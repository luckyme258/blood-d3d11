// 在 session 1 里起一个 GUI 程序，等它显示出来后截它窗口的客户区，存 BMP，再收掉进程。
//
// 为什么需要它：`session1_run.exe` 是阻塞的（起完就等），没法一边跑 GUI 一边截图；
// 而窗口真的有没有上屏，只有屏幕上的像素能证明 —— 程序自己的 exit code 只能证明它没报错。
//
// 本程序自己必须运行在 session 1（由 session1_run_cmd.exe 拉进去）。
//
// Build: zig cc -target x86_64-windows-gnu -mcpu=baseline -O2 -o session1_shot.exe session1_shot.c
// Run:   session1_shot.exe <exe> <bmp-out> [wait_ms] [window-title]

#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

// 32 位 BGRA → 24 位 BMP（自下而上），供人工查看。
static int save_bmp(const char *path, const uint8_t *px, uint32_t w, uint32_t h) {
    const uint32_t row = w * 3u;
    const uint32_t pad = (4u - (row % 4u)) % 4u;
    const uint32_t stride = row + pad;
    const uint32_t img_size = stride * h;
    const uint32_t file_size = 54u + img_size;

    uint8_t hdr[54];
    memset(hdr, 0, sizeof(hdr));
    hdr[0] = 'B'; hdr[1] = 'M';
    memcpy(hdr + 2, &file_size, 4);
    uint32_t off = 54u;
    memcpy(hdr + 10, &off, 4);
    uint32_t ihs = 40u;
    memcpy(hdr + 14, &ihs, 4);
    memcpy(hdr + 18, &w, 4);
    memcpy(hdr + 22, &h, 4);
    uint16_t planes = 1u, bpp = 24u;
    memcpy(hdr + 26, &planes, 2);
    memcpy(hdr + 28, &bpp, 2);
    memcpy(hdr + 34, &img_size, 4);

    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    int ok = (int)(fwrite(hdr, 1, sizeof(hdr), f) == sizeof(hdr));

    uint8_t *line = (uint8_t *)calloc(1, stride);
    if (!line) { fclose(f); return 0; }
    for (int32_t y = (int32_t)h - 1; y >= 0 && ok; y--) {
        const uint8_t *src = px + (size_t)y * w * 4u;
        for (uint32_t x = 0; x < w; x++) {
            line[x * 3u + 0u] = src[x * 4u + 0u];   // B
            line[x * 3u + 1u] = src[x * 4u + 1u];   // G
            line[x * 3u + 2u] = src[x * 4u + 2u];   // R
        }
        if (fwrite(line, 1, stride, f) != stride) ok = 0;
    }
    free(line);
    fclose(f);
    return ok;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        printf("usage: session1_shot.exe <exe> <bmp-out> [wait_ms] [title]\n");
        return 2;
    }
    DWORD wait_ms = 2500u;
    if (argc >= 4) {
        int v = atoi(argv[3]);
        if (v > 0 && v < 60000) wait_ms = (DWORD)v;
    }
    const wchar_t *title = L"Blood UI smoke";
    wchar_t wtitle[256];
    if (argc >= 5) { MultiByteToWideChar(CP_UTF8, 0, argv[4], -1, wtitle, 256); title = wtitle; }

    wchar_t wcmd[1024];
    MultiByteToWideChar(CP_UTF8, 0, argv[1], -1, wcmd, 1024);
    // CreateProcessW 会改写缓冲区，所以复制一份
    wchar_t cmdline[1024];
    wcscpy_s(cmdline, 1024, wcmd);

    STARTUPINFOW si;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    si.lpDesktop = L"winsta0\\default";
    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof(pi));

    if (!CreateProcessW(NULL, cmdline, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        printf("CreateProcess failed err=%lu\n", (unsigned long)GetLastError());
        return 1;
    }
    printf("child pid=%lu, waiting %lu ms for window...\n",
           (unsigned long)pi.dwProcessId, (unsigned long)wait_ms);

    HWND hwnd = NULL;
    DWORD step = 200u;
    for (DWORD waited = 0u; waited < wait_ms; waited += step) {
        Sleep(step);
        hwnd = FindWindowW(NULL, title);
        if (hwnd) break;
    }

    int rc = 1;
    if (!hwnd) {
        printf("window '%ls' not found after %lu ms\n", title, (unsigned long)wait_ms);
    } else {
        RECT r;
        GetClientRect(hwnd, &r);
        uint32_t cw = (uint32_t)(r.right - r.left);
        uint32_t ch = (uint32_t)(r.bottom - r.top);
        POINT org = { 0, 0 };
        ClientToScreen(hwnd, &org);
        printf("window: hwnd=%p client=%ux%u at (%ld,%ld)\n",
               (void *)hwnd, cw, ch, (long)org.x, (long)org.y);

        uint8_t *px = grab_client(hwnd, cw, ch);
        if (!px) {
            printf("grab_client failed\n");
        } else {
            // 统计：非黑像素占比 + 左上/中心采样，作为「真的画了东西」的判据
            uint64_t nonblack = 0u;
            for (uint32_t i = 0; i < cw * ch; i++) {
                if (px[i * 4u] || px[i * 4u + 1u] || px[i * 4u + 2u]) nonblack++;
            }
            printf("nonblack=%llu/%u (%.1f%%)\n",
                   (unsigned long long)nonblack, cw * ch,
                   100.0 * (double)nonblack / (double)(cw * ch));
            uint32_t sx[3] = { 0u, cw / 2u, cw - 1u };
            uint32_t sy[3] = { 0u, ch / 2u, ch - 1u };
            for (int i = 0; i < 3; i++) {
                const uint8_t *p = px + ((size_t)sy[i] * cw + sx[i]) * 4u;
                printf("px(%u,%u)=B%d G%d R%d\n", sx[i], sy[i], p[0], p[1], p[2]);
            }
            if (save_bmp(argv[2], px, cw, ch)) {
                printf("saved %s (%ux%u)\n", argv[2], cw, ch);
                rc = 0;
            } else {
                printf("save_bmp failed\n");
            }
            free(px);
        }
    }

    TerminateProcess(pi.hProcess, 0);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    printf("done rc=%d\n", rc);
    return rc;
}
