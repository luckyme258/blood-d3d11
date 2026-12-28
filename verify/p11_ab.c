// verify/p11_ab.c -- ClearType A/B 基线（上游 myzig#30 第 2、3 项要的那组数）
//
// 3 档字号（13/14/16 px）× 2 种底（浅底深字 / 深底浅字），每档出 CT 关/开两张 PNG，
// 进程内同时算四个数：ink 像素、亚像素像素（R≠B）、横向边缘能量、墨量 Σ|lum-bg|。
// 开头把本机四个 SPI 原值打出来（SMOOTHING / TYPE / ORIENTATION / CONTRAST）。
//
// Build: zig cc -target x86_64-windows-gnu -O2 -I <pkg>/ui -I <pkg>/ui/win -I src
//          -o build/p11_ab.exe verify/p11_ab.c build/p9_backend.c build/text_win_ct.o
//          -ld3d11 -ldxgi -ldwrite -lgdi32 -luser32 -lole32 -luuid
// Run（必须在交互会话，Session 0 的 SPI 不可信）:
//   verify\session1_run_cmd.exe "<abs>\build\p11_ab.exe <abs>\build\p11" <out.txt> 180
#include <windows.h>
#include "ui_win.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W_PT 560u
#define H_PT 72u

typedef struct { uint64_t ink, sub, edge_n; double edge_sum, ink_sum; int x0, y0, x1, y1; } Metric;

static double lum_of(uint8_t b, uint8_t g, uint8_t r) {
    return 0.2126 * (double)r + 0.7152 * (double)g + 0.0722 * (double)b;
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

// 量一帧：四指标。背景亮度取 (3,3) 像素当基准。
static int measure(UiGpu *g, Metric *m) {
    size_t total = (size_t)W_PT * H_PT * 4u;
    uint8_t *px = (uint8_t *)malloc(total);
    if (!px) return 0;
    if (ui_gpu_read_pixels(g, px, (uint64_t)total) != (uint64_t)total) { free(px); return 0; }
    memset(m, 0, sizeof(*m));
    m->x0 = (int)W_PT; m->y0 = (int)H_PT; m->x1 = -1; m->y1 = -1;
    double bg = lum_of(px[(3u * W_PT + 3u) * 4u], px[(3u * W_PT + 3u) * 4u + 1u], px[(3u * W_PT + 3u) * 4u + 2u]);
    uint8_t *ink = (uint8_t *)calloc((size_t)W_PT * H_PT, 1u);
    if (!ink) { free(px); return 0; }
    for (uint32_t y = 0; y < H_PT; y++) {
        for (uint32_t x = 0; x < W_PT; x++) {
            size_t i = ((size_t)y * W_PT + x) * 4u;
            uint8_t b = px[i], gg = px[i + 1], r = px[i + 2];
            double lum = lum_of(b, gg, r);
            double d = lum - bg; if (d < 0.0) d = -d;
            if (d > 20.0) {
                ink[(size_t)y * W_PT + x] = 1u;
                m->ink++;
                m->ink_sum += d;
                int diff = (int)r - (int)b; if (diff < 0) diff = -diff;
                if (diff >= 8) m->sub++;
                if ((int)x < m->x0) m->x0 = (int)x;
                if ((int)x > m->x1) m->x1 = (int)x;
                if ((int)y < m->y0) m->y0 = (int)y;
                if ((int)y > m->y1) m->y1 = (int)y;
            }
        }
    }
    for (uint32_t y = 0; y < H_PT; y++) {
        for (uint32_t x = 1; x < W_PT; x++) {
            if (!ink[(size_t)y * W_PT + x] && !ink[(size_t)y * W_PT + x - 1u]) continue;
            size_t i0 = ((size_t)y * W_PT + x - 1u) * 4u, i1 = ((size_t)y * W_PT + x) * 4u;
            double l0 = lum_of(px[i0], px[i0 + 1], px[i0 + 2]);
            double l1 = lum_of(px[i1], px[i1 + 1], px[i1 + 2]);
            double d = l1 - l0; if (d < 0.0) d = -d;
            m->edge_sum += d; m->edge_n++;
        }
    }
    free(ink); free(px);
    return 1;
}

int main(int argc, char **argv) {
    const char *prefix = (argc > 1) ? argv[1] : "<local-path>";
    _putenv("UI_D3D11_CT_TRACE=1");
    _putenv("UI_D3D11_SKIP_STATIC=0");
    _putenv("UI_D3D11_DIRTY=0");

    // ---- 本机 SPI 原值（Session 0 里会失败或返回垃圾，必须交互会话跑）
    BOOL fs = FALSE; UINT fst = 0u, fsc = 1400u, fso = 1u;
    BOOL ok_fs = SystemParametersInfoW(SPI_GETFONTSMOOTHING, 0u, &fs, 0u);
    BOOL ok_typ = SystemParametersInfoW(SPI_GETFONTSMOOTHINGTYPE, 0u, &fst, 0u);
    BOOL ok_c = SystemParametersInfoW(SPI_GETFONTSMOOTHINGCONTRAST, 0u, &fsc, 0u);
    BOOL ok_o = SystemParametersInfoW(SPI_GETFONTSMOOTHINGORIENTATION, 0u, &fso, 0u);
    // 常量口径：FE_FONTSMOOTHINGSTANDARD=1、FE_FONTSMOOTHINGCLEARTYPE=2；
    //           FE_FONTSMOOTHINGORIENTATIONBGR=0、ORIENTATIONRGB=1。
    printf("SPI smoothing=%d(ok=%d) type=%u(ok=%d, 1=STANDARD 2=CLEARTYPE) orient=%u(ok=%d, 0=BGR 1=RGB) contrast=%u(ok=%d)\n",
           (int)fs, (int)ok_fs, fst, (int)ok_typ, fso, (int)ok_o, fsc, (int)ok_c);
    printf("SPI os_cleartype_enabled=%d bgr=%d\n",
           (int)(ok_fs && ok_typ && fs && fst == FE_FONTSMOOTHINGCLEARTYPE),
           (int)(ok_o && fso == FE_FONTSMOOTHINGORIENTATIONBGR));

    uint8_t *text = (uint8_t *)malloc(1u << 16);
    if (!text) return 1;
    const char *s = "字体清晰度对照 ClearType 3x1 中文正文 subpixel 0123 ABC abc 汉字边缘";
    uint32_t len = (uint32_t)strlen(s);
    memcpy(text, s, len);

    UiWinSurface surf;
    memset(&surf, 0, sizeof(surf));
    surf.kind = UI_WIN_SURFACE_HEADLESS;
    surf.prefer_warp = false;
    surf.is_overlay = 0;

    UiGpu *g = ui_gpu_create(&surf, W_PT, H_PT, 1.0f);
    if (!g) { printf("FAIL ui_gpu_create\n"); return 1; }

    const int sizes[3] = { 13, 14, 16 };
    const char *pol_name[2] = { "light", "dark" };
    const float bgc[2][3] = { {0.96f, 0.96f, 0.96f}, {0.07f, 0.07f, 0.07f} };
    const uint8_t inku[2][4] = { {23, 23, 23, 255}, {237, 237, 237, 255} };

    ClipRect clips[1];
    memset(clips, 0, sizeof(clips));
    clips[0].rect = (blood_f32x4){ 0.0f, 0.0f, (float)W_PT, (float)H_PT };
    clips[0].radii = (blood_f32x4){ 0.0f, 0.0f, 0.0f, 0.0f };

    for (int si = 0; si < 3; si++) {
        for (int pi = 0; pi < 2; pi++) {
            QuadInst q;
            fill_quad(&q, 0.0f, 0.0f, (float)W_PT, (float)H_PT, bgc[pi][0], bgc[pi][1], bgc[pi][2], 1.0f);

            TextRun run;
            memset(&run, 0, sizeof(run));
            run.rect = (blood_f32x4){ 10.0f, 14.0f, (float)W_PT - 20.0f, (float)H_PT - 20.0f };
            run.clip = (blood_f32x4){ 0.0f, 0.0f, (float)W_PT, (float)H_PT };
            run.byte_off = 0u;
            run.byte_len = len;
            run.size_milli = (uint16_t)(sizes[si] * 16);
            run.face = 0u;
            run.align = (uint8_t)(pi == 0 ? UI_RUN_ON_LIGHT : UI_RUN_ON_DARK);
            run.rgba[0] = inku[pi][0]; run.rgba[1] = inku[pi][1];
            run.rgba[2] = inku[pi][2]; run.rgba[3] = inku[pi][3];

            Metric m0, m1; uint64_t us0 = 0u, us1 = 0u; char path[512];

            _putenv("BLOOD_UI_CLEARTYPE=0");
            ui_gpu_refresh_cleartype();
            us0 = ui_gpu_render(g, &q, 1u, NULL, 0u, &run, 1u, text, len, NULL, 0u, NULL, 0u, clips, 1u, 0.0f, 0u);
            measure(g, &m0);
            snprintf(path, sizeof(path), "%s_%d_%s_ctoff.png", prefix, sizes[si], pol_name[pi]);
            ui_gpu_save_png(g, path);

            _putenv("BLOOD_UI_CLEARTYPE=1");
            ui_gpu_refresh_cleartype();
            us1 = ui_gpu_render(g, &q, 1u, NULL, 0u, &run, 1u, text, len, NULL, 0u, NULL, 0u, clips, 1u, 0.0f, 0u);
            measure(g, &m1);
            snprintf(path, sizeof(path), "%s_%d_%s_cton.png", prefix, sizes[si], pol_name[pi]);
            ui_gpu_save_png(g, path);

            printf("CASE px=%2d pol=%-5s | off: ink=%5llu sub=%5llu edge=%6.1f inksum=%9.0f us=%llu | on: ink=%5llu sub=%5llu edge=%6.1f inksum=%9.0f us=%llu | d_ink=%+d d_inksum=%+.1f%% d_edge=%+.1f%%\n",
                   sizes[si], pol_name[pi],
                   (unsigned long long)m0.ink, (unsigned long long)m0.sub, m0.edge_n ? m0.edge_sum / (double)m0.edge_n : 0.0,
                   m0.ink_sum, (unsigned long long)us0,
                   (unsigned long long)m1.ink, (unsigned long long)m1.sub, m1.edge_n ? m1.edge_sum / (double)m1.edge_n : 0.0,
                   m1.ink_sum, (unsigned long long)us1,
                   (int)((long long)m1.ink - (long long)m0.ink),
                   m0.ink_sum > 0.0 ? (m1.ink_sum - m0.ink_sum) / m0.ink_sum * 100.0 : 0.0,
                   m0.edge_sum > 0.0 ? (m1.edge_sum - m0.edge_sum) / m0.edge_sum * 100.0 : 0.0);
            printf("  bbox off=(%d,%d)-(%d,%d) on=(%d,%d)-(%d,%d) sub_ratio_on=%.1f%%\n",
                   m0.x0, m0.y0, m0.x1, m0.y1, m1.x0, m1.y0, m1.x1, m1.y1,
                   m1.ink ? 100.0 * (double)m1.sub / (double)m1.ink : 0.0);
            fflush(stdout);
        }
    }

    ui_gpu_destroy(g);
    free(text);
    printf("P11=OK\n");
    return 0;
}
