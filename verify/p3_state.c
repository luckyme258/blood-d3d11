// P3 判据：M3 状态机 + PNG 导出（docs/19 §5 第三格）。
//
// 两个模式：
//   默认        headless：J1 save_png / J2 resize 强制整帧 / J3 图集整表重传
//   "window"    窗口态：J4 最小化不提交 + 恢复后必须整帧（要走 session1_run_cmd 跨会话）
//
// Build（headless）：
//   zig cc -O2 -I src -I src\win -o build\p3_state.exe verify\p3_state.c ^
//       verify\text_dw.c src\win\d3d11_win.c -ld3d11 -ldxgi -lgdi32 -luser32

#include "ui_win.h"

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define W 800u
#define H 600u
#define QUADS 16u
#define ROUNDS 6

static int g_fail = 0;

static void judgef(const char *id, int ok, const char *line) {
    printf("%s %s  %s\n", ok ? "PASS" : "FAIL", id, line ? line : "");
    if (!ok) g_fail++;
}

static void build_quads(QuadInst *q) {
    for (uint32_t i = 0u; i < QUADS; i++) {
        memset(&q[i], 0, sizeof(q[i]));
        q[i].rect = (blood_f32x4){ 20.0f + 40.0f * (float)(i % 8u), 20.0f + 40.0f * (float)(i / 8u), 36.0f, 36.0f };
        q[i].fill = ui_f16x4(0.2f + 0.05f * (float)i, 0.3f, 0.6f, 1.0f);
    }
}

static uint64_t frame(UiGpu *g, const QuadInst *q) {
    return ui_gpu_render(g, q, QUADS, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, 0.0f, 0u);
}

static uint64_t read_all(UiGpu *g, uint8_t *dst, size_t n) {
    return ui_gpu_read_pixels(g, dst, (uint64_t)n);
}

// ---------------------------------------------------------------- headless
static int run_headless(void)
{
    UiWinSurface surf;
    memset(&surf, 0, sizeof(surf));
    surf.kind = UI_WIN_SURFACE_HEADLESS;

    size_t total = (size_t)W * H * 4u;
    QuadInst *q = calloc(QUADS, sizeof(QuadInst));
    uint8_t *pa = malloc(total), *pb = malloc(total);
    if (!q || !pa || !pb) { printf("FAIL alloc\n"); return 1; }
    build_quads(q);

    _putenv_s("UI_D3D11_SKIP_STATIC", "1");
    _putenv_s("UI_D3D11_DIRTY", "1");
    UiGpu *g = ui_gpu_create(&surf, W, H, 1.0f);
    if (!g) { printf("FAIL create\n"); return 1; }

    char line[320];
    frame(g, q);
    frame(g, q);   // 同参 → 应跳过
    uint64_t r = frame(g, q);
    // J1：save_png 之前先真画一帧（改一格颜色，避免全静态被跳过）
    q[0].fill = ui_f16x4(0.9f, 0.2f, 0.2f, 1.0f);
    uint64_t drawn = frame(g, q);
    bool ok_read = read_all(g, pa, total) == total;
    bool ok_png = ui_gpu_save_png(g, "<local-path>");
    FILE *fp = fopen("<local-path>", "rb");
    long fsz = 0;
    uint8_t head[33];
    memset(head, 0, sizeof(head));
    if (fp) {
        fseek(fp, 0, SEEK_END);
        fsz = ftell(fp);
        fseek(fp, 0, SEEK_SET);
        (void)!fread(head, 1u, sizeof(head), fp);
        fclose(fp);
    }
    uint32_t pw = 0u, ph = 0u;
    if (fsz > 33) {
        pw = ((uint32_t)head[16] << 24) | ((uint32_t)head[17] << 16) | ((uint32_t)head[18] << 8) | head[19];
        ph = ((uint32_t)head[20] << 24) | ((uint32_t)head[21] << 16) | ((uint32_t)head[22] << 8) | head[23];
    }
    const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' };
    bool sig_ok = fsz > 33 && memcmp(head, sig, 8u) == 0 && head[12] == 'I' && head[13] == 'H' && head[14] == 'D' && head[15] == 'R';
    snprintf(line, sizeof(line), "drawn=%llu skip_prev=%llu save_png=%d bytes=%ld sig=%d ihdr=%ux%u expect=%ux%u",
             (unsigned long long)drawn, (unsigned long long)r, (int)ok_png, fsz, (int)sig_ok, pw, ph, W, H);
    judgef("J1 save-png-file", ok_png && ok_read && sig_ok && pw == W && ph == H && fsz > 1000, line);

    // 把回读的 RGBA 落盘，交给外部（System.Drawing 解 PNG）逐像素比。
    // target_tex 是 BGRA，这里换成 RGBA 再写，和 PNG 的通道顺序对齐。
    if (ok_read) {
        for (size_t i = 0u; i < total; i += 4u) {
            uint8_t bc = pa[i + 0u];
            pa[i + 0u] = pa[i + 2u];
            pa[i + 2u] = bc;
        }
        FILE *raw = fopen("<local-path>", "wb");
        if (raw) { (void)!fwrite(pa, 1u, total, raw); fclose(raw); }
    }

    // J3：图集整表重传（上游 forget_glyphs 的语义：mark_all_dirty = 0..2048 全高）
    UiText *t = ui_gpu_text(g);
    ui_text_mark_all_dirty(t);
    uint32_t dy0 = 0u, dy1 = 0u;
    bool took = ui_text_take_dirty(t, &dy0, &dy1);
    // 再画两帧（每帧都真画，因此每帧都会把全高图集传一遍），最后回到与 pa 相同的画面
    QuadInst orig0 = q[0];
    q[0].fill = ui_f16x4(0.1f, 0.9f, 0.3f, 1.0f);
    uint64_t mid = frame(g, q);
    q[0] = orig0;
    uint64_t after = frame(g, q);
    bool ok_b = read_all(g, pb, total) == total;
    uint64_t diff = 0u;
    for (size_t i = 0u; i < total; i += 4u) {
        // 上一帧 pa 已被换序成 RGBA，这里同样处理后再比
        uint8_t b0 = pb[i + 0u], b2 = pb[i + 2u];
        if (b0 != pa[i + 2u] || b2 != pa[i + 0u] || pb[i + 1u] != pa[i + 1u] || pb[i + 3u] != pa[i + 3u]) diff++;
    }
    snprintf(line, sizeof(line), "mark_all_dirty -> dirty=%d y=[%u,%u) mid_us=%llu back_us=%llu px_diff=%llu",
             (int)took, dy0, dy1, (unsigned long long)mid, (unsigned long long)after, (unsigned long long)diff);
    judgef("J3 atlas-full-reupload", took && dy0 == 0u && dy1 == 2048u && mid > 0u && after > 0u && ok_b && diff == 0u, line);

    // J2：resize 之后必须整帧（入参不变也不能被 M1 跳过）
    frame(g, q);
    uint64_t skip_before = frame(g, q);   // 同参 → 0
    bool ok_resize = ui_gpu_resize(g, W + 96u, H + 64u, 1.0f);
    uint64_t after_resize = frame(g, q);  // need_full → 必须 > 0
    uint64_t settle = frame(g, q);        // 之后回到"同参跳过" = 0
    snprintf(line, sizeof(line), "resize=%d skip_before=%llu after_resize_us=%llu settle=%llu",
             (int)ok_resize, (unsigned long long)skip_before,
             (unsigned long long)after_resize, (unsigned long long)settle);
    judgef("J2 resize-forces-full", ok_resize && skip_before == 0u && after_resize > 0u && settle == 0u, line);

    printf("---\nresult: %s (%d failure%s)\n", g_fail ? "FAIL" : "ALL PASS", g_fail, g_fail == 1 ? "" : "s");
    free(pa); free(pb); free(q);
    ui_gpu_destroy(g);
    return g_fail ? 1 : 0;
}

// ---------------------------------------------------------------- windowed
static LRESULT CALLBACK wnd_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcW(h, m, w, l);
}

static void pump(void) {
    MSG msg;
    while (PeekMessageW(&msg, NULL, 0u, 0u, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

static int run_window(void)
{
    _putenv_s("UI_D3D11_SKIP_STATIC", "1");
    _putenv_s("UI_D3D11_DIRTY", "1");
    SetProcessDPIAware();

    WNDCLASSW wc;
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"BloodUiP3Window";
    if (!RegisterClassW(&wc)) { printf("FAIL RegisterClass %lu\n", (unsigned long)GetLastError()); return 1; }

    HWND hwnd = CreateWindowExW(WS_EX_TOPMOST, L"BloodUiP3Window", L"Blood D3D11 p3",
                                WS_OVERLAPPEDWINDOW, 60, 60, 640, 480, NULL, NULL, wc.hInstance, NULL);
    if (!hwnd) { printf("FAIL CreateWindowEx %lu\n", (unsigned long)GetLastError()); return 1; }
    ShowWindow(hwnd, SW_SHOW);
    SetForegroundWindow(hwnd);
    pump();
    Sleep(300);

    UiWinSurface surf;
    memset(&surf, 0, sizeof(surf));
    surf.kind = UI_WIN_SURFACE_HWND;
    surf.hwnd = (void *)hwnd;

    RECT rc;
    GetClientRect(hwnd, &rc);
    uint32_t cw = (uint32_t)(rc.right - rc.left), ch = (uint32_t)(rc.bottom - rc.top);
    UiGpu *g = ui_gpu_create(&surf, cw, ch, 1.0f);
    if (!g) { printf("FAIL create gpu\n"); DestroyWindow(hwnd); return 1; }

    QuadInst *q = calloc(QUADS, sizeof(QuadInst));
    if (!q) { printf("FAIL alloc\n"); ui_gpu_destroy(g); DestroyWindow(hwnd); return 1; }
    build_quads(q);

    char line[320];
    uint64_t r1 = frame(g, q);
    uint64_t r2 = frame(g, q);
    pump();
    snprintf(line, sizeof(line), "first=%llu second=%llu (second should be 0: static skip)",
             (unsigned long long)r1, (unsigned long long)r2);
    judgef("J4a window-static-skip", r1 > 0u && r2 == 0u, line);

    // 最小化：入参一字不改，连提 4 帧，一帧都不许提交
    ShowWindow(hwnd, SW_MINIMIZE);
    pump();
    Sleep(250);
    int icon = IsIconic(hwnd) ? 1 : 0;
    uint64_t minsum = 0u;
    int min_bad = 0;
    for (int i = 0; i < 4; i++) {
        uint64_t r = frame(g, q);
        if (r != 0u) min_bad++;
        minsum += r;
        pump();
        Sleep(20);
    }
    snprintf(line, sizeof(line), "IsIconic=%d submit_sum=%llu nonzero_frames=%d", icon,
             (unsigned long long)minsum, min_bad);
    judgef("J4b minimized-makes-no-submit", icon == 1 && minsum == 0u && min_bad == 0, line);

    // 恢复：入参与最小化前完全一致，但后缓冲内容未定义 → 必须真画一帧
    ShowWindow(hwnd, SW_RESTORE);
    SetForegroundWindow(hwnd);
    pump();
    Sleep(300);
    uint64_t restored = frame(g, q);
    pump();
    Sleep(60);

    size_t total = (size_t)cw * (size_t)ch * 4u;
    uint8_t *px = malloc(total);
    uint64_t got = px ? read_all(g, px, total) : 0u;
    uint64_t nonbg = 0u;
    if (got == total) {
        for (size_t i = 0u; i < total; i += 4u)
            if (!(px[i] == 22u && px[i + 1] == 22u && px[i + 2] == 24u)) nonbg++;
    }
    snprintf(line, sizeof(line), "restore_frame_us=%llu readback=%llu nonbg=%llu",
             (unsigned long long)restored, (unsigned long long)got, (unsigned long long)nonbg);
    judgef("J4c restore-forces-full", restored > 0u && got == total && nonbg > 0u, line);

    printf("---\nresult: %s (%d failure%s)\n", g_fail ? "FAIL" : "ALL PASS", g_fail, g_fail == 1 ? "" : "s");
    free(px); free(q);
    Sleep(150);
    ui_gpu_destroy(g);
    DestroyWindow(hwnd);
    return g_fail ? 1 : 0;
}

int main(int argc, char **argv)
{
    bool win = (argc > 1 && strcmp(argv[1], "window") == 0);
    {
        const char *e = getenv("P3_WINDOW");   // session1_run_cmd 下 argv 可能丢，用它兜底
        if (e && e[0] == '1') win = true;
    }
    printf("p3_state: %s mode\n", win ? "window" : "headless");
    return win ? run_window() : run_headless();
}
