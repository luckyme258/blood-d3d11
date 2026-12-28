// shim v3：--version 冒充 clang 17（MSVC target），其余调用原样转发给 `zig cc`。
// 目的：验证能否用 zig 自带的 LLVM 顶替真 clang，省掉 LLVM + VS Build Tools 的安装。
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <errno.h>
#include <process.h>
#include <windows.h>

static void logline(const char *fmt, ...) {
    const char *path = getenv("CLANG_PROBE_LOG");
    if (!path || !*path) path = "clang_shim.log";
    FILE *f = fopen(path, "a");
    if (!f) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fclose(f);
}

int main(int argc, char **argv) {
    if (argc >= 2 && (strcmp(argv[1], "--version") == 0 || strcmp(argv[1], "-v") == 0)) {
        printf("clang version 17.0.6\n");
        printf("Target: x86_64-pc-windows-msvc\n");
        printf("Thread model: posix\n");
        printf("InstalledDir: <local-path>");
        return 0;
    }

    const char *zig = "<local-path>";
    char **nargv = (char **)malloc(sizeof(char *) * (size_t)(argc + 24));
    if (!nargv) return 1;
    nargv[0] = (char *)zig;
    nargv[1] = (char *)"cc";
    // 真 clang 接受 `--` 表示"后面都是输入文件"，zig cc 不认这个选项，过滤掉。
    // zig 的 target 语法是 <arch>-<os>-<abi>，不接受 vendor 段（pc），需要改写。
    // 编译类调用：-c（出 .o）、-E（预处理 / 头依赖扫描）、-S、-M*。
    // 只有真正的链接调用才需要过滤 MSVC 链接参数并追加 synch 垫片；
    // 早期版本只认 -c，把 Blood 的 -E 依赖扫描误当成链接，给预处理命令行追加了 .obj。
    int is_compile = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-c") == 0 || strcmp(a, "-E") == 0 || strcmp(a, "-S") == 0) is_compile = 1;
        else if (a[0] == '-' && a[1] == 'M') is_compile = 1;
    }
    int is_link = !is_compile;

    int j = 2;

    // BLOOD_DEBUG=1：编译阶段注入 DWARF，让 zig cc 产出 .debug_info/.debug_line 等段。
    // 注意不能用裸 -g：zig 在 Windows target 下 -g 默认产 CodeView（.debug$S/.debug$T），
    // 而 lld 在 windows-gnu 下不合成 PDB，CodeView 就白存了。必须显式 -gdwarf-4。
    // 官方 clang 走 MSVC 时用 /DEBUG + /PDB: 出 PDB；mingw 路线用 DWARF + LLDB，
    // 断点/单步/变量/调用栈/行号映射与 PDB 等价，只少 WinDbg 的 !analyze 与 VS 集成。
    int want_debug = 0;
    {
        const char *d = getenv("BLOOD_DEBUG");
        if (d && *d && strcmp(d, "0") != 0) want_debug = 1;
    }
    if (is_compile && want_debug) nargv[j++] = (char *)"-gdwarf-4";
    for (int i = 1; i < argc; i++) {
        // MSVC link.exe 采样参数与 MSVC 专属库：改走 mingw 运行时后全部不适用
        if (is_link) {
            // -Xlinker <arg> 是成对出现的直通参数（dev/run 用它传 /PDB:），
            // 单独丢掉 arg 会让 -Xlinker 吞掉后面一个正常参数，必须整对丢弃。
            if (strcmp(argv[i], "-Xlinker") == 0) { i++; continue; }
            if (strncmp(argv[i], "-Wl,/", 5) == 0) continue;
            // -Wl,-lNAME 是"把 -lNAME 直接丢给链接器"，要还原成 clang 驱动的 -lNAME
            if (strncmp(argv[i], "-Wl,-l", 7) == 0) {
                nargv[j++] = argv[i] + 4;
                continue;
            }
            // 裸的 MSVC 链接器参数（dev 模式会传 /PDB:<path>）
            if (argv[i][0] == '/' && (strncmp(argv[i], "/PDB:", 5) == 0 || strncmp(argv[i], "/DEBUG", 6) == 0)) continue;
            if (strncmp(argv[i], "-fms-runtime-lib", 16) == 0) continue;
            if (strcmp(argv[i], "-llegacy_stdio_definitions") == 0) continue;
            if (strcmp(argv[i], "-lucrt") == 0) continue;
            if (strcmp(argv[i], "-lvcruntime") == 0) continue;
            // mingw 默认就链 msvcrt；UCRT 的 API set 导入库在 zig 的库表里没有
            if (strcmp(argv[i], "-lmsvcrt") == 0) continue;
            if (strcmp(argv[i], "-lsynchronization") == 0) continue;
        }
        if (strcmp(argv[i], "--") == 0) continue;
        if (strncmp(argv[i], "--target=", 9) == 0) {
            static char tbuf[8][256];
            static int ti = 0;
            char *slot = tbuf[ti++ & 7];
            const char *t = argv[i] + 9;
            const char *dash = strchr(t, '-');
            if (dash && strncmp(dash + 1, "pc-", 3) == 0) {
                snprintf(slot, 256, "%.*s-%s", (int)(dash - t), t, dash + 4);
            } else {
                snprintf(slot, 256, "%s", t);
            }
            // zig 在 msvc target 下强制查找 Windows SDK（WindowsSdkNotFound）。
            // 改用 zig 自带的 mingw 运行时（windows-gnu），不依赖本机 SDK。
            char *w = strstr(slot, "windows-msvc");
            if (w) memcpy(w, "windows-gnu", 12);   // 12 = 含结尾 NUL，"windows-msvc" 同长
            nargv[j++] = (char *)"-target";
            nargv[j++] = slot;
            continue;
        }
        if (strncmp(argv[i], "-march=", 7) == 0) {
            // zig 用 -mcpu=<model>，CPU 名里的连字符要换成下划线
            static char mbuf[8][64];
            static int mi = 0;
            char *slot = mbuf[mi++ & 7];
            memcpy(slot, "-mcpu=", 6);
            snprintf(slot + 6, 58, "%s", argv[i] + 7);
            for (char *p = slot + 6; *p; p++) if (*p == '-') *p = '_';
            nargv[j++] = slot;
            continue;
        }
        nargv[j++] = argv[i];
    }
    nargv[j] = NULL;

    // 链接阶段补上 WaitOnAddress / WakeByAddressAll 的垫片（zig 的 kernel32 库表缺这两项）
    if (is_link) nargv[j++] = (char *)"<local-path>";

    // BLOOD_CC_EXTRA_OBJ：链接期注入额外 .obj，分号分隔（"a.obj;b.obj"），只在链接阶段生效。
    // 用途：把 crash_dump 的自动安装器（src/win/crash_auto.c + verify/crash_dump.c）塞进
    // Blood 产出的 exe —— 上游包源码一个字符都不用动。不设这个变量时行为与旧垫片完全一致。
    if (is_link) {
        const char *extra = getenv("BLOOD_CC_EXTRA_OBJ");
        if (extra && *extra) {
            static char ebuf[2048];
            _snprintf(ebuf, sizeof ebuf, "%s", extra);
            ebuf[sizeof ebuf - 1] = '\0';
            char *p = ebuf;
            int added = 0;
            while (p && *p && added < 8) {
                char *semi = strchr(p, ';');
                if (semi) *semi = '\0';
                if (*p) { nargv[j++] = p; added++; }
                p = semi ? semi + 1 : NULL;
            }
            logline("=== extra obj: %d\n", added);
        }
    }
    nargv[j] = NULL;

    // 记下第一个非 -c 的形态，便于判断走到哪一阶段
    logline("=== forward argc=%d first=%s\n", argc, argc > 1 ? argv[1] : "");
    for (int i = 1; i < argc; i++) logline("    av[%d] %s\n", i, argv[i]);

    // 链接阶段走 @rsp 响应文件，把内容原样记下来（MSVC link 参数需要翻译）
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] != '@') continue;
        FILE *rf = fopen(argv[i] + 1, "r");
        if (!rf) { logline("    rsp unreadable: %s\n", argv[i] + 1); continue; }
        logline("--- rsp %s ---\n", argv[i] + 1);
        char line[1024];
        while (fgets(line, sizeof line, rf)) logline("    %s", line);
        logline("--- end rsp ---\n");
        fclose(rf);
    }

    intptr_t rc = _spawnv(_P_WAIT, zig, (const char *const *)nargv);
    if (rc == -1) {
        logline("    spawn failed errno=%d\n", errno);
        fprintf(stderr, "clang_shim: spawn zig failed errno=%d\n", errno);
        free(nargv);
        return 1;
    }
    logline("    zig cc -> exit %d\n", (int)rc);
    free(nargv);
    return (int)rc;
}
