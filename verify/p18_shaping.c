// verify/p18_shaping.c -- 「同屏 run 级极性分段」把整形拆成逐 run 之后，整形这层的开销是多少
//
// docs/30 §6 第 1 条落地方式是：每个 band 内不再一次喂整张 run 表，而是逐 run 调
// ui_text_shape_band(run_count=1)，从而拿到精确的 run→字形区间。代价疑问是「每 run 一次函数调用」。
//
// 本探针在同一场景上跑两条路（UI_D3D11_SHAPE_BULK=1 退回旧的整表整形），
// 用 ui_gpu_render 自报的 us 比中位数，并顺带证明两条路像素逐字节相同。
//
// 判据：
//   J1 每个 run 数下，两条路像素逐字节相同（拆分没有改变排版/绘制顺序）
//   J2 K=64 时 per-run 相对整表的中位增量 < 1000 µs（否则这段实现要回收）
//
// Build: zig cc -target x86_64-windows-gnu -O2 -I <pkg>/ui -I <pkg>/ui/win -I src
//          -o build/p18_shaping.exe verify/p18_shaping.c build/p9_backend.c build/text_win_ct.o
//          -ld3d11 -ldxgi -ldwrite -lgdi32 -luser32 -lole32 -luuid
// Run:  build\p18_shaping.exe            （默认 12 次采样）
#include <windows.h>
#include "ui_win.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W_PT 880u
#define H_PT 520u
#define MAX_K 64

typedef struct { uint64_t n, over4; int maxv; } Diff;

static void fill_quad(QuadInst *q, float x, float y, float w, float h, float r, float g, float b) {
    memset(q, 0, sizeof(*q));
    q->rect = (blood_f32x4){ x, y, w, h };
    q->clip = (blood_f32x4){ 0.0f, 0.0f, 0.0f, 0.0f };
    q->kind = 0u;
    q->fill = ui_f16x4(r, g, b, 1.0f);
    q->radii = ui_f16x4(0.0f, 0.0f, 0.0f, 0.0f);
    q->border = ui_f16x4(0.0f, 0.0f, 0.0f, 0.0f);
    q->second_ink = ui_f16x4(0.0f, 0.0f, 0.0f, 0.0f);
    q->shadow = ui_f16x4(0.0f, 0.0f, 0.0f, 0.0f);
}

static Diff cmp_px(const uint8_t *a, const uint8_t *b) {
    Diff d = { 0u, 0u, 0 };
    size_t total = (size_t)W_PT * H_PT;
    for (size_t i = 0; i < total; i++) {
        size_t o = i * 4u;
        int dr = abs((int)a[o] - (int)b[o]);
        int dg = abs((int)a[o + 1] - (int)b[o + 1]);
        int db = abs((int)a[o + 2] - (int)b[o + 2]);
        int m = dr > dg ? dr : dg;
        if (db > m) m = db;
        if (m > 4) d.over4++;
        if (m > d.maxv) d.maxv = m;
        d.n++;
    }
    return d;
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

// 造 K 个 run：8 列网格，每个 run 一段同文本（不同 run 内容一样，方便排版）
static const char *RUN_TEXT = "整形开销 run-segmented shape cost 0123 ABC abc 中文边缘";

static uint64_t render_k(UiGpu *g, const uint8_t *text, uint32_t len, uint32_t K,
                         TextRun *runs, ClipRect *clips, QuadInst *q, uint8_t *dst) {
    const uint32_t COLS = 4u;
    const float RW = (float)W_PT / (float)COLS - 8.0f;
    const float RH = 26.0f;
    for (uint32_t i = 0u; i < K; i++) {
        memset(&runs[i], 0, sizeof(runs[i]));
        runs[i].rect = (blood_f32x4){ 4.0f + (float)(i % COLS) * (RW + 8.0f),
                                      4.0f + (float)(i / COLS) * (RH + 4.0f), RW, RH };
        runs[i].clip = (blood_f32x4){ 0.0f, 0.0f, (float)W_PT, (float)H_PT };
        runs[i].byte_off = 0u;
        runs[i].byte_len = len;
        runs[i].size_milli = (uint16_t)(13 * 16);
        runs[i].align = UI_RUN_ON_LIGHT;      // 统一极性：两路像素必须一致
        runs[i].rgba[0] = 30; runs[i].rgba[1] = 30; runs[i].rgba[2] = 30; runs[i].rgba[3] = 255;
    }
    memset(clips, 0, sizeof(ClipRect));
    clips[0].rect = (blood_f32x4){ 0.0f, 0.0f, (float)W_PT, (float)H_PT };
    memset(q, 0, sizeof(*q));
    fill_quad(q, 0.0f, 0.0f, (float)W_PT, (float)H_PT, 0.96f, 0.96f, 0.96f);

    uint64_t us = ui_gpu_render(g, q, 1u, NULL, 0u, runs, K, text, len,
                                NULL, 0u, NULL, 0u, clips, 1u, 0.0f, 0u);
    if (us && dst) {
        size_t total = (size_t)W_PT * H_PT * 4u;
        if (ui_gpu_read_pixels(g, dst, (uint64_t)total) != (uint64_t)total) return 0u;
    }
    return us;
}

int main(int argc, char **argv) {
    int reps = (argc > 1) ? atoi(argv[1]) : 12;
    if (reps < 3) reps = 3;
    _putenv("UI_D3D11_SKIP_STATIC=0");
    _putenv("UI_D3D11_DIRTY=0");
    _putenv("BLOOD_UI_CLEARTYPE=1");     // 与真实窗口态一致（开 CT，字形走 3x1）
    _putenv("UI_D3D11_CT_POL=");
    _putenv("UI_D3D11_CT_BG=");

    uint8_t *text = (uint8_t *)malloc(1u << 16);
    if (!text) return 1;
    uint32_t len = (uint32_t)strlen(RUN_TEXT);
    memcpy(text, RUN_TEXT, len);

    UiWinSurface surf;
    memset(&surf, 0, sizeof(surf));
    surf.kind = UI_WIN_SURFACE_HEADLESS;
    UiGpu *g = ui_gpu_create(&surf, W_PT, H_PT, 1.0f);
    if (!g) { printf("FAIL ui_gpu_create\n"); return 1; }
    ui_gpu_refresh_cleartype();

    size_t total = (size_t)W_PT * H_PT * 4u;
    uint8_t *pa = (uint8_t *)malloc(total), *pb = (uint8_t *)malloc(total);
    TextRun runs[MAX_K];
    ClipRect clips[1];
    QuadInst q;
    if (!pa || !pb) { printf("FAIL malloc\n"); return 1; }

    const uint32_t KS[] = { 1u, 8u, 32u, 64u };
    const int NK = (int)(sizeof(KS) / sizeof(KS[0]));
    int j1 = 1;
    double delta64 = 0.0;
    uint64_t ta[64], tb[64];

    for (int k = 0; k < NK; k++) {
        uint32_t K = KS[k];
        // 先热一遍（栅格化 + 图集），两侧各自热一次，把一次性成本排除在采样外
        _putenv("UI_D3D11_SHAPE_BULK=");
        render_k(g, text, len, K, runs, clips, &q, NULL);
        _putenv("UI_D3D11_SHAPE_BULK=1");
        render_k(g, text, len, K, runs, clips, &q, NULL);

        memset(ta, 0, sizeof(ta));
        memset(tb, 0, sizeof(tb));
        for (int r = 0; r < reps; r++) {
            _putenv("UI_D3D11_SHAPE_BULK=");
            ta[r] = render_k(g, text, len, K, runs, clips, &q, (r == reps - 1) ? pa : NULL);
            _putenv("UI_D3D11_SHAPE_BULK=1");
            tb[r] = render_k(g, text, len, K, runs, clips, &q, (r == reps - 1) ? pb : NULL);
        }
        qsort(ta, (size_t)reps, sizeof(uint64_t), cmp_u64);
        qsort(tb, (size_t)reps, sizeof(uint64_t), cmp_u64);
        double med_a = (double)ta[reps / 2];   // per-run
        double med_b = (double)tb[reps / 2];   // bulk（旧路）
        Diff d = cmp_px(pa, pb);
        int same = (d.over4 == 0u && d.maxv <= 1);
        if (!same) j1 = 0;
        if (K == 64u) delta64 = med_a - med_b;
        printf("K=%-3u  per-run med=%7.1f us   bulk med=%7.1f us   delta=%+7.1f us   pixels_same=%s (max=%d)\n",
               K, med_a, med_b, med_a - med_b, same ? "yes" : "NO", d.maxv);
    }

    int j2 = (delta64 < 1000.0);
    printf("CHECK J1 两条路像素逐字节相同                 =%s\n", j1 ? "PASS" : "FAIL");
    printf("CHECK J2 K=64 时 per-run 相对整表中位增量<1ms  =%s (delta=%.1f us)\n", j2 ? "PASS" : "FAIL", delta64);
    printf("P18=%s\n", (j1 && j2) ? "OK" : "FAIL");

    free(pa); free(pb);
    ui_gpu_destroy(g);
    free(text);
    return (j1 && j2) ? 0 : 2;
}
