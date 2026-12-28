// verify/p20_atlasstat.c -- UI_D3D11_ATLAS_STAT 显存账（docs/README 未做第 ② 条）
//
// 这一项不改渲染，只回答一个问题：后端自己固定吃掉的显存有多大、口径是什么。
// 后端在每帧帧尾按 UI_D3D11_ATLAS_STAT=N 打一行到 stderr：
//   ui d3d11: atlas-stat frame=<k> dim=<D> r8=<D*D> rgba_tex=<0|1> rgba=<r8*4 或 0>
//             target=<px_w*px_h*4> total=<三者之和> rgba_uploads=<u> rgba_rows=<r> overlay=<0|1>
// 本探针只负责稳定地渲染 N 帧（每帧都真的走一次 render），数字由
// verify/p20_atlasstat.ps1 从 stderr 里抓、逐字段比对：
//   A1 CT 开（默认 BLOOD_UI_CLEARTYPE=1）+ STAT=1，2 帧
//        → 两行都 dim=2048 r8=4194304 rgba_tex=1 rgba=16777216
//          target=307200 total=21278720 frame=1 / frame=2
//   A2 CT 关（BLOOD_UI_CLEARTYPE=0）+ STAT=1，2 帧
//        → rgba_tex=0 rgba=0 total=4501504（惰性 RGBA 伴随图集不该被创建）
//   A3 不设 STAT → 一行都不许打（默认零开销）
//   A4 STAT=2 + 4 帧 → 只有 frame=2 / frame=4 两行（第 1/3 帧静默）
//
// Build: zig cc -target x86_64-windows-gnu -O2 -I <pkg>/ui -I <pkg>/ui/win -I src
//          -o build/p20_atlasstat.exe verify/p20_atlasstat.c build/p9_backend.c
//          build/text_win_ct.o -ld3d11 -ldxgi -ldwrite -lgdi32 -luser32 -lole32 -luuid
// Run:  build\p20_atlasstat.exe build\p20 4
#include <windows.h>
#include "ui_win.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W_PT 640u
#define H_PT 120u

static void fill_quad(QuadInst *q, float w, float h, float r, float g, float b) {
    memset(q, 0, sizeof(*q));
    q->rect = (blood_f32x4){ 0.0f, 0.0f, w, h };
    q->clip = (blood_f32x4){ 0.0f, 0.0f, 0.0f, 0.0f };
    q->kind = 0u;
    q->flags = 0u;
    q->radii = ui_f16x4(0.0f, 0.0f, 0.0f, 0.0f);
    q->border = ui_f16x4(0.0f, 0.0f, 0.0f, 0.0f);
    q->fill = ui_f16x4(r, g, b, 1.0f);
    q->second_ink = ui_f16x4(0.0f, 0.0f, 0.0f, 0.0f);
    q->shadow = ui_f16x4(0.0f, 0.0f, 0.0f, 0.0f);
}

int main(int argc, char **argv) {
    const char *prefix = (argc > 1) ? argv[1] : "build\\p20";
    int frames = (argc > 2) ? atoi(argv[2]) : 4;
    if (frames < 1) frames = 1;

    // 不许探针自己改 STAT：这一项的被测对象就是 env 解析本身，由外层脚本给。
    _putenv("UI_D3D11_SKIP_STATIC=0");   // 每帧都真的重画
    _putenv("UI_D3D11_DIRTY=0");

    const char *s = "显存账 atlas 0123 ABC abc 中文";
    uint32_t len = (uint32_t)strlen(s);
    uint8_t *text = (uint8_t *)malloc(1u << 16);
    if (!text) return 1;
    memcpy(text, s, len);

    UiWinSurface surf;
    memset(&surf, 0, sizeof(surf));
    surf.kind = UI_WIN_SURFACE_HEADLESS;

    UiGpu *g = ui_gpu_create(&surf, W_PT, H_PT, 1.0f);
    if (!g) { printf("FAIL ui_gpu_create\n"); return 1; }
    ui_gpu_refresh_cleartype();

    QuadInst q[1];
    fill_quad(&q[0], (float)W_PT, (float)H_PT, 0.96f, 0.96f, 0.96f);

    ClipRect clips[1];
    memset(clips, 0, sizeof(clips));
    clips[0].rect = (blood_f32x4){ 0.0f, 0.0f, (float)W_PT, (float)H_PT };
    clips[0].radii = (blood_f32x4){ 0.0f, 0.0f, 0.0f, 0.0f };

    TextRun run;
    memset(&run, 0, sizeof(run));
    run.rect = (blood_f32x4){ 8.0f, 12.0f, (float)(W_PT - 16u), 64.0f };
    run.clip = (blood_f32x4){ 0.0f, 0.0f, (float)W_PT, (float)H_PT };
    run.byte_off = 0u;
    run.byte_len = len;
    run.size_milli = (uint16_t)(14 * 16);
    run.face = 0u;
    run.align = UI_RUN_ON_LIGHT;
    run.rgba[0] = 128u; run.rgba[1] = 128u; run.rgba[2] = 128u; run.rgba[3] = 255u;

    size_t total = (size_t)W_PT * H_PT * 4u;
    uint8_t *dst = (uint8_t *)malloc(total);
    if (!dst) { ui_gpu_destroy(g); free(text); return 1; }

    for (int i = 0; i < frames; i++) {
        q[0].fill = ui_f16x4(0.96f, 0.96f, 0.96f, 1.0f);
        uint64_t us = ui_gpu_render(g, q, 1u, NULL, 0u, &run, 1u, text, len,
                                    NULL, 0u, NULL, 0u, clips, 1u, 0.0f, 0u);
        if (us == 0u) { printf("FAIL render frame=%d\n", i + 1); ui_gpu_destroy(g); return 1; }
        if (ui_gpu_read_pixels(g, dst, (uint64_t)total) != (uint64_t)total) {
            printf("FAIL readback frame=%d\n", i + 1);
            ui_gpu_destroy(g);
            return 1;
        }
    }

    char path[512];
    snprintf(path, sizeof(path), "%s_last.png", prefix);
    ui_gpu_save_png(g, path);

    free(dst);
    ui_gpu_destroy(g);
    free(text);
    printf("FRAMES=%d\n", frames);
    printf("P20PROBE=OK\n");
    return 0;
}