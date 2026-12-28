// verify/p12_phase.c -- myzig#30 第 4 项：4 个横向亚像素相位的真实命中率
//
// 场景：一页 8 行中文正文（13/14/16px 混排，共用同一份字形缓存无关紧要，每档字号各自量化），
// 起点 x 分两种：整数 10.0 / 半像素 10.5，用来回答"UI 起点是整数时相位是否恒 0"。
// 统计来自插桩版 text_win_stat.c：落字相位直方图、CT 条目相位直方图、逐字形亚像素占比直方图。
//
// Build: zig cc -target x86_64-windows-gnu -O2 -I <pkg>/ui -I <pkg>/ui/win -I src
//          -o build/p12_phase.exe verify/p12_phase.c build/p9_backend.c build/text_win_stat.o
//          -ld3d11 -ldxgi -ldwrite -lgdi32 -luser32 -lole32 -luuid
#include <windows.h>
#include "ui_win.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W_PT 900u
#define H_PT 430u
#define MAX_LINE 8

void ui_text_stat_dump(void);

static const char *g_lines[MAX_LINE] = {
    "字体清晰度对照：中文字形在亚像素渲染下的横向采样分布，正文与小字混排。",
    "永国一二三中文字体清晰度 H m b g 0123 ABC abc 边缘与笔画粗细。",
    "行内包含数字 2026-12-27 与英文 ClearType subpixel RGB 三通道采样示意。",
    "第二段正文：同一行里中文、数字、英文混排，用来观察笔位小数的累计。",
    "短行：确定 取消 保存 删除 设置 关于 返回 应用 冻结 解冻",
    "极扁字陷阱行：二 三 一 十 土 工（13px 下内圈可能全空）",
    "标点与括号：（）【】《》「」，。；：！？——…… 混排。",
    "最后一行用来把行数撑到八行，观察不同基线下相位是否同样分散。",
};

typedef struct { uint32_t off, len; } Slice;

static int utf8_len(const char *s) { return (int)strlen(s); }

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    _putenv("UI_D3D11_SKIP_STATIC=0");
    _putenv("UI_D3D11_DIRTY=0");

    const char *names[2] = { "x=10.0(整数起点)", "x=10.5(半像素起点)" };
    const float xs[2] = { 10.0f, 10.5f };
    const int sizes[3] = { 13, 14, 16 };

    for (int sc = 0; sc < 2; sc++) {
        uint8_t *blob = (uint8_t *)malloc(1u << 14);
        if (!blob) return 1;
        Slice sl[MAX_LINE];
        uint32_t used = 0u;
        for (int i = 0; i < MAX_LINE; i++) {
            int n = utf8_len(g_lines[i]);
            memcpy(blob + used, g_lines[i], (size_t)n);
            sl[i].off = used;
            sl[i].len = (uint32_t)n;
            used += (uint32_t)n;
            blob[used++] = '\n';
        }

        UiWinSurface surf;
        memset(&surf, 0, sizeof(surf));
        surf.kind = UI_WIN_SURFACE_HEADLESS;
        surf.prefer_warp = false;
        surf.is_overlay = 0;

        UiGpu *g = ui_gpu_create(&surf, W_PT, H_PT, 1.0f);
        if (!g) { printf("FAIL ui_gpu_create\n"); return 1; }

        QuadInst q;
        memset(&q, 0, sizeof(q));
        q.rect = (blood_f32x4){ 0.0f, 0.0f, (float)W_PT, (float)H_PT };
        q.clip = (blood_f32x4){ 0.0f, 0.0f, 0.0f, 0.0f };
        q.kind = 0u;
        q.radii = ui_f16x4(0.0f, 0.0f, 0.0f, 0.0f);
        q.border = ui_f16x4(0.0f, 0.0f, 0.0f, 0.0f);
        q.fill = ui_f16x4(0.96f, 0.96f, 0.96f, 1.0f);
        q.second_ink = ui_f16x4(0.0f, 0.0f, 0.0f, 0.0f);
        q.shadow = ui_f16x4(0.0f, 0.0f, 0.0f, 0.0f);

        TextRun runs[MAX_LINE];
        memset(runs, 0, sizeof(runs));
        for (int i = 0; i < MAX_LINE; i++) {
            runs[i].rect = (blood_f32x4){ xs[sc], (float)(6 + i * 48), (float)W_PT - xs[sc] - 10.0f, (float)(sizes[i % 3] + 8) };
            runs[i].clip = (blood_f32x4){ 0.0f, 0.0f, (float)W_PT, (float)H_PT };
            runs[i].byte_off = sl[i].off;
            runs[i].byte_len = sl[i].len;
            runs[i].size_milli = (uint16_t)(sizes[i % 3] * 16);
            runs[i].face = 0u;
            runs[i].align = UI_RUN_ON_LIGHT;
            runs[i].rgba[0] = 23u; runs[i].rgba[1] = 23u; runs[i].rgba[2] = 29u; runs[i].rgba[3] = 255u;
        }

        ClipRect clip0;
        memset(&clip0, 0, sizeof(clip0));
        clip0.rect = (blood_f32x4){ 0.0f, 0.0f, (float)W_PT, (float)H_PT };
        clip0.radii = (blood_f32x4){ 0.0f, 0.0f, 0.0f, 0.0f };

        _putenv("BLOOD_UI_CLEARTYPE=1");
        ui_gpu_refresh_cleartype();
        printf("\n===== 场景 %d：%s =====\n", sc, names[sc]);
        ui_gpu_render(g, &q, 1u, NULL, 0u, runs, MAX_LINE, blob, used, NULL, 0u, NULL, 0u, &clip0, 1u, 0.0f, 0u);
        ui_text_stat_dump();

        ui_gpu_destroy(g);
        free(blob);
    }

    printf("P12=OK\n");
    return 0;
}
