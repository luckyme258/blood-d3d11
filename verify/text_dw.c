// 真字形图集：用 GDI 的 GetGlyphOutlineW 栅格化，产 2048×2048 R8_UNORM 图集。
//
// 定位：这是**验证用的真字形源**，不是最终实现。
//   上游 pkg/ui/win/text_win.c 用 DirectWrite 做整形与栅格化，接它时只需把本文件替换掉；
//   本文件存在的意义是让 glyph 路径（图集上传 / UV / 采样 / 混合）在**不依赖 Blood 编译器**
//   的前提下拿到逐像素证据。
//
// 与上游的已知差异（接 text_win.c 时要重新校准，不要拿本文件的数字当上游行为）：
//   1. 只做单字节码（ASCII），不做 shaping（连字、字距调整、复杂脚本）
//   2. 只用一种字体（Consolas），不做 face 注册与字重回退
//   3. size_milli 按 /1000 解释成 pt，与上游的单位约定未核对
//   4. shape_band 只支持 want_band == 0（非分带路径）；分带需要上游的 band 约定
//
// 图集分配策略照 MyZig 的 src/d3d11_backend/atlas.zig 翻译（shelf + free_list best-fit）：
//   先顺着 shelf 往后排；放不下则从回收空洞里 best-fit 捡；面积相同优先取靠上的块
//   （同一 shelf 上的块更容易和邻居再合并，碎片长得慢）；小于 2px 的碎片不留。
//
// Build 时链接：-lgdi32 -luser32

#include "ui_win.h"

#include <windows.h>
#include <stdlib.h>
#include <string.h>

#define ATLAS_W   2048u
#define ATLAS_H   2048u
#define MAX_SLOTS 512u
#define MAX_FREES 256u

typedef struct Rect { uint32_t x, y, w, h; } Rect;

typedef struct GlyphSlot {
    uint32_t cp;          // 字符码
    uint32_t px;          // 字号（像素）
    uint32_t x, y, w, h;  // 图集里的位置
    int32_t  bearing_x;   // 相对笔位的左偏（像素）
    int32_t  bearing_y;   // 基线以上高度（像素）
    int32_t  advance;     // 前进宽度（像素）
    bool     valid;
} GlyphSlot;

struct UiText {
    float scale;
    uint8_t *atlas;

    // shelf 分配游标
    uint32_t cursor_x, cursor_y, shelf_h;
    // 回收空洞
    Rect free_list[MAX_FREES];
    uint32_t free_n;

    // 脏行范围（左闭右开）
    uint32_t dirty_y0, dirty_y1;
    bool dirty;

    // GDI 现场
    HDC dc;
    HFONT font;
    uint32_t cur_font_px;

    uint64_t hits, misses;
    GlyphSlot slots[MAX_SLOTS];
    uint32_t slot_n;
};

// ---------------------------------------------------------------- 图集分配

static void push_free(UiText *t, Rect r) {
    if (r.w == 0u || r.h == 0u) return;
    if (t->free_n >= MAX_FREES) return;   // 表满就丢弃，退化到只往后开 shelf
    t->free_list[t->free_n++] = r;
}

// 从空洞里 best-fit 捡一块，切出右侧与下侧的余量。
static bool take_free(UiText *t, uint32_t w, uint32_t h, Rect *out) {
    int best = -1;
    uint64_t best_area = ~0ull;
    for (uint32_t i = 0u; i < t->free_n; i++) {
        Rect f = t->free_list[i];
        if (f.w < w || f.h < h) continue;
        uint64_t area = (uint64_t)f.w * f.h;
        if (area < best_area || (area == best_area && best >= 0 && f.y < t->free_list[best].y)) {
            best = (int)i;
            best_area = area;
        }
    }
    if (best < 0) return false;
    Rect f = t->free_list[best];
    t->free_list[best] = t->free_list[--t->free_n];

    if (f.w - w >= 2u) push_free(t, (Rect){ f.x + w, f.y, f.w - w, h });
    if (f.h - h >= 2u) push_free(t, (Rect){ f.x, f.y + h, f.w, f.h - h });

    *out = (Rect){ f.x, f.y, w, h };
    return true;
}

// 顺着 shelf 往后排；当前 shelf 放不下就另起一行。
static bool advance_cursor(UiText *t, uint32_t w, uint32_t h, Rect *out) {
    if (w > ATLAS_W || h > ATLAS_H) return false;
    if (t->cursor_x + w > ATLAS_W) {              // 换行
        t->cursor_y += t->shelf_h;
        t->cursor_x = 0u;
        t->shelf_h = 0u;
    }
    if (t->cursor_y + h > ATLAS_H) return false;  // 图集满
    *out = (Rect){ t->cursor_x, t->cursor_y, w, h };
    t->cursor_x += w;
    if (h > t->shelf_h) t->shelf_h = h;
    return true;
}

static bool alloc_block(UiText *t, uint32_t w, uint32_t h, Rect *out) {
    if (w == 0u || h == 0u) return false;
    if (take_free(t, w, h, out)) return true;
    return advance_cursor(t, w, h, out);
}

static void mark_dirty_rows(UiText *t, uint32_t y0, uint32_t y1) {
    if (!t->dirty) {
        t->dirty_y0 = y0;
        t->dirty_y1 = y1;
        t->dirty = true;
    } else {
        if (y0 < t->dirty_y0) t->dirty_y0 = y0;
        if (y1 > t->dirty_y1) t->dirty_y1 = y1;
    }
}

// ---------------------------------------------------------------- GDI 字体

static bool select_font(UiText *t, uint32_t px) {
    if (t->font && t->cur_font_px == px) return true;
    if (t->font) { DeleteObject(t->font); t->font = NULL; }

    // CONSolas：Win11 必带，等宽，字形简单，便于判据。
    t->font = CreateFontW(-(int)px, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                          DEFAULT_CHARSET, OUT_TT_ONLY_PRECIS, CLIP_DEFAULT_PRECIS,
                          ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Consolas");
    if (!t->font) return false;
    SelectObject(t->dc, t->font);
    t->cur_font_px = px;
    return true;
}

// 在缓存里找 (cp, px)；没有就栅格化并写进图集。
static const GlyphSlot *find_or_add(UiText *t, uint32_t cp, uint32_t px) {
    for (uint32_t i = 0u; i < t->slot_n; i++) {
        if (t->slots[i].valid && t->slots[i].cp == cp && t->slots[i].px == px) {
            t->hits++;
            return &t->slots[i];
        }
    }
    if (t->slot_n >= MAX_SLOTS) return NULL;
    if (!select_font(t, px)) return NULL;

    GLYPHMETRICS gm;
    MAT2 mat;
    memset(&mat, 0, sizeof(mat));
    mat.eM11.value = 1;   // 16.16 定点，identity
    mat.eM22.value = 1;

    DWORD need = GetGlyphOutlineW(t->dc, cp, GGO_GRAY8_BITMAP, &gm, 0u, NULL, &mat);
    if (need == GDI_ERROR) return NULL;

    GlyphSlot *s = &t->slots[t->slot_n];
    memset(s, 0, sizeof(*s));
    s->cp = cp;
    s->px = px;
    s->advance = gm.gmCellIncX;
    s->bearing_x = gm.gmptGlyphOrigin.x;
    s->bearing_y = gm.gmptGlyphOrigin.y;

    if (need > 0u && gm.gmBlackBoxX > 0u && gm.gmBlackBoxY > 0u) {
        uint8_t *bits = malloc(need);
        if (!bits) return NULL;
        DWORD got = GetGlyphOutlineW(t->dc, cp, GGO_GRAY8_BITMAP, &gm, need, bits, &mat);
        if (got == GDI_ERROR) { free(bits); return NULL; }

        Rect r;
        if (!alloc_block(t, gm.gmBlackBoxX, gm.gmBlackBoxY, &r)) { free(bits); return NULL; }

        // GGO_GRAY8_BITMAP 是 0..64 的灰度，映射到 0..255；每行按 4 字节对齐。
        const uint32_t pitch = ((gm.gmBlackBoxX + 3u) & ~3u);
        for (uint32_t y = 0u; y < gm.gmBlackBoxY; y++) {
            const uint8_t *src = bits + (size_t)y * pitch;
            uint8_t *dst = t->atlas + (size_t)(r.y + y) * ATLAS_W + r.x;
            for (uint32_t x = 0u; x < gm.gmBlackBoxX; x++) {
                uint32_t v = src[x];
                dst[x] = (uint8_t)((v * 255u + 32u) / 64u);
            }
        }
        free(bits);

        s->x = r.x; s->y = r.y; s->w = r.w; s->h = r.h;
        mark_dirty_rows(t, r.y, r.y + r.h);
    }

    s->valid = true;
    t->slot_n++;
    t->misses++;
    return s;
}

// ---------------------------------------------------------------- 对外接口

UiText *ui_text_create(float scale) {
    UiText *t = calloc(1u, sizeof(UiText));
    if (!t) return NULL;
    t->scale = (scale > 0.0f) ? scale : 1.0f;
    t->atlas = calloc((size_t)ATLAS_W * ATLAS_H, 1u);
    if (!t->atlas) { free(t); return NULL; }
    t->dc = CreateCompatibleDC(NULL);
    if (!t->dc) { free(t->atlas); free(t); return NULL; }
    return t;
}

void ui_text_destroy(UiText *t) {
    if (!t) return;
    if (t->font) DeleteObject(t->font);
    if (t->dc) DeleteDC(t->dc);
    free(t->atlas);
    free(t);
}

void ui_text_set_scale(UiText *t, float scale) {
    if (t && scale > 0.0f) t->scale = scale;
}

void ui_text_begin_frame(UiText *t) { (void)t; }

bool ui_text_register_face(UiText *t, uint32_t face, const uint8_t *spec, uint64_t spec_len, uint32_t weight) {
    (void)spec; (void)spec_len; (void)weight;
    // 单一字体：只承认 face 0，其余回退到同一字体。
    return t != NULL && face == 0u;
}

bool ui_text_has_icon_face(const UiText *t) { (void)t; return false; }
uint32_t ui_text_face_style(const UiText *t, uint32_t face) { (void)t; (void)face; return UINT32_MAX; }

const uint8_t *ui_text_atlas(const UiText *t) { return t ? t->atlas : NULL; }

bool ui_text_take_dirty(UiText *t, uint32_t *y0, uint32_t *y1) {
    if (!t || !t->dirty) return false;
    if (y0) *y0 = t->dirty_y0;
    if (y1) *y1 = t->dirty_y1;
    t->dirty = false;
    return true;
}

void ui_text_mark_all_dirty(UiText *t) {
    if (!t) return;
    t->dirty_y0 = 0u;
    t->dirty_y1 = ATLAS_H;
    t->dirty = true;
}

void ui_text_mark_dirty_range(UiText *t, uint32_t y0, uint32_t y1) {
    if (!t || y1 <= y0 || y0 >= ATLAS_H) return;
    if (y1 > ATLAS_H) y1 = ATLAS_H;
    mark_dirty_rows(t, y0, y1);
}

// size_milli → pt → px。96 dpi 下 1pt = 4/3 px，再乘外部 scale。
static uint32_t font_px_of(const UiText *t, uint16_t size_milli) {
    float pt = (float)size_milli / 1000.0f;
    float px = pt * (96.0f / 72.0f) * t->scale;
    long v = lroundf(px);
    if (v < 1) v = 1;
    if (v > 400) v = 400;
    return (uint32_t)v;
}

uint32_t ui_text_shape(
    UiText *t,
    const TextRun *runs, uint32_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    bool overlay,
    GlyphInst *out, uint32_t start, uint32_t cap,
    ClipRect *clips, uint32_t *clip_count, uint32_t clip_cap, uint32_t frame_clips
) {
    (void)clips; (void)clip_count; (void)clip_cap; (void)frame_clips;
    if (!t || !runs || !out || !text_bytes) return 0u;

    uint32_t n = 0u;
    for (uint32_t ri = 0u; ri < run_count; ri++) {
        const TextRun *r = &runs[ri];
        if (r->size_milli == 0u || r->byte_len == 0u || r->rgba[3] == 0u) continue;
        if (((r->align & UI_RUN_OVERLAY) != 0u) != overlay) continue;

        const uint32_t px = font_px_of(t, r->size_milli);
        const float base_pt_x = r->rect[0] + r->shift[0];
        const float base_pt_y = r->rect[1] + r->shift[1];
        // 基线：rect 顶 + 一个字号（近似 ascent），后续接 text_win.c 时按 FontMetrics 换掉
        const float baseline_pt = base_pt_y + (float)r->size_milli / 1000.0f * 0.8f;

        float pen_px = base_pt_x * t->scale;
        const float baseline_px = baseline_pt * t->scale;

        const uint32_t end = r->byte_off + r->byte_len;
        for (uint32_t bi = r->byte_off; bi < end && (uint64_t)bi < text_len; bi++) {
            if (start + n >= cap) break;
            const uint32_t cp = text_bytes[bi];
            const GlyphSlot *s = find_or_add(t, cp, px);
            if (!s) continue;

            if (s->w > 0u && s->h > 0u) {
                GlyphInst *gi = &out[start + n];
                gi->pos = (blood_f32x2){
                    pen_px + (float)s->bearing_x,
                    baseline_px - (float)s->bearing_y
                };
                gi->color = ui_f16x4(
                    (float)r->rgba[0] / 255.0f,
                    (float)r->rgba[1] / 255.0f,
                    (float)r->rgba[2] / 255.0f,
                    (float)r->rgba[3] / 255.0f
                );
                gi->size = ui_f16x2((float)s->w, (float)s->h);
                gi->uv_pos = ui_f16x2((float)s->x / (float)ATLAS_W, (float)s->y / (float)ATLAS_H);
                gi->uv_size = ui_f16x2((float)s->w / (float)ATLAS_W, (float)s->h / (float)ATLAS_H);
                gi->clip_ix = UI_NO_CLIP;
                n++;
            }
            pen_px += (float)s->advance;
        }
    }
    return n;
}

// 分带路径：只有 want_band == 0 时输出全部，其余为空。
// 真正按 band 切分需要上游的 band 与 y 的对应约定（见文件头「已知差异」第 4 条）。
uint32_t ui_text_shape_band(
    UiText *t,
    const TextRun *runs, uint32_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    bool overlay, uint32_t want_band,
    GlyphInst *out, uint32_t start, uint32_t cap,
    ClipRect *clips, uint32_t *clip_count, uint32_t clip_cap, uint32_t frame_clips
) {
    if (want_band != 0u) return 0u;
    return ui_text_shape(t, runs, run_count, text_bytes, text_len, overlay,
                         out, start, cap, clips, clip_count, clip_cap, frame_clips);
}

float ui_text_measure(
    UiText *t, float scale,
    const uint8_t *text, uint64_t text_len,
    float size_pt, uint32_t weight,
    const uint8_t *family, uint64_t family_len
) {
    (void)weight; (void)family; (void)family_len;
    if (!t || !text) return 0.0f;
    const float sc = (scale > 0.0f) ? scale : t->scale;
    uint16_t milli = (uint16_t)(size_pt * 1000.0f);
    if (milli == 0u) milli = 1u;
    const uint32_t px = font_px_of(t, milli);

    float w = 0.0f;
    for (uint64_t i = 0u; i < text_len; i++) {
        const GlyphSlot *s = find_or_add(t, text[i], px);
        if (s) w += (float)s->advance;
    }
    return w / (sc > 0.0f ? sc : 1.0f);   // 回到 pt
}

bool ui_text_font_metrics(UiText *t, float size_pt, uint32_t face, float out[4]) {
    (void)face;
    if (!t || !out || size_pt <= 0.0f) return false;
    uint16_t milli = (uint16_t)(size_pt * 1000.0f);
    if (milli == 0u) milli = 1u;
    const uint32_t px = font_px_of(t, milli);
    if (!select_font(t, px)) return false;

    TEXTMETRICW tm;
    if (!GetTextMetricsW(t->dc, &tm)) return false;
    const float k = 72.0f / (96.0f * t->scale);   // px → pt
    out[0] = (float)tm.tmAscent * k;
    out[1] = (float)tm.tmDescent * k;
    out[2] = (float)tm.tmExternalLeading * k;
    out[3] = (float)tm.tmHeight * k;
    return true;
}

void ui_text_shape_stats(const UiText *t, uint64_t *hits, uint64_t *misses) {
    if (hits) *hits = t ? t->hits : 0u;
    if (misses) *misses = t ? t->misses : 0u;
}
