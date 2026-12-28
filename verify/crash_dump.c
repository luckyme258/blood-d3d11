/* verify/crash_dump.c
 *
 * Blood GUI 崩溃现场采集器 —— 补零安装方案（zig cc + mingw + DWARF，无 PDB）
 * 缺失的那一段："崩了之后 AI 能直接读到现场"。
 *
 * 问题：本机没有 WinDbg 的 !analyze 可用，进程崩了只留一个 exit code；
 *       DWARF 段虽然已经进产物（docs/13），但没有任何东西去消费它。
 * 做法：进程内 SetUnhandledExceptionFilter，把异常码 + 出错模块 + 出错 RVA +
 *       栈帧 RVA 列表写成一段自描述 JSON。RVA 交给 sym_addr.exe，
 *       用 PE 里的 .debug_line 还原成 file:line。
 *
 * 三条硬约束（handler 跑在"堆可能已经坏了"的上下文里）：
 *   1. 不调用任何可能分配内存的 API —— 无 malloc / 无 printf / 无 C++ 异常
 *   2. 只用预分配 static 缓冲 + CreateFileW / WriteFile
 *   3. 一次写完即 TerminateProcess，不做清理、不返回给宿主
 *
 * 为什么输出 RVA 而不是绝对地址：ASLR 下绝对地址每次不同，只有 RVA 能和
 * .debug_line 里链接期的地址对上（sym_addr 会把两边都归一化成 RVA）。
 */

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winnt.h>
#include <dbghelp.h>
#include <stdint.h>
#include <string.h>

#if !defined(__x86_64__) && !defined(_M_X64)
#error "crash_dump.c 只支持 x86-64：栈展开依赖 RtlVirtualUnwind 的 x64 SEH"
#endif

#define CD_BUF_SIZE   (64 * 1024)
#define CD_MAX_FRAMES 48
#define CD_PATH_W     640

static char    g_buf[CD_BUF_SIZE];
static size_t  g_len;
static wchar_t g_path_w[CD_PATH_W];
static int     g_installed;

/* ---- minidump：系统自带 dbghelp.dll，不需要任何 SDK ---- */
typedef BOOL (WINAPI *PFN_MiniDumpWriteDump)(
    HANDLE, DWORD, HANDLE, MINIDUMP_TYPE,
    PMINIDUMP_EXCEPTION_INFORMATION,
    PMINIDUMP_USER_STREAM_INFORMATION,
    PMINIDUMP_CALLBACK_INFORMATION);

static PFN_MiniDumpWriteDump g_pMiniDumpWriteDump;
static HMODULE               g_dbghelp;
static wchar_t               g_dump_path_w[CD_PATH_W];
static int                   g_dump_ready;

/* ============================ 无分配写入器 ============================ */

static void bput(const char *s) {
    size_t n = strlen(s);
    if (g_len + n < CD_BUF_SIZE - 1) { memcpy(g_buf + g_len, s, n); g_len += n; }
}

static void bputc(char c) {
    if (g_len < CD_BUF_SIZE - 1) g_buf[g_len++] = c;
}

static void bput_u64(uint64_t v) {
    char t[24];
    int i = 0;
    if (v == 0) { bputc('0'); return; }
    while (v) { t[i++] = (char)('0' + (v % 10)); v /= 10; }
    while (i) bputc(t[--i]);
}

static void bput_hex(uint64_t v) {
    static const char *H = "0123456789ABCDEF";
    char t[16];
    int i;
    for (i = 0; i < 16; i++) t[15 - i] = H[(v >> (i * 4)) & 0xF];
    bput("0x");
    for (i = 0; i < 16; i++) bputc(t[i]);
}

/* JSON 字符串转义：只处理 " \ 和 0x00-0x1F，够用且不分配 */
static void bput_json_ascii(const char *s) {
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') { bputc('\\'); bputc((char)c); }
        else if (c == '\n') bput("\\n");
        else if (c == '\r') bput("\\r");
        else if (c == '\t') bput("\\t");
        else if (c < 0x20) { const char *H = "0123456789abcdef"; bput("\\u00"); bputc(H[c >> 4]); bputc(H[c & 0xF]); }
        else bputc((char)c);
    }
}

/* 宽字符路径 -> UTF-8 JSON 字符串。用栈上固定缓冲，不进堆。 */
static void bput_json_wpath(const wchar_t *w) {
    char tmp[CD_PATH_W * 4];
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, tmp, (int)sizeof(tmp), NULL, NULL);
    if (n <= 0) { bput("\"<unconvertible>\""); return; }
    bputc('"');
    bput_json_ascii(tmp);
    bputc('"');
}

/* ============================ PE / 模块 ============================ */

/* 从已加载模块的基址读 PE 头。崩溃路径上防御性检查每一步。 */
static int pe_query(uint64_t base, wchar_t *path, DWORD path_cch, uint32_t *size_of_image, uint64_t *pref_base) {
    uint16_t *mz = (uint16_t *)(uintptr_t)base;
    if (!mz) return 0;
    if (*mz != IMAGE_DOS_SIGNATURE) return 0;

    int32_t e_lfanew = *(int32_t *)(uintptr_t)(base + 0x3C);
    if (e_lfanew <= 0 || e_lfanew > 0x1000) return 0;

    IMAGE_NT_HEADERS64 *nt = (IMAGE_NT_HEADERS64 *)(uintptr_t)(base + (uint32_t)e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;
    if (nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return 0;

    if (size_of_image) *size_of_image = nt->OptionalHeader.SizeOfImage;
    if (pref_base)     *pref_base     = nt->OptionalHeader.ImageBase;
    if (path && path_cch) {
        DWORD got = GetModuleFileNameW((HMODULE)(uintptr_t)base, path, path_cch);
        if (got == 0) path[0] = 0;
        else if (got >= path_cch) path[path_cch - 1] = 0;
    }
    return 1;
}

/* ============================ 栈展开 ============================ */

typedef struct { uint64_t rva; } cd_frame;

/* 用 x64 SEH 的 .pdata unwind 信息走栈。不走 dbghelp、不读磁盘。
 * 读栈内存一律用 ReadProcessMemory —— 它在越界时干净地失败，不像裸指针解引用会二次崩。 */
static int cd_walk_stack(EXCEPTION_POINTERS *ep, uint64_t mod_base, uint32_t mod_size,
                         cd_frame *out, int max) {
    CONTEXT ctx = *ep->ContextRecord;
    int n = 0;
    uint64_t mod_hi = mod_base + (uint64_t)mod_size;

    for (int i = 0; i < max; i++) {
        uint64_t pc = (uint64_t)ctx.Rip;
        if (pc == 0) break;

        /* 只收落在本模块映像范围内的帧：ntdll / kernel32 的地址没有本模块的
         * .debug_line，混进去只会让查表结果变成噪音 */
        if (pc >= mod_base && pc < mod_hi) out[n].rva = pc - mod_base, n++;

        DWORD64 image_base = 0;
        PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry((DWORD64)ctx.Rip, &image_base, NULL);

        uint64_t next_rip = 0;
        if (rf) {
            PVOID handler_data = NULL;
            DWORD64 establisher = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, (DWORD64)ctx.Rip, rf,
                             &ctx, &handler_data, &establisher, NULL);
            next_rip = (uint64_t)ctx.Rip;
        } else {
            /* leaf 函数没有 unwind 记录：返回地址就在栈顶 */
            uint64_t *sp = (uint64_t *)(uintptr_t)ctx.Rsp;
            uint64_t ret = 0;
            SIZE_T got = 0;
            if (!sp) break;
            if (!ReadProcessMemory(GetCurrentProcess(), sp, &ret, sizeof(ret), &got)) break;
            if (got != sizeof(ret) || ret == 0) break;
            ctx.Rip = (DWORD64)ret;
            ctx.Rsp += 8;
            next_rip = ret;
        }

        if (next_rip == 0 || next_rip == pc) break;   /* 展不下去了 */
        if (n >= max) break;
    }
    return n;
}

/* ============================ handler ============================ */

static const char *cd_exc_name(DWORD code) {
    switch (code) {
    case EXCEPTION_ACCESS_VIOLATION:      return "ACCESS_VIOLATION";
    case EXCEPTION_ARRAY_BOUNDS_EXCEEDED: return "ARRAY_BOUNDS_EXCEEDED";
    case EXCEPTION_DATATYPE_MISALIGNMENT: return "DATATYPE_MISALIGNMENT";
    case EXCEPTION_FLT_DIVIDE_BY_ZERO:    return "FLT_DIVIDE_BY_ZERO";
    case EXCEPTION_ILLEGAL_INSTRUCTION:   return "ILLEGAL_INSTRUCTION";
    case EXCEPTION_INT_DIVIDE_BY_ZERO:    return "INT_DIVIDE_BY_ZERO";
    case EXCEPTION_INT_OVERFLOW:          return "INT_OVERFLOW";
    case EXCEPTION_PRIV_INSTRUCTION:      return "PRIV_INSTRUCTION";
    case EXCEPTION_STACK_OVERFLOW:        return "STACK_OVERFLOW";
    case EXCEPTION_IN_PAGE_ERROR:         return "IN_PAGE_ERROR";
    case 0xE06D7363:                      return "CPP_EXCEPTION_UNCAUGHT";
    default:                              return "UNKNOWN";
    }
}

static LONG WINAPI cd_handler(EXCEPTION_POINTERS *ep);

/* 链接期注入用：把本 handler 的地址交出去（给 SetUnhandledExceptionFilter 用），
 * 并允许指定"下一个"handler —— Blood 程序自己也会装一个 SetUnhandledExceptionFilter，
 * 两个只能共用一个槽位，所以由注入侧做 IAT 链式转接：先写我们的 JSON/minidump，
 * 再调上游那个（它负责打 backtrace 并 TerminateProcess）。 */
static LPTOP_LEVEL_EXCEPTION_FILTER g_next_filter;

void *crash_dump_handler_addr(void) { return (void *)cd_handler; }

void crash_dump_set_next_handler(void *fn) {
    g_next_filter = (LPTOP_LEVEL_EXCEPTION_FILTER)fn;
}

static LONG WINAPI cd_handler(EXCEPTION_POINTERS *ep) {
    g_len = 0;

    /* 先落 minidump：它要遍历全部线程抓 CONTEXT，越早做状态越完整。
     * 失败不影响后面的 JSON —— 两条路互不依赖。 */
    int dump_ok = 0;
    if (g_dump_ready && g_pMiniDumpWriteDump && g_dump_path_w[0]) {
        HANDLE hd = CreateFileW(g_dump_path_w, GENERIC_WRITE, FILE_SHARE_READ, NULL,
                                CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (hd != INVALID_HANDLE_VALUE) {
            MINIDUMP_EXCEPTION_INFORMATION mei;
            mei.ThreadId          = GetCurrentThreadId();
            mei.ExceptionPointers = ep;
            mei.ClientPointers    = FALSE;
            if (g_pMiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), hd,
                                     MiniDumpNormal, &mei, NULL, NULL))
                dump_ok = 1;
            CloseHandle(hd);
        }
    }

    PEXCEPTION_RECORD er = ep->ExceptionRecord;
    uint64_t fault_addr = (uint64_t)er->ExceptionAddress;
    uint64_t mod_base = 0;
    HMODULE hmod = NULL;

    /* 找出异常地址落在哪个模块里 */
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                       GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCWSTR)(uintptr_t)fault_addr, &hmod);
    if (hmod) mod_base = (uint64_t)(uintptr_t)hmod;

    /* 主模块（exe）永远也报一份，便于对照 */
    uint64_t exe_base = (uint64_t)(uintptr_t)GetModuleHandleW(NULL);

    static wchar_t wpath_exe[CD_PATH_W];
    static wchar_t wpath_mod[CD_PATH_W];
    uint32_t size_exe = 0, size_mod = 0;
    uint64_t pref_exe = 0, pref_mod = 0;

    int ok_exe = pe_query(exe_base, wpath_exe, CD_PATH_W, &size_exe, &pref_exe);
    int ok_mod = (mod_base && mod_base != exe_base)
               ? pe_query(mod_base, wpath_mod, CD_PATH_W, &size_mod, &pref_mod)
               : 0;

    bput("{\n  \"schema\": \"blood_ui.crash/1\",\n");

    bput("  \"exe\": ");
    if (ok_exe) bput_json_wpath(wpath_exe); else bput("\"<unknown>\"");
    bput(",\n");

    bput("  \"minidump\": ");
    if (dump_ok) bput_json_wpath(g_dump_path_w); else bput("null");
    bput(",\n");

    bput("  \"exe_base_actual\": "); bput_hex(exe_base); bput(",\n");
    bput("  \"image_base_preferred\": "); bput_hex(pref_exe); bput(",\n");
    bput("  \"size_of_image\": "); bput_u64(size_exe); bput(",\n");

    /* ---- 异常本体 ---- */
    bput("  \"exception\": {\n");
    bput("    \"code\": ");       bput_u64(er->ExceptionCode); bput(",\n");
    bput("    \"code_hex\": ");   bput_hex(er->ExceptionCode); bput(",\n");
    bput("    \"name\": \"");     bput(cd_exc_name(er->ExceptionCode)); bput("\",\n");
    bput("    \"address\": ");    bput_hex(fault_addr); bput(",\n");
    bput("    \"address_rva\": ");bput_u64(fault_addr >= mod_base ? fault_addr - mod_base : 0); bput(",\n");
    bput("    \"flags\": ");      bput_u64(er->ExceptionFlags); bput(",\n");

    /* 访问违例的两个附加参数：读还是写、访问了哪个地址 —— 这两个值是定位真因的关键 */
    if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2) {
        bput("    \"av_kind\": \"");
        bput(er->ExceptionInformation[0] == 0 ? "read" :
             er->ExceptionInformation[0] == 1 ? "write" : "execute");
        bput("\",\n");
        bput("    \"av_address\": "); bput_hex(er->ExceptionInformation[1]); bput(",\n");
    }

    bput("    \"module\": ");
    if (ok_mod)      bput_json_wpath(wpath_mod);
    else if (ok_exe) bput_json_wpath(wpath_exe);
    else             bput("\"<unknown>\"");
    bput(",\n");

    bput("    \"module_base_actual\": "); bput_hex(mod_base ? mod_base : exe_base); bput(",\n");
    bput("    \"module_image_base_preferred\": "); bput_hex(ok_mod ? pref_mod : pref_exe); bput(",\n");
    bput("    \"module_size_of_image\": "); bput_u64(ok_mod ? size_mod : size_exe); bput("\n");
    bput("  },\n");

    /* ---- 栈帧 ---- */
    cd_frame frames[CD_MAX_FRAMES];
    int nf = cd_walk_stack(ep, exe_base, size_exe, frames, CD_MAX_FRAMES);

    bput("  \"stack\": [\n");
    for (int i = 0; i < nf; i++) {
        bput("    { \"i\": "); bput_u64((uint64_t)i);
        bput(", \"rva\": ");   bput_u64(frames[i].rva);
        bput(", \"addr\": ");  bput_hex(exe_base + frames[i].rva);
        bput(" }");
        if (i + 1 < nf) bputc(',');
        bputc('\n');
    }
    bput("  ],\n");

    bput("  \"hint\": \"把 stack[].rva 交给 sym_addr.exe -exe <本文的 exe> -rva <n>，"
         "用 .debug_line 还原成 file:line；address_rva 是崩溃指令本身的 RVA\",\n");
    bput("  \"note\": \"RVA 相对本模块基址；无 -gdwarf-4 的产物查不到行号，"
         "构建时需 BLOOD_DEBUG=1\"\n");
    bput("}\n");

    /* 落盘。handler 里只做一次写，写完就走。 */
    if (g_path_w[0]) {
        HANDLE h = CreateFileW(g_path_w, GENERIC_WRITE, FILE_SHARE_READ, NULL,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (h != INVALID_HANDLE_VALUE) {
            DWORD wrote = 0;
            WriteFile(h, g_buf, (DWORD)g_len, &wrote, NULL);
            CloseHandle(h);
        }
    }

    /* 链式转接：上游（Blood 运行时）也装了一个 unhandled filter，它负责打 backtrace
     * 并 TerminateProcess。我们的现场已经落盘，这里把它叫上，两边都留。 */
    if (g_next_filter && (void *)g_next_filter != (void *)cd_handler) {
        return g_next_filter(ep);
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

/* ============================ 对外接口 ============================ */

/* json_path 用 UTF-8（ANSI 也行），相对路径是相对进程当前目录 */
void crash_dump_install(const char *json_path) {
    if (!json_path || !json_path[0]) return;
    if (MultiByteToWideChar(CP_UTF8, 0, json_path, -1, g_path_w, CD_PATH_W) <= 0) {
        if (MultiByteToWideChar(CP_ACP, 0, json_path, -1, g_path_w, CD_PATH_W) <= 0) return;
    }
    SetUnhandledExceptionFilter(cd_handler);
    g_installed = 1;
}

/* 带 minidump 的安装。dbghelp.dll 是 Windows 系统组件（System32 下），
 * 不需要装 Debugging Tools —— 这一步仍然零安装。 */
void crash_dump_install_ex(const char *json_path, const char *dump_path) {
    crash_dump_install(json_path);

    g_dump_ready = 0;
    g_dump_path_w[0] = 0;
    if (!dump_path || !dump_path[0]) return;

    if (MultiByteToWideChar(CP_UTF8, 0, dump_path, -1, g_dump_path_w, CD_PATH_W) <= 0 &&
        MultiByteToWideChar(CP_ACP, 0, dump_path, -1, g_dump_path_w, CD_PATH_W) <= 0) {
        g_dump_path_w[0] = 0;
        return;
    }

    if (!g_dbghelp) g_dbghelp = LoadLibraryW(L"dbghelp.dll");
    if (!g_dbghelp) return;
    if (!g_pMiniDumpWriteDump)
        g_pMiniDumpWriteDump = (PFN_MiniDumpWriteDump)(void *)GetProcAddress(g_dbghelp, "MiniDumpWriteDump");

    g_dump_ready = (g_pMiniDumpWriteDump != NULL);
}

int crash_dump_is_installed(void) { return g_installed; }
