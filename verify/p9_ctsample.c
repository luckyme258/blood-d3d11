// verify/p9_ctsample.c -- docs/27 §5 判据 C5 / C6：采样侧（第 4 步）的端到端证据。
//
// C5  开/关 ClearType 的像素差异必须全落在字形边缘一带（差异像素的 8 邻域内有 ink）。
// C6  关掉 ClearType 时的输出必须与改动前那版逐字节相同（两版可执行文件各跑一次再比）。
//
// 一个进程跑两次渲染（同一 UiGpu，配置逐次刷新）：
//   pass0  BLOOD_UI_CLEARTYPE=0 -> <prefix>_ctoff.rgba
//   pass1  BLOOD_UI_CLEARTYPE=1 -> <prefix>_cton.rgba
// 像素比较留给外部脚本（PowerShell/Python），本探针只保证同一份几何、同一帧参数。
//
// 注意：进程级 ct 配置只在 ui_gpu_refresh_cleartype() 里重读环境变量（同上游 d3d12 契约），
// 所以每次改环境变量之后必须显式刷新一次，否则 ct_frame 永远停在初始值。
//
// Build（dev 头 + dev 树后端，绕开 src/win/ui_win.h 遮蔽）：
//   zig cc -target x86_64-windows-gnu -O2 -I <pkg>/ui -I <pkg>/ui/win -I src `
//       -o build/p9_ctsample.exe verify/p9_ctsample.c build/p9_backend.c `
//       build/text_win_ct.o -ld3d11 -ldxgi -ldwrite -lgdi32 -luser32 -lole32 -luuid
#include <windows.h>
#include "ui_win.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W_PT 480u
#define H_PT 240u
#define CLIP_CAP 8u

static int g_fail = 0;

static void judgef(const char *id, int ok, const char *line) {
    printf("%s %s  %s\n", ok ? "PASS" : "FAIL", id, line ? line : "");
    if (!ok) g_fail++;
}

static uint32_t utf8_put(uint8_t *b, uint32_t cp) {
    b[0] = (uint8_t)(0xE0u | (cp >> 12));
    b[1] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
    b[2] = (uint8_t)(0x80u | (cp & 0x3Fu));
    return 3u;
}

static bool dump_rgba(UiGpu *g, const char *path, size_t total) {
    uint8_t *px = (uint8_t *)malloc(total);
    if (!px) return false;
    if (ui_gpu_read_pixels(g, px, (uint64_t)total) != (uint64_t)total) { free(px); return false; }
    // 目标纹理是 BGRA，落盘换成 RGBA 与 PNG/外部比较口径一致。
    for (size_t i = 0u; i < total; i += 4u) {
        uint8_t b = px[i + 0u];
        px[i + 0u] = px[i + 2u];
        px[i + 2u] = b;
    }
    FILE *fp = fopen(path, "wb");
    bool ok = false;
    if (fp) {
        ok = fwrite(px, 1u, total, fp) == total;
        fclose(fp);
    }
    free(px);
    return ok;
}

static uint64_t render(UiGpu *g, TextRun *run, const uint8_t *text, uint32_t len, ClipRect *clips) {
    clips[0].rect = (blood_f32x4){ 0.0f, 0.0f, (float)W_PT, (float)H_PT };
    clips[0].radii = (blood_f32x4){ 0.0f, 0.0f, 0.0f, 0.0f };
    return ui_gpu_render(g, NULL, 0u, NULL, 0u, run, 1u, text, len,
                         NULL, 0u, NULL, 0u, clips, 1u, 0.0f, 0u);
}

int main(int argc, char **argv) {
    const char *prefix = (argc > 1) ? argv[1] : "<local-path>";
    _putenv("UI_D3D11_CT_TRACE=1");       // 后端把 ct_frame 决策打到 stderr，便于归因
    _putenv("UI_D3D11_SKIP_STATIC=0");
    _putenv("UI_D3D11_DIRTY=0");

    uint8_t *text = (uint8_t *)malloc(1u << 16);
    if (!text) { printf("oom\n"); return 1; }
    uint32_t len = 0u;
    const char *latin = "ClearType 3x1 subpixel ABC abc 0123";
    for (const char *p = latin; *p; p++) text[len++] = (uint8_t)*p;
    text[len++] = ' ';
    for (uint32_t i = 0; i < 8u; i++) len += utf8_put(text + len, 0x4E00u + i * 37u); // 若干 CJK
    printf("text bytes=%u\n", len);

    UiWinSurface surf;
    memset(&surf, 0, sizeof(surf));
    surf.kind = UI_WIN_SURFACE_HEADLESS;
    surf.prefer_warp = false;
    surf.is_overlay = 0;

    UiGpu *g = ui_gpu_create(&surf, W_PT, H_PT, 1.0f);
    if (!g) { printf("FAIL ui_gpu_create\n"); return 1; }

    TextRun run;
    memset(&run, 0, sizeof(run));
    run.rect = (blood_f32x4){ 12.0f, 40.0f, (float)W_PT - 24.0f, (float)H_PT - 80.0f };
    run.clip = (blood_f32x4){ 0.0f, 0.0f, (float)W_PT, (float)H_PT };
    run.byte_off = 0u;
    run.byte_len = len;
    run.size_milli = (uint16_t)(16u * 16u);   // 16 pt，字形足够大，亚像素边缘可测
    run.face = 0u;
    run.align = 0u;
    run.rgba[0] = run.rgba[1] = run.rgba[2] = run.rgba[3] = 255u;

    ClipRect clips[CLIP_CAP];
    memset(clips, 0, sizeof(clips));

    size_t total = (size_t)W_PT * H_PT * 4u;
    char path[512];

    // pass0：强关 CT
    _putenv("BLOOD_UI_CLEARTYPE=0");
#ifndef P9_BASELINE
    ui_gpu_refresh_cleartype();
#endif
    uint64_t us0 = render(g, &run, text, len, clips);
    snprintf(path, sizeof(path), "%s_ctoff.rgba", prefix);
    bool d0 = dump_rgba(g, path, total);

    // pass1：强开 CT（headless 也开）
    _putenv("BLOOD_UI_CLEARTYPE=1");
#ifndef P9_BASELINE
    ui_gpu_refresh_cleartype();
#endif
    uint64_t us1 = render(g, &run, text, len, clips);
    snprintf(path, sizeof(path), "%s_cton.rgba", prefix);
    bool d1 = dump_rgba(g, path, total);

    snprintf(path, sizeof(path), "%s_cton.png", prefix);
    bool png = ui_gpu_save_png(g, path);

    char line[256];
    snprintf(line, sizeof(line), "us_off=%llu us_on=%llu total=%llu", (unsigned long long)us0,
             (unsigned long long)us1, (unsigned long long)total);
    judgef("S0 two-passes-rendered", us0 > 0uLL && us1 > 0uLL, line);
    snprintf(line, sizeof(line), "ctoff=%d cton=%d png=%d", (int)d0, (int)d1, (int)png);
    judgef("S1 dumps-written", d0 && d1 && png, line);

    ui_gpu_destroy(g);
    free(text);
    printf("CTPROBE=%s\n", g_fail == 0 ? "OK" : "NO");
    return g_fail == 0 ? 0 : 1;
}
