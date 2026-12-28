// verify/p8_ctatlas.c -- gate for docs/27 steps 1-2: prove the ClearType companion atlas is
// actually allocated, uploaded and (for overlay surfaces) suppressed, using the REAL backend
// (src/win/d3d11_win.c) with the REAL text rasterizer (upstream pkg/ui/win/text_win.c).
//
// Why this probe exists: the link test only proves `ui_gpu_refresh_cleartype` exists. The
// interesting failure modes are quieter -- companion atlas never allocated, allocated but empty,
// or allocated even for an overlay surface. All three are observable here from text-side state.
//
// Modes (one process, two surfaces):
//   A  headless + BLOOD_UI_CLEARTYPE=1  -> companion atlas must exist and be non-empty
//   B  headless + is_overlay=1          -> companion atlas must stay NULL (0 bytes, contract)
//
// Backend upload counters (C4) are printed by ui_gpu_destroy under UI_D3D11_ATLAS_STAT=1; the
// harness sets that env var itself, so the run's stderr carries uploads=<n> rows=<n>.
//
// Build (dev pkg headers, no Blood toolchain needed):
//   zig cc -target x86_64-windows-gnu -O2 -c -I <pkg> -I <pkg>/ui -I <pkg>/ui/win `
//       -o build/text_win_up.o <pkg>/ui/win/text_win.c
//   zig cc -target x86_64-windows-gnu -O2 -I <pkg> -I <pkg>/ui -I <pkg>/ui/win -I src `
//       -o build/p8_ctatlas.exe verify/p8_ctatlas.c src/win/d3d11_win.c build/text_win_up.o `
//       -ld3d11 -ldxgi -ldwrite -lgdi32 -luser32 -lole32 -luuid
#include <windows.h>
#include "ui_win.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W_PT 640u
#define H_PT 400u
#define CHARS 600u
#define RUN_CAP 8u
#define CLIP_CAP 16u

static uint32_t utf8_put(uint8_t *b, uint32_t cp) {
    b[0] = (uint8_t)(0xE0u | (cp >> 12));
    b[1] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
    b[2] = (uint8_t)(0x80u | (cp & 0x3Fu));
    return 3u;
}

typedef struct { uint32_t a8_high, rgba_high; uint64_t rgba_ink; } AtlasStats;

static AtlasStats scan_atlases(UiText *t) {
    AtlasStats st;
    memset(&st, 0, sizeof(st));
    const uint8_t *a8 = ui_text_atlas(t);
    if (a8) {
        for (uint32_t y = 0; y < UI_ATLAS_DIM; y++) {
            const uint8_t *row = a8 + (size_t)y * UI_ATLAS_DIM;
            uint32_t nz = 0;
            for (uint32_t x = 0; x < UI_ATLAS_DIM; x++) nz += row[x] != 0u;
            if (nz) st.a8_high = y + 1u;
        }
    }
    const uint8_t *rgba = ui_text_atlas_rgba(t);
    if (rgba) {
        for (uint32_t y = 0; y < UI_ATLAS_DIM; y++) {
            const uint8_t *row = rgba + (size_t)y * UI_ATLAS_DIM * 4u;
            uint64_t nz = 0;
            for (uint32_t x = 0; x < UI_ATLAS_DIM; x++) {
                const uint8_t *p = row + (size_t)x * 4u;
                if (p[0] | p[1] | p[2] | p[3]) nz++;
            }
            if (nz) { st.rgba_high = y + 1u; st.rgba_ink += nz; }
        }
    }
    return st;
}

// One full frame: a run of CHARS CJK codepoints at the given milli-point size.
static int draw_text_frame(UiGpu *g, uint8_t *text, uint32_t len, TextRun *run, ClipRect *clips) {
    UiText *t = ui_gpu_text(g);
    if (!t) { printf("FAIL ui_gpu_text NULL\n"); return 0; }
    uint32_t clip_count = 1u;
    clips[0].rect = (blood_f32x4){ 0.0f, 0.0f, (float)W_PT, (float)H_PT };
    clips[0].radii = (blood_f32x4){ 0.0f, 0.0f, 0.0f, 0.0f };
    uint64_t us = ui_gpu_render(g, NULL, 0u, NULL, 0u, run, 1u, text, len,
                                NULL, 0u, NULL, 0u, clips, clip_count, 0.0f, 0u);
    printf("  render=%llu us\n", (unsigned long long)us);
    return us > 0uLL;
}

int main(void) {
    // 注意：SetEnvironmentVariableA 只改 Win32 环境块，MSVC/zig CRT 的 getenv 看不到它；
    // 后端用的是 getenv，所以这里必须走 _putenv（同时也会同步到环境块）。
    _putenv("UI_D3D11_ATLAS_STAT=1");   // backend prints companion-atlas counters at destroy

    uint8_t *text = (uint8_t *)malloc(8u << 20);
    if (!text) { printf("oom\n"); return 1; }
    uint32_t len = 0u;
    for (uint32_t i = 0; i < CHARS; i++) len += utf8_put(text + len, 0x4E00u + i);
    const char *pdf = getenv("P8_ENV");
    bool env_on = pdf && pdf[0] == '1';
    if (!env_on) _putenv("BLOOD_UI_CLEARTYPE=1");
    printf("env BLOOD_UI_CLEARTYPE=%s chars=%u bytes=%u\n",
           getenv("BLOOD_UI_CLEARTYPE") ? getenv("BLOOD_UI_CLEARTYPE") : "(unset)", CHARS, len);

    int fails = 0;

    for (int overlay = 0; overlay < 2; overlay++) {
        printf("== surface %s ==\n", overlay ? "B overlay=1" : "A overlay=0");
        UiWinSurface surf;
        memset(&surf, 0, sizeof(surf));
        surf.kind = UI_WIN_SURFACE_HEADLESS;
        surf.prefer_warp = false;
        surf.is_overlay = overlay ? 1 : 0;

        UiGpu *g = ui_gpu_create(&surf, W_PT, H_PT, 1.0f);
        if (!g) { printf("FAIL ui_gpu_create\n"); fails++; continue; }

        TextRun run;
        memset(&run, 0, sizeof(run));
        run.rect = (blood_f32x4){ 0.0f, 0.0f, (float)W_PT, (float)H_PT };
        run.clip = (blood_f32x4){ 0.0f, 0.0f, (float)W_PT, (float)H_PT };
        run.byte_off = 0u;
        run.byte_len = len;
        run.size_milli = (uint16_t)(14u * 16u);  // milli-POINTS (text_win.c: size_pt = milli/16)
        run.face = 0u;
        run.align = 0u;
        run.rgba[0] = run.rgba[1] = run.rgba[2] = run.rgba[3] = 255u;
        ClipRect clips[CLIP_CAP];
        memset(clips, 0, sizeof(clips));

        if (!draw_text_frame(g, text, len, &run, clips)) { printf("FAIL render\n"); fails++; }

        UiText *t = ui_gpu_text(g);
        AtlasStats st = scan_atlases(t);
        const uint8_t *rgba = ui_text_atlas_rgba(t);
        printf("  a8_high=%u rgba_ptr=%s rgba_high=%u rgba_ink=%llu\n",
               st.a8_high, rgba ? "nonnull" : "NULL", st.rgba_high,
               (unsigned long long)st.rgba_ink);

        if (st.a8_high == 0u) { printf("  FAIL A8 atlas empty (text never rasterized)\n"); fails++; }
        if (overlay) {
            if (rgba) { printf("  FAIL overlay allocated a companion atlas\n"); fails++; }
            else printf("  ok overlay: companion atlas 0 bytes\n");
        } else {
            if (!rgba) { printf("  FAIL non-overlay: companion atlas never allocated\n"); fails++; }
            else if (st.rgba_high == 0u) { printf("  FAIL companion atlas allocated but empty\n"); fails++; }
            else printf("  ok non-overlay: companion atlas rows=%u ink=%llu\n",
                        st.rgba_high, (unsigned long long)st.rgba_ink);
        }
        ui_gpu_destroy(g);
    }

    printf("CTATLAS=%s\n", fails == 0 ? "OK" : "NO");
    free(text);
    return fails == 0 ? 0 : 1;
}
