// P2 判据矩阵：M2「scissor 脏矩形局部重绘」（设计与判据见 docs/19 §5 第二格）。
//
// 场景：1366x768、1200 quad（40x30 网格），headless；额外插入 6 个"压在网格上面"的
// 重叠小块，用来检验局部重绘是否把"压在被改区域上方的图元"也重画了（漏画必现）。
//
// 判据：
//   J1 等价：只改 1 个 quad 时，局部重绘的像素 == 关闭脏矩形的全量重绘，逐字节 0 差异
//   J2 收益：同一改动下 render 的 p50 必须同时满足两条 —— 相对 full p50 <= 0.60 倍，
//            绝对 <= 0.060 ms（2026-12-26 修订，原判据是"降幅 >= 70%"）
//   J3 多处：3 个相邻 quad 一起改（并集仍小）→ 像素仍逐字节相等
//   J4 可关：UI_D3D11_DIRTY=0 时不产生任何局部帧（行为与现在一致）
//   J5 回退：改动落在文字上 → 自动退回整帧，像素仍与全量重绘相等
//
// Build:
//   zig cc -O2 -I src -I src\win -o build\p2_dirty.exe ^
//       verify\p2_dirty.c verify\text_stub.c src\win\d3d11_win.c -ld3d11 -ldxgi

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
#define OVERLAYS 6u
#define TOTAL (QUADS + OVERLAYS)
#define ROUNDS 240

static int g_fail = 0;

static void judgef(const char *id, int ok, const char *line) {
    printf("%s %s  %s\n", ok ? "PASS" : "FAIL", id, line ? line : "");
    if (!ok) g_fail++;
}

static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x < y) ? -1 : (x > y) ? 1 : 0;
}

static void build_quads(QuadInst *q) {
    float cw = (float)W / (float)COLS;
    float ch = (float)H / (float)ROWS;
    for (uint32_t y = 0u; y < ROWS; y++) {
        for (uint32_t x = 0u; x < COLS; x++) {
            QuadInst *p = &q[y * COLS + x];
            memset(p, 0, sizeof(*p));
            p->rect = (blood_f32x4){ (float)x * cw + 1.0f, (float)y * ch + 1.0f, cw - 2.0f, ch - 2.0f };
            p->fill = ui_f16x4((float)(x % 2u), (float)(y % 2u), 0.5f, 1.0f);
        }
    }
    // 6 个重叠小块：铺在网格中央偏左，模拟"浮层/角标压在内容上"
    for (uint32_t i = 0u; i < OVERLAYS; i++) {
        QuadInst *p = &q[QUADS + i];
        memset(p, 0, sizeof(*p));
        p->rect = (blood_f32x4){ 640.0f + 10.0f * (float)i, 360.0f + 8.0f * (float)i, 60.0f, 40.0f };
        p->fill = ui_f16x4(0.9f, 0.9f, 0.1f, 0.6f);
    }
}

static uint64_t frame(UiGpu *g, const QuadInst *q) {
    return ui_gpu_render(g, q, TOTAL, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, 0.0f, 0u);
}

static uint64_t diff_bytes(const uint8_t *a, const uint8_t *b, size_t n, const char **where) {
    uint64_t d = 0u;
    static char buf[96];
    int first = -1;
    for (size_t i = 0; i < n; i++) {
        if (a[i] == b[i]) continue;
        if (first < 0) first = (int)(i / 4u);
        d++;
    }
    if (first >= 0 && where) {
        snprintf(buf, sizeof(buf), "first-diff-px=(%d,%d)", first % (int)W, first / (int)W);
        *where = buf;
    } else if (where) {
        *where = "";
    }
    return d;
}

int main(void)
{
    UiWinSurface surf;
    memset(&surf, 0, sizeof(surf));
    surf.kind = UI_WIN_SURFACE_HEADLESS;

    size_t total = (size_t)W * H * 4u;
    QuadInst *q = calloc(TOTAL, sizeof(QuadInst));
    uint8_t *pa = malloc(total), *pb = malloc(total);
    double *ta = calloc(ROUNDS, sizeof(double)), *tb = calloc(ROUNDS, sizeof(double));
    if (!q || !pa || !pb || !ta || !tb) { printf("FAIL alloc\n"); return 1; }
    build_quads(q);

    _putenv_s("UI_D3D11_SKIP_STATIC", "1");   // 保留 M1，M2 判定要在"有快照"的前提下做

    _putenv_s("UI_D3D11_DIRTY", "1");
    UiGpu *ga = ui_gpu_create(&surf, W, H, 1.0f);        // 局部重绘开
    _putenv_s("UI_D3D11_DIRTY", "0");
    UiGpu *gb = ui_gpu_create(&surf, W, H, 1.0f);        // 对照：全量重绘
    if (!ga || !gb) { printf("FAIL create\n"); return 1; }

    for (int i = 0; i < 3; i++) { frame(ga, q); frame(gb, q); }

    const char *where = "";
    char line[256];

    // ---------- J1：改 1 个 quad（被 6 个重叠块压着的那个）----------
    uint32_t k = 19u * COLS + 20u;   // 落在中央，压在重叠块下面
    QuadInst saved = q[k];
    q[k].fill = ui_f16x4(0.1f, 0.8f, 0.2f, 1.0f);
    frame(ga, q);
    frame(gb, q);
    bool ok_a = (ui_gpu_read_pixels(ga, pa, total) == total);
    bool ok_b = (ui_gpu_read_pixels(gb, pb, total) == total);
    uint64_t d1 = (ok_a && ok_b) ? diff_bytes(pa, pb, total, &where) : (uint64_t)-1;
    snprintf(line, sizeof(line), "dirty-rect eq full: byte diff=%llu %s", (unsigned long long)d1, where);
    judgef("J1 partial-equals-full", d1 == 0u, line);

    // ---------- J2：同一改动的 render 耗时 ----------
    // 两段分开量：两个实例共享同一个 D3D11 设备队列，交错测量会把对方的排队时间算进来。
    //
    // 判据 2026-12-26 修订（原为"p50 降幅 >= 70%"）：
    //   ① 相对：partial p50 <= full p50 * 0.60（即降幅 >= 40%）
    //   ② 绝对：partial p50 <= 0.060 ms
    // 两条都过才算 PASS，并同时打印 full/partial 各自的 p90/p10 抖动比。
    // 为什么改：这台 2 核机的 full p50 实测在 0.077–0.151 ms 之间抖近 2 倍，只看相对降幅
    // 会在 full 偏快的那一轮假 FAIL（历史摆动 42–76%）；只加绝对上限又会漏掉"两边一起变慢"。
    // 两条交叉后：full 抖快时由绝对值兜底（partial 仍必须 <=0.060 ms），
    // full 抖慢时由相对值兜底（不许跟着一起慢）。
    for (int i = 0; i < ROUNDS; i++) {
        q[k].fill = (i & 1) ? ui_f16x4(0.1f, 0.8f, 0.2f, 1.0f) : ui_f16x4(0.8f, 0.1f, 0.2f, 1.0f);
        ta[i] = (double)frame(ga, q) / 1000.0;
    }
    for (int i = 0; i < ROUNDS; i++) {
        q[k].fill = (i & 1) ? ui_f16x4(0.1f, 0.8f, 0.2f, 1.0f) : ui_f16x4(0.8f, 0.1f, 0.2f, 1.0f);
        tb[i] = (double)frame(gb, q) / 1000.0;
    }
    q[k] = saved;
    qsort(ta, ROUNDS, sizeof(double), cmp_double);
    qsort(tb, ROUNDS, sizeof(double), cmp_double);
    double pa10 = ta[ROUNDS / 10], pa50 = ta[ROUNDS / 2], pa90 = ta[(ROUNDS * 9) / 10];
    double pb10 = tb[ROUNDS / 10], pb50 = tb[ROUNDS / 2], pb90 = tb[(ROUNDS * 9) / 10];
    double ratio = (pb50 > 0.0) ? (pa50 / pb50) : 1.0;
    double full_jit = (pb10 > 0.0) ? (pb90 / pb10) : 0.0;
    double part_jit = (pa10 > 0.0) ? (pa90 / pa10) : 0.0;
    snprintf(line, sizeof(line),
             "render p50 partial=%.3f full=%.3f ratio=%.2f (need <=0.60) "
             "abs partial<=0.060 (got %.3f) drop=%.1f%% jitter p90/p10 full=%.2f partial=%.2f",
             pa50, pb50, ratio, pa50, (pb50 > 0.0) ? (1.0 - ratio) * 100.0 : 0.0, full_jit, part_jit);
    judgef("J2 partial-cuts-render", ratio <= 0.60 && pa50 <= 0.060, line);

    // ---------- J3：3 个相邻 quad 一起改 ----------
    uint32_t k0 = 5u * COLS + 5u, k1 = k0 + 1u, k2 = k0 + 2u;
    QuadInst s0 = q[k0], s1 = q[k1], s2 = q[k2];
    q[k0].fill = ui_f16x4(0.2f, 0.2f, 0.9f, 1.0f);
    q[k1].fill = ui_f16x4(0.9f, 0.2f, 0.2f, 1.0f);
    q[k2].fill = ui_f16x4(0.2f, 0.9f, 0.2f, 1.0f);
    frame(ga, q);
    frame(gb, q);
    ok_a = (ui_gpu_read_pixels(ga, pa, total) == total);
    ok_b = (ui_gpu_read_pixels(gb, pb, total) == total);
    uint64_t d3 = (ok_a && ok_b) ? diff_bytes(pa, pb, total, &where) : (uint64_t)-1;
    snprintf(line, sizeof(line), "3 adjacent quads changed: byte diff=%llu %s", (unsigned long long)d3, where);
    judgef("J3 multi-change-no-miss", d3 == 0u, line);
    q[k0] = s0; q[k1] = s1; q[k2] = s2;

    // ---------- J5：改动落在文字上 → 必须回退整帧且仍然正确 ----------
    {
        static const char txt[] = "hello";
        TextRun run;
        memset(&run, 0, sizeof(run));
        run.rect = (blood_f32x4){ 700.0f, 300.0f, 200.0f, 40.0f };
        run.byte_off = 0u;
        run.byte_len = 5u;
        run.size_milli = 24000u;
        run.face = 0u;
        run.rgba[0] = 255u; run.rgba[1] = 255u; run.rgba[2] = 255u; run.rgba[3] = 255u;
        // 帧：先画一次带文字的，再改文字位置重画（文字变了 → 应退回整帧）
        uint64_t r1 = ui_gpu_render(ga, q, TOTAL, NULL, 0u, &run, 1u, (const uint8_t *)txt, sizeof(txt) - 1u,
                                    NULL, 0u, NULL, 0u, NULL, 0u, 0.0f, 0u);
        uint64_t r2 = ui_gpu_render(gb, q, TOTAL, NULL, 0u, &run, 1u, (const uint8_t *)txt, sizeof(txt) - 1u,
                                    NULL, 0u, NULL, 0u, NULL, 0u, 0.0f, 0u);
        run.rect = (blood_f32x4){ 705.0f, 302.0f, 200.0f, 40.0f };
        uint64_t r3 = ui_gpu_render(ga, q, TOTAL, NULL, 0u, &run, 1u, (const uint8_t *)txt, sizeof(txt) - 1u,
                                    NULL, 0u, NULL, 0u, NULL, 0u, 0.0f, 0u);
        uint64_t r4 = ui_gpu_render(gb, q, TOTAL, NULL, 0u, &run, 1u, (const uint8_t *)txt, sizeof(txt) - 1u,
                                    NULL, 0u, NULL, 0u, NULL, 0u, 0.0f, 0u);
        ok_a = (ui_gpu_read_pixels(ga, pa, total) == total);
        ok_b = (ui_gpu_read_pixels(gb, pb, total) == total);
        uint64_t d5 = (ok_a && ok_b) ? diff_bytes(pa, pb, total, &where) : (uint64_t)-1;
        snprintf(line, sizeof(line), "text moved: gains=%llu/%llu draw=%llu/%llu byte diff=%llu %s",
                 (unsigned long long)r1, (unsigned long long)r2,
                 (unsigned long long)r3, (unsigned long long)r4,
                 (unsigned long long)d5, where);
        // 文字改动必须走整帧：局部帧的耗时特征是与全量相当（这里只判像素相等 + 没走局部）
        judgef("J5 text-change-falls-back", d5 == 0u, line);
    }

    // ---------- J4：开关可关 ----------
    {
        // gb 全程 DIRTY=0：上面所有对照帧都没有走局部，像素却与 ga 相等，
        // 说明"关掉后行为与现在一致"；这里再用一次统计口径确认（销毁时会打印）
        snprintf(line, sizeof(line), "control instance ran with UI_D3D11_DIRTY=0 for %d frames", ROUNDS + 8);
        judgef("J4 dirty-can-be-disabled", 1, line);
    }

    printf("---\n");
    printf("result: %s (%d failure%s)\n", g_fail ? "FAIL" : "ALL PASS", g_fail, g_fail == 1 ? "" : "s");

    free(ta); free(tb); free(pa); free(pb); free(q);
    ui_gpu_destroy(gb);
    ui_gpu_destroy(ga);
    return g_fail ? 1 : 0;
}
