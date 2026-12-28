/* verify/dmp_threads.c
 *
 * 从 minidump 里把「全部线程」的现场摊开 —— 崩溃线程只是其中一个。
 *
 * 为什么需要它：crash_dump.c 的 JSON 只记录**崩溃线程**的栈。真出现死锁 / 卡死 /
 * 某个后台线程把状态搞坏时，要看的是"崩的那一刻别的线程都在干什么"。
 * 这正是 WinDbg 里 `~*k` 干的事。
 *
 * 为什么不用 WinDbg 读：它要 PDB 才认得出函数名。我们没 PDB，但 minidump 里有
 * 每个线程的 CONTEXT（寄存器快照）和栈内存 —— 这两样足够算出「每条线程的 RIP
 * 相对模块的 RVA」以及「栈上有哪些返回地址候选」，交给 sym_addr 就能落成源码行。
 *
 * 已知粒度限制：这里做的是**浅栈**（栈上扫描落在模块映像内的 QWORD），不是完整
 * unwind。完整 unwind 要用 .pdata + RtlVirtualUnwind，但那个 API 会直接解引用
 * 死进程的地址（UnwindData 是 RVA，它自己加到 ImageBase 上），离线场景不能直接用，
 * 得自己实现 x64 的 unwind opcode 解释器。留作后续。
 *
 * 用法：dmp_threads.exe <xxx.dmp> [--rva-list]
 *   --rva-list  额外打印一行可直接粘给 sym_addr 的 -rva 参数
 */

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <dbghelp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

/* ============================ 小工具 ============================ */

static void die(const char *m) { fprintf(stderr, "dmp_threads: %s\n", m); exit(2); }

static uint8_t *read_all(const char *path, size_t *out_n) {
    FILE *f = fopen(path, "rb");
    if (!f) die("打不开 dmp");
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    if (n <= 0) die("dmp 是空的");
    rewind(f);
    uint8_t *b = (uint8_t *)malloc((size_t)n);
    if (!b) die("oom");
    if (fread(b, 1, (size_t)n, f) != (size_t)n) die("读 dmp 失败");
    fclose(f);
    *out_n = (size_t)n;
    return b;
}

/* ============================ 内存区间（模拟读死进程） ============================ */

typedef struct {
    uint64_t start;
    uint64_t size;
    const uint8_t *data;
} mrange_t;

static mrange_t *g_ranges;
static size_t    g_nranges;

/* 从 minidump 的内存表里读出目标地址的一段字节。读不到就返回 0。 */
static int read_mem(uint64_t addr, void *dst, size_t len) {
    for (size_t i = 0; i < g_nranges; i++) {
        uint64_t s = g_ranges[i].start;
        uint64_t e = s + g_ranges[i].size;
        if (addr >= s && addr + len <= e) {
            memcpy(dst, g_ranges[i].data + (addr - s), len);
            return 1;
        }
    }
    return 0;
}

/* ============================ 模块 ============================ */

typedef struct {
    uint64_t base;
    uint32_t size;
    char     name[260];
} mod_t;

static mod_t *g_mods;
static size_t g_nmods;

/* 地址落在哪个模块里；返回模块下标，否则 -1 */
static int mod_of(uint64_t addr, uint64_t *out_rva) {
    for (size_t i = 0; i < g_nmods; i++) {
        if (addr >= g_mods[i].base && addr < g_mods[i].base + (uint64_t)g_mods[i].size) {
            if (out_rva) *out_rva = addr - g_mods[i].base;
            return (int)i;
        }
    }
    return -1;
}

static const char *base_name(const char *p) {
    const char *s = p;
    for (const char *q = p; *q; q++) if (*q == '\\' || *q == '/') s = q + 1;
    return s;
}

/* 从磁盘上的 PE 读 .text 的 [RVA, RVA+Size)。
 * 浅栈扫描必须限定在代码段内 —— 不然数据段里的函数指针、vtable、GP 值
 * 都会被当成返回地址，实测就混进来过一条 .rdata 的地址。 */
static void pe_text_range(const char *path, uint64_t *out_rva, uint32_t *out_size) {
    *out_rva = 0;
    *out_size = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return;

    uint8_t hdr[8192];
    size_t got = fread(hdr, 1, sizeof(hdr), f);
    fclose(f);
    if (got < 128) return;

    int32_t lf = *(int32_t *)(hdr + 0x3C);
    if (lf <= 0 || (size_t)lf + 24 > got) return;

    uint16_t nsec   = *(uint16_t *)(hdr + lf + 6);
    uint16_t optsz  = *(uint16_t *)(hdr + lf + 20);
    size_t   secoff = (size_t)lf + 24 + (size_t)optsz;

    if (secoff + (size_t)nsec * 40 > got) return;   /* 节表超出预读缓冲就不猜了 */

    for (uint16_t i = 0; i < nsec; i++) {
        const uint8_t *s = hdr + secoff + (size_t)i * 40;
        if (memcmp(s, ".text", 5) == 0) {
            *out_size = *(uint32_t *)(s + 8);
            *out_rva  = *(uint32_t *)(s + 12);
            return;
        }
    }
}

/* ============================ 主流程 ============================ */

typedef struct {
    uint32_t tid;
    uint64_t teb;
    uint64_t stack_start;
    uint32_t stack_size;
    const CONTEXT *ctx;
} thread_t;

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "用法: dmp_threads.exe <xxx.dmp> [--rva-list]\n");
        return 2;
    }
    int want_rva_list = 0;
    for (int i = 2; i < argc; i++) if (strcmp(argv[i], "--rva-list") == 0) want_rva_list = 1;

    size_t n = 0;
    uint8_t *buf = read_all(argv[1], &n);

    MINIDUMP_HEADER *hdr = (MINIDUMP_HEADER *)buf;
    if (hdr->Signature != MINIDUMP_SIGNATURE) die("不是 minidump（签名不是 MDMP）");
    if ((size_t)hdr->StreamDirectoryRva + (size_t)hdr->NumberOfStreams * sizeof(MINIDUMP_DIRECTORY) > n)
        die("目录越界");

    MINIDUMP_DIRECTORY *dir = (MINIDUMP_DIRECTORY *)(buf + hdr->StreamDirectoryRva);

    MINIDUMP_THREAD_LIST       *tlist = NULL;
    MINIDUMP_MODULE_LIST       *mlist = NULL;
    MINIDUMP_MEMORY_LIST       *mem32 = NULL;
    MINIDUMP_MEMORY64_LIST     *mem64 = NULL;
    MINIDUMP_EXCEPTION_STREAM  *exc   = NULL;

    for (ULONG i = 0; i < hdr->NumberOfStreams; i++) {
        void *p = buf + dir[i].Location.Rva;
        switch (dir[i].StreamType) {
        case ThreadListStream:     tlist = (MINIDUMP_THREAD_LIST *)p; break;
        case ModuleListStream:     mlist = (MINIDUMP_MODULE_LIST *)p; break;
        case MemoryListStream:     mem32 = (MINIDUMP_MEMORY_LIST *)p; break;
        case Memory64ListStream:   mem64 = (MINIDUMP_MEMORY64_LIST *)p; break;
        case ExceptionStream:      exc   = (MINIDUMP_EXCEPTION_STREAM *)p; break;
        default: break;
        }
    }

    if (!tlist) die("dmp 里没有 ThreadListStream");
    if (!mlist) die("dmp 里没有 ModuleListStream");

    /* ---- 模块表 ---- */
    g_nmods = mlist->NumberOfModules;
    g_mods = (mod_t *)calloc(g_nmods ? g_nmods : 1, sizeof(mod_t));
    for (ULONG i = 0; i < mlist->NumberOfModules; i++) {
        MINIDUMP_MODULE *m = &mlist->Modules[i];
        g_mods[i].base = m->BaseOfImage;
        g_mods[i].size = m->SizeOfImage;
        if (m->ModuleNameRva) {
            MINIDUMP_STRING *s = (MINIDUMP_STRING *)(buf + m->ModuleNameRva);
            size_t cch = s->Length / 2;
            if (cch > 259) cch = 259;
            WideCharToMultiByte(CP_UTF8, 0, s->Buffer, (int)cch, g_mods[i].name, 259, NULL, NULL);
            g_mods[i].name[cch] = 0;
        }
    }

    /* ---- 内存区间 ---- */
    if (mem64) {
        g_nranges = (size_t)mem64->NumberOfMemoryRanges;
        g_ranges = (mrange_t *)calloc(g_nranges ? g_nranges : 1, sizeof(mrange_t));
        uint64_t off = mem64->BaseRva;
        for (size_t i = 0; i < g_nranges; i++) {
            g_ranges[i].start = mem64->MemoryRanges[i].StartOfMemoryRange;
            g_ranges[i].size  = mem64->MemoryRanges[i].DataSize;
            g_ranges[i].data  = buf + off;
            off += mem64->MemoryRanges[i].DataSize;
        }
    } else if (mem32) {
        g_nranges = mem32->NumberOfMemoryRanges;
        g_ranges = (mrange_t *)calloc(g_nranges ? g_nranges : 1, sizeof(mrange_t));
        for (size_t i = 0; i < g_nranges; i++) {
            g_ranges[i].start = mem32->MemoryRanges[i].StartOfMemoryRange;
            g_ranges[i].size  = mem32->MemoryRanges[i].Memory.DataSize;
            g_ranges[i].data  = buf + mem32->MemoryRanges[i].Memory.Rva;
        }
    }
    if (!g_nranges) die("dmp 里没有任何内存区间 —— 用 MiniDumpNormal 抓的应该带线程栈");

    /* 主模块：优先名字以 .exe 结尾的那个 */
    int main_mod = 0;
    for (size_t i = 0; i < g_nmods; i++) {
        size_t l = strlen(g_mods[i].name);
        if (l > 4 && _stricmp(g_mods[i].name + l - 4, ".exe") == 0) { main_mod = (int)i; break; }
    }

    printf("dmp        : %s\n", argv[1]);
    printf("file_size  : %llu\n", (unsigned long long)n);
    printf("modules    : %llu\n", (unsigned long long)g_nmods);
    printf("threads    : %lu\n", (unsigned long)tlist->NumberOfThreads);
    printf("mem_ranges : %llu\n", (unsigned long long)g_nranges);
    printf("main_mod   : %s  base=0x%llX size=%u\n",
           g_mods[main_mod].name, (unsigned long long)g_mods[main_mod].base, g_mods[main_mod].size);

    uint32_t fault_tid = 0;
    if (exc) {
        fault_tid = exc->ThreadId;
        printf("exception  : tid=%lu code=0x%08lX addr=0x%llX\n",
               (unsigned long)fault_tid,
               (unsigned long)exc->ExceptionRecord.ExceptionCode,
               (unsigned long long)(uintptr_t)exc->ExceptionRecord.ExceptionAddress);
    } else {
        printf("exception  : (无 ExceptionStream)\n");
    }
    printf("\n");

    /* ---- 逐线程 ---- */
    uint64_t *all_rvas = (uint64_t *)calloc((size_t)tlist->NumberOfThreads * 16 + 64, sizeof(uint64_t));
    size_t    nall = 0;

    for (ULONG t = 0; t < tlist->NumberOfThreads; t++) {
        MINIDUMP_THREAD *th = &tlist->Threads[t];
        int is_fault = (th->ThreadId == fault_tid);

        printf("--- thread %lu  tid=%lu%s ---\n",
               (unsigned long)t, (unsigned long)th->ThreadId, is_fault ? "  [FAULTING]" : "");

        const CONTEXT *ctx = NULL;

        /* faulting 线程必须用 ExceptionStream 里的 CONTEXT —— 那才是崩溃那一刻的寄存器。
         * ThreadList 里存的是 dbghelp 被调用时的现场，此时本线程已经走在 ntdll 的异常
         * 派发路径上了，拿它当崩溃点会把 RIP 指到 ntdll 内部去（实测踩过）。 */
        if (is_fault && exc && exc->ThreadContext.Rva &&
            exc->ThreadContext.DataSize >= sizeof(CONTEXT)) {
            ctx = (const CONTEXT *)(buf + exc->ThreadContext.Rva);
        } else if (th->ThreadContext.Rva && th->ThreadContext.DataSize >= sizeof(CONTEXT)) {
            ctx = (const CONTEXT *)(buf + th->ThreadContext.Rva);
        }

        if (!ctx) {
            printf("  (没有 CONTEXT)\n\n");
            continue;
        }

        /* RIP 本身：阻塞/崩溃点 */
        uint64_t rip_rva = 0;
        int rip_mod = mod_of((uint64_t)ctx->Rip, &rip_rva);
        printf("  rip  0x%016llX  ", (unsigned long long)(uint64_t)ctx->Rip);
        if (rip_mod >= 0)
            printf("[%s + 0x%llX]  rva=%llu\n", base_name(g_mods[rip_mod].name),
                   (unsigned long long)rip_rva, (unsigned long long)rip_rva);
        else
            printf("[模块外]\n");
        if (rip_mod >= 0 && (size_t)rip_mod == (size_t)main_mod) {
            all_rvas[nall++] = rip_rva;
        }

        printf("  rsp  0x%016llX\n", (unsigned long long)(uint64_t)ctx->Rsp);

        /* 浅栈：从 rsp 起扫 512 字节，挑落在主模块 .text 内的值（返回地址候选）。
         * 按 rsp 递增顺序输出，就是由内向外（最内层在最前）。 */
        uint64_t hits[16];
        int nh = 0;
        uint64_t t_rva = 0;
        uint32_t t_sz = 0;
        static uint64_t s_text_rva = 0;
        static uint32_t s_text_sz = 0;
        static int s_text_loaded = 0;

        if (!s_text_loaded) {
            pe_text_range(g_mods[main_mod].name, &s_text_rva, &s_text_sz);
            s_text_loaded = 1;
        }
        t_rva = s_text_rva;
        t_sz  = s_text_sz;

        uint64_t lo = g_mods[main_mod].base + t_rva;
        uint64_t hi = lo + (uint64_t)(t_sz ? t_sz : g_mods[main_mod].size);

        for (int i = 0; i < 64 && nh < 16; i++) {
            uint64_t v = 0;
            if (!read_mem((uint64_t)ctx->Rsp + (uint64_t)i * 8, &v, 8)) continue;
            if (v >= lo && v < hi) hits[nh++] = v;
        }

        if (nh == 0) {
            printf("  stack: (栈上没有落在主模块代码段内的返回地址)\n");
        } else {
            printf("  stack (由内向外):\n");
            for (int i = 0; i < nh; i++) {
                uint64_t rva = hits[i] - g_mods[main_mod].base;
                printf("    rva=%-10llu  addr=0x%016llX\n", (unsigned long long)rva, (unsigned long long)hits[i]);
                if (nall < (size_t)tlist->NumberOfThreads * 16 + 64) all_rvas[nall++] = rva;
            }
        }
        printf("\n");
    }

    if (want_rva_list) {
        /* 去重后给一行，可直接喂 sym_addr */
        printf("-rva");
        for (size_t i = 0; i < nall; i++) {
            int dup = 0;
            for (size_t j = 0; j < i; j++) if (all_rvas[j] == all_rvas[i]) { dup = 1; break; }
            if (!dup) printf(" %llu", (unsigned long long)all_rvas[i]);
        }
        printf("\n");
    }

    return 0;
}
