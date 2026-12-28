// P5 判据：F1「D3D11 版 GPU fence」+ F2「save_png 线性反预乘」（docs/23）。
//
// 背景：ui_gpu_pending_fence 曾是恒返回 0 的空壳，等于向上游 RenderQueue 宣布
// "GPU 立刻空了"；ui_gpu_save_png 只做 BGRA→RGBA 交换，没做 ABI 要求的
// "linear 空间反预乘的直通 alpha"（ref/ui_win.h:195）。
//
// 判据（每条独立失败，全部打印真实数字）：
//   A1 token 单调：连续真画帧里 pending_fence(…) 返回的 token 不回落
//   A2 在飞可见：重度帧后立刻查询，至少 1 次报"还在飞"（旧实现恒 0，这条必 FAIL）
//   A3 完成归零：Flush/回读之后同一 token 必须变 0
//   A4 未来 token：传入超过已提交序号的 token 时保守返回该 token（不当成已完成）
//   A5 陈旧 token：被更新提交覆盖的旧 token 必须返回 0（不能永远挂着）
//   B1 PNG 直通 alpha：DCOMP 透明底 + alpha=0.5 的矩形，PNG 里该点应为直通色
//                      (200,100,50,128)（本程序把期望值写进 build\p5_expect.txt，
//                       由 PowerShell + System.Drawing 解码比对，容差 3 码）
//   B2 不透明像素不动：alpha=255 的点 PNG 值必须与回读完全一致
//
// Build:
//   zig cc -O2 -I src -I src\win -o build\p5_fence.exe verify\p5_fence.c ^
//       verify\text_stub.c src\win\d3d11_win.c -ld3d11 -ldxgi

#include "ui_win.h"

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <math.h>

#define W 1366u
#define H 768u
#define COLS 40u
#define ROWS 30u
#define QUADS (COLS * ROWS)
#define FRAMES 60

// B 段用的独立小画布（DCOMP 透明底）
#define BW 320u
#define BH 240u

static int g_fail = 0;

static void judgef(const char *id, int ok, const char *line) {
    printf("%s %s  %s\n", ok ? "PASS" : "FAIL", id, line ? line : "");
    if (!ok) g_fail++;
}

static void info(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    printf("INFO ");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
}

static double now_ms(void) {
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}

static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x < y) ? -1 : (x > y) ? 1 : 0;
}

static void build_quads(QuadInst *q, float dx) {
    float cw = (float)W / (float)COLS;
    float ch = (float)H / (float)ROWS;
    for (uint32_t y = 0u; y < ROWS; y++) {
        for (uint32_t x = 0u; x < COLS; x++) {
            QuadInst *p = &q[y * COLS + x];
            memset(p, 0, sizeof(*p));
            p->rect = (blood_f32x4){ (float)x * cw + 1.0f + dx, (float)y * ch + 1.0f, cw - 2.0f, ch - 2.0f };
            p->kind = 0u;
            p->fill = ui_f16x4((float)(x % 2u), (float)(y % 2u), 0.5f, 1.0f);
        }
    }
}

static uint64_t frame(UiGpu *g, const QuadInst *q, uint32_t n) {
    return ui_gpu_render(g, q, n, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, 0.0f, 0u);
}

// 8bit sRGB 码 -> 线性（与后端同一条曲线）
static float srgb8_lin(uint32_t v) {
    float s = (float)v / 255.0f;
    return (s <= 0.04045f) ? (s / 12.92f) : powf((s + 0.055f) / 1.055f, 2.4f);
}

static uint32_t lin_srgb8(float x) {
    if (!(x > 0.0f)) return 0u;
    if (x >= 1.0f) return 255u;
    float s = (x <= 0.0031308f) ? (x * 12.92f) : (1.055f * powf(x, 1.0f / 2.4f) - 0.055f);
    int32_t v = (int32_t)lroundf(s * 255.0f);
    return (uint32_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

// ---------------------------------------------------------------- A：fence
static void run_fence(void) {
    UiWinSurface surf;
    memset(&surf, 0, sizeof(surf));
    surf.kind = UI_WIN_SURFACE_HEADLESS;

    _putenv_s("UI_D3D11_SKIP_STATIC", "1");
    _putenv_s("UI_D3D11_DIRTY", "1");

    UiGpu *g = ui_gpu_create(&surf, W, H, 1.0f);
    if (!g) { printf("FAIL create(gpu)\n"); g_fail++; return; }

    QuadInst *q = calloc(QUADS, sizeof(QuadInst));
    if (!q) { printf("FAIL alloc\n"); g_fail++; ui_gpu_destroy(g); return; }

    double drain[FRAMES];
    uint32_t pending_hits = 0u, mono_bad = 0u;
    uint64_t last_tok = 0uLL;
    uint64_t max_tok = 0uLL;

    for (uint32_t i = 0u; i < FRAMES; i++) {
        build_quads(q, (float)(i % 3u));            // 每帧都改内容，不给 M1 跳过机会
        frame(g, q, QUADS);
        uint64_t t = ui_gpu_pending_fence(g, 0u);
        if (t != 0uLL) {
            pending_hits++;
            if (last_tok != 0uLL && t < last_tok) mono_bad++;
            last_tok = t;
            if (t > max_tok) max_tok = t;
        }
        double t0 = now_ms();
        double el = 0.0;
        for (;;) {
            el = (now_ms() - t0) * 1000.0;
            if (t == 0uLL) break;                    // 本来就没在飞
            if (ui_gpu_pending_fence(g, t) == 0uLL) break;
            if (el > 20000.0) break;                 // 20 ms 兜底
            Sleep(0);
        }
        drain[i] = el;
    }

    qsort(drain, FRAMES, sizeof(double), cmp_double);
    char line[320];

    // A1 单调
    snprintf(line, sizeof(line), "monotonic_violations=%u last_token=%llu",
             mono_bad, (unsigned long long)last_tok);
    judgef("A1 token monotonic", mono_bad == 0u && last_tok != 0uLL, line);

    // A2 在飞可见
    snprintf(line, sizeof(line), "pending_hits=%u/%u (old stub: 0/%u)", pending_hits, (uint32_t)FRAMES, (uint32_t)FRAMES);
    judgef("A2 in-flight visible", pending_hits > 0u, line);

    // A3 完成归零：先回读（内部 Flush + CopyResource），再查最新 token
    {
        size_t total = (size_t)W * H * 4u;
        uint8_t *px = malloc(total);
        bool okr = px && ui_gpu_read_pixels(g, px, total) == (uint64_t)total;
        uint64_t after = ui_gpu_pending_fence(g, 0u);
        snprintf(line, sizeof(line), "readback_ok=%d pending_after_flush=%llu", okr ? 1 : 0,
                 (unsigned long long)after);
        judgef("A3 done after flush", okr && after == 0uLL, line);
        free(px);
    }

    // A4 未来 token 保守返回
    {
        uint64_t fut = ui_gpu_pending_fence(g, 0u);
        uint64_t probe = (fut ? fut : 7uLL) + 1000uLL;
        uint64_t got = ui_gpu_pending_fence(g, probe);
        snprintf(line, sizeof(line), "ask=%llu got=%llu", (unsigned long long)probe, (unsigned long long)got);
        judgef("A4 future token pending", got == probe, line);
    }

    // A5 陈旧 token 归零：连画 8 帧（不清队列），第 1 帧的 token 会被滚出 4 槽环，
    // 之后必须报"已完成"而不是永远挂着（环覆盖规则）。
    {
        uint64_t captured = 0uLL;
        for (uint32_t i = 0u; i < 8u; i++) {
            build_quads(q, (float)(i % 3u));
            frame(g, q, QUADS);
            if (captured == 0uLL) captured = ui_gpu_pending_fence(g, 0u);
        }
        uint64_t got = captured ? ui_gpu_pending_fence(g, captured) : 0uLL;
        snprintf(line, sizeof(line), "captured_token=%llu status_after_ring_wrap=%llu",
                 (unsigned long long)captured, (unsigned long long)got);
        judgef("A5 stale token completes", captured != 0uLL && got == 0uLL, line);
    }

    snprintf(line, sizeof(line), "drain_us p50=%.1f p90=%.1f max=%.1f",
             drain[FRAMES / 2], drain[(FRAMES * 9u) / 10u], drain[FRAMES - 1u]);
    info("%s", line);

    free(q);
    ui_gpu_destroy(g);
}

// ---------------------------------------------------------------- B：PNG
static void run_png(void) {
    UiWinSurface surf;
    memset(&surf, 0, sizeof(surf));
    surf.kind = UI_WIN_SURFACE_DCOMP;   // 透明底：alpha 才能 <255

    _putenv_s("UI_D3D11_SKIP_STATIC", "0");
    _putenv_s("UI_D3D11_DIRTY", "0");

    UiGpu *g = ui_gpu_create(&surf, BW, BH, 1.0f);
    if (!g) { printf("FAIL create(png)\n"); g_fail++; return; }

    // 两个矩形：半透明 (200,100,50,50%) 与不透明 (40,160,90,100%)
    QuadInst q[2];
    memset(q, 0, sizeof(q));
    q[0].rect = (blood_f32x4){ 40.0f, 40.0f, 120.0f, 80.0f };
    q[0].fill = ui_f16x4(srgb8_lin(200u) * 0.5f, srgb8_lin(100u) * 0.5f, srgb8_lin(50u) * 0.5f, 0.5f);
    q[1].rect = (blood_f32x4){ 200.0f, 40.0f, 80.0f, 80.0f };
    q[1].fill = ui_f16x4(srgb8_lin(40u), srgb8_lin(160u), srgb8_lin(90u), 1.0f);

    frame(g, q, 2u);

    size_t total = (size_t)BW * BH * 4u;
    uint8_t *px = malloc(total);
    bool okr = px && ui_gpu_read_pixels(g, px, total) == (uint64_t)total;

    // 采样点：半透明矩形中心 (100,80)，不透明矩形中心 (240,80)
    uint32_t sx0 = 100u, sy0 = 80u, sx1 = 240u, sy1 = 80u;
    size_t i0 = ((size_t)sy0 * BW + sx0) * 4u;
    size_t i1 = ((size_t)sy1 * BW + sx1) * 4u;
    uint32_t pre_b = px ? px[i0 + 0u] : 0u, pre_g = px ? px[i0 + 1u] : 0u;
    uint32_t pre_r = px ? px[i0 + 2u] : 0u, pre_a = px ? px[i0 + 3u] : 0u;
    uint32_t op_b = px ? px[i1 + 0u] : 0u, op_g = px ? px[i1 + 1u] : 0u;
    uint32_t op_r = px ? px[i1 + 2u] : 0u, op_a = px ? px[i1 + 3u] : 0u;

    // 期望：直通 sRGB 码（半透明点应回到 (200,100,50)，alpha 128）
    uint32_t exp_pre_r = 200u, exp_pre_g = 100u, exp_pre_b = 50u, exp_pre_a = 128u;
    uint32_t exp_op_r = 40u, exp_op_g = 160u, exp_op_b = 90u, exp_op_a = 255u;

    char line[400];
    snprintf(line, sizeof(line),
             "premul_px readback=R%u G%u B%u A%u expect_straight=R%u G%u B%u A%u",
             pre_r, pre_g, pre_b, pre_a,
             exp_pre_r, exp_pre_g, exp_pre_b, exp_pre_a);
    info("%s", line);

    bool ok_png = ui_gpu_save_png(g, "<local-path>");
    judgef("B1 save_png written", ok_png, ok_png ? "build\\p5_out.png" : "save_png failed");

    // 采样点 alpha 前提：透明底 + 0.5 覆盖
    snprintf(line, sizeof(line), "alpha half=%u (expect %u) opaque=%u (expect %u)",
             pre_a, exp_pre_a, op_a, exp_op_a);
    judgef("B2 alpha coverage", pre_a == exp_pre_a && op_a == exp_op_a, line);

    // 不透明点：回读值应等于直通值（没有预乘可去，路径必须原样）
    snprintf(line, sizeof(line), "readback R%u G%u B%u (expect R%u G%u B%u)",
             op_r, op_g, op_b, exp_op_r, exp_op_g, exp_op_b);
    judgef("B3 opaque pixel untouched", abs((int)op_r - (int)exp_op_r) <= 2 &&
                                       abs((int)op_g - (int)exp_op_g) <= 2 &&
                                       abs((int)op_b - (int)exp_op_b) <= 2, line);

    // 半透明点回读是"预乘后"的码值，留数字供比对 PNG（PNG 必须回到直通值）
    uint32_t prem_r = pre_r, prem_g = pre_g, prem_b = pre_b;
    snprintf(line, sizeof(line), "premultiplied readback = R%u G%u B%u (straight target R%u G%u B%u)",
             prem_r, prem_g, prem_b, exp_pre_r, exp_pre_g, exp_pre_b);
    info("%s", line);
    // 预乘值必须明显暗于直通值，否则说明画的时候就没预乘
    judgef("B4 readback is premultiplied", prem_r + 20u <= exp_pre_r && prem_g + 20u <= exp_pre_g, line);

    // 写期望值给外部解码器比对
    FILE *fp = fopen("<local-path>", "w");
    if (fp) {
        fprintf(fp, "# x y r g b a  (straight sRGB, from ABI contract)\n");
        fprintf(fp, "%u %u %u %u %u %u  half\n", sx0, sy0, exp_pre_r, exp_pre_g, exp_pre_b, exp_pre_a);
        fprintf(fp, "%u %u %u %u %u %u  opaque\n", sx1, sy1, exp_op_r, exp_op_g, exp_op_b, exp_op_a);
        fclose(fp);
    }

    free(px);
    ui_gpu_destroy(g);
}

int main(void) {
    printf("== p5: D3D11 fence + save_png unpremultiply ==\n");
    run_fence();
    run_png();
    printf("%s total_fail=%d\n", g_fail ? "RESULT FAIL" : "RESULT PASS", g_fail);
    return g_fail ? 1 : 0;
}
