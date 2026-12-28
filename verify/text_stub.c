// 冒烟测试用的 DirectWrite 替代实现。
//
// 目的：让 d3d11_win.c 能在不编译上游 text_win.c 的前提下完成链接，
// 从而只验证 GPU 路径（设备/缓冲/常量/绘制/回读）。文字整形留到接 shell_win.c 时用真实现。
//
// 这个文件的图集全 0（全透明），所以任何字形都会画成"什么都不显示"，
// 这样反而保证冒烟测试里出现的非背景像素只可能来自 quad/tri/stroke/image 路径。

#include "ui_win.h"
#include <stdlib.h>
#include <string.h>

typedef struct UiText {
    float scale;
    uint8_t *atlas;
    uint32_t w, h;
} UiText;

UiText *ui_text_create(float scale) {
    UiText *t = calloc(1u, sizeof(UiText));
    if (!t) return NULL;
    t->scale = (scale > 0.0f) ? scale : 1.0f;
    t->w = 2048u;
    t->h = 2048u;
    t->atlas = calloc((size_t)t->w * t->h, 1u);
    if (!t->atlas) {
        free(t);
        return NULL;
    }
    return t;
}

void ui_text_destroy(UiText *t) {
    if (!t) return;
    free(t->atlas);
    free(t);
}

void ui_text_set_scale(UiText *t, float scale) {
    if (t && scale > 0.0f) t->scale = scale;
}

void ui_text_begin_frame(UiText *t) { (void)t; }

bool ui_text_register_face(UiText *t, uint32_t face, const uint8_t *spec, uint64_t spec_len, uint32_t weight) {
    (void)t; (void)face; (void)spec; (void)spec_len; (void)weight;
    return false;
}

bool ui_text_has_icon_face(const UiText *t) { (void)t; return false; }

uint32_t ui_text_face_style(const UiText *t, uint32_t face) { (void)t; (void)face; return UINT32_MAX; }

uint32_t ui_text_shape(
    UiText *t,
    const TextRun *runs, uint32_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    bool overlay,
    GlyphInst *out, uint32_t start, uint32_t cap,
    ClipRect *clips, uint32_t *clip_count, uint32_t clip_cap, uint32_t frame_clips
) {
    (void)t; (void)runs; (void)run_count; (void)text_bytes; (void)text_len;
    (void)overlay; (void)out; (void)start; (void)cap;
    (void)clips; (void)clip_count; (void)clip_cap; (void)frame_clips;
    return 0u;
}

uint32_t ui_text_shape_band(
    UiText *t,
    const TextRun *runs, uint32_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    bool overlay, uint32_t want_band,
    GlyphInst *out, uint32_t start, uint32_t cap,
    ClipRect *clips, uint32_t *clip_count, uint32_t clip_cap, uint32_t frame_clips
) {
    (void)t; (void)runs; (void)run_count; (void)text_bytes; (void)text_len;
    (void)overlay; (void)want_band; (void)out; (void)start; (void)cap;
    (void)clips; (void)clip_count; (void)clip_cap; (void)frame_clips;
    return 0u;
}

bool ui_text_take_dirty(UiText *t, uint32_t *y0, uint32_t *y1) {
    (void)t; (void)y0; (void)y1;
    return false;
}

const uint8_t *ui_text_atlas(const UiText *t) { return t ? t->atlas : NULL; }

void ui_text_mark_all_dirty(UiText *t) { (void)t; }
void ui_text_mark_dirty_range(UiText *t, uint32_t y0, uint32_t y1) { (void)t; (void)y0; (void)y1; }

float ui_text_measure(
    UiText *t, float scale,
    const uint8_t *text, uint64_t text_len,
    float size_pt, uint32_t weight,
    const uint8_t *family, uint64_t family_len
) {
    (void)t; (void)scale; (void)text; (void)text_len; (void)size_pt; (void)weight; (void)family; (void)family_len;
    return 0.0f;
}

bool ui_text_font_metrics(UiText *t, float size_pt, uint32_t face, float out[4]) {
    (void)t; (void)size_pt; (void)face; (void)out;
    return false;
}

void ui_text_shape_stats(const UiText *t, uint64_t *hits, uint64_t *misses) {
    (void)t;
    if (hits) *hits = 0u;
    if (misses) *misses = 0u;
}
