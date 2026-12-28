// P1 判据矩阵：M1「帧间 diff + 静态帧跳过」（设计与判据见 docs/19 §5）。
//
// 场景与 bench_backend.c 完全一致：1366x768、1200 quad（40x30 网格），headless，
// 走完整后端代码路径。judge 之间的差异只有"入参改没改"和"跳过开关开没开"。
//
// 判据（每条独立失败，报 PASS/FAIL 并给数字）：
//   J1 静态 120 帧：第 1 帧之后全部返回 0（= 整帧跳过，没有 clear/draw/CopyResource/Present）
//   J2 跳过路径开销：被跳过那一帧的调用耗时 p50 < 50 µs（序列化 + memcmp 的全部成本）
//   J3 像素等价：跳过 120 帧后回读 == 关闭跳过连画 120 帧后回读，逐字节 diff = 0
//   J4 开关有效：UI_D3D11_SKIP_STATIC=0 时 120 帧全部真画（无一返回 0）
//   J5 改动即重绘：改 1 个 quad 的填充色 → 该帧返回 >0，且像素变化全部落在该 quad 内
//   J6 上载即失效：入参不变但上载了外部纹理 → 下一帧强制重绘（content_epoch 生效）
//
// Build:
//   zig cc -O2 -I src -I src\win -o build\p1_skip.exe ^
//       verify\p1_skip.c verify\text_stub.c src\win\d3d11_win.c -ld3d11 -ldxgi

#include "ui_win.h"

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define W 1366u
#define H 768u
#define COLS 40u
#define ROWS 30u
#define QUADS (COLS * ROWS)
#define STATIC_FRAMES 120

static int g_fail = 0;

static void judge(const char *id, int ok, const char *fmt, ...) {
    (void)fmt;
    printf("%s %s\n", ok ? "PASS" : "FAIL", id);
    if (!ok) g_fail++;
}

static void judgef(const char *id, int ok, const char *line) {
    printf("%s %s  %s\n", ok ? "PASS" : "FAIL", id, line ? line : "");
    if (!ok) g_fail++;
}

static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x < y) ? -1 : (x > y) ? 1 : 0;
}

static double now_ms(void) {
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}

static void build_quads(QuadInst *q) {
    float cw = (float)W / (float)COLS;
    float ch = (float)H / (float)ROWS;
    for (uint32_t y = 0u; y < ROWS; y++) {
        for (uint32_t x = 0u; x < COLS; x++) {
            QuadInst *p = &q[y * COLS + x];
            memset(p, 0, sizeof(*p));
            p->rect = (blood_f32x4){ (float)x * cw + 1.0f, (float)y * ch + 1.0f, cw - 2.0f, ch - 2.0f };
            p->kind = 0u;
            p->fill = ui_f16x4((float)(x % 2u), (float)(y % 2u), 0.5f, 1.0f);
        }
    }
}

// 一次完整入参的调用（除 quads 外全空，与 bench_backend 一致）
static uint64_t frame(UiGpu *g, const QuadInst *q) {
    return ui_gpu_render(g, q, QUADS, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, 0.0f, 0u);
}

int main(void)
{
    UiWinSurface surf;
    memset(&surf, 0, sizeof(surf));
    surf.kind = UI_WIN_SURFACE_HEADLESS;

    QuadInst *q = calloc(QUADS, sizeof(QuadInst));
    size_t total = (size_t)W * H * 4u;
    uint8_t *pix_skip = malloc(total);
    uint8_t *pix_full = malloc(total);
    uint8_t *pix_edit = malloc(total);
    double *cost = calloc(STATIC_FRAMES, sizeof(double));
    if (!q || !pix_skip || !pix_full || !pix_edit || !cost) {
        printf("FAIL alloc\n");
        return 1;
    }
    build_quads(q);

    // ---------------- 实例 A：跳过开启 ----------------
    _putenv_s("UI_D3D11_SKIP_STATIC", "1");
    UiGpu *ga = ui_gpu_create(&surf, W, H, 1.0f);
    if (!ga) { printf("FAIL ui_gpu_create(A)\n"); return 1; }

    // 预热 8 帧：让驱动/缓冲/图集就位，第 8 帧结束后快照已提交
    for (int i = 0; i < 8; i++) frame(ga, q);

    // J1 + J2：静态 120 帧
    int zero_frames = 0;
    for (int i = 0; i < STATIC_FRAMES; i++) {
        double t0 = now_ms();
        uint64_t r = frame(ga, q);
        double t1 = now_ms();
        cost[i] = (t1 - t0) * 1000.0;   // µs
        if (r == 0uLL) zero_frames++;
    }
    {
        double *s = calloc(STATIC_FRAMES, sizeof(double));
        memcpy(s, cost, (size_t)STATIC_FRAMES * sizeof(double));
        qsort(s, STATIC_FRAMES, sizeof(double), cmp_double);
        double p50 = s[STATIC_FRAMES / 2];
        double p95 = s[(int)(STATIC_FRAMES * 0.95)];
        char line[256];
        snprintf(line, sizeof(line), "zero-return frames=%d/%d  skip path p50=%.1f p95=%.1f us",
                 zero_frames, STATIC_FRAMES, p50, p95);
        judgef("J1 static-frames-all-skipped", zero_frames == STATIC_FRAMES, line);
        judgef("J2 skip-path-under-50us", p50 < 50.0, line);
        free(s);
    }

    // J2b（诊断）：同样的静态帧，改成"整块计时再除帧数"。
    // 若单帧口径和整块口径差很多，说明差异来自计时方式，而不是后端。
    {
        const int N = 1000;
        double t0 = now_ms();
        for (int i = 0; i < N; i++) frame(ga, q);
        double t1 = now_ms();
        printf("  info J2b block timing: %.1f us/frame over %d static frames\n",
               (t1 - t0) * 1000.0 / (double)N, N);
    }

    // 跳过 120 帧后回读：目标纹理必须仍是正确内容（没被清空、没被旧帧覆盖）
    bool ok_skip = (ui_gpu_read_pixels(ga, pix_skip, total) == total);

    // J5：改 1 个 quad 的填充色 → 必须重绘
    uint32_t ex = 20u, ey = 15u;
    uint64_t r_edit = frame(ga, q);   // 先确认未改前是跳过
    QuadInst saved_quad = q[ey * COLS + ex];
    q[ey * COLS + ex].fill = ui_f16x4(0.0f, 0.0f, 1.0f, 1.0f);
    uint64_t r_changed = frame(ga, q);
    bool ok_edit = (ui_gpu_read_pixels(ga, pix_edit, total) == total);
    uint64_t r_changed2 = frame(ga, q);   // 改完再画一次同样的内容 → 又该跳过
    q[ey * COLS + ex] = saved_quad;       // 复原，B 实例必须拿到同一份"原图"

    // J6：入参不变，但上载外部纹理 → content_epoch 让快照失效
    static uint8_t texel[4 * 4 * 4];
    for (int i = 0; i < 16; i++) { texel[i * 4 + 0] = 255; texel[i * 4 + 1] = 0; texel[i * 4 + 2] = 0; texel[i * 4 + 3] = 255; }
    bool up_ok = ui_gpu_upload_external_pixels(ga, 1u, texel, sizeof(texel), 4u, 4u, 16u, 0u);
    uint64_t r_after_upload = frame(ga, q);
    uint64_t r_after_upload2 = frame(ga, q);

    // ---------------- 实例 B：跳过关闭（对照） ----------------
    _putenv_s("UI_D3D11_SKIP_STATIC", "0");
    UiGpu *gb = ui_gpu_create(&surf, W, H, 1.0f);
    if (!gb) { printf("FAIL ui_gpu_create(B)\n"); return 1; }
    for (int i = 0; i < 8; i++) frame(gb, q);
    int nonzero_full = 0;
    for (int i = 0; i < STATIC_FRAMES; i++) {
        if (frame(gb, q) > 0uLL) nonzero_full++;
    }
    bool ok_full = (ui_gpu_read_pixels(gb, pix_full, total) == total);

    char line[256];
    snprintf(line, sizeof(line), "frames>0 with skip off = %d/%d", nonzero_full, STATIC_FRAMES);
    judgef("J4 skip-can-be-disabled", nonzero_full == STATIC_FRAMES, line);

    // J3：两条路径的像素必须逐字节相同
    if (ok_skip && ok_full) {
        uint64_t diff = 0u, first = 0u;
        int bx0 = 1 << 30, by0 = 1 << 30, bx1 = -1, by1 = -1;
        for (int y = 0; y < (int)H; y++) {
            for (int x = 0; x < (int)W; x++) {
                size_t o = ((size_t)y * W + (size_t)x) * 4u;
                if (pix_skip[o] == pix_full[o] && pix_skip[o + 1] == pix_full[o + 1] &&
                    pix_skip[o + 2] == pix_full[o + 2] && pix_skip[o + 3] == pix_full[o + 3]) continue;
                diff += 4u;
                if (first < 4u) {
                    printf("  diff px (%d,%d): skip=%u,%u,%u,%u  full=%u,%u,%u,%u\n", x, y,
                           pix_skip[o], pix_skip[o + 1], pix_skip[o + 2], pix_skip[o + 3],
                           pix_full[o], pix_full[o + 1], pix_full[o + 2], pix_full[o + 3]);
                    first++;
                }
                if (x < bx0) bx0 = x;
                if (y < by0) by0 = y;
                if (x > bx1) bx1 = x;
                if (y > by1) by1 = y;
            }
        }
        if (bx1 >= 0) printf("  diff bbox: x[%d..%d] y[%d..%d]\n", bx0, bx1, by0, by1);
        snprintf(line, sizeof(line), "byte diff = %llu / %llu (skip-on vs skip-off, 120 identical frames)",
                 (unsigned long long)diff, (unsigned long long)total);
        judgef("J3 pixels-identical", diff == 0u, line);
    } else {
        judgef("J3 pixels-identical", 0, "readback failed");
    }

    // J5 判定：改动前那帧应跳过；改动后应重绘；再画应跳过；像素变化只能落在该 quad 内
    {
        int outside = 0;
        if (ok_skip && ok_edit) {
            float cw = (float)W / (float)COLS, ch = (float)H / (float)ROWS;
            int x0 = (int)floorf((float)ex * cw) - 2, x1 = (int)ceilf((float)(ex + 1u) * cw) + 2;
            int y0 = (int)floorf((float)ey * ch) - 2, y1 = (int)ceilf((float)(ey + 1u) * ch) + 2;
            if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0;
            if (x1 > (int)W) x1 = (int)W; if (y1 > (int)H) y1 = (int)H;
            for (int y = 0; y < (int)H; y++) {
                for (int x = 0; x < (int)W; x++) {
                    size_t o = ((size_t)y * W + (size_t)x) * 4u;
                    if (pix_skip[o] == pix_edit[o] && pix_skip[o + 1] == pix_edit[o + 1] &&
                        pix_skip[o + 2] == pix_edit[o + 2] && pix_skip[o + 3] == pix_edit[o + 3]) continue;
                    if (x < x0 || x >= x1 || y < y0 || y >= y1) outside++;
                }
            }
        }
        snprintf(line, sizeof(line),
                 "before-edit=%llu changed=%llu after-edit=%llu  changed-pixels-outside-quad=%d",
                 (unsigned long long)r_edit, (unsigned long long)r_changed,
                 (unsigned long long)r_changed2, outside);
        judgef("J5 edit-forces-redraw", ok_skip && ok_edit && r_edit == 0uLL && r_changed > 0uLL &&
                                      r_changed2 == 0uLL && outside == 0, line);
    }

    // J6 判定：上载后第一帧重绘、第二帧又跳过
    snprintf(line, sizeof(line), "upload_ok=%d after-upload=%llu again=%llu",
             (int)up_ok, (unsigned long long)r_after_upload, (unsigned long long)r_after_upload2);
    judgef("J6 upload-invalidates-snapshot", up_ok && r_after_upload > 0uLL && r_after_upload2 == 0uLL, line);

    // J7（诊断，不是判据）：M1 对"每帧都在变的真实帧"要付多少代价。
    // 入参每帧都改一个 quad，跳过永远不成立 → 两边都是真画，差值就是快照的成本。
    {
        const int N = 240;
        double *on = calloc(N, sizeof(double)), *off = calloc(N, sizeof(double));
        if (on && off) {
            for (int i = 0; i < N; i++) {
                uint32_t k = (uint32_t)i % QUADS;
                QuadInst tmp = q[k];
                q[k].fill = ui_f16x4((float)(i & 1), 0.0f, 0.0f, 1.0f);
                on[i]  = (double)frame(ga, q) / 1000.0;
                off[i] = (double)frame(gb, q) / 1000.0;
                q[k] = tmp;
            }
            qsort(on, N, sizeof(double), cmp_double);
            qsort(off, N, sizeof(double), cmp_double);
            printf("  info J7 real-frame cost: skip-on p50=%.3f ms  skip-off p50=%.3f ms  (delta=%.1f us)\n",
                   on[N / 2], off[N / 2], (on[N / 2] - off[N / 2]) * 1000.0);
        }
        free(on); free(off);
    }

    printf("---\n");
    printf("result: %s (%d failure%s)\n", g_fail ? "FAIL" : "ALL PASS", g_fail, g_fail == 1 ? "" : "s");

    free(cost);
    free(pix_edit);
    free(pix_full);
    free(pix_skip);
    free(q);
    ui_gpu_destroy(gb);
    ui_gpu_destroy(ga);
    return g_fail ? 1 : 0;
}
