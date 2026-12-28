/* verify/crash_bait.c
 *
 * 故意崩的靶子进程，用来验证 crash_dump.c 采到的现场准不准。
 *
 * 会额外起三个后台线程，让 minidump 里能看到"崩的那一刻别的线程在干什么"：
 *   A 阻塞在 WaitForSingleObject  —— 模拟等消息 / 等 GPU fence
 *   B 循环 Sleep                  —— 模拟定时器 / 心跳
 *   C 死循环自增                  —— 模拟正在算的 worker
 *
 * 三种崩法（第二个参数）：
 *   0  空指针读，穿三层函数 —— 验证"栈上有几帧、最深那帧是不是真正的出错处"
 *   1  整数除零
 *   2  向空指针写 —— 验证 av_kind 报的是 write 而不是 read
 *
 * 用法：crash_bait.exe <crash.json> [模式] [crash.dmp]
 */

#include <stdio.h>
#include <stdlib.h>
#include <windows.h>
#include "crash_dump.h"

static HANDLE g_ev;

static DWORD WINAPI bg_wait(LPVOID p) {
    (void)p;
    WaitForSingleObject(g_ev, INFINITE);
    return 0;
}

static DWORD WINAPI bg_tick(LPVOID p) {
    (void)p;
    for (;;) Sleep(1000);
    return 0;
}

static DWORD WINAPI bg_spin(LPVOID p) {
    (void)p;
    volatile long x = 0;
    for (;;) {
        x++;
        if (x > 1000000) x = 0;
    }
    return 0;
}

/* 三层嵌套，且每层都 touched 过一次栈，确保 unwind 链完整 */
static int layer3(volatile int *p) {
    int v = *p;            /* 模式 0 在这里炸 */
    return v + 1;
}

static int layer2(volatile int *p) {
    int seed = 0x1234;
    int r = layer3(p);
    return r + seed;
}

static int layer1(volatile int *p) {
    int pad[4] = {1, 2, 3, 4};
    int r = layer2(p);
    return r + pad[0];
}

int main(int argc, char **argv) {
    const char *out = (argc > 1) ? argv[1] : "crash.json";
    int mode = (argc > 2) ? atoi(argv[2]) : 0;
    const char *dmp = (argc > 3) ? argv[3] : NULL;

    crash_dump_install_ex(out, dmp);

    fprintf(stderr, "[crash_bait] 现场采集已装，模式 %d，json -> %s，dmp -> %s\n",
            mode, out, dmp ? dmp : "(无)");

    g_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    CreateThread(NULL, 0, bg_wait, NULL, 0, NULL);
    CreateThread(NULL, 0, bg_tick, NULL, 0, NULL);
    CreateThread(NULL, 0, bg_spin, NULL, 0, NULL);

    /* 让后台线程确实跑起来再崩，否则它们可能还没进入函数体 */
    Sleep(300);

    if (mode == 1) {
        volatile int zero = 0;
        volatile int bad = 1 / zero;
        printf("%d\n", (int)bad);
    } else if (mode == 2) {
        volatile int *np = (volatile int *)0;
        *np = 1;
    } else {
        int r = layer1(NULL);
        printf("%d\n", r);
    }

    fprintf(stderr, "[crash_bait] 没崩，说明靶子失效\n");
    return 0;
}
