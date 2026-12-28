// 后端的真实规模性能测试：1366x768、1200 个 quad（40x30 网格）、240 帧。
//
// 与 docs/02 里的 A3（裸 D3D11 路径，5.2ms/帧）同一个场景，便于直接对比：
// A3 是最小路径（无混合、无 clip、无阴影、无文字），这里走的是完整后端代码
// （分区、常量缓冲、动态缓冲 Map、状态切换），但仍然是全 Opaque 混合路径。
//
// 报告两个数：
//   p50 CPU 提交耗时 —— 异步提交给驱动的开销
//   end-to-end GPU  —— 连续提交 N 帧后强制同步一次的墙钟时间 / 帧数，代表 GPU 真实吞吐
//
// Build:
//   zig cc -O2 -I src -I src\win -o build\bench_backend.exe ^
//       verify\bench_backend.c verify\text_stub.c src\win\d3d11_win.c -ld3d11 -ldxgi

#include "ui_win.h"

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 1366u
#define H 768u
#define COLS 40u
#define ROWS 30u
#define QUADS (COLS * ROWS)
#define FRAMES 240

static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x < y) ? -1 : (x > y) ? 1 : 0;
}

int main(void)
{
    UiWinSurface surf;
    memset(&surf, 0, sizeof(surf));
    surf.kind = UI_WIN_SURFACE_HEADLESS;

    // 这是"纯提交能力"压测：每帧入参完全相同，若放任 M1 静态帧跳过，
    // 240 帧会被全部跳过，测出的就不是提交开销了。显式关掉。
    _putenv_s("UI_D3D11_SKIP_STATIC", "0");
    _putenv_s("UI_D3D11_DIRTY", "0");   // M2 同理：要量整帧提交基准，局部重绘必须关

    UiGpu *g = ui_gpu_create(&surf, W, H, 1.0f);
    if (!g) {
        printf("FAIL: ui_gpu_create\n");
        return 1;
    }

    QuadInst *q = calloc(QUADS, sizeof(QuadInst));
    if (!q) return 1;
    float cw = (float)W / (float)COLS;
    float ch = (float)H / (float)ROWS;
    for (uint32_t y = 0u; y < ROWS; y++) {
        for (uint32_t x = 0u; x < COLS; x++) {
            QuadInst *p = &q[y * COLS + x];
            memset(p, 0, sizeof(*p));
            p->rect = (blood_f32x4){ (float)x * cw + 1.0f, (float)y * ch + 1.0f, cw - 2.0f, ch - 2.0f };
            p->clip = (blood_f32x4){ 0.0f, 0.0f, 0.0f, 0.0f };
            p->kind = 0u;
            p->flags = 0u;
            float r = (float)(x % 2u);
            float gg = (float)(y % 2u);
            p->fill = ui_f16x4(r, gg, 0.5f, 1.0f);
            p->radii = ui_f16x4(0.0f, 0.0f, 0.0f, 0.0f);
            p->border = ui_f16x4(0.0f, 0.0f, 0.0f, 0.0f);
            p->second_ink = ui_f16x4(0.0f, 0.0f, 0.0f, 0.0f);
            p->shadow = ui_f16x4(0.0f, 0.0f, 0.0f, 0.0f);
        }
    }

    // 预热 10 帧（驱动 JIT / 缓冲首次分配）
    for (int i = 0; i < 10; i++) {
        ui_gpu_render(g, q, QUADS, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, 0.0f, 0u);
    }

    double *ms = calloc(FRAMES, sizeof(double));
    if (!ms) return 1;
    for (int i = 0; i < FRAMES; i++) {
        uint64_t us = ui_gpu_render(g, q, QUADS, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, 0.0f, 0u);
        ms[i] = (double)us / 1000.0;
    }

    // 端到端吞吐：连续提交 FRAMES 帧，最后强制同步一次。
    double gpu_ms_per_frame = 0.0;
    {
        LARGE_INTEGER freq, t0, t1;
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&t0);
        for (int i = 0; i < FRAMES; i++) {
            ui_gpu_render(g, q, QUADS, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, 0.0f, 0u);
        }
        size_t total = (size_t)W * H * 4u;
        uint8_t *tmp = malloc(total);
        if (tmp) {
            ui_gpu_read_pixels(g, tmp, total);
            free(tmp);
        }
        QueryPerformanceCounter(&t1);
        gpu_ms_per_frame = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)freq.QuadPart / (double)FRAMES;
    }

    double *sorted = calloc(FRAMES, sizeof(double));
    memcpy(sorted, ms, (size_t)FRAMES * sizeof(double));
    qsort(sorted, FRAMES, sizeof(double), cmp_double);
    double sum = 0.0;
    for (int i = 0; i < FRAMES; i++) sum += ms[i];

    printf("scene: %ux%u, %u quads, %d frames (headless, full backend path)\n", W, H, QUADS, FRAMES);
    printf("cpu submit: avg=%.3f  p50=%.3f  p95=%.3f  best=%.3f  worst=%.3f ms\n",
           sum / (double)FRAMES, sorted[FRAMES / 2], sorted[(int)(FRAMES * 0.95)], sorted[0], sorted[FRAMES - 1]);
    printf("end-to-end GPU: %.3f ms/frame  => %.1f fps\n",
           gpu_ms_per_frame, 1000.0 / (gpu_ms_per_frame > 0.0 ? gpu_ms_per_frame : 1.0));

    // 正确性抽查：回读一帧，确认不是"什么都没画"。
    size_t total = (size_t)W * H * 4u;
    uint8_t *px = malloc(total);
    if (px) {
        if (ui_gpu_read_pixels(g, px, total) == total) {
            uint64_t nonbg = 0u;
            for (size_t i = 0; i < total; i += 4u) {
                if (!(px[i] == 24u && px[i + 1] == 22u && px[i + 2] == 22u)) nonbg++;
            }
            printf("readback: %llu non-background pixels of %u\n", (unsigned long long)nonbg, W * H);
        }
        free(px);
    }

    free(sorted);
    free(ms);
    free(q);
    ui_gpu_destroy(g);
    return 0;
}
