// 窗口态 GUI 性能：走完整后端路径（23 个 ui_gpu_*），真实 HWND 交换链 + Present。
//
// 与 bench_backend.c 的差别只有一个：surface 是 HWND 而不是 HEADLESS。
// 场景相同（1366x768、40x30 = 1200 quad、240 帧），便于和 A5 的 7.90 ms/帧 直接对比。
//
// 报三组数：
//   A 连续提交（不 Sleep）—— 无节流的真实吞吐，Present 是否形成背压会体现在均值上；
//   B 60fps 节拍（Sleep 16ms）—— 模拟正常 GUI 循环，看每帧还剩多少余量；
//   C 抖动 —— dt > 33ms 的帧数（掉到 2 帧以下的次数）。
//
// 必须跑在交互会话：窗口态在 session 0 拿不到合成器（0x887A0022）。
//   session1_run_cmd.exe "build\bench_window.exe" out.txt 120
//
// Build:
//   zig cc -O2 -I src -I src\win -o build\bench_window.exe ^
//       verify\bench_window.c verify\text_stub.c src\win\d3d11_win.c ^
//       -ld3d11 -ldxgi -lgdi32 -luser32

#include "ui_win.h"

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 1366u
#define H 768u
#define COLS 40u
#define ROWS 30u
#define QUADS (COLS * ROWS)
#define FRAMES_A 240
#define FRAMES_B 120

static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x < y) ? -1 : (x > y) ? 1 : 0;
}

static LRESULT CALLBACK wnd_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcW(h, m, w, l);
}

static bool s_anim = false;
static int s_frame = 0;

// 统一入口：默认每帧同参（整帧口径，和 docs/18 可比）；
// s_anim 时每帧只改左上角 1 个 quad（约 0.08% 屏），让 M2 的局部重绘真正生效。
static uint64_t submit(UiGpu *g, QuadInst *q) {
    if (s_anim)
        q[0].fill = (s_frame & 1) ? ui_f16x4(0.9f, 0.1f, 0.1f, 1.0f) : ui_f16x4(0.1f, 0.1f, 0.9f, 1.0f);
    s_frame++;
    return ui_gpu_render(g, q, QUADS, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, 0.0f, 0u);
}

static void pump(void) {
    MSG msg;
    while (PeekMessageW(&msg, NULL, 0u, 0u, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

static double now_ms(void) {
    LARGE_INTEGER f, t;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1000.0 / (double)f.QuadPart;
}

static void stats(const char *tag, double *ms, int n, double wall_ms) {
    double *s = malloc((size_t)n * sizeof(double));
    memcpy(s, ms, (size_t)n * sizeof(double));
    qsort(s, (size_t)n, sizeof(double), cmp_double);
    double sum = 0.0;
    for (int i = 0; i < n; i++) sum += ms[i];
    int jank = 0;
    for (int i = 0; i < n; i++) if (ms[i] > 33.4) jank++;
    printf("%s (%d frames)\n", tag, n);
    printf("  per-frame : avg=%.3f  p50=%.3f  p95=%.3f  min=%.3f  max=%.3f ms\n",
           sum / (double)n, s[n / 2], s[(int)((double)n * 0.95)], s[0], s[n - 1]);
    printf("  wall      : %.2f ms total  => %.2f ms/frame  => %.1f fps\n",
           wall_ms, wall_ms / (double)n, 1000.0 * (double)n / wall_ms);
    printf("  jank      : %d frames over 33.4 ms (%.1f%%)\n\n", jank, 100.0 * (double)jank / (double)n);
    free(s);
}

int main(int argc, char **argv)
{
    // 这个探针量的是"连续提交 + 真实 Present"的能力，每帧入参完全相同；
    // 若放任 M1 静态帧跳过，所有帧都会被跳过，量到的就不是上屏开销了。显式关掉。
    _putenv_s("UI_D3D11_SKIP_STATIC", "0");
    s_anim = ((argc > 1) && (strcmp(argv[1], "dirty") == 0)) ||
             (getenv("UI_BENCH_DIRTY") && getenv("UI_BENCH_DIRTY")[0] == '1');
    if (!s_anim) _putenv_s("UI_D3D11_DIRTY", "0");   // 无参数＝整帧口径；"dirty"＝让 M2 生效
    SetProcessDPIAware();
    printf("bench_window: Blood D3D11 backend, windowed Present\n");
    printf("desktop   : %dx%d\n", GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN));

    WNDCLASSW wc;
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hbrBackground = NULL;
    wc.lpszClassName = L"BloodUiBenchWindow";
    if (!RegisterClassW(&wc)) {
        printf("FAIL: RegisterClass err=%lu\n", (unsigned long)GetLastError());
        return 1;
    }

    // 无边框贴顶：客户区就是整块面板，不引入标题栏尺寸换算误差
    HWND hwnd = CreateWindowExW(WS_EX_TOPMOST, L"BloodUiBenchWindow", L"Blood D3D11 bench",
                                WS_POPUP, 0, 0, (int)W, (int)H,
                                NULL, NULL, wc.hInstance, NULL);
    if (!hwnd) {
        printf("FAIL: CreateWindowEx err=%lu\n", (unsigned long)GetLastError());
        return 1;
    }
    ShowWindow(hwnd, SW_SHOW);
    SetForegroundWindow(hwnd);
    UpdateWindow(hwnd);
    pump();

    RECT cr;
    GetClientRect(hwnd, &cr);
    printf("client    : %ldx%ld\n", cr.right - cr.left, cr.bottom - cr.top);

    UiWinSurface surf;
    memset(&surf, 0, sizeof(surf));
    surf.kind = UI_WIN_SURFACE_HWND;
    surf.hwnd = (void *)hwnd;
    surf.prefer_warp = false;

    UiGpu *g = ui_gpu_create(&surf, W, H, 1.0f);
    if (!g) {
        printf("FAIL: ui_gpu_create (swapchain rejected — need an interactive session)\n");
        DestroyWindow(hwnd);
        return 1;
    }

    QuadInst *q = calloc(QUADS, sizeof(QuadInst));
    if (!q) return 1;
    const float cw = (float)W / (float)COLS, ch = (float)H / (float)ROWS;
    for (uint32_t y = 0u; y < ROWS; y++) {
        for (uint32_t x = 0u; x < COLS; x++) {
            QuadInst *p = &q[y * COLS + x];
            p->rect = (blood_f32x4){ (float)x * cw + 1.0f, (float)y * ch + 1.0f, cw - 2.0f, ch - 2.0f };
            p->kind = 0u;
            p->flags = 0u;
            p->fill = ui_f16x4((float)(x % 2u), (float)(y % 2u), 0.5f, 1.0f);
        }
    }

    // 预热：驱动 JIT、缓冲首次分配、swapchain 首帧
    for (int i = 0; i < 10; i++) {
        submit(g, q);
        pump();
    }
    Sleep(200);

    double *ms = calloc(FRAMES_A > FRAMES_B ? FRAMES_A : FRAMES_B, sizeof(double));
    if (!ms) return 1;

    // ---- A: 连续提交，无人工节流
    double t0 = now_ms();
    for (int i = 0; i < FRAMES_A; i++) {
        double f0 = now_ms();
        submit(g, q);
        ms[i] = now_ms() - f0;
        pump();
    }
    double wallA = now_ms() - t0;
    stats("A 连续提交（无节流）", ms, FRAMES_A, wallA);

    // ---- B: 60fps 节拍（Sleep 16ms 模拟正常 GUI 循环）
    t0 = now_ms();
    for (int i = 0; i < FRAMES_B; i++) {
        double f0 = now_ms();
        submit(g, q);
        ms[i] = now_ms() - f0;
        pump();
        Sleep(16);
    }
    double wallB = now_ms() - t0;
    stats("B 60fps 节拍（每帧后 Sleep 16ms）", ms, FRAMES_B, wallB);
    printf("B 预算占用 : 每帧渲染 %.2f ms / 16.67 ms 预算 = %.1f%%（剩余 %.1f ms）\n\n",
           wallA / (double)FRAMES_A, 100.0 * (wallA / (double)FRAMES_A) / 16.67,
           16.67 - wallA / (double)FRAMES_A);

    // ---- C: 终帧确实画出了东西（防止把「什么都没画」测成很快）
    {
        size_t total = (size_t)W * H * 4u;
        uint8_t *px = malloc(total);
        if (px && ui_gpu_read_pixels(g, px, total) == total) {
            uint64_t nonbg = 0u;
            for (size_t i = 0u; i < total; i += 4u)
                if (!(px[i] == 24u && px[i + 1] == 22u && px[i + 2] == 22u)) nonbg++;
            printf("C readback : %llu non-background pixels of %u (%.1f%%)\n",
                   (unsigned long long)nonbg, W * H, 100.0 * (double)nonbg / (double)(W * H));
        } else {
            printf("C readback : failed\n");
        }
        free(px);
    }

    Sleep(200);
    DestroyWindow(hwnd);
    ui_gpu_destroy(g);
    free(ms);
    free(q);
    printf("\ndone\n");
    fflush(stdout);
    return 0;
}
