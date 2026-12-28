// verify/p15_uploadcost.c -- 「ClearType 首帧 16 MB 上载」到底多贵（真实 D3D11 设备实测）
//
// 回答 docs/27 §11 遗留的第 6 项：
//   1) 2048² RGBA8 伴随图集整张上载（16 MB）与 R8 图集（4 MB）在一次 flush 内的墙钟代价；
//   2) 若改成按行带分帧上载，单帧峰值（一次带 + 一次 flush/poll）是多少，能否进 16.7 ms 预算；
//   3) 空 flush 开销作为基线，避免把 Submit/Poll 的开销算到数据拷贝头上。
//
// 口径：每项 = UpdateSubresource（可无）+ End(EVENT) + Flush + 轮询到完成 的墙钟时间，
// 单位 ms；多次重复取中位数并给 min/max。cpu 列只统计 UpdateSubresource 自身耗时。
// 分带项用「带序轮转」采样，避免只测第一条带带来的缓存偏置。
//
// Build:
//   zig cc -target x86_64-windows-gnu -O2 -o build\p15_uploadcost.exe verify\p15_uploadcost.c -ld3d11 -ldxgi -luuid
// Run:
//   build\p15_uploadcost.exe [reps]     （默认 15）
#ifndef COBJMACROS
#define COBJMACROS
#endif
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DIM 2048u
#define REP_DEFAULT 15

static double now_us(void) {
    static LARGE_INTEGER f;
    static int init = 0;
    LARGE_INTEGER c;
    if (!init) { QueryPerformanceFrequency(&f); init = 1; }
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1e6 / (double)f.QuadPart;
}

static int cmp_d(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static double median_of(double *v, int n) {
    if (n <= 0) return 0.0;
    double *t = (double *)malloc(sizeof(double) * (size_t)n);
    memcpy(t, v, sizeof(double) * (size_t)n);
    qsort(t, (size_t)n, sizeof(double), cmp_d);
    double m = (n & 1) ? t[n / 2] : 0.5 * (t[n / 2 - 1] + t[n / 2]);
    free(t);
    return m;
}

typedef struct {
    ID3D11Device *dev;
    ID3D11DeviceContext *ctx;
    ID3D11Query *ev;
} Gpu;

static int gpu_init(Gpu *g) {
    D3D_FEATURE_LEVEL fl;
    D3D_FEATURE_LEVEL want[3] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };
    HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                   want, 3, D3D11_SDK_VERSION, &g->dev, &fl, &g->ctx);
    if (FAILED(hr) || !g->dev) { printf("FAIL D3D11CreateDevice hr=0x%08lx\n", (unsigned long)hr); return 0; }
    D3D11_QUERY_DESC qd = { D3D11_QUERY_EVENT, 0u };
    if (FAILED(ID3D11Device_CreateQuery(g->dev, &qd, &g->ev)) || !g->ev) { printf("FAIL CreateQuery\n"); return 0; }
    printf("device fl=0x%x\n", (unsigned)fl);
    return 1;
}

static ID3D11Texture2D *make_tex(Gpu *g, DXGI_FORMAT fmt) {
    D3D11_TEXTURE2D_DESC td;
    memset(&td, 0, sizeof(td));
    td.Width = DIM; td.Height = DIM; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = fmt; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D *tex = NULL;
    if (FAILED(ID3D11Device_CreateTexture2D(g->dev, &td, NULL, &tex)) || !tex) {
        printf("FAIL CreateTexture2D fmt=%u\n", (unsigned)fmt);
        return NULL;
    }
    return tex;
}

// 一次「上载 + 落地」：rows==0 表示不做更新（只量 flush/poll 基线）
static double submit_and_wait(Gpu *g, ID3D11Texture2D *tex, const uint8_t *src, UINT row_bytes,
                              UINT y0, UINT rows, double *cpu) {
    double t0 = now_us();
    if (rows) {
        D3D11_BOX box = { 0u, y0, 0u, DIM, y0 + rows, 1u };
        ID3D11DeviceContext_UpdateSubresource(g->ctx, (ID3D11Resource *)tex, 0u, &box,
                                              src + (size_t)y0 * row_bytes, row_bytes, 0u);
    }
    double t1 = now_us();
    ID3D11DeviceContext_End(g->ctx, (ID3D11Asynchronous *)g->ev);
    ID3D11DeviceContext_Flush(g->ctx);
    while (ID3D11DeviceContext_GetData(g->ctx, (ID3D11Asynchronous *)g->ev, NULL, 0u, 0u) == S_FALSE) {
        YieldProcessor();
    }
    double t2 = now_us();
    if (cpu) *cpu = t1 - t0;
    return t2 - t0;
}

static void print_row(const char *label, const char *mode, double *v, int n, double cpu_med) {
    double mn = v[0], mx = v[0];
    for (int i = 1; i < n; i++) { if (v[i] < mn) mn = v[i]; if (v[i] > mx) mx = v[i]; }
    printf("%-10s %-14s med=%6.2f ms  min=%6.2f  max=%6.2f   cpu=%7.1f us\n",
           label, mode, median_of(v, n) / 1000.0, mn / 1000.0, mx / 1000.0, cpu_med);
}

int main(int argc, char **argv) {
    int reps = (argc > 1) ? atoi(argv[1]) : REP_DEFAULT;
    if (reps < 3) reps = 3;
    if (reps > 200) reps = 200;

    Gpu g; memset(&g, 0, sizeof(g));
    if (!gpu_init(&g)) return 1;

    const size_t rgba_bytes = (size_t)DIM * DIM * 4u;
    const size_t a8_bytes = (size_t)DIM * DIM;
    uint8_t *rgba = (uint8_t *)malloc(rgba_bytes);
    uint8_t *a8 = (uint8_t *)malloc(a8_bytes);
    if (!rgba || !a8) { printf("oom\n"); return 1; }
    for (UINT y = 0; y < DIM; y++) {
        for (UINT x = 0; x < DIM; x++) {
            uint8_t v = (uint8_t)(((x * 31u + y * 17u) ^ (x >> 3)) & 0xFFu);
            a8[(size_t)y * DIM + x] = v;
            uint8_t *p = rgba + ((size_t)y * DIM + x) * 4u;
            p[0] = v; p[1] = (uint8_t)(255u - v); p[2] = v; p[3] = 255u;
        }
    }
    ID3D11Texture2D *tex_rgba = make_tex(&g, DXGI_FORMAT_B8G8R8A8_UNORM);
    ID3D11Texture2D *tex_a8 = make_tex(&g, DXGI_FORMAT_R8_UNORM);
    if (!tex_rgba || !tex_a8) return 1;

    double *v = (double *)malloc(sizeof(double) * (size_t)reps);
    double c = 0.0;

    printf("dim=%u reps=%d  rgba=16.0 MB  a8=4.0 MB\n", DIM, reps);

    for (int i = 0; i < reps; i++) v[i] = submit_and_wait(&g, tex_a8, a8, DIM, 0u, 0u, &c);
    print_row("baseline", "flush only", v, reps, 0.0);

    for (int i = 0; i < reps; i++) v[i] = submit_and_wait(&g, tex_rgba, rgba, DIM * 4u, 0u, DIM, &c);
    print_row("RGBA 16MB", "full upload", v, reps, c);

    for (int i = 0; i < reps; i++) v[i] = submit_and_wait(&g, tex_a8, a8, DIM, 0u, DIM, &c);
    print_row("R8 4MB", "full upload", v, reps, c);

    for (int i = 0; i < reps; i++) {
        UINT band = (UINT)i % 16u;
        v[i] = submit_and_wait(&g, tex_rgba, rgba, DIM * 4u, band * 128u, 128u, &c);
    }
    print_row("RGBA 16MB", "band 128 rows", v, reps, c);

    for (int i = 0; i < reps; i++) {
        UINT band = (UINT)i % 4u;
        v[i] = submit_and_wait(&g, tex_rgba, rgba, DIM * 4u, band * 512u, 512u, &c);
    }
    print_row("RGBA 16MB", "band 512 rows", v, reps, c);

    for (int i = 0; i < reps; i++) {
        UINT band = (UINT)i % 16u;
        v[i] = submit_and_wait(&g, tex_a8, a8, DIM, band * 128u, 128u, &c);
    }
    print_row("R8 4MB", "band 128 rows", v, reps, c);

    // 3) 同一帧内切成多次调用（不跨帧，语义不变）：验证「单次超大 UpdateSubresource」是不是病根
    for (int i = 0; i < reps; i++) {
        double t0 = now_us(), submit = 0.0;
        for (UINT k = 0; k < 4u; k++) {
            D3D11_BOX box = { 0u, k * 512u, 0u, DIM, (k + 1u) * 512u, 1u };
            double a0 = now_us();
            ID3D11DeviceContext_UpdateSubresource(g.ctx, (ID3D11Resource *)tex_rgba, 0u, &box,
                                                  rgba + (size_t)(k * 512u) * DIM * 4u, DIM * 4u, 0u);
            submit += now_us() - a0;
        }
        ID3D11DeviceContext_End(g.ctx, (ID3D11Asynchronous *)g.ev);
        ID3D11DeviceContext_Flush(g.ctx);
        while (ID3D11DeviceContext_GetData(g.ctx, (ID3D11Asynchronous *)g.ev, NULL, 0u, 0u) == S_FALSE) {
            YieldProcessor();
        }
        v[i] = now_us() - t0;
        c = submit;
    }
    print_row("RGBA 16MB", "4 x 4MB/1frame", v, reps, c);

    for (int i = 0; i < reps; i++) {
        double t0 = now_us(), submit = 0.0;
        for (UINT k = 0; k < 16u; k++) {
            D3D11_BOX box = { 0u, k * 128u, 0u, DIM, (k + 1u) * 128u, 1u };
            double a0 = now_us();
            ID3D11DeviceContext_UpdateSubresource(g.ctx, (ID3D11Resource *)tex_rgba, 0u, &box,
                                                  rgba + (size_t)(k * 128u) * DIM * 4u, DIM * 4u, 0u);
            submit += now_us() - a0;
        }
        ID3D11DeviceContext_End(g.ctx, (ID3D11Asynchronous *)g.ev);
        ID3D11DeviceContext_Flush(g.ctx);
        while (ID3D11DeviceContext_GetData(g.ctx, (ID3D11Asynchronous *)g.ev, NULL, 0u, 0u) == S_FALSE) {
            YieldProcessor();
        }
        v[i] = now_us() - t0;
        c = submit;
    }
    print_row("RGBA 16MB", "16 x 1MB/1frame", v, reps, c);

    ID3D11Texture2D_Release(tex_rgba);
    ID3D11Texture2D_Release(tex_a8);
    ID3D11Query_Release(g.ev);
    ID3D11DeviceContext_Release(g.ctx);
    ID3D11Device_Release(g.dev);
    free(rgba); free(a8); free(v);
    printf("P15=DONE\n");
    return 0;
}
