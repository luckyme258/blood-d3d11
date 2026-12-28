// verify/p10_ctwindow.c -- 窗口态 ClearType 实测（docs/27 §5 第 5 步的最后一格）。
//
// 前面所有 CT 证据（C5/C6）都在离屏画布上。这一格问的是另一个问题：
// **同一条渲染通路走到真实 HWND swapchain、再经 DWM 合成上屏之后，亚像素还在不在。**
// 判据只认屏幕：GetDC(NULL) + BitBlt 抓客户区，然后要求文字 ink 里有 R≠B 的像素
// （亚像素着色的直接指纹），灰度通路不可能出现。
//
// 会创建可见窗口，必须在交互会话里跑：
//   session1_run.exe build\p10_ctwindow.exe <repo>\build\p10_win
//
// Build（dev 头 + dev 树 CT 版 text_win）：
//   zig cc -target x86_64-windows-gnu -O2 -I <pkg>/ui -I <pkg>/ui/win -I src `
//       -o build/p10_ctwindow.exe verify/p10_ctwindow.c build/p9_backend.c `
//       build/text_win_ct.o -ld3d11 -ldxgi -ldwrite -lgdi32 -luser32 -lole32 -luuid
#include <windows.h>
#include "ui_win.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CW 640u
#define CH 480u
#define FRAMES 12u

static int g_pass = 0, g_fail = 0;

static void verdict(const char *name, bool ok, const char *detail) {
    printf("  [%-10s] %s   %s\n", ok ? "PASS" : "FAIL", name, detail ? detail : "");
    if (ok) g_pass++; else g_fail++;
}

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

// 抓客户区，返回 top-down BGRA（调用方 free）。
static uint8_t *grab_client(HWND hwnd, uint32_t w, uint32_t h) {
    POINT org = { 0, 0 };
    if (!ClientToScreen(hwnd, &org)) return NULL;
    HDC screen = GetDC(NULL);
    if (!screen) return NULL;
    HDC mem = CreateCompatibleDC(screen);
    HBITMAP bmp = CreateCompatibleBitmap(screen, (int)w, (int)h);
    if (!mem || !bmp) {
        if (bmp) DeleteObject(bmp);
        if (mem) DeleteDC(mem);
        ReleaseDC(NULL, screen);
        return NULL;
    }
    HGDIOBJ old = SelectObject(mem, bmp);
    BOOL ok = BitBlt(mem, 0, 0, (int)w, (int)h, screen, org.x, org.y, SRCCOPY);
    uint8_t *px = NULL;
    if (ok) {
        BITMAPINFO bi;
        memset(&bi, 0, sizeof(bi));
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = (LONG)w;
        bi.bmiHeader.biHeight = -(LONG)h;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        px = malloc((size_t)w * h * 4u);
        if (px && GetDIBits(mem, bmp, 0u, h, px, &bi, DIB_RGB_COLORS) == 0) { free(px); px = NULL; }
    }
    SelectObject(mem, old);
    DeleteObject(bmp);
    DeleteDC(mem);
    ReleaseDC(NULL, screen);
    return px;
}

// 抓窗口自己的 DWM 重定向面（PrintWindow + PW_RENDERFULLCONTENT），完全不看屏幕。
// 用途：窗口摆到屏幕外（-32000）也能拿到「经 swapchain Present + DWM 合成」后的像素，
// 于是判据不用上屏、不抢焦点、用户桌面不会出现任何窗口。Win10+ 支持 flag=2。
static uint8_t *grab_window(HWND hwnd, uint32_t w, uint32_t h) {
    HDC screen = GetDC(NULL);
    if (!screen) return NULL;
    HDC mem = CreateCompatibleDC(screen);
    HBITMAP bmp = CreateCompatibleBitmap(screen, (int)w, (int)h);
    if (!mem || !bmp) {
        if (bmp) DeleteObject(bmp);
        if (mem) DeleteDC(mem);
        ReleaseDC(NULL, screen);
        return NULL;
    }
    HGDIOBJ old = SelectObject(mem, bmp);
    BOOL ok = PrintWindow(hwnd, mem, 2u);   /* PW_RENDERFULLCONTENT */
    uint8_t *px = NULL;
    if (ok) {
        BITMAPINFO bi;
        memset(&bi, 0, sizeof(bi));
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = (LONG)w;
        bi.bmiHeader.biHeight = -(LONG)h;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        px = malloc((size_t)w * h * 4u);
        if (px && GetDIBits(mem, bmp, 0u, h, px, &bi, DIB_RGB_COLORS) == 0) { free(px); px = NULL; }
    }
    SelectObject(mem, old);
    DeleteObject(bmp);
    DeleteDC(mem);
    ReleaseDC(NULL, screen);
    return px;
}

int main(int argc, char **argv) {
    const char *prefix = (argc > 1) ? argv[1] : "<local-path>";
    SetProcessDPIAware();
    // 默认强开 CT；P10_CT=0 时关掉，跑阴性对照（亚像素比例应塌到接近 0，
    // 证明这个判据不是恒 PASS）。
    const char *ct_env = getenv("P10_CT");
    const int ct_on = !(ct_env && ct_env[0] == '0');
    _putenv(ct_on ? "BLOOD_UI_CLEARTYPE=1" : "BLOOD_UI_CLEARTYPE=0");
    printf("cleartype requested: %d (%s)\n", ct_on, ct_on ? "on" : "off, negative control");
    _putenv("UI_D3D11_CT_TRACE=1");
    ui_gpu_refresh_cleartype();

    WNDCLASSW wc;
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    wc.hbrBackground = NULL;
    wc.lpszClassName = L"BloodUiP10";
    if (!RegisterClassW(&wc)) { printf("RegisterClass failed\n"); return 1; }

    RECT rc = { 0, 0, (LONG)CW, (LONG)CH };
    AdjustWindowRectEx(&rc, WS_OVERLAPPEDWINDOW, FALSE, 0);
    const int ww = rc.right - rc.left, wh = rc.bottom - rc.top;
    const int wx = (GetSystemMetrics(SM_CXSCREEN) - ww) / 2;
    const int wy = (GetSystemMetrics(SM_CYSCREEN) - wh) / 2;
    // P10_OFFSCREEN=1：窗口 640x480 popup、摆到屏幕外 (-32000)、不激活。
    // 仍然 WS_VISIBLE（DWM 才会给它重定向面），但用户桌面上看不到、也不抢焦点。
    const char *off_env = getenv("P10_OFFSCREEN");
    const int offscreen = (off_env && off_env[0] == '1') ? 1 : 0;
    printf("mode: %s\n", offscreen ? "offscreen (PrintWindow, no on-screen window)"
                                   : "on-screen (BitBlt from desktop)");
    HWND hwnd = CreateWindowExW(offscreen ? (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE) : 0,
                                L"BloodUiP10", L"Blood D3D11 ClearType window probe",
                                offscreen ? WS_POPUP : WS_OVERLAPPEDWINDOW,
                                offscreen ? -32000 : wx, offscreen ? -32000 : wy,
                                offscreen ? (int)CW : ww, offscreen ? (int)CH : wh,
                                NULL, NULL, wc.hInstance, NULL);
    if (!hwnd) { printf("CreateWindowEx failed\n"); return 1; }
    if (offscreen) {
        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    } else {
        ShowWindow(hwnd, SW_SHOW);
        SetForegroundWindow(hwnd);
    }
    // 自证：把窗口真实矩形与虚拟屏矩形都打出来，用数字证明"没有上屏"。
    {
        RECT wr; GetWindowRect(hwnd, &wr);
        const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
        const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
        const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
        const int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
        const int onscreen = !(wr.right <= vx || wr.left >= vx + vw ||
                               wr.bottom <= vy || wr.top >= vy + vh);
        printf("window rect: %ld,%ld %ldx%ld | virtual screen: %d,%d %dx%d | intersects=%d\n",
               (long)wr.left, (long)wr.top, (long)(wr.right - wr.left), (long)(wr.bottom - wr.top),
               vx, vy, vw, vh, onscreen);
    }
    UpdateWindow(hwnd);
    pump();

    UiWinSurface surf;
    memset(&surf, 0, sizeof(surf));
    surf.kind = UI_WIN_SURFACE_HWND;
    surf.hwnd = (void *)hwnd;
    surf.prefer_warp = false;
    surf.is_overlay = 0;

    UiGpu *g = ui_gpu_create(&surf, CW, CH, 1.0f);
    if (!g) { printf("ui_gpu_create failed\n"); DestroyWindow(hwnd); return 1; }

    uint8_t *text = (uint8_t *)malloc(4096u);
    uint32_t len = 0u;
    const char *latin = "ClearType subpixel ABC abc 0123";
    for (const char *p = latin; *p; p++) text[len++] = (uint8_t)*p;

    TextRun run;
    memset(&run, 0, sizeof(run));
    run.rect = (blood_f32x4){ 16.0f, 40.0f, (float)CW - 32.0f, 60.0f };
    run.clip = (blood_f32x4){ 0.0f, 0.0f, 0.0f, 0.0f };
    run.byte_off = 0u;
    run.byte_len = len;
    run.size_milli = (uint16_t)(18u * 16u);   // 18 pt，边缘足够宽便于抓亚像素
    run.face = 0u;
    run.align = 0u;
    run.rgba[0] = run.rgba[1] = run.rgba[2] = run.rgba[3] = 255u;

    // 背景用一块深色 quad，保证文字有对比；文字画在同一帧里。
    QuadInst bg;
    memset(&bg, 0, sizeof(bg));
    bg.rect = (blood_f32x4){ 0.0f, 0.0f, (float)CW, (float)CH };
    bg.radii = ui_f16x4(0.0f, 0.0f, 0.0f, 0.0f);
    bg.border = ui_f16x4(0.0f, 0.0f, 0.0f, 0.0f);
    bg.fill = ui_f16x4(0.09f, 0.09f, 0.10f, 1.0f);
    bg.second_ink = ui_f16x4(0.0f, 0.0f, 0.0f, 0.0f);
    bg.shadow = ui_f16x4(0.0f, 0.0f, 0.0f, 0.0f);

    for (uint32_t i = 0u; i < FRAMES; i++) {
        ui_gpu_render(g, &bg, 1u, NULL, 0u, &run, 1u, text, len,
                      NULL, 0u, NULL, 0u, NULL, 0u, 0.0f, 0u);
        pump();
        Sleep(16);
    }
    Sleep(400);
    pump();

    uint8_t *shot = offscreen ? grab_window(hwnd, CW, CH) : grab_client(hwnd, CW, CH);
    verdict("SCREENSHOT", shot != NULL,
            shot ? (offscreen ? "PrintWindow(PW_RENDERFULLCONTENT) from DWM redirection surface"
                              : "client area grabbed from desktop (BitBlt)")
                 : (offscreen ? "PrintWindow failed" : "BitBlt failed"));

    int fails = 0;
    if (shot) {
        char path[512];
        snprintf(path, sizeof(path), "%s.bgra", prefix);
        FILE *fp = fopen(path, "wb");
        if (fp) { fwrite(shot, 1u, (size_t)CW * CH * 4u, fp); fclose(fp); }

        const uint8_t *p0 = shot;                 // 背景取样（左上角）
        const int bgl = (int)p0[0] * 3 + (int)p0[1] * 6 + (int)p0[2];
        uint32_t ink = 0u, sub = 0u;
        for (uint32_t y = 0u; y < CH; y++) {
            for (uint32_t x = 0u; x < CW; x++) {
                const uint8_t *p = shot + ((size_t)y * CW + x) * 4u;
                const int l = (int)p[0] * 3 + (int)p[1] * 6 + (int)p[2];
                if (abs(l - bgl) <= 30) continue;   // 背景
                ink++;
                const int r = p[2], b = p[0];
                if (abs(r - b) >= 8) sub++;         // 通道失衡 = 亚像素指纹
            }
        }
        char line[256];
        snprintf(line, sizeof(line), "ink=%u subpixel=%u (%.1f%%)",
                 ink, sub, ink ? 100.0 * (double)sub / (double)ink : 0.0);
        verdict("INK", ink > 200u, line);
        snprintf(line, sizeof(line), "subpixel=%u", sub);
        verdict("SUBPIXEL", sub > 100u, line);
        if (ink <= 200u || sub <= 100u) fails++;
        free(shot);
    } else {
        fails++;
    }

    ui_gpu_destroy(g);
    DestroyWindow(hwnd);
    free(text);
    printf("================ P10 SUMMARY ================\n  PASS %d   FAIL %d\n", g_pass, g_fail);
    printf("P10 %s\n", g_fail == 0 ? "ALL PASSED" : "HAS FAILURES");
    return g_fail == 0 ? 0 : 1;
}
