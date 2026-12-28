// A7 判据：glyph 路径（真字形 → 图集上传 → UV 采样 → 混合）。
//
// 前面 A2/A6 验的都是"彩色方块"。真实 UI 里 90% 的像素是字形，而 glyph 这条路径
// 的风险点最多：图集装箱、脏行增量上传、UV 归一化、POINT 采样、覆盖度提升、
// 基线与 bearing 的像素对齐。本程序给这条路径第一批逐像素证据。
//
// 判据（每条独立失败，便于定位）：
//   [1] SHAPE     "HELLO" 得 5 个 glyph，尺寸/UV/位置全部合法
//   [2] ATLAS     图集里有真实灰度（非零字节数 > 200），且不是全图集被写满
//   [3] DIRTY      首次 take_dirty 为 true 且行范围落在字形附近（不是整个 2048）
//   [4] INK        render 后文字区域有 ink 像素，数量在合理区间
//   [5] SEGMENTS   穿过文字的一条扫描线上有 ≥4 段 ink（字距间隙）—— 证明排版正确而非一整块
//   [6] ORIGIN     首个 ink 列落在 rect.x 起点的窄窗口内 —— 证明起点与 bearing 对齐
//   [7] CACHE      再次 shape 同一串：hits 增加、misses 不变
//   [8] DIRTY2     render 之后 take_dirty 为 false —— 脏行被正确消费
//
// Build:
//   zig cc -O2 -I src -I src\win -o build\a7_glyph.exe ^
//       verify\a7_glyph.c verify\text_dw.c src\win\d3d11_win.c -ld3d11 -ldxgi -lgdi32 -luser32

#include "ui_win.h"
#include "shaders_sm5.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 256u
#define H 256u

#define BG_B 24u
#define BG_G 22u
#define BG_R 22u
#define BG_A 255u

#define TEXT_X_PT   20.0f
#define TEXT_Y_PT   24.0f
#define TEXT_SIZE_PT 23.0f
#define TEXT_MILLI  23000u
#define TEXT_LEN    5u

static const uint8_t TEXT[] = { 'H', 'E', 'L', 'L', 'O' };

static int g_pass = 0;
static int g_fail = 0;
static uint8_t *g_px = NULL;

static const uint8_t *at(uint32_t x, uint32_t y) {
    return g_px + ((size_t)y * (size_t)W + (size_t)x) * 4u;
}

// 背景是很暗的 (22,22,24)，字形是白色。用亮度阈值区分，避开 AA 中间值的干扰。
static bool is_ink(uint32_t x, uint32_t y) {
    const uint8_t *p = at(x, y);
    return (uint32_t)p[0] + p[1] + p[2] > 120u;
}

static void verdict(const char *name, bool ok, const char *detail) {
    printf("  [%-9s] %s   %s\n", ok ? "PASS" : "FAIL", name, detail ? detail : "");
    if (ok) g_pass++;
    else g_fail++;
}

static uint64_t count_ink(void) {
    uint64_t n = 0u;
    for (uint32_t y = 0u; y < H; y++)
        for (uint32_t x = 0u; x < W; x++)
            if (is_ink(x, y)) n++;
    return n;
}

static uint64_t count_atlas_nonzero(const uint8_t *a) {
    if (!a) return 0u;
    uint64_t n = 0u;
    for (size_t i = 0u; i < (size_t)2048u * 2048u; i++)
        if (a[i] != 0u) n++;
    return n;
}

int main(void) {
    UiWinSurface surf;
    memset(&surf, 0, sizeof(surf));
    surf.kind = UI_WIN_SURFACE_HEADLESS;
    surf.prefer_warp = false;

    UiGpu *g = ui_gpu_create(&surf, W, H, 1.0f);
    if (!g) { printf("FAIL: ui_gpu_create returned NULL\n"); return 1; }

    UiText *tx = ui_gpu_text(g);
    if (!tx) { printf("FAIL: ui_gpu_text returned NULL\n"); return 1; }

    g_px = malloc((size_t)W * H * 4u);
    if (!g_px) return 1;

    TextRun run;
    memset(&run, 0, sizeof(run));
    run.rect = (blood_f32x4){ TEXT_X_PT, TEXT_Y_PT, 200.0f, 40.0f };
    run.clip = (blood_f32x4){ 0.0f, 0.0f, 0.0f, 0.0f };
    run.byte_off = 0u;
    run.byte_len = TEXT_LEN;
    run.size_milli = TEXT_MILLI;
    run.face = 0u;
    run.align = 0u;                       // 关键：不设 BANDED/CLIP_INDEX → 走非分带路径
    run.rgba[0] = 255u; run.rgba[1] = 255u; run.rgba[2] = 255u; run.rgba[3] = 255u;
    run.shift = (blood_f32x2){ 0.0f, 0.0f };
    run.loose = 0.0f;
    run.fade_y = 0.0f;

    // ---------------------------------------------------------- [1] SHAPE
    GlyphInst gs[64];
    memset(gs, 0, sizeof(gs));
    uint32_t cn = 0u;
    ui_gpu_register_face(g, 0u, (const uint8_t *)"Consolas", 8u, 400u);
    uint32_t gn = ui_text_shape(tx, &run, 1u, TEXT, TEXT_LEN, false,
                                gs, 0u, 64u, NULL, &cn, 0u, 0u);
    printf("\n[1] SHAPE —— \"HELLO\" @ %.0fpt\n", (double)TEXT_SIZE_PT);
    printf("    glyph_count = %u (expect %u)\n", gn, TEXT_LEN);
    bool geo_ok = true;
    for (uint32_t i = 0u; i < gn; i++) {
        const float uw = (float)gs[i].uv_size[0], uh = (float)gs[i].uv_size[1];
        const float ux = (float)gs[i].uv_pos[0],  uy = (float)gs[i].uv_pos[1];
        const float sw = (float)gs[i].size[0],    sh = (float)gs[i].size[1];
        bool ok = uw > 0.0f && uh > 0.0f && ux >= 0.0f && uy >= 0.0f &&
                  ux + uw <= 1.0001f && uy + uh <= 1.0001f &&
                  sw > 0.0f && sh > 0.0f &&
                  gs[i].pos[0] >= 0.0f && gs[i].pos[0] < (float)W &&
                  gs[i].pos[1] >= 0.0f && gs[i].pos[1] < (float)H;
        if (i < 5u) {
            printf("    #%u pos=(%6.1f,%6.1f) size=(%4.1f,%4.1f) uv=(%.4f,%.4f)+%.4fx%.4f%s\n",
                   i, (double)gs[i].pos[0], (double)gs[i].pos[1],
                   (double)sw, (double)sh, (double)ux, (double)uy, (double)uw, (double)uh,
                   ok ? "" : "  <-- ILLEGAL");
        }
        if (!ok) geo_ok = false;
    }
    verdict("SHAPE", gn == TEXT_LEN && geo_ok,
            geo_ok ? "5 glyphs, geometry + UV all legal" : "glyph count or geometry illegal");

    // ---------------------------------------------------------- [2] ATLAS
    const uint8_t *atlas = ui_text_atlas(tx);
    uint64_t nz = count_atlas_nonzero(atlas);
    printf("\n[2] ATLAS —— 2048x2048 R8\n");
    printf("    nonzero_bytes = %llu of %llu (%.4f%%)\n",
           (unsigned long long)nz, (unsigned long long)(2048ull * 2048ull),
           (double)nz * 100.0 / (2048.0 * 2048.0));
    // 5 个 23pt 字形大约几百到几千个非零字节；全零=没栅格化，铺满=装错
    verdict("ATLAS", nz > 200ull && nz < 200000ull,
            nz > 200ull ? (nz < 200000ull ? "real glyph coverage" : "atlas looks fully painted")
                        : "atlas is empty (rasterizer produced nothing)");

    // ---------------------------------------------------------- [3] DIRTY
    uint32_t dy0 = 0u, dy1 = 0u;
    bool got_dirty = ui_text_take_dirty(tx, &dy0, &dy1);
    printf("\n[3] DIRTY —— 首次取脏行\n");
    printf("    got=%d  y0=%u  y1=%u  span=%u\n", (int)got_dirty, dy0, dy1, dy1 - dy0);
    bool dirty_ok = got_dirty && dy1 > dy0 && (dy1 - dy0) < 200u && dy1 <= 2048u;
    verdict("DIRTY", dirty_ok,
            dirty_ok ? "dirty span is narrow and inside the atlas" : "dirty span missing or implausible");

    // 后面 render 需要图集内容完整上传，这里重新标脏
    ui_text_mark_all_dirty(tx);

    // ---------------------------------------------------------- [4] INK
    ui_gpu_render(g, NULL, 0u, NULL, 0u, &run, 1u, TEXT, TEXT_LEN,
                  NULL, 0u, NULL, 0u, NULL, 0u, 0.0f, 0u);
    ui_gpu_read_pixels(g, g_px, (uint64_t)W * H * 4u);

    uint64_t ink = count_ink();
    printf("\n[4] INK —— 全画布 ink 像素\n");
    printf("    ink = %llu of %u\n", (unsigned long long)ink, W * H);
    verdict("INK", ink > 100ull && ink < 20000ull,
            ink > 100ull ? (ink < 20000ull ? "glyph pixels landed on screen" : "too much ink (block?)")
                         : "no visible glyph pixels");

    // ---------------------------------------------------------- [5] SEGMENTS
    // 找 ink 最多的那一行，数它有几段连续 ink。
    uint32_t best_y = 0u, best_segs = 0u;
    uint64_t best_cnt = 0u;
    for (uint32_t y = 0u; y < H; y++) {
        uint32_t segs = 0u;
        bool prev = false;
        uint64_t c = 0u;
        for (uint32_t x = 0u; x < W; x++) {
            bool cur = is_ink(x, y);
            if (cur) c++;
            if (cur && !prev) segs++;
            prev = cur;
        }
        if (c > best_cnt) { best_cnt = c; best_y = y; best_segs = segs; }
    }
    printf("\n[5] SEGMENTS —— 扫描线 y=%u\n", best_y);
    printf("    ink_on_row=%llu  segments=%u\n", (unsigned long long)best_cnt, best_segs);
    // 5 个字母之间应有 4 个间隙 → 至少 5 段；允许某个字母在一行上断开更多段
    verdict("SEGMENTS", best_segs >= 5u && best_segs <= 24u,
            best_segs >= 5u ? "letter gaps present (layout is not one blob)"
                            : "letters merged into fewer segments than expected");

    // ---------------------------------------------------------- [6] ORIGIN
    uint32_t first_x = W;
    for (uint32_t y = 0u; y < H && first_x == W; y++)
        for (uint32_t x = 0u; x < W; x++)
            if (is_ink(x, y)) { first_x = x; break; }
    printf("\n[6] ORIGIN —— 首个 ink 列\n");
    printf("    first_ink_x = %u (rect.x = %.0f pt)\n", first_x, (double)TEXT_X_PT);
    // 左 bearing 通常 0~3 px，允许 20..26
    verdict("ORIGIN", first_x >= 20u && first_x <= 26u,
            (first_x >= 20u && first_x <= 26u) ? "pen origin matches rect.x + bearing"
                                               : "first ink column far from rect.x");

    // ---------------------------------------------------------- [7] CACHE
    uint64_t h0 = 0u, m0 = 0u, h1 = 0u, m1 = 0u;
    ui_text_shape_stats(tx, &h0, &m0);
    GlyphInst gs2[64];
    uint32_t gn2 = ui_text_shape(tx, &run, 1u, TEXT, TEXT_LEN, false,
                                 gs2, 0u, 64u, NULL, &cn, 0u, 0u);
    ui_text_shape_stats(tx, &h1, &m1);
    printf("\n[7] CACHE —— 再次 shape 同一串\n");
    printf("    glyphs=%u  hits %llu -> %llu  misses %llu -> %llu\n",
           gn2, (unsigned long long)h0, (unsigned long long)h1,
           (unsigned long long)m0, (unsigned long long)m1);
    bool cache_ok = gn2 == TEXT_LEN && h1 >= h0 + TEXT_LEN && m1 == m0;
    verdict("CACHE", cache_ok,
            cache_ok ? "all 5 glyphs served from atlas cache" : "cache did not absorb the reshape");

    // ---------------------------------------------------------- [8] DIRTY2
    uint32_t dy2 = 0u, dy3 = 0u;
    bool dirty_after = ui_text_take_dirty(tx, &dy2, &dy3);
    printf("\n[8] DIRTY2 —— render 之后的脏行\n");
    printf("    got=%d\n", (int)dirty_after);
    verdict("DIRTY2", !dirty_after,
            !dirty_after ? "dirty rows were consumed by the atlas upload"
                         : "atlas still dirty after upload");

    free(g_px);
    ui_gpu_destroy(g);

    printf("\n================ A7 SUMMARY ================\n");
    printf("  PASS %d   FAIL %d\n", g_pass, g_fail);
    printf("%s\n", g_fail == 0 ? "A7 ALL PASSED" : "A7 HAS FAILURES");
    return g_fail == 0 ? 0 : 1;
}
