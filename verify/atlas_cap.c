// verify/atlas_cap.c -- measures the REAL UI_ATLAS_DIM occupancy of upstream's text
// rasterizer (pkg/ui/win/text_win.c) for a corpus x font-size matrix.
//
// Why: docs/07 section 10 assumed the atlas is uploaded per glyph; reading text_win.c
// shows dirty rows are merged into one span per frame, so the open question is not upload
// count but CAPACITY: how many rows a realistic corpus really consumes at each size, and
// when shelf packing overflows (atlas_full -> forget_glyphs -> re-rasterize churn).
//
// Build (no Blood toolchain needed, text_win.c compiles standalone):
//   zig cc -target x86_64-windows-gnu -O2 -c -I pkg -I pkg/ui -I pkg/ui/win `
//       -o build\text_win_up.o pkg\ui\win\text_win.c
//   zig cc -target x86_64-windows-gnu -O2 -I pkg -I pkg/ui -I pkg/ui/win `
//       -o build\atlas_cap.exe verify\atlas_cap.c build\text_win_up.o `
//       -ldwrite -lgdi32 -luser32 -lole32 -luuid
//
// Env: AC_CORPUS=latin|cjk|mixed (default cjk)
//      AC_COUNT=<unique chars>   (default 3000)
//      AC_SIZES=13,16,20,32      (default)
//      AC_CHUNK=<chars per run>  (default 1000; one huge run hits the per-run glyph cap)
//      AC_SCALE=1.0
//
// Reported per size: glyphs emitted, dirty row span (what a frame uploads), atlas
// high-water rows (real occupancy after this size, found by scanning the atlas for the
// last non-empty row), ink pixels, and glyphs dropped by the per-run cap or atlas_full.
#include "ui_win.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DIM UI_ATLAS_DIM
#define OUT_CAP 20000u
#define CLIP_CAP 128u
#define RUN_CAP 128u

static uint32_t utf8_put(uint8_t *b, uint32_t cp) {
    if (cp < 0x80) { b[0] = (uint8_t)cp; return 1; }
    if (cp < 0x800) { b[0] = (uint8_t)(0xC0 | (cp >> 6)); b[1] = (uint8_t)(0x80 | (cp & 0x3F)); return 2; }
    b[0] = (uint8_t)(0xE0 | (cp >> 12));
    b[1] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
    b[2] = (uint8_t)(0x80 | (cp & 0x3F));
    return 3;
}

int main(void) {
    const char *corpus = getenv("AC_CORPUS");
    if (!corpus || !*corpus) corpus = "cjk";
    uint32_t want = getenv("AC_COUNT") ? (uint32_t)atoi(getenv("AC_COUNT")) : 3000u;
    const char *sizes = getenv("AC_SIZES");
    if (!sizes || !*sizes) sizes = "13,16,20,32";
    uint32_t chunk = getenv("AC_CHUNK") ? (uint32_t)atoi(getenv("AC_CHUNK")) : 1000u;
    float scale = getenv("AC_SCALE") ? (float)atof(getenv("AC_SCALE")) : 1.0f;
    if (want > 20000u) want = 20000u;
    if (chunk == 0u) chunk = 1000u;

    uint8_t *text = (uint8_t *)malloc(8u << 20);
    uint32_t *coff = (uint32_t *)malloc(sizeof(uint32_t) * (want + 2u));
    GlyphInst *g = (GlyphInst *)malloc(sizeof(GlyphInst) * OUT_CAP);
    static ClipRect clips[CLIP_CAP];
    static TextRun runs[RUN_CAP];
    if (!text || !coff || !g) { printf("oom\n"); return 1; }

    uint32_t len = 0, chars = 0;
    int cjk = strcmp(corpus, "cjk") == 0;
    int mixed = strcmp(corpus, "mixed") == 0;
    for (uint32_t i = 0; i < want; i++) {
        uint32_t cp;
        if (cjk) cp = 0x4E00u + i;                       // CJK Unified Ideographs
        else if (mixed) cp = (i & 1u) ? (0x4E00u + (i >> 1)) : (0x21u + (i >> 1) % 94u);
        else cp = 0x21u + (i % 94u);                     // printable ASCII
        coff[chars] = len;
        len += utf8_put(text + len, cp);
        chars++;
    }
    coff[chars] = len;

    UiText *t = ui_text_create(scale);
    if (!t) { printf("ui_text_create failed\n"); return 1; }
    printf("corpus=%s chars=%u bytes=%u dim=%u scale=%.2f chunk=%u\n",
           corpus, chars, len, DIM, scale, chunk);

    char buf[256];
    strncpy(buf, sizes, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = 0;
    for (char *tok = strtok(buf, ","); tok; tok = strtok(NULL, ",")) {
        uint32_t px = (uint32_t)atoi(tok);
        if (!px) continue;
        uint32_t nruns = 0;
        for (uint32_t c0 = 0; c0 < chars && nruns < RUN_CAP; c0 += chunk) {
            uint32_t c1 = c0 + chunk < chars ? c0 + chunk : chars;
            TextRun *r = &runs[nruns++];
            memset(r, 0, sizeof(*r));
            r->rect = (blood_f32x4){0.0f, 0.0f, 200000.0f, 200000.0f};
            r->clip = (blood_f32x4){0.0f, 0.0f, 200000.0f, 200000.0f};
            r->byte_off = coff[c0];
            r->byte_len = coff[c1] - coff[c0];
            r->size_milli = (uint16_t)(px * 16u); // milli-POINTS: text_win.c does size_pt = milli/16
            r->face = 0;
            r->align = 0;
            r->rgba[0] = r->rgba[1] = r->rgba[2] = r->rgba[3] = 255;
        }
        // A clip slot is mandatory per run: text_shape_impl drops runs when the clip
        // table is NULL or has zero capacity.
        uint32_t clip_count = 0;
        uint32_t ng = ui_text_shape(t, runs, nruns, text, len, false, g, 0, OUT_CAP,
                                    clips, &clip_count, CLIP_CAP, 0);
        uint32_t y0 = 0, y1 = 0;
        bool dirty = ui_text_take_dirty(t, &y0, &y1);
        const uint8_t *atlas = ui_text_atlas(t);
        uint32_t high = 0;
        uint64_t nz = 0;
        for (uint32_t y = 0; y < DIM; y++) {
            const uint8_t *row = atlas + (size_t)y * DIM;
            uint32_t row_nz = 0;
            for (uint32_t x = 0; x < DIM; x++) row_nz += row[x] != 0;
            if (row_nz) { high = y + 1; nz += row_nz; }
        }
        printf("size=%2upx runs=%u glyphs=%5u dirty=%d span=[%u,%u) rows=%5u "
               "upload_bytes=%8u high_water=%5u (%5.1f%%) ink_px=%9llu dropped=%u\n",
               px, nruns, ng, (int)dirty, y0, y1, dirty ? (y1 - y0) : 0u,
               dirty ? (y1 - y0) * DIM : 0u, high, 100.0 * high / DIM,
               (unsigned long long)nz, chars > ng ? chars - ng : 0u);
        fflush(stdout);
    }
    ui_text_destroy(t);
    free(g);
    free(coff);
    free(text);
    return 0;
}
