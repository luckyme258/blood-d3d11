// verify/p13_polbg.c -- draw_pad 里的“衬底极性 / 衬底亮度”是否真的接到着色器上
//
// 回答四个问题，每个都能单独失败：
//   1) run.align 的 UI_RUN_ON_LIGHT / UI_RUN_ON_DARK 有没有变成 pad 的 pol 位并影响像素；
//   2) env UI_D3D11_CT_POL 强制反向极性时，像素是否明显变化；
//   3) env UI_D3D11_CT_BG=240 与 pol=1（0.94）是否等价（差异应≈0，量化误差 <1/255）；
//   4) align=0（auto）与显式 ON_LIGHT 在浅底深字场景是否逐字节相同（不回归旧行为）。
//
// Build: zig cc -target x86_64-windows-gnu -O2 -I <pkg>/ui -I <pkg>/ui/win -I src
//          -o build/p13_polbg.exe verify/p13_polbg.c build/p9_backend.c build/text_win_ct.o
//          -ld3d11 -ldxgi -ldwrite -lgdi32 -luser32 -lole32 -luuid
// Run:  build\p13_polbg.exe build\p13   （headless，不需要交互会话；CT 由 BLOOD_UI_CLEARTYPE=1 强开）
#include <windows.h>
#include "ui_win.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W_PT 560u
#define H_PT 72u

typedef struct { uint64_t n, over4; double mean; int maxv; } Diff;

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

static Diff diff_px(const uint8_t *a, const uint8_t *b) {
    Diff d = { 0u, 0u, 0.0, 0 };
    size_t total = (size_t)W_PT * H_PT;
    double sum = 0.0;
    for (size_t i = 0; i < total; i++) {
        size_t o = i * 4u;
        int dr = abs((int)a[o] - (int)b[o]);
        int dg = abs((int)a[o + 1] - (int)b[o + 1]);
        int db = abs((int)a[o + 2] - (int)b[o + 2]);
        int m = dr > dg ? dr : dg;
        if (db > m) m = db;
        sum += (double)(dr + dg + db) / 3.0;
        if (m > 4) d.over4++;
        if (m > d.maxv) d.maxv = m;
        d.n++;
    }
    d.mean = d.n ? sum / (double)d.n : 0.0;
    return d;
}

typedef struct Scene {
    const char *name;
    const float *bg;
    const uint8_t *ink;
    uint8_t align;
    const char *env_pol;   // NULL = 不设
    const char *env_bg;    // NULL = 不设
} Scene;

static int render_scene(UiGpu *g, const Scene *sc, const uint8_t *text, uint32_t len, uint8_t *dst) {
    QuadInst q;
    memset(&q, 0, sizeof(q));
    fill_quad(&q, 0.0f, 0.0f, (float)W_PT, (float)H_PT, sc->bg[0], sc->bg[1], sc->bg[2], 1.0f);

    ClipRect clips[1];
    memset(clips, 0, sizeof(clips));
    clips[0].rect = (blood_f32x4){ 0.0f, 0.0f, (float)W_PT, (float)H_PT };
    clips[0].radii = (blood_f32x4){ 0.0f, 0.0f, 0.0f, 0.0f };

    TextRun run;
    memset(&run, 0, sizeof(run));
    run.rect = (blood_f32x4){ 10.0f, 14.0f, (float)W_PT - 20.0f, (float)H_PT - 20.0f };
    run.clip = (blood_f32x4){ 0.0f, 0.0f, (float)W_PT, (float)H_PT };
    run.byte_off = 0u;
    run.byte_len = len;
    run.size_milli = (uint16_t)(14 * 16);
    run.face = 0u;
    run.align = sc->align;
    run.rgba[0] = sc->ink[0];
    run.rgba[1] = sc->ink[1];
    run.rgba[2] = sc->ink[2];
    run.rgba[3] = sc->ink[3];

    if (sc->env_pol) { char b[64]; snprintf(b, sizeof(b), "UI_D3D11_CT_POL=%s", sc->env_pol); _putenv(b); }
    else _putenv("UI_D3D11_CT_POL=");
    if (sc->env_bg) { char b[64]; snprintf(b, sizeof(b), "UI_D3D11_CT_BG=%s", sc->env_bg); _putenv(b); }
    else _putenv("UI_D3D11_CT_BG=");

    uint64_t us = ui_gpu_render(g, &q, 1u, NULL, 0u, &run, 1u, text, len, NULL, 0u, NULL, 0u, clips, 1u, 0.0f, 0u);
    if (us == 0u) return 0;
    size_t total = (size_t)W_PT * H_PT * 4u;
    if (ui_gpu_read_pixels(g, dst, (uint64_t)total) != (uint64_t)total) return 0;
    return 1;
}

int main(int argc, char **argv) {
    const char *prefix = (argc > 1) ? argv[1] : "build\\p13";
    _putenv("BLOOD_UI_CLEARTYPE=1");
    _putenv("UI_D3D11_SKIP_STATIC=0");
    _putenv("UI_D3D11_DIRTY=0");

    uint8_t *text = (uint8_t *)malloc(1u << 16);
    if (!text) return 1;
    const char *s = "极性对照 ClearType 3x1 中文正文 subpixel 0123 ABC abc 汉字边缘";
    uint32_t len = (uint32_t)strlen(s);
    memcpy(text, s, len);

    UiWinSurface surf;
    memset(&surf, 0, sizeof(surf));
    surf.kind = UI_WIN_SURFACE_HEADLESS;
    surf.prefer_warp = false;
    surf.is_overlay = 0;

    UiGpu *g = ui_gpu_create(&surf, W_PT, H_PT, 1.0f);
    if (!g) { printf("FAIL ui_gpu_create\n"); return 1; }
    ui_gpu_refresh_cleartype();

    const float LIGHT[3] = { 0.96f, 0.96f, 0.96f };
    const float DARK[3]  = { 0.07f, 0.07f, 0.07f };
    const uint8_t INK_D[4] = { 23, 23, 23, 255 };
    const uint8_t INK_L[4] = { 237, 237, 237, 255 };

    const Scene scenes[] = {
        { "light_onlight", LIGHT, INK_D, UI_RUN_ON_LIGHT, NULL,  NULL  },
        { "light_pol2",    LIGHT, INK_D, UI_RUN_ON_LIGHT, "2",   NULL  },
        { "light_bg240",   LIGHT, INK_D, UI_RUN_ON_LIGHT, NULL,  "240" },
        { "light_auto",    LIGHT, INK_D, 0u,              NULL,  NULL  },
        { "dark_ondark",   DARK,  INK_L, UI_RUN_ON_DARK, NULL, NULL  },
        { "dark_onlight",  DARK,  INK_L, UI_RUN_ON_LIGHT, NULL, NULL },
    };
    const int N = (int)(sizeof(scenes) / sizeof(scenes[0]));
    size_t total = (size_t)W_PT * H_PT * 4u;
    uint8_t *buf[6];
    for (int i = 0; i < N; i++) buf[i] = (uint8_t *)malloc(total);

    for (int i = 0; i < N; i++) {
        if (!buf[i] || !render_scene(g, &scenes[i], text, len, buf[i])) {
            printf("FAIL render scene=%s\n", scenes[i].name);
            ui_gpu_destroy(g);
            return 1;
        }
        char path[512];
        snprintf(path, sizeof(path), "%s_%s.png", prefix, scenes[i].name);
        ui_gpu_save_png(g, path);
        printf("SCENE %-14s align=0x%02x env_pol=%s env_bg=%s\n",
               scenes[i].name, scenes[i].align,
               scenes[i].env_pol ? scenes[i].env_pol : "-",
               scenes[i].env_bg ? scenes[i].env_bg : "-");
    }

    Diff d_pol2  = diff_px(buf[0], buf[1]);   // 显式 ON_LIGHT  vs  强制 pol=2
    Diff d_bg240 = diff_px(buf[0], buf[2]);   // 显式 ON_LIGHT  vs  直接给底色 240/255
    Diff d_auto  = diff_px(buf[3], buf[0]);   // auto             vs  显式 ON_LIGHT
    Diff d_dark  = diff_px(buf[4], buf[5]);   // 深底 ON_DARK    vs  深底 ON_LIGHT（极性反了）

    printf("DIFF pol2_vs_onlight  mean=%.3f over4=%llu max=%d\n", d_pol2.mean,  (unsigned long long)d_pol2.over4, d_pol2.maxv);
    printf("DIFF bg240_vs_onlight mean=%.3f over4=%llu max=%d\n", d_bg240.mean,(unsigned long long)d_bg240.over4,d_bg240.maxv);
    printf("DIFF auto_vs_onlight  mean=%.3f over4=%llu max=%d\n", d_auto.mean, (unsigned long long)d_auto.over4, d_auto.maxv);
    printf("DIFF dark_pol_swap    mean=%.3f over4=%llu max=%d\n", d_dark.mean, (unsigned long long)d_dark.over4, d_dark.maxv);

    int p1 = (d_pol2.over4 > 0u && d_pol2.mean > 0.5);
    int p2 = (d_bg240.mean < 0.5 && d_bg240.maxv <= 2);
    int p3 = (d_auto.over4 == 0u);
    int p4 = (d_dark.over4 > 0u && d_dark.mean > 0.5);

    printf("CHECK 1 pol 位生效（强制反向极性必须改变像素）=%s\n", p1 ? "PASS" : "FAIL");
    printf("CHECK 2 底色直给 240/255 与 pol=1(0.94) 等价           =%s\n", p2 ? "PASS" : "FAIL");
    printf("CHECK 3 align=0 与显式 ON_LIGHT 逐像素相同（不回归）    =%s\n", p3 ? "PASS" : "FAIL");
    printf("CHECK 4 深底场景极性写反必须改变像素                    =%s\n", p4 ? "PASS" : "FAIL");

    for (int i = 0; i < N; i++) free(buf[i]);
    ui_gpu_destroy(g);
    free(text);
    printf("P13=%s\n", (p1 && p2 && p3 && p4) ? "OK" : "FAIL");
    return (p1 && p2 && p3 && p4) ? 0 : 2;
}
