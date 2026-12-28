// headless 冒烟：走真实的 23 个 ui_gpu_* 接口画一个居中红方块，再逐像素回读。
//
// 判据（与 docs/02 的 A2 完全同构，便于直接对比）：
//   - 中心像素 BGRA = 0,0,255,255
//   - 角落像素 = clear 色，即 BGRA = 24,22,22,255（sRGB 编码后的 (22,22,24)）
//   - 红区像素数 = 128*128 = 16384
//   - 外部像素数 = 256*256 - 16384 = 49152
//   - 意外像素 = 0
//
// Build:
//   zig cc -O2 -I src -I src\win -o verify\backend_smoke.exe ^
//       verify\backend_smoke.c verify\text_stub.c src\win\d3d11_win.c -ld3d11 -ldxgi -luser32

#include "ui_win.h"
#include "shaders_sm5.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void)
{
    const uint32_t W = 256u, H = 256u;
    UiWinSurface surf;
    memset(&surf, 0, sizeof(surf));
    surf.kind = UI_WIN_SURFACE_HEADLESS;
    surf.prefer_warp = false;

    UiGpu *g = ui_gpu_create(&surf, W, H, 1.0f);
    if (!g) {
        printf("FAIL: ui_gpu_create returned NULL\n");
        return 1;
    }
    printf("ui_gpu_create ok, is_warp=%d, px=%llux%llu\n",
           (int)ui_gpu_is_warp(g),
           (unsigned long long)(ui_gpu_read_pixels(g, NULL, 0) >> 32),
           (unsigned long long)(ui_gpu_read_pixels(g, NULL, 0) & 0xFFFFFFFFu));

    QuadInst q;
    memset(&q, 0, sizeof(q));
    q.rect = (blood_f32x4){ 64.0f, 64.0f, 128.0f, 128.0f };
    q.clip = (blood_f32x4){ 0.0f, 0.0f, 0.0f, 0.0f };
    q.kind = 0u;
    q.flags = 0u;
    q.radii = ui_f16x4(0.0f, 0.0f, 0.0f, 0.0f);
    q.border = ui_f16x4(0.0f, 0.0f, 0.0f, 0.0f);
    q.fill = ui_f16x4(1.0f, 0.0f, 0.0f, 1.0f);
    q.second_ink = ui_f16x4(0.0f, 0.0f, 0.0f, 0.0f);
    q.shadow = ui_f16x4(0.0f, 0.0f, 0.0f, 0.0f);

    uint64_t us = ui_gpu_render(g, &q, 1u, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, 0.0f, 0u);
    printf("ui_gpu_render returned %llu us\n", (unsigned long long)us);

    size_t total = (size_t)W * H * 4u;
    uint8_t *px = malloc(total);
    if (!px) return 1;
    uint64_t got = ui_gpu_read_pixels(g, px, total);
    if (got != total) {
        printf("FAIL: read_pixels returned %llu of %zu\n", (unsigned long long)got, total);
        return 1;
    }

    // 统计：BGRA 顺序。
    uint64_t red = 0u, bg = 0u, other = 0u;
    for (uint32_t y = 0u; y < H; y++) {
        for (uint32_t x = 0u; x < W; x++) {
            const uint8_t *p = px + ((size_t)y * W + x) * 4u;
            bool is_red = (p[0] == 0u && p[1] == 0u && p[2] == 255u && p[3] == 255u);
            bool is_bg  = (p[0] == 24u && p[1] == 22u && p[2] == 22u && p[3] == 255u);
            if (is_red) red++;
            else if (is_bg) bg++;
            else other++;
        }
    }

    const uint8_t *c = px + ((size_t)128u * W + 128u) * 4u;
    const uint8_t *k = px + ((size_t)8u * W + 8u) * 4u;
    printf("center BGRA = %u,%u,%u,%u\n", c[0], c[1], c[2], c[3]);
    printf("corner BGRA = %u,%u,%u,%u\n", k[0], k[1], k[2], k[3]);
    printf("red=%llu  bg=%llu  other=%llu\n",
           (unsigned long long)red, (unsigned long long)bg, (unsigned long long)other);

    int fail = 0;
    if (!(c[0] == 0u && c[1] == 0u && c[2] == 255u && c[3] == 255u)) { printf("FAIL: center not pure red\n"); fail = 1; }
    if (!(k[0] == 24u && k[1] == 22u && k[2] == 22u && k[3] == 255u)) { printf("FAIL: corner not clear color\n"); fail = 1; }
    if (red != 16384u) { printf("FAIL: red count %llu != 16384\n", (unsigned long long)red); fail = 1; }
    if (bg != 49152u) { printf("FAIL: bg count %llu != 49152\n", (unsigned long long)bg); fail = 1; }
    if (other != 0u) { printf("FAIL: unexpected pixels %llu\n", (unsigned long long)other); fail = 1; }

    free(px);

    // ---- 稳态帧时间：首帧含驱动 JIT，跳过前 3 帧再看。 ----
    enum { N = 40 };
    double ms[N];
    for (int i = 0; i < N; i++) {
        uint64_t u = ui_gpu_render(g, &q, 1u, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, 0.0f, 0u);
        ms[i] = (double)u / 1000.0;
    }
    double sum = 0.0, best = 1e9, worst = 0.0;
    int cnt = 0;
    for (int i = 3; i < N; i++) {
        sum += ms[i];
        if (ms[i] < best) best = ms[i];
        if (ms[i] > worst) worst = ms[i];
        cnt++;
    }
    printf("\nframe time (1 quad, 256x256): frame0=%.3f ms  steady avg=%.3f ms  best=%.3f  worst=%.3f  (n=%d)\n",
           ms[0], sum / (double)cnt, best, worst, cnt);

    ui_gpu_destroy(g);

    printf("\n%s\n", fail ? "SMOKE FAILED" : "SMOKE PASSED");
    return fail;
}
