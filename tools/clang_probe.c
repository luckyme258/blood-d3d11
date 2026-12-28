// 探针：冒充 clang.exe，把 Blood 传给 clang 的完整 argv 记录下来，然后失败返回。
// 目的：判断能不能用 `zig cc` 顶替真 clang（省掉几 GB 的 LLVM + VS Build Tools 安装）。
#include <stdio.h>
#include <stdlib.h>
#include <windows.h>

int main(int argc, char **argv) {
    const char *log = getenv("CLANG_PROBE_LOG");
    if (!log || !*log) log = "clang_argv.txt";

    FILE *f = fopen(log, "a");
    if (f) {
        SYSTEMTIME st;
        GetLocalTime(&st);
        char cwd[MAX_PATH] = {0};
        GetCurrentDirectoryA(MAX_PATH, cwd);
        fprintf(f, "=== call %04d-%02d-%02d %02d:%02d:%02d argc=%d cwd=%s\n",
                st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, argc, cwd);
        for (int i = 0; i < argc; i++) fprintf(f, "  [%d] %s\n", i, argv[i]);
        fclose(f);
    }
    fprintf(stderr, "clang_probe: argv recorded, refusing to compile\n");
    return 1;
}
