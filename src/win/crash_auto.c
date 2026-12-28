/* crash_auto.c —— 把 crash_dump_install_ex 接进「Blood 程序本体」的自动安装器。
 *
 * 为什么用这种方式：Blood 侧加 FFI 声明要改上游包（`pkg/ui/...`），本仓纪律是上游只读；
 * 而 `blood build` 的链接阶段由我们自己的 clang 垫片（`tools/clang_shim.c`）转发，
 * 所以可以在**链接期**把一个带构造函数的 .obj 塞进任何 Blood 产出的 exe —— 零源码改动。
 * 构造函数在 `main` 之前跑（本机 zig cc -target x86_64-windows-gnu 实测，见 build/ctor_probe.*）。
 *
 * 落盘位置：默认跟着 exe 走（<exe目录>\crash.json / crash.dmp），不依赖当前工作目录——
 * Blood 程序被别的进程拉起来时 cwd 不一定是 exe 目录。
 *
 * 环境变量：
 *   BLOOD_CRASH_JSON=<utf8 路径>   覆盖 JSON 落盘路径
 *   BLOOD_CRASH_DMP=<utf8 路径>    覆盖 minidump 路径；设为空串则只要 JSON 不要 dump
 *   BLOOD_CRASH_TRACE=1            安装时往 <exe目录>\crash_auto.log 追加一行（自证用）
 *   BLOOD_CRASH_SELFTEST=1         起一个线程，500 ms 后故意写 0x10 制造 0xC0000005
 *                                  —— 用来在真实 Blood 程序里验证「崩溃时 handler 还在」
 *                                  （防止 Blood 运行时在 main 之后又把
 *                                  SetUnhandledExceptionFilter 换成它自己的）
 *
 * 编译（与 Blood 链接目标同为 windows-gnu）：
 *   zig cc -target x86_64-windows-gnu -O2 -c -o build\crash_auto.obj src\win\crash_auto.c
 *   zig cc -target x86_64-windows-gnu -O2 -c -o build\crash_dump.obj verify\crash_dump.c
 * 注入：
 *   $env:BLOOD_CC_EXTRA_OBJ='<repo>\build\crash_auto.obj;<repo>\build\crash_dump.obj'
 */

#include <windows.h>
#include <stdio.h>
#include <string.h>

/* verify/crash_dump.c 提供 */
void crash_dump_install_ex(const char *json_path, const char *dump_path);
int crash_dump_is_installed(void);
void *crash_dump_handler_addr(void);
void crash_dump_set_next_handler(void *fn);

typedef LPTOP_LEVEL_EXCEPTION_FILTER (WINAPI *PFN_SET_UEF)(LPTOP_LEVEL_EXCEPTION_FILTER);

static PFN_SET_UEF g_real_set_uef;
static LPTOP_LEVEL_EXCEPTION_FILTER g_our_handler;
static const char *g_iat_note = "not-tried";
static int g_iat_hits;

#define CA_PATH_W 1024
#define CA_PATH_A 4096

static int wide_to_utf8(const wchar_t *w, char *out, int cch) {
    return WideCharToMultiByte(CP_UTF8, 0, w, -1, out, cch, NULL, NULL);
}

/* 取 exe 所在目录，带结尾反斜杠 */
static int exe_dir_w(wchar_t *out, int cch) {
    DWORD n = GetModuleFileNameW(NULL, out, (DWORD)cch);
    if (n == 0 || n >= (DWORD)cch) return 0;
    for (DWORD i = n; i > 0; i--) {
        wchar_t c = out[i - 1];
        if (c == L'\\' || c == L'/') { out[i] = L'\0'; return 1; }
    }
    if (cch > 1) { out[0] = L'.'; out[1] = L'\\'; out[2] = L'\0'; return 1; }
    return 0;
}

static void append_w(wchar_t *dst, int cch, const wchar_t *suffix) {
    size_t have = wcslen(dst);
    size_t room = (size_t)cch - have - 1;
    if (room == 0) return;
    wcsncat(dst, suffix, room);
}

/* 解析一个路径：环境变量优先（UTF-8），否则 <exe目录>\<default_name>。
 * 环境变量存在但为空串 = 显式关闭该路径。 */
static void resolve_path(const char *env_name, const wchar_t *default_name,
                         char *out_a, int cch_a) {
    out_a[0] = '\0';
    const char *e = getenv(env_name);
    if (e) {
        if (!e[0]) return;
        strncpy(out_a, e, (size_t)cch_a - 1);
        out_a[cch_a - 1] = '\0';
        return;
    }
    wchar_t path[CA_PATH_W];
    if (!exe_dir_w(path, CA_PATH_W)) return;
    append_w(path, CA_PATH_W, default_name);
    if (wide_to_utf8(path, out_a, cch_a) <= 0) out_a[0] = '\0';
}

static void trace_line(const char *msg) {
    const char *t = getenv("BLOOD_CRASH_TRACE");
    if (!t || t[0] != '1') return;
    wchar_t dir[CA_PATH_W];
    if (!exe_dir_w(dir, CA_PATH_W)) return;
    append_w(dir, CA_PATH_W, L"crash_auto.log");
    HANDLE h = CreateFileW(dir, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD wrote = 0;
    WriteFile(h, msg, (DWORD)strlen(msg), &wrote, NULL);
    WriteFile(h, "\r\n", 2, &wrote, NULL);
    CloseHandle(h);
}

/* ---------------- IAT 链式转接 ----------------
 *
 * 背景（实测得出的硬约束）：Blood 生成的程序**自己**会调 SetUnhandledExceptionFilter
 * 装一个 handler（`__blood_win_unhandled_exception`，打 "blood crash: ..." + backtrace
 * 后 TerminateProcess(101)）。这个调用发生在我们构造函数之后，会把我们的顶掉——
 * crashy.exe 实测：崩溃时只有 Blood 的 backtrace，没有 crash.json。
 *
 * 单槽位没法"两个都装"，所以改从导入表下手：把我们自己的 handler 一直保持在位，
 * 谁再来调 SetUnhandledExceptionFilter 就被截住，把它的 handler 记成"下一个"。
 * 崩溃时先落我们的 JSON/minidump，再调它的 —— Blood 的 backtrace 照样打。
 */
static LPTOP_LEVEL_EXCEPTION_FILTER WINAPI my_set_uef(LPTOP_LEVEL_EXCEPTION_FILTER f);

static int hook_set_uef(void) {
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    if (!k32) { g_iat_note = "no-kernel32"; return 0; }
    void *real = (void *)GetProcAddress(k32, "SetUnhandledExceptionFilter");
    if (!real) { g_iat_note = "no-symbol"; return 0; }

    BYTE *base = (BYTE *)GetModuleHandleW(NULL);
    if (!base) { g_iat_note = "no-exe"; return 0; }
    IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER *)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) { g_iat_note = "bad-dos"; return 0; }
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) { g_iat_note = "bad-nt"; return 0; }
    IMAGE_DATA_DIRECTORY *dir = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir->VirtualAddress) { g_iat_note = "no-iat"; return 0; }

    IMAGE_IMPORT_DESCRIPTOR *imp = (IMAGE_IMPORT_DESCRIPTOR *)(base + dir->VirtualAddress);
    for (; imp->Name; imp++) {
        IMAGE_THUNK_DATA *th = (IMAGE_THUNK_DATA *)(base + imp->FirstThunk);
        if (!imp->FirstThunk) continue;
        for (; th->u1.Function; th++) {
            void **slot = (void **)&th->u1.Function;
            if (*slot != real) continue;
            DWORD oldp = 0;
            if (!VirtualProtect(slot, sizeof(void *), PAGE_READWRITE, &oldp)) continue;
            *slot = (void *)my_set_uef;
            VirtualProtect(slot, sizeof(void *), oldp, &oldp);
            g_iat_hits++;
        }
    }
    g_iat_note = g_iat_hits ? "patched" : "not-found";
    return g_iat_hits;
}

/* 任何模块来装 unhandled filter 都走这里：记下它，但槽位里始终留我们的 */
static LPTOP_LEVEL_EXCEPTION_FILTER WINAPI my_set_uef(LPTOP_LEVEL_EXCEPTION_FILTER f) {
    LPTOP_LEVEL_EXCEPTION_FILTER prev = NULL;
    if (g_real_set_uef && g_our_handler) prev = g_real_set_uef(g_our_handler);
    crash_dump_set_next_handler((void *)((f && f != g_our_handler) ? f : NULL));
    return prev;
}

static DWORD WINAPI selftest_thread(LPVOID p) {
    (void)p;
    Sleep(500);
    volatile int *boom = (volatile int *)(ULONG_PTR)0x10;
    *boom = 1;             /* 故意触发 0xC0000005，验证崩溃时 handler 仍是我们的 */
    return 0;
}

__attribute__((constructor)) static void crash_auto_install(void) {
    char js[CA_PATH_A], dp[CA_PATH_A];
    resolve_path("BLOOD_CRASH_JSON", L"crash.json", js, CA_PATH_A);
    resolve_path("BLOOD_CRASH_DMP", L"crash.dmp", dp, CA_PATH_A);

    const char *dmp_env = getenv("BLOOD_CRASH_DMP");
    if (dmp_env && !dmp_env[0]) dp[0] = '\0';   /* 显式关掉 dump */

    if (!js[0]) { trace_line("install skipped: no json path"); return; }
    crash_dump_install_ex(js, dp[0] ? dp : NULL);

    /* 抢先把自己装上位（crash_dump_install_ex 内部已调过一次，这里拿到真 API 指针），
     * 再把 exe 导入表里的 SetUnhandledExceptionFilter 换成转接器，
     * 让 Blood 运行时后装的那个 handler 变成"下一个"而不是把我们顶掉。 */
    {
        HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
        if (k32) g_real_set_uef = (PFN_SET_UEF)(void *)GetProcAddress(k32, "SetUnhandledExceptionFilter");
        g_our_handler = (LPTOP_LEVEL_EXCEPTION_FILTER)crash_dump_handler_addr();
        if (g_real_set_uef && g_our_handler) g_real_set_uef(g_our_handler);
        hook_set_uef();
    }

    char line[1600];
    _snprintf(line, sizeof line, "installed=%d json=%s dmp=%s iat=%s(%d)",
              crash_dump_is_installed(), js, dp[0] ? dp : "(none)", g_iat_note, g_iat_hits);
    line[sizeof line - 1] = '\0';
    trace_line(line);

    const char *st = getenv("BLOOD_CRASH_SELFTEST");
    if (st && st[0] == '1') {
        HANDLE th = CreateThread(NULL, 0, selftest_thread, NULL, 0, NULL);
        if (th) CloseHandle(th);
    }
}

/* 给 C 侧探针/以后 Blood FFI 调用用的显式入口（幂等：crash_dump_install_ex 可重复调） */
void blood_crash_auto_install(void) { crash_auto_install(); }
