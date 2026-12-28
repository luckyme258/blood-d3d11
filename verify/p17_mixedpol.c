// verify/p17_mixedpol.c -- 同屏 run 级极性分段（docs/30 §6 第 1 条）
//
// 一帧里既有 on-light 又有 on-dark 的 run 时，旧逻辑把整帧 pad_pol 设 0（退 auto），
// 两半共用一套底色假设；新逻辑按 run 的 align 逐段给 pad。
//
// 判据（每个都能单独失败）：
//   C1 混排帧左半 == "单 run、显式 ON_LIGHT、同一位置" 的真值（逐字节）
//   C2 混排帧右半 == "单 run、显式 ON_DARK、同一位置"  的真值（逐字节）
//   C3 混排帧左半 != "单 run、align=0、同一位置"（确认退 auto 真的有可见差异，否则本判据空转）
//   C4 混排帧右半 != "单 run、align=0、同一位置"
//
// 墨色取中性灰 128：近黑/近白墨在 auto 下几乎总判对，只有中间调能把 pol 的差别逼出来。
//
// Build: zig cc -target x86_64-windows-gnu -O2 -I <pkg>/ui -I <pkg>/ui/win -I src
//          -o build/p17_mixedpol.exe verify/p17_mixedpol.c build/p9_backend.c build/text_win_ct.o
//          -ld3d11 -ldxgi -ldwrite -lgdi32 -luser32 -lole32 -luuid
// Run:  build\p17_mixedpol.exe build\p17
#include <windows.h>
#include "ui_win.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W_PT 640u
#define H_PT 120u

#define LX0 8.0f
#define RX0 326.0f
#define RY0 12.0f
#define RW  306.0f
#define RH  64.0f

// 比较窗口（pt == px，scale = 1）：左半、右半各取 run 矩形外扩 2 pt
#define LX0_I 6
#define LX0_O 316
#define RX0_I 324
#define RX0_O 634
#define RY0_I 10
#define RY0_O 78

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

typedef struct { uint64_t n, over4; double mean; int maxv; } Diff;

static Diff diff_region(const uint8_t *a, const uint8_t *b, int x0, int y0, int x1, int y1) {
    Diff d = { 0u, 0u, 0.0, 0 };
    double sum = 0.0;
    for (int y = y0; y < y1; y++) {
        for (int x = x0; x < x1; x++) {
            size_t o = ((size_t)y * W_PT + (size_t)x) * 4u;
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
    }
    d.mean = d.n ? sum / (double)d.n : 0.0;
    return d;
}

typedef struct {
    const char *name;
    bool     split;         // true = 左半用 bg[0]、右半用 bg[1]；false = 整幅用 bg[0]
    float    bg[2][3];
    int      n_runs;        // 1 或 2
    float    rx[2];         // 每个 run 的 x 起点（宽的用 RW）
    uint8_t  align[2];
} Scene;

static int render_scene(UiGpu *g, const Scene *sc, const uint8_t *text, uint32_t len,
                        const uint8_t ink[4], uint8_t *dst) {
    QuadInst q[2];
    memset(q, 0, sizeof(q));
    uint32_t nq;
    if (sc->split) {
        fill_quad(&q[0], 0.0f, 0.0f, (float)(W_PT / 2u), (float)H_PT,
                  sc->bg[0][0], sc->bg[0][1], sc->bg[0][2], 1.0f);
        fill_quad(&q[1], (float)(W_PT / 2u), 0.0f, (float)(W_PT / 2u), (float)H_PT,
                  sc->bg[1][0], sc->bg[1][1], sc->bg[1][2], 1.0f);
        nq = 2u;
    } else {
        fill_quad(&q[0], 0.0f, 0.0f, (float)W_PT, (float)H_PT,
                  sc->bg[0][0], sc->bg[0][1], sc->bg[0][2], 1.0f);
        nq = 1u;
    }

    ClipRect clips[1];
    memset(clips, 0, sizeof(clips));
    clips[0].rect = (blood_f32x4){ 0.0f, 0.0f, (float)W_PT, (float)H_PT };
    clips[0].radii = (blood_f32x4){ 0.0f, 0.0f, 0.0f, 0.0f };

    TextRun runs[2];
    memset(runs, 0, sizeof(runs));
    for (int i = 0; i < sc->n_runs; i++) {
        runs[i].rect = (blood_f32x4){ sc->rx[i], RY0, RW, RH };
        runs[i].clip = (blood_f32x4){ 0.0f, 0.0f, (float)W_PT, (float)H_PT };
        runs[i].byte_off = 0u;
        runs[i].byte_len = len;
        runs[i].size_milli = (uint16_t)(14 * 16);
        runs[i].face = 0u;
        runs[i].align = sc->align[i];
        runs[i].rgba[0] = ink[0];
        runs[i].rgba[1] = ink[1];
        runs[i].rgba[2] = ink[2];
        runs[i].rgba[3] = ink[3];
    }

    uint64_t us = ui_gpu_render(g, q, nq, NULL, 0u, runs, (uint32_t)sc->n_runs, text, len,
                                NULL, 0u, NULL, 0u, clips, 1u, 0.0f, 0u);
    if (us == 0u) return 0;
    size_t total = (size_t)W_PT * H_PT * 4u;
    if (ui_gpu_read_pixels(g, dst, (uint64_t)total) != (uint64_t)total) return 0;
    return 1;
}

int main(int argc, char **argv) {
    const char *prefix = (argc > 1) ? argv[1] : "build\\p17";
    _putenv("BLOOD_UI_CLEARTYPE=1");
    _putenv("UI_D3D11_SKIP_STATIC=0");
    _putenv("UI_D3D11_DIRTY=0");
    _putenv("UI_D3D11_CT_POL=");   // 不许强制：强制会压掉 run 级极性
    _putenv("UI_D3D11_CT_BG=");

    uint8_t *text = (uint8_t *)malloc(1u << 16);
    if (!text) return 1;
    const char *s = "混排极性 RunLevel ClearType 3x1 subpixel 中文正文 0123 ABC abc 边缘对比";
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
    const uint8_t INK_MID[4] = { 128, 128, 128, 255 };

    Scene sc[5];
    memset(sc, 0, sizeof(sc));

    // 0: 混排（左亮底 on-light / 右暗底 on-dark）
    sc[0].name = "mixed";
    sc[0].split = true;
    memcpy(sc[0].bg[0], LIGHT, sizeof(LIGHT));
    memcpy(sc[0].bg[1], DARK, sizeof(DARK));
    sc[0].n_runs = 2;
    sc[0].rx[0] = LX0; sc[0].rx[1] = RX0;
    sc[0].align[0] = UI_RUN_ON_LIGHT; sc[0].align[1] = UI_RUN_ON_DARK;

    // 1: 左半真值（整幅亮底、单 run 在 LX0、显式 on-light）
    sc[1].name = "truth_left";
    sc[1].split = false;
    memcpy(sc[1].bg[0], LIGHT, sizeof(LIGHT));
    sc[1].n_runs = 1;
    sc[1].rx[0] = LX0;
    sc[1].align[0] = UI_RUN_ON_LIGHT;

    // 2: 右半真值（整幅暗底、单 run 在 RX0、显式 on-dark）
    sc[2].name = "truth_right";
    sc[2].split = false;
    memcpy(sc[2].bg[0], DARK, sizeof(DARK));
    sc[2].n_runs = 1;
    sc[2].rx[0] = RX0;
    sc[2].align[0] = UI_RUN_ON_DARK;

    // 3: 左半 auto（整幅亮底、同位置、align=0）
    sc[3].name = "auto_left";
    sc[3].split = false;
    memcpy(sc[3].bg[0], LIGHT, sizeof(LIGHT));
    sc[3].n_runs = 1;
    sc[3].rx[0] = LX0;
    sc[3].align[0] = 0u;

    // 4: 右半 auto（整幅暗底、同位置、align=0）
    sc[4].name = "auto_right";
    sc[4].split = false;
    memcpy(sc[4].bg[0], DARK, sizeof(DARK));
    sc[4].n_runs = 1;
    sc[4].rx[0] = RX0;
    sc[4].align[0] = 0u;

    const int N = 5;
    size_t total = (size_t)W_PT * H_PT * 4u;
    uint8_t *buf[5];
    for (int i = 0; i < N; i++) buf[i] = (uint8_t *)malloc(total);
    if (!buf[0]) { printf("FAIL malloc\n"); ui_gpu_destroy(g); return 1; }

    for (int i = 0; i < N; i++) {
        if (!render_scene(g, &sc[i], text, len, INK_MID, buf[i])) {
            printf("FAIL render scene=%s\n", sc[i].name);
            ui_gpu_destroy(g);
            return 1;
        }
        char path[512];
        snprintf(path, sizeof(path), "%s_%s.png", prefix, sc[i].name);
        ui_gpu_save_png(g, path);
        printf("SCENE %-12s runs=%d align=[0x%02x%s]\n", sc[i].name, sc[i].n_runs, sc[i].align[0],
               sc[i].n_runs > 1 ? ", 0x20" : "");
    }

    Diff c1 = diff_region(buf[0], buf[1], LX0_I, RY0_I, LX0_O, RY0_O);   // 混排左半 vs 真值左半
    Diff c2 = diff_region(buf[0], buf[2], RX0_I, RY0_I, RX0_O, RY0_O);   // 混排右半 vs 真值右半
    Diff c3 = diff_region(buf[0], buf[3], LX0_I, RY0_I, LX0_O, RY0_O);   // 混排左半 vs 左半 auto
    Diff c4 = diff_region(buf[0], buf[4], RX0_I, RY0_I, RX0_O, RY0_O);   // 混排右半 vs 右半 auto

    printf("DIFF mixed_vs_truth_left   mean=%.4f over4=%llu max=%d\n", c1.mean, (unsigned long long)c1.over4, c1.maxv);
    printf("DIFF mixed_vs_truth_right  mean=%.4f over4=%llu max=%d\n", c2.mean, (unsigned long long)c2.over4, c2.maxv);
    printf("DIFF mixed_vs_auto_left    mean=%.4f over4=%llu max=%d\n", c3.mean, (unsigned long long)c3.over4, c3.maxv);
    printf("DIFF mixed_vs_auto_right   mean=%.4f over4=%llu max=%d\n", c4.mean, (unsigned long long)c4.over4, c4.maxv);

    // C1/C2：与显式真值必须逐字节相同（容 1 级量化）
    int p1 = (c1.over4 == 0u && c1.maxv <= 1);
    int p2 = (c2.over4 == 0u && c2.maxv <= 1);
    // C3/C4：auto 必须真的不一样，否则这两条判据没信息量（判为 FAIL，提示换墨色）
    int p3 = (c3.over4 > 0u && c3.mean > 0.2);
    int p4 = (c4.over4 > 0u && c4.mean > 0.2);

    printf("CHECK 1 混排左半 == 显式 on-light 真值（逐字节）     =%s\n", p1 ? "PASS" : "FAIL");
    printf("CHECK 2 混排右半 == 显式 on-dark  真值（逐字节）     =%s\n", p2 ? "PASS" : "FAIL");
    printf("CHECK 3 左半退 auto 确有可见差异（判据不空转）        =%s\n", p3 ? "PASS" : "FAIL");
    printf("CHECK 4 右半退 auto 确有可见差异（判据不空转）        =%s\n", p4 ? "PASS" : "FAIL");

    for (int i = 0; i < N; i++) free(buf[i]);
    ui_gpu_destroy(g);
    free(text);
    int ok = p1 && p2 && p3 && p4;
    printf("P17=%s\n", ok ? "OK" : "FAIL");
    return ok ? 0 : 2;
}
