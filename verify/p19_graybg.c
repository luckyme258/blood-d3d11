// verify/p19_graybg.c -- 灰度（非 ClearType）路径的底色 / 极性（docs/30 §6 第 2 条）
//
// 事实先摆清（读 dev 树 text_win.c:2029）：这一版上游**已经**把 run 的 align 写进
// clip_ix bit30..31（`em.clip_ix = clip_ix | (pol << 30);`），所以灰度路径的**极性**
// 本来就有效（glyph_fs 读 clip_ix>>30）。docs/30 §6 第 4 条「上游不写这两位」是
// 对更早版本的说法，本轮实测订正。
//
// 真正缺的是**底色**：clip_ix 没有位置放衬底亮度，glyph_fs 只能写死 0.94/0.06。
// 本探针的重点判据 G2/G5 就是这条：
//   改前 —— glyph_fs 不读 draw_pad，UI_D3D11_CT_BG 对灰度路径完全无效；
//   改后 —— 后端在灰度段按 run 极性切段并把 pad（pol bit25..26 + bg bit17..24）传下去，
//           glyph_fs 先读 pad、pad 为 0 才回落 clip_ix>>30 与常量。
//
// 判据（每个都能单独失败）：
//   G1 极性生效（回归）：亮底上写反极性必须改变像素
//   G2 底色直给生效：UI_D3D11_CT_BG=32（0.125）必须显著偏离 pol=1 的常量 0.94
//   G3 混排灰度帧两半 == 各自单极性真值，逐字节
//   G4 判据不空转：同位置退 auto 必须与显式极性有可见差异
//   G5 底色单调：|bg32−真值| > |bg128−真值| > |bg240−真值| ≈ 0
//
// Build: zig cc -target x86_64-windows-gnu -O2 -I <pkg>/ui -I <pkg>/ui/win -I src
//          -o build/p19_graybg.exe verify/p19_graybg.c build/p9_backend.c build/text_win_ct.o
//          -ld3d11 -ldxgi -ldwrite -lgdi32 -luser32 -lole32 -luuid
// Run:  build\p19_graybg.exe build\p19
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
    const char *env_bg;     // NULL = 不设 UI_D3D11_CT_BG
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

    if (sc->env_bg) {
        char b[64];
        snprintf(b, sizeof(b), "UI_D3D11_CT_BG=%s", sc->env_bg);
        _putenv(b);
    } else {
        _putenv("UI_D3D11_CT_BG=");
    }

    uint64_t us = ui_gpu_render(g, q, nq, NULL, 0u, runs, (uint32_t)sc->n_runs, text, len,
                                NULL, 0u, NULL, 0u, clips, 1u, 0.0f, 0u);
    if (us == 0u) return 0;
    size_t total = (size_t)W_PT * H_PT * 4u;
    if (ui_gpu_read_pixels(g, dst, (uint64_t)total) != (uint64_t)total) return 0;
    return 1;
}

#define N_SCENE 9

int main(int argc, char **argv) {
    const char *prefix = (argc > 1) ? argv[1] : "build\\p19";
    _putenv("BLOOD_UI_CLEARTYPE=0");     // 关键：整帧走灰度路径
    _putenv("UI_D3D11_SKIP_STATIC=0");
    _putenv("UI_D3D11_DIRTY=0");
    _putenv("UI_D3D11_CT_POL=");          // 不许强制：强制会压掉逐段极性

    uint8_t *text = (uint8_t *)malloc(1u << 16);
    if (!text) return 1;
    const char *s = "灰度路径 GrayPath 底色衬底 0123 ABC abc 中文边缘对比";
    uint32_t len = (uint32_t)strlen(s);
    memcpy(text, s, len);

    UiWinSurface surf;
    memset(&surf, 0, sizeof(surf));
    surf.kind = UI_WIN_SURFACE_HEADLESS;

    UiGpu *g = ui_gpu_create(&surf, W_PT, H_PT, 1.0f);
    if (!g) { printf("FAIL ui_gpu_create\n"); return 1; }
    ui_gpu_refresh_cleartype();

    const float LIGHT[3] = { 0.96f, 0.96f, 0.96f };
    const float DARK[3]  = { 0.07f, 0.07f, 0.07f };
    const uint8_t INK_MID[4] = { 128, 128, 128, 255 };

    Scene sc[N_SCENE];
    memset(sc, 0, sizeof(sc));

    // 0: 混排（左亮底 on-light / 右暗底 on-dark）
    sc[0].name = "mixed"; sc[0].split = true;
    memcpy(sc[0].bg[0], LIGHT, sizeof(LIGHT)); memcpy(sc[0].bg[1], DARK, sizeof(DARK));
    sc[0].n_runs = 2; sc[0].rx[0] = LX0; sc[0].rx[1] = RX0;
    sc[0].align[0] = UI_RUN_ON_LIGHT; sc[0].align[1] = UI_RUN_ON_DARK;

    // 1: 左半真值（整幅亮底、单 run 在 LX0、显式 on-light）
    sc[1].name = "truth_left"; sc[1].split = false;
    memcpy(sc[1].bg[0], LIGHT, sizeof(LIGHT)); sc[1].n_runs = 1; sc[1].rx[0] = LX0;
    sc[1].align[0] = UI_RUN_ON_LIGHT;

    // 2: 右半真值（整幅暗底、单 run 在 RX0、显式 on-dark）
    sc[2].name = "truth_right"; sc[2].split = false;
    memcpy(sc[2].bg[0], DARK, sizeof(DARK)); sc[2].n_runs = 1; sc[2].rx[0] = RX0;
    sc[2].align[0] = UI_RUN_ON_DARK;

    // 3: 左半 auto（同位置、align=0）
    sc[3].name = "auto_left"; sc[3].split = false;
    memcpy(sc[3].bg[0], LIGHT, sizeof(LIGHT)); sc[3].n_runs = 1; sc[3].rx[0] = LX0;
    sc[3].align[0] = 0u;

    // 4: 右半 auto
    sc[4].name = "auto_right"; sc[4].split = false;
    memcpy(sc[4].bg[0], DARK, sizeof(DARK)); sc[4].n_runs = 1; sc[4].rx[0] = RX0;
    sc[4].align[0] = 0u;

    // 5: 亮底上写反极性（on-dark）
    sc[5].name = "swap_left"; sc[5].split = false;
    memcpy(sc[5].bg[0], LIGHT, sizeof(LIGHT)); sc[5].n_runs = 1; sc[5].rx[0] = LX0;
    sc[5].align[0] = UI_RUN_ON_DARK;

    // 6/7/8: 底色直给 32 / 128 / 240。极性统一给 on-light（pol=1 常量 0.94），
    // 这样唯一的变量就是 bg —— 32 与 0.94 差得足够远，改前/改后必须分得开。
    sc[6].name = "bg32_left"; sc[6].split = false;
    memcpy(sc[6].bg[0], LIGHT, sizeof(LIGHT)); sc[6].n_runs = 1; sc[6].rx[0] = LX0;
    sc[6].align[0] = UI_RUN_ON_LIGHT; sc[6].env_bg = "32";

    sc[7].name = "bg128_left"; sc[7].split = false;
    memcpy(sc[7].bg[0], LIGHT, sizeof(LIGHT)); sc[7].n_runs = 1; sc[7].rx[0] = LX0;
    sc[7].align[0] = UI_RUN_ON_LIGHT; sc[7].env_bg = "128";

    sc[8].name = "bg240_left"; sc[8].split = false;
    memcpy(sc[8].bg[0], LIGHT, sizeof(LIGHT)); sc[8].n_runs = 1; sc[8].rx[0] = LX0;
    sc[8].align[0] = UI_RUN_ON_LIGHT; sc[8].env_bg = "240";

    size_t total = (size_t)W_PT * H_PT * 4u;
    uint8_t *buf[N_SCENE];
    for (int i = 0; i < N_SCENE; i++) buf[i] = (uint8_t *)malloc(total);
    if (!buf[0]) { printf("FAIL malloc\n"); ui_gpu_destroy(g); return 1; }

    for (int i = 0; i < N_SCENE; i++) {
        if (!render_scene(g, &sc[i], text, len, INK_MID, buf[i])) {
            printf("FAIL render scene=%s\n", sc[i].name);
            ui_gpu_destroy(g);
            return 1;
        }
        char path[512];
        snprintf(path, sizeof(path), "%s_%s.png", prefix, sc[i].name);
        ui_gpu_save_png(g, path);
        printf("SCENE %-12s runs=%d align0=0x%02x env_bg=%s\n",
               sc[i].name, sc[i].n_runs, sc[i].align[0], sc[i].env_bg ? sc[i].env_bg : "-");
    }

    Diff g1  = diff_region(buf[5], buf[1], LX0_I, RY0_I, LX0_O, RY0_O);  // 反极性 vs 正极性
    Diff g2  = diff_region(buf[6], buf[1], LX0_I, RY0_I, LX0_O, RY0_O);  // bg128 vs pol=1 常量
    Diff g3l = diff_region(buf[0], buf[1], LX0_I, RY0_I, LX0_O, RY0_O);  // 混排左半 vs 真值
    Diff g3r = diff_region(buf[0], buf[2], RX0_I, RY0_I, RX0_O, RY0_O);  // 混排右半 vs 真值
    Diff g4l = diff_region(buf[0], buf[3], LX0_I, RY0_I, LX0_O, RY0_O);  // 混排左半 vs auto
    Diff g4r = diff_region(buf[0], buf[4], RX0_I, RY0_I, RX0_O, RY0_O);  // 混排右半 vs auto
    Diff b128 = diff_region(buf[7], buf[1], LX0_I, RY0_I, LX0_O, RY0_O); // bg128 vs 真值
    Diff b240 = diff_region(buf[8], buf[1], LX0_I, RY0_I, LX0_O, RY0_O); // bg240 vs 真值

    printf("DIFF swap_vs_light   mean=%.4f over4=%llu max=%d\n", g1.mean, (unsigned long long)g1.over4, g1.maxv);
    printf("DIFF bg32_vs_light   mean=%.4f over4=%llu max=%d\n", g2.mean, (unsigned long long)g2.over4, g2.maxv);
    printf("DIFF bg128_vs_light  mean=%.4f over4=%llu max=%d\n", b128.mean, (unsigned long long)b128.over4, b128.maxv);
    printf("DIFF bg240_vs_light  mean=%.4f over4=%llu max=%d\n", b240.mean, (unsigned long long)b240.over4, b240.maxv);
    printf("DIFF mixed_vs_truthL mean=%.4f over4=%llu max=%d\n", g3l.mean, (unsigned long long)g3l.over4, g3l.maxv);
    printf("DIFF mixed_vs_truthR mean=%.4f over4=%llu max=%d\n", g3r.mean, (unsigned long long)g3r.over4, g3r.maxv);
    printf("DIFF mixed_vs_autoL  mean=%.4f over4=%llu max=%d\n", g4l.mean, (unsigned long long)g4l.over4, g4l.maxv);
    printf("DIFF mixed_vs_autoR  mean=%.4f over4=%llu max=%d\n", g4r.mean, (unsigned long long)g4r.over4, g4r.maxv);

    int p1 = (g1.over4 > 0u && g1.mean > 0.2);
    int p2 = (g2.over4 > 0u && g2.mean > 1.0);
    int p3 = (g3l.over4 == 0u && g3l.maxv <= 1 && g3r.over4 == 0u && g3r.maxv <= 1);
    int p4 = (g4l.over4 > 0u && g4r.over4 > 0u);
    int p5 = (g2.mean > b128.mean && b128.mean > b240.mean && b240.mean < 0.5);

    printf("CHECK G1 极性生效（亮底写反极性必须改像素）            =%s\n", p1 ? "PASS" : "FAIL");
    printf("CHECK G2 底色直给生效（bg32 必须显著偏离 pol=1 常量）  =%s\n", p2 ? "PASS" : "FAIL");
    printf("CHECK G3 混排灰度帧两半 == 各自单极性真值（逐字节）     =%s\n", p3 ? "PASS" : "FAIL");
    printf("CHECK G4 判据不空转（退 auto 与显式极性有差异）         =%s\n", p4 ? "PASS" : "FAIL");
    printf("CHECK G5 底色单调（32 > 128 > 240≈0）                   =%s\n", p5 ? "PASS" : "FAIL");

    for (int i = 0; i < N_SCENE; i++) free(buf[i]);
    ui_gpu_destroy(g);
    free(text);
    int ok = p1 && p2 && p3 && p4 && p5;
    printf("P19=%s\n", ok ? "OK" : "FAIL");
    return ok ? 0 : 2;
}
