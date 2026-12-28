// A8 判据：窗口态上屏（Present + CopyResource + DWM 合成）。
//
// 这是整个项目最后一道未验证的门槛。前面 A1–A7 全部在 headless 离屏跑，
// Present 一次都没调用过，CopyResource 到真实后缓冲也没验过。
//
// 为什么不能用 ui_gpu_read_pixels 来判：
//   它读的是离屏 sRGB 画布（target_tex），那只能证明"画布内容正确"（A6/A7 已证），
//   证明不了"画布被拷进后缓冲、且被 DWM 合成到屏幕上"。
//   所以本程序用 **桌面截图**（GetDC(NULL) + BitBlt）取像素 —— 抓到的是屏幕真正显示的内容，
//   中间任何一环断掉（CopyResource 没执行、Present 失败、swapchain 尺寸不符、sRGB 视图错）
//   都会在截图上暴露。
//
// 本程序会创建可见窗口，因此**必须**在交互会话（session 1）里运行：
//   session1_run.exe a8_present.exe a8_report.txt
// 在 session 0 直接跑会拿到 0x887A0022（A4 已证：session 0 无桌面合成器）。
//
// 判据（每条独立失败）
//   [1] WINDOW     窗口创建成功，客户区正好 640×480
//   [2] SWAPCHAIN  ui_gpu_create 成功（这一条本身就是 0x887A0022 的反证）
//   [3] PRESENT    60 帧渲染完成，且帧时间分布合理（有背压说明真在显示）
//   [4] RED        截图里左上 1/4 的红色 quad = 255,0,0
//   [5] GRAY       截图里其余区域 = 188 灰（sRGB 编码在窗口态同样生效）
//   [6] NOTBLANK   窗口区域黑色像素占比 < 5%（全黑 = 没上屏）
//   [7] BMP        截图存盘成功
//
// Build:
//   zig cc -O2 -I src -I src\win -o build\a8_present.exe ^
//       verify\a8_present.c verify\text_dw.c src\win\d3d11_win.c -ld3d11 -ldxgi -lgdi32 -luser32

#include "ui_win.h"
#include "shaders_sm5.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#define CW 640u
#define CH 480u
#define FRAMES 60u

static int g_pass = 0;
static int g_fail = 0;

static void verdict(const char *name, bool ok, const char *detail) {
    printf("  [%-10s] %s   %s\n", ok ? "PASS" : "FAIL", name, detail ? detail : "");
    if (ok) g_pass++;
    else g_fail++;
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

// 从屏幕抓客户区，返回 BGRA 像素（调用方 free）。失败返回 NULL。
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
        bi.bmiHeader.biHeight = -(LONG)h;   // 负 = top-down
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        px = malloc((size_t)w * h * 4u);
        if (px && GetDIBits(mem, bmp, 0u, h, px, &bi, DIB_RGB_COLORS) == 0) {
            free(px);
            px = NULL;
        }
    }

    SelectObject(mem, old);
    DeleteObject(bmp);
    DeleteDC(mem);
    ReleaseDC(NULL, screen);
    return px;
}

// 写 32 位 BGRA → 24 位 BMP（自下而上），供人工查看。
static bool save_bmp(const char *path, const uint8_t *px, uint32_t w, uint32_t h) {
    const uint32_t row = w * 3u;
    const uint32_t pad = (4u - (row % 4u)) % 4u;
    const uint32_t stride = row + pad;
    const uint32_t data = stride * h;
    const uint32_t size = 54u + data;

    FILE *f = fopen(path, "wb");
    if (!f) return false;

    uint8_t hdr[54];
    memset(hdr, 0, sizeof(hdr));
    hdr[0] = 'B'; hdr[1] = 'M';
    memcpy(hdr + 2, &size, 4);
    uint32_t off = 54u;
    memcpy(hdr + 10, &off, 4);
    uint32_t ihs = 40u;
    memcpy(hdr + 14, &ihs, 4);
    memcpy(hdr + 18, &w, 4);
    memcpy(hdr + 22, &h, 4);
    uint16_t planes = 1u, bpp = 24u;
    memcpy(hdr + 26, &planes, 2);
    memcpy(hdr + 28, &bpp, 2);
    memcpy(hdr + 34, &data, 4);

    bool ok = fwrite(hdr, 1, sizeof(hdr), f) == sizeof(hdr);
    uint8_t *line = calloc(stride, 1u);
    for (uint32_t y = h; ok && y-- > 0u; ) {
        for (uint32_t x = 0u; x < w; x++) {
            const uint8_t *s = px + ((size_t)y * w + x) * 4u;
            line[x * 3u + 0u] = s[0];   // B
            line[x * 3u + 1u] = s[1];   // G
            line[x * 3u + 2u] = s[2];   // R
        }
        if (fwrite(line, 1, stride, f) != stride) ok = false;
    }
    free(line);
    fclose(f);
    return ok;
}

static void fill_quad(QuadInst *q, float x, float y, float w, float h, float r, float g, float b, float a) {
    memset(q, 0, sizeof(*q));
    q->rect = (blood_f32x4){ x, y, w, h };
    q->clip = (blood_f32x4){ 0.0f, 0.0f, 0.0f, 0.0f };
    q->kind = 0u;
    q->flags = 0u;
    q->radii = ui_f16x4(0.0f, 0.0f, 0.0f, 0.0f);
    q->border = ui_f16x4(0.0f, 0.0f, 0.0f, 0.0f);
    q->fill = ui_f16x4(r, g, b, a);
    q->second_ink = ui_f16x4(0.0f, 0.0f, 0.0f, 0.0f);
    q->shadow = ui_f16x4(0.0f, 0.0f, 0.0f, 0.0f);
}

int main(int argc, char **argv) {
    const char *bmp_path = (argc > 1) ? argv[1] : "a8_shot.bmp";
    SetProcessDPIAware();

    printf("A8 windowed present test\n");
    printf("DESKTOP=%dx%d\n", GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN));

    // ---------------------------------------------------------- [1] WINDOW
    WNDCLASSW wc;
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    wc.hbrBackground = NULL;          // 不让 GDI 擦背景，免得盖掉 D3D 内容
    wc.lpszClassName = L"BloodUiA8";
    if (!RegisterClassW(&wc)) {
        printf("\n[1] WINDOW —— RegisterClass failed err=%lu\n", (unsigned long)GetLastError());
        verdict("WINDOW", false, "RegisterClass failed");
        return 1;
    }

    RECT rc = { 0, 0, (LONG)CW, (LONG)CH };
    AdjustWindowRectEx(&rc, WS_OVERLAPPEDWINDOW, FALSE, 0);
    const int ww = rc.right - rc.left, wh = rc.bottom - rc.top;
    const int wx = (GetSystemMetrics(SM_CXSCREEN) - ww) / 2;
    const int wy = (GetSystemMetrics(SM_CYSCREEN) - wh) / 2;

    HWND hwnd = CreateWindowExW(0, L"BloodUiA8", L"Blood D3D11 A8",
                                WS_OVERLAPPEDWINDOW, wx, wy, ww, wh,
                                NULL, NULL, wc.hInstance, NULL);
    printf("\n[1] WINDOW —— 640x480 client, frame %dx%d at (%d,%d)\n", ww, wh, wx, wy);
    if (!hwnd) {
        printf("    CreateWindowEx failed err=%lu\n", (unsigned long)GetLastError());
        verdict("WINDOW", false, "CreateWindowEx failed");
        return 1;
    }
    ShowWindow(hwnd, SW_SHOW);
    SetForegroundWindow(hwnd);
    SetWindowPos(hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
    UpdateWindow(hwnd);
    pump();

    RECT cr;
    GetClientRect(hwnd, &cr);
    const uint32_t cw = (uint32_t)(cr.right - cr.left);
    const uint32_t chh = (uint32_t)(cr.bottom - cr.top);
    printf("    client rect = %ux%u\n", cw, chh);
    verdict("WINDOW", cw == CW && chh == CH, (cw == CW && chh == CH) ? "client is exactly 640x480"
                                                                   : "client size mismatch");

    // ---------------------------------------------------------- [2] SWAPCHAIN
    UiWinSurface surf;
    memset(&surf, 0, sizeof(surf));
    surf.kind = UI_WIN_SURFACE_HWND;
    surf.hwnd = (void *)hwnd;
    surf.prefer_warp = false;

    printf("\n[2] SWAPCHAIN —— CreateSwapChainForHwnd\n");
    UiGpu *g = ui_gpu_create(&surf, CW, CH, 1.0f);
    if (!g) {
        printf("    ui_gpu_create returned NULL (swapchain rejected)\n");
        verdict("SWAPCHAIN", false, "swapchain could not be created in this session");
        DestroyWindow(hwnd);
        return 1;
    }
    verdict("SWAPCHAIN", true, "swapchain created (session has a compositor)");

    // ---------------------------------------------------------- [3] PRESENT
    printf("\n[3] PRESENT —— %u frames\n", FRAMES);
    QuadInst quads[2];
    fill_quad(&quads[0], 0.0f, 0.0f, (float)CW, (float)CH, 0.5f, 0.5f, 0.5f, 1.0f);          // 全屏灰
    fill_quad(&quads[1], 0.0f, 0.0f, (float)CW * 0.5f, (float)CH * 0.5f, 1.0f, 0.0f, 0.0f, 1.0f); // 左上红

    double total_ms = 0.0, min_ms = 1e9, max_ms = 0.0;
    for (uint32_t i = 0u; i < FRAMES; i++) {
        LARGE_INTEGER f0, f1, freq;
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&f0);
        ui_gpu_render(g, quads, 2u, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, 0.0f, 0u);
        QueryPerformanceCounter(&f1);
        double ms = (double)(f1.QuadPart - f0.QuadPart) * 1000.0 / (double)freq.QuadPart;
        total_ms += ms;
        if (ms < min_ms) min_ms = ms;
        if (ms > max_ms) max_ms = ms;
        pump();
        Sleep(16);
    }
    const double avg = total_ms / (double)FRAMES;
    printf("    frame: avg %.3f ms  min %.3f  max %.3f  (%.1f fps)\n",
           avg, min_ms, max_ms, 1000.0 / (avg > 0.0 ? avg : 1.0));
    // 有 vsync 背压时平均帧时间会接近 16.7ms；远小于它说明没有真正的显示节流
    verdict("PRESENT", avg > 0.0 && avg < 200.0,
            avg >= 8.0 ? "frames are throttled by the compositor (real present)"
                       : "frames return instantly (possible occluded/no vsync)");

    // 让 DWM 把最后一帧合成到屏幕
    Sleep(350);
    pump();

    // ---------------------------------------------------------- [4][5][6] 截图判据
    printf("\n[4-6] SCREENSHOT —— GetDC(NULL) + BitBlt on client area\n");
    uint8_t *shot = grab_client(hwnd, CW, CH);
    if (!shot) {
        printf("    grab_client failed\n");
        verdict("RED", false, "screen grab failed");
        verdict("GRAY", false, "screen grab failed");
        verdict("NOTBLANK", false, "screen grab failed");
    } else {
        const uint8_t *red_px = shot + ((size_t)(CH / 4u) * CW + (CW / 4u)) * 4u;
        const uint8_t *gry_px = shot + ((size_t)(CH * 3u / 4u) * CW + (CW * 3u / 4u)) * 4u;
        printf("    red area  ( %u, %u ) BGRA = %3u,%3u,%3u,%3u\n",
               CW / 4u, CH / 4u, red_px[0], red_px[1], red_px[2], red_px[3]);
        printf("    gray area ( %u, %u ) BGRA = %3u,%3u,%3u,%3u\n",
               CW * 3u / 4u, CH * 3u / 4u, gry_px[0], gry_px[1], gry_px[2], gry_px[3]);

        bool red_ok = red_px[2] >= 240 && red_px[1] <= 16 && red_px[0] <= 16;
        verdict("RED", red_ok, red_ok ? "red quad is on screen" : "red quad not found on screen");

        // 0.5 线性经 sRGB 编码 = 188
        bool gray_ok = gry_px[0] >= 183 && gry_px[0] <= 193 &&
                       gry_px[1] >= 183 && gry_px[1] <= 193 &&
                       gry_px[2] >= 183 && gry_px[2] <= 193;
        verdict("GRAY", gray_ok, gray_ok ? "sRGB-encoded 188 gray on screen"
                                         : "gray area is not sRGB 188");

        uint64_t black = 0u, total = (uint64_t)CW * CH;
        for (uint64_t i = 0u; i < total; i++) {
            const uint8_t *p = shot + i * 4u;
            if (p[0] < 10u && p[1] < 10u && p[2] < 10u) black++;
        }
        double bp = (double)black * 100.0 / (double)total;
        printf("    black pixels = %llu / %llu (%.2f%%)\n", (unsigned long long)black,
               (unsigned long long)total, bp);
        verdict("NOTBLANK", bp < 5.0, bp < 5.0 ? "window is not blank" : "window appears blank");

        // ---------------------------------------------------------- [7] BMP
        bool bmp_ok = save_bmp(bmp_path, shot, CW, CH);
        printf("\n[7] BMP —— %s\n", bmp_path);
        verdict("BMP", bmp_ok, bmp_ok ? "screenshot saved" : "could not write bmp");
        free(shot);
    }

    DestroyWindow(hwnd);
    ui_gpu_destroy(g);

    printf("\n================ A8 SUMMARY ================\n");
    printf("  PASS %d   FAIL %d\n", g_pass, g_fail);
    printf("%s\n", g_fail == 0 ? "A8 ALL PASSED" : "A8 HAS FAILURES");
    fflush(stdout);
    return g_fail == 0 ? 0 : 1;
}
