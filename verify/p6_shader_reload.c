// P6 判据：F3「HLSL 热重载」三个 ABI（docs/24）。
//
// 背景：上游 master 在 ui_win.h 新增了
//   ui_gpu_set_shader_ready_cb / ui_gpu_reload_shaders_async / ui_gpu_shader_reload_status，
// 状态打包 gen_u32 | state<<32 | elapsed_ms_u16<<36 | msg_len_u12<<52（0=IDLE 1=BUSY 2=OK 3=ERROR）。
// 本后端此前这三个函数都不存在（链不上），D11 侧等于没有热重载能力。
//
// 判据（每条独立失败，全部打印真实数字）：
//   C1 同源码重编：重载 ref/shaders.hlsl 原文 -> state=OK、gen 增长、msg 非空，
//                  且重载生效后整屏像素与重载前逐字节相同（override 必须等价）
//   C2 坏源码不破坏现状：语法错误 -> state=ERROR、msg 非空，整屏像素不变（旧 shader 继续用）
//   C3 override 真的被绑定：只定义 quad_vs + quad_fs 的最小源码（全屏纯红）-> state=OK、
//                  整屏变红（其它 10 个入口保留基线，不崩）
//   C4 生命周期：reload 刚发出就 destroy，不得崩溃/挂死（destroy 计时 < 5 s）
//   C5 回调：set_shader_ready_cb 注册的回调必须在每次状态落地时被调用（计数与次数对账）
//
// Build:
//   zig cc -O2 -I src -I src\win -o build\p6_reload.exe verify\p6_shader_reload.c ^
//       verify\text_stub.c src\win\d3d11_win.c -ld3d11 -ldxgi

#include "ui_win.h"

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

#define W 320u
#define H 240u

static int g_fail = 0;

static void judgef(const char *id, int ok, const char *line) {
    printf("%s %s  %s\n", ok ? "PASS" : "FAIL", id, line ? line : "");
    if (!ok) g_fail++;
}

static void info(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    printf("INFO ");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
}

static double now_ms(void) {
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}

// ---- 状态解包（与上游打包方式一致）----
static uint32_t st_gen(uint64_t s)    { return (uint32_t)(s & 0xFFFFFFFFuLL); }
static uint32_t st_state(uint64_t s)  { return (uint32_t)((s >> 32) & 0xFu); }
static uint32_t st_ms(uint64_t s)     { return (uint32_t)((s >> 36) & 0xFFFFu); }
static uint32_t st_msglen(uint64_t s) { return (uint32_t)((s >> 52) & 0xFFFu); }

static const char *state_name(uint32_t v) {
    switch (v) {
        case 0u: return "IDLE";
        case 1u: return "BUSY";
        case 2u: return "OK";
        case 3u: return "ERROR";
        default: return "?";
    }
}

static int g_cb_count = 0;
static void on_shader_ready(void *ctx) {
    (void)ctx;
    g_cb_count++;
}

static void build_scene(QuadInst *q, uint32_t n) {
    for (uint32_t i = 0u; i < n; i++) {
        memset(&q[i], 0, sizeof(q[i]));
        float x = (float)(i % 4u) * 80.0f;
        float y = (float)(i / 4u) * 60.0f;
        q[i].rect = (blood_f32x4){ x + 2.0f, y + 2.0f, 70.0f, 50.0f };
        q[i].kind = 0u;
        q[i].fill = ui_f16x4((float)(i % 2u), (float)((i / 2u) % 2u), 0.5f, 1.0f);
    }
}

static uint64_t draw(UiGpu *g, const QuadInst *q, uint32_t n) {
    return ui_gpu_render(g, q, n, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, 0.0f, 0u);
}

static bool grab(UiGpu *g, uint8_t *buf, size_t total) {
    return ui_gpu_read_pixels(g, buf, total) == (uint64_t)total;
}

static uint64_t pixel_diff(const uint8_t *a, const uint8_t *b, size_t total) {
    uint64_t n = 0u;
    for (size_t i = 0u; i < total; i += 4u) {
        if (a[i] != b[i] || a[i + 1u] != b[i + 1u] || a[i + 2u] != b[i + 2u] || a[i + 3u] != b[i + 3u]) n++;
    }
    return n;
}

// 8x6 网格采样，纯诊断：看得出画面哪块被谁覆盖。
static void dump_grid(const char *tag, const uint8_t *px) {
    char buf[8 * 24];
    printf("GRID %s\n", tag);
    for (uint32_t gy = 0u; gy < 6u; gy++) {
        buf[0] = 0;
        for (uint32_t gx = 0u; gx < 8u; gx++) {
            size_t x = ((size_t)gx * 2u + 1u) * W / 16u;
            size_t y = ((size_t)gy * 2u + 1u) * H / 12u;
            size_t i = (y * W + x) * 4u;
            char cell[16];
            snprintf(cell, sizeof(cell), " %3u/%3u/%3u", px[i + 2u], px[i + 1u], px[i]);
            strcat(buf, cell);
        }
        printf("  %s\n", buf);
    }
}

static bool read_file(const char *path, char **out, size_t *out_len) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return false; }
    long n = ftell(fp);
    if (n <= 0) { fclose(fp); return false; }
    rewind(fp);
    char *buf = (char *)malloc((size_t)n + 1u);
    if (!buf) { fclose(fp); return false; }
    size_t got = fread(buf, 1u, (size_t)n, fp);
    fclose(fp);
    buf[got] = 0;
    *out = buf;
    *out_len = got;
    return true;
}

// 从 HLSL 源里删掉某个入口的函数定义（含函数体），用来模拟"没有该入口的旧源码"。
// 返回删除的块数，便于断言"确实删掉了、不是本来就没有"。
static uint32_t strip_entry(char *src, const char *entry) {
    uint32_t removed = 0u;
    char sig[128];
    snprintf(sig, sizeof(sig), "%s(", entry);
    char *p = src;
    for (;;) {
        char *hit = strstr(p, sig);
        if (!hit) break;
        // 回到该行的行首，向前再吃掉同行的返回类型（可能跨一行，够用即可）
        char *ls = hit;
        while (ls > src && ls[-1] != '\n') ls--;
        char *brace = strchr(hit, '{');
        if (!brace) { p = hit + 1; continue; }
        int depth = 1;
        char *q = brace + 1;
        while (*q && depth > 0) {
            if (*q == '{') depth++;
            else if (*q == '}') depth--;
            q++;
        }
        while (*q == '\r' || *q == '\n') q++;   // 连同换行一起去掉
        memmove(ls, q, strlen(q) + 1u);
        p = ls;
        removed++;
    }
    return removed;
}

// 等到状态不再是 BUSY（每轮都真画一帧，好让 UI 线程把候选提交进 shared 槽）。
static uint64_t wait_done(UiGpu *g, const QuadInst *q, uint32_t n, double timeout_ms,
                          uint32_t *polls, double *wait_ms) {
    double t0 = now_ms();
    uint32_t it = 0u;
    uint8_t msg[600];
    uint64_t st = ui_gpu_shader_reload_status(g, msg, sizeof(msg));
    while (st_state(st) == 1u) {
        draw(g, q, n);
        it++;
        st = ui_gpu_shader_reload_status(g, msg, sizeof(msg));
        if ((now_ms() - t0) > timeout_ms) break;
        Sleep(1);
    }
    if (polls) *polls = it;
    if (wait_ms) *wait_ms = now_ms() - t0;
    return st;
}

static void statline(UiGpu *g, uint64_t st, uint32_t polls, double waited, char *line, size_t cap,
                     const char *extra) {
    uint8_t msg[600];
    (void)st;
    uint64_t now = ui_gpu_shader_reload_status(g, msg, sizeof(msg));
    snprintf(line, cap,
             "state=%s gen=%u ms=%u msg_len=%u wait_ms=%.1f polls=%u msg=\"%.140s\"%s",
             state_name(st_state(now)), st_gen(now), st_ms(now), st_msglen(now),
             waited, polls, (const char *)msg, extra ? extra : "");
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);   // 崩溃也要看到进度（默认全缓冲会吞掉已打印的判据）
    printf("== p6: D3D11 HLSL shader reload ==\n");

    _putenv_s("UI_D3D11_SKIP_STATIC", "0");   // 每次都要真画：判据看的是像素
    _putenv_s("UI_D3D11_DIRTY", "0");

    UiWinSurface surf;
    memset(&surf, 0, sizeof(surf));
    surf.kind = UI_WIN_SURFACE_HEADLESS;

    UiGpu *g = ui_gpu_create(&surf, W, H, 1.0f);
    if (!g) { printf("FAIL create(gpu)\n"); return 1; }

    QuadInst q[8];
    build_scene(q, 8u);

    const size_t total = (size_t)W * H * 4u;
    uint8_t *base = malloc(total);
    uint8_t *cur  = malloc(total);
    if (!base || !cur) { printf("FAIL alloc\n"); ui_gpu_destroy(g); return 1; }

    ui_gpu_set_shader_ready_cb(g, on_shader_ready, NULL);

    draw(g, q, 8u);
    bool ok_base = grab(g, base, total);
    if (ok_base) dump_grid("baseline", base);

    char line[600];
    uint32_t polls = 0u, prev_gen = 0u;
    double waited = 0.0;

    // ---------------- C1：同源码重编 ----------------
    {
        char *src = NULL;
        size_t len = 0u;
        bool got_src = read_file("<local-path>", &src, &len);
        uint64_t st0 = ui_gpu_shader_reload_status(g, line, sizeof(line));
        prev_gen = st_gen(st0);
        bool req = got_src && ui_gpu_reload_shaders_async(g, (const uint8_t *)src, (uint64_t)len);
        uint8_t busy_msg[8];
        uint64_t busy = ui_gpu_shader_reload_status(g, busy_msg, sizeof(busy_msg));   // 立刻查：应为 BUSY
        uint64_t st = req ? wait_done(g, q, 8u, 30000.0, &polls, &waited) : 0uLL;

        draw(g, q, 8u);
        bool ok_cur = grab(g, cur, total);
        uint64_t diff = (ok_cur && ok_base) ? pixel_diff(base, cur, total) : (uint64_t)total;
        if (ok_cur) dump_grid("after same-source reload", cur);

        char extra[96];
        snprintf(extra, sizeof(extra), " src_bytes=%llu req=%d busy_hint=%s px_diff=%llu gen_delta=%u",
                 (unsigned long long)len, got_src ? 1 : 0, state_name(st_state(busy)),
                 (unsigned long long)diff, req ? st_gen(ui_gpu_shader_reload_status(g, NULL, 0u)) - prev_gen : 0u);
        statline(g, st, polls, waited, line, sizeof(line), extra);
        judgef("C1 same-source reload", req && st_state(st) == 2u && st_gen(st) > prev_gen &&
                                       st_msglen(st) > 0u && ok_cur && diff == 0u, line);
        if (ok_cur) memcpy(base, cur, total);   // 重载后的画面就是新基线
        free(src);
    }

    // ---------------- C2：坏源码不破坏现状 ----------------
    {
        const char *bad = "float4 quad_vs() : SV_Position { this_is_not_hlsl }\n";
        bool req = ui_gpu_reload_shaders_async(g, (const uint8_t *)bad, (uint64_t)strlen(bad));
        uint64_t st = req ? wait_done(g, q, 8u, 30000.0, &polls, &waited) : 0uLL;

        draw(g, q, 8u);
        bool ok_cur = grab(g, cur, total);
        uint64_t diff = (ok_cur && ok_base) ? pixel_diff(base, cur, total) : (uint64_t)total;

        char extra[64];
        snprintf(extra, sizeof(extra), " req=%d px_diff=%llu", req ? 1 : 0, (unsigned long long)diff);
        statline(g, st, polls, waited, line, sizeof(line), extra);
        judgef("C2 bad source keeps old shaders", req && st_state(st) == 3u &&
                                                  st_msglen(st) > 0u && ok_cur && diff == 0u, line);
    }

    // ---------------- C3：最小源码（全屏纯红）必须真的生效 ----------------
    {
        const char *mini =
            "struct VSOut { float4 pos : SV_Position; };\n"
            "VSOut quad_vs(uint vid : SV_VertexID) {\n"
            "    VSOut o;\n"
            "    float x = (vid == 1u) ? 3.0f : -1.0f;\n"
            "    float y = (vid == 2u) ? 3.0f : -1.0f;\n"
            "    o.pos = float4(x, y, 0.0f, 1.0f);\n"
            "    return o;\n"
            "}\n"
            "float4 quad_fs(VSOut i) : SV_Target { return float4(1.0f, 0.0f, 0.0f, 1.0f); }\n";
        bool req = ui_gpu_reload_shaders_async(g, (const uint8_t *)mini, (uint64_t)strlen(mini));
        uint64_t st = req ? wait_done(g, q, 8u, 30000.0, &polls, &waited) : 0uLL;

        draw(g, q, 8u);
        bool ok_cur = grab(g, cur, total);
        size_t ic = ((size_t)(H / 2u) * W + (W / 2u)) * 4u;
        uint32_t b = ok_cur ? cur[ic + 0u] : 0u;
        uint32_t gg = ok_cur ? cur[ic + 1u] : 0u;
        uint32_t r = ok_cur ? cur[ic + 2u] : 0u;
        uint32_t a = ok_cur ? cur[ic + 3u] : 0u;
        uint64_t red = 0u;
        if (ok_cur) {
            for (size_t i = 0u; i < total; i += 4u) {
                if (cur[i + 2u] > 200u && cur[i + 1u] < 60u && cur[i] < 60u) red++;
            }
        }
        if (ok_cur) dump_grid("after minimal override", cur);

        char extra[160];
        snprintf(extra, sizeof(extra), " req=%d center=BGRA(%u,%u,%u,%u) red_px=%llu/%llu",
                 req ? 1 : 0, b, gg, r, a, (unsigned long long)red,
                 (unsigned long long)(total / 4u));
        statline(g, st, polls, waited, line, sizeof(line), extra);
        judgef("C3 minimal override takes effect", req && st_state(st) == 2u && ok_cur &&
                                                  r > 200u && gg < 60u && b < 60u && a > 200u &&
                                                  red == (uint64_t)(total / 4u), line);
    }

    // ---------------- C6：缺 CT 入口的旧 HLSL 必须整批成功 ----------------
    // 这次适配给着色器表加了 glyph_ct_vs / glyph_ct_fs。旧的 ref/shaders.hlsl（或第三方
    // 拷来的副本）没有这两个入口，热重载不能因此整批拒载——按 FXC X3501 识别为 MISSING，
    // 保留基线对象、其余入口照常换新。
    {
        char *src = NULL;
        size_t len = 0u;
        bool got_src = read_file("<local-path>", &src, &len);
        uint32_t removed = 0u;
        if (got_src) removed = strip_entry(src, "glyph_ct_vs") + strip_entry(src, "glyph_ct_fs");
        uint64_t st_before = ui_gpu_shader_reload_status(g, NULL, 0u);
        prev_gen = st_gen(st_before);
        bool req = got_src && removed == 2u &&
                   ui_gpu_reload_shaders_async(g, (const uint8_t *)src, (uint64_t)strlen(src));
        uint64_t st = req ? wait_done(g, q, 8u, 30000.0, &polls, &waited) : 0uLL;

        draw(g, q, 8u);
        bool ok_cur = grab(g, cur, total);
        uint64_t diff = (ok_cur && ok_base) ? pixel_diff(base, cur, total) : (uint64_t)total;

        char extra[128];
        snprintf(extra, sizeof(extra), " req=%d removed=%u px_diff_vs_C1=%llu gen_delta=%u",
                 req ? 1 : 0, removed, (unsigned long long)diff,
                 req ? st_gen(ui_gpu_shader_reload_status(g, NULL, 0u)) - prev_gen : 0u);
        statline(g, st, polls, waited, line, sizeof(line), extra);
        judgef("C6 reload without CT entries", req && st_state(st) == 2u && ok_cur && diff == 0u, line);
        free(src);
    }

    // ---------------- C5：回调对账 ----------------
    {
        snprintf(line, sizeof(line), "cb_count=%d (C1+C2+C3+C6 共 4 次状态落地)", g_cb_count);
        judgef("C5 ready callback fired", g_cb_count == 4, line);
    }

    free(base);
    free(cur);
    ui_gpu_destroy(g);

    // ---------------- C4：reload 在飞时 destroy ----------------
    {
        UiGpu *g2 = ui_gpu_create(&surf, W, H, 1.0f);
        if (!g2) { printf("FAIL create(gpu2)\n"); g_fail++; }
        else {
            char *src = NULL;
            size_t len = 0u;
            bool got_src = read_file("<local-path>", &src, &len);
            bool req = got_src && ui_gpu_reload_shaders_async(g2, (const uint8_t *)src, (uint64_t)len);
            double t0 = now_ms();
            ui_gpu_destroy(g2);          // 立刻 destroy：worker 正在编译
            double el = now_ms() - t0;
            snprintf(line, sizeof(line), "req=%d destroy_ms=%.1f (cap 5000)", req ? 1 : 0, el);
            judgef("C4 teardown while reloading", req && el < 5000.0, line);
            free(src);
        }
    }

    printf("%s total_fail=%d\n", g_fail ? "RESULT FAIL" : "RESULT PASS", g_fail);
    return g_fail ? 1 : 0;
}
