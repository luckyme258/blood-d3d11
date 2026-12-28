// A6 判据矩阵：一次编译、一次运行，输出五条彼此独立的判据。
//
// 设计依据（docs/07 与本轮约定）：一次验证可以带多条断言，但必须每条都能独立失败，
// 失败时直接指向唯一原因。因此每个场景只喂自己的 primitive，读回立刻判定，互不干扰。
//
// 判据（全部 256×256 headless，B8G8R8A8_TYPELESS + UNORM RTV）
//   [1] TRI      红三角形：内部点纯红、外部点 clear 色、红像素数落在解析面积区间
//   [2] STROKE   绿圆环（arc 模式 meta.w=2）：圆周纯绿、圆心 clear、绿像素数落在环带区间
//   [3] IMAGE    4×4 纯蓝拉伸成 128×128：内部纯蓝、蓝像素数 = 16384
//   [4] VIBRANCY kind=1 孔洞打穿：区域内 BGRA 全 0、外部仍 clear
//   [5] GRAY     0.5 灰填充：读回 128 = 线性存储；读回 188 = sRGB 编码。这是后缓冲
//                sRGB 二选一的基线数据，两种结果都打印，只有偏离两者才判 FAIL。
//
// 每条判据独立打印 PASS/FAIL，末尾汇总；任一条失败返回非零。
//
// Build:
//   zig cc -O2 -I src -I src\win -o build\a6_matrix.exe ^
//       verify\a6_matrix.c verify\text_stub.c src\win\d3d11_win.c -ld3d11 -ldxgi -luser32

#include "ui_win.h"
#include "shaders_sm5.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 256u
#define H 256u

// 后端每帧 clear 的固定色（与 dispatch/A2/A5 一致），BGRA 顺序读回是 24,22,22,255。
#define BG_B 24u
#define BG_G 22u
#define BG_R 22u
#define BG_A 255u

static int g_pass = 0;
static int g_fail = 0;

static uint8_t *g_px = NULL;

static const uint8_t *at(uint32_t x, uint32_t y) {
    return g_px + ((size_t)y * (size_t)W + (size_t)x) * 4u;
}

static void print_px(const char *tag, uint32_t x, uint32_t y) {
    const uint8_t *p = at(x, y);
    printf("    %-14s (%3u,%3u) BGRA = %3u,%3u,%3u,%3u\n", tag, x, y, p[0], p[1], p[2], p[3]);
}

// 容差比较。图像经过 f16 量化与 8bit 舍入，允许 ±tol。
static bool px_near(uint32_t x, uint32_t y, int b, int g, int r, int a, int tol) {
    const uint8_t *p = at(x, y);
    return abs((int)p[0] - b) <= tol && abs((int)p[1] - g) <= tol &&
           abs((int)p[2] - r) <= tol && abs((int)p[3] - a) <= tol;
}

// 统计某颜色的像素数与"既不是它也不是 clear 色"的意外像素。
static void count_rgba(uint8_t b, uint8_t g, uint8_t r, uint8_t a, int tol,
                       uint64_t *hit, uint64_t *bg, uint64_t *other) {
    uint64_t h = 0u, k = 0u, o = 0u;
    for (uint32_t y = 0u; y < H; y++) {
        for (uint32_t x = 0u; x < W; x++) {
            const uint8_t *p = at(x, y);
            bool is_hit = abs((int)p[0] - (int)b) <= tol && abs((int)p[1] - (int)g) <= tol &&
                          abs((int)p[2] - (int)r) <= tol && abs((int)p[3] - (int)a) <= tol;
            bool is_bg = (p[0] == BG_B && p[1] == BG_G && p[2] == BG_R && p[3] == BG_A);
            if (is_hit) h++;
            else if (is_bg) k++;
            else o++;
        }
    }
    *hit = h;
    *bg = k;
    *other = o;
}

static void verdict(const char *name, bool ok, const char *detail) {
    printf("  [%-8s] %s   %s\n", ok ? "PASS" : "FAIL", name, detail ? detail : "");
    if (ok) g_pass++;
    else g_fail++;
}

// 一条 render 调用的统一入口：只喂本场景需要的那一类 primitive。
static void render_only(UiGpu *g, const QuadInst *q, uint32_t qn, const TriInst *t, uint32_t tn,
                        const StrokeInst *s, uint32_t sn, const ImageInst *m, uint32_t mn) {
    ui_gpu_render(g, q, qn, t, tn, NULL, 0u, NULL, 0u, s, sn, m, mn, NULL, 0u, 0.0f, 0u);
}

// ---------------------------------------------------------------- [1] TRI
static void scene_tri(UiGpu *g) {
    printf("\n[1] TRI —— 红三角形 (128,64)-(64,160)-(192,160)\n");

    TriInst t;
    memset(&t, 0, sizeof(t));
    t.a = (blood_f32x2){ 128.0f, 64.0f };
    t.b = (blood_f32x2){ 64.0f, 160.0f };
    t.c = (blood_f32x2){ 192.0f, 160.0f };
    t.ink_a = ui_f16x4(1.0f, 0.0f, 0.0f, 1.0f);
    t.ink_b = t.ink_a;
    t.ink_c = t.ink_a;
    // meta.x = clip 槽（0xFFFFFFFF = 不裁），meta.y = 边缘 sharp 位（0 = 全部走 AA）
    t.meta = (blood_u32x4){ 0xFFFFFFFFu, 0u, 0u, 0u };

    render_only(g, NULL, 0u, &t, 1u, NULL, 0u, NULL, 0u);
    ui_gpu_read_pixels(g, g_px, (uint64_t)W * H * 4u);

    // 解析面积：底 128 × 高 96 / 2 = 6144。AA 边缘会让纯红区略小于解析值。
    const double area = 6144.0;

    uint64_t red = 0u, bg = 0u, other = 0u;
    count_rgba(0u, 0u, 255u, 255u, 1, &red, &bg, &other);

    print_px("inside", 128u, 120u);
    print_px("outside-corner", 20u, 20u);
    printf("    red=%llu (analytic %.0f, %.1f%%)  bg=%llu  other=%llu\n",
           (unsigned long long)red, area, (double)red / area * 100.0,
           (unsigned long long)bg, (unsigned long long)other);

    bool ok = true;
    char detail[192];

    if (!px_near(128u, 120u, 0, 0, 255, 255, 1)) {
        ok = false;
        snprintf(detail, sizeof detail, "inside point is not pure red");
    } else if (!px_near(20u, 20u, BG_B, BG_G, BG_R, BG_A, 0)) {
        ok = false;
        snprintf(detail, sizeof detail, "outside point is not clear color");
    } else if (red < (uint64_t)(area * 0.93) || red > (uint64_t)(area * 1.03)) {
        ok = false;
        snprintf(detail, sizeof detail, "red count outside [93%%,103%%] of analytic area");
    } else if (other > 560u) {
        // AA 边缘本来就是中间色，不算意外。三角形周长 = 128 + 2*sqrt(64^2+96^2) ≈ 359，
        // 1px 宽的 AA 带给上界约 550，取 560 留余量。
        ok = false;
        snprintf(detail, sizeof detail, "%llu unexpected pixels (> AA edge budget 560)",
                 (unsigned long long)other);
    } else {
        snprintf(detail, sizeof detail, "geometry + ink exact, %llu AA edge px",
                 (unsigned long long)other);
    }
    verdict("TRI", ok, detail);
}

// -------------------------------------------------------------- [2] STROKE
static void scene_stroke(UiGpu *g) {
    printf("\n[2] STROKE —— 绿圆环 r=60 hw=4 圆心(128,128)，arc 模式 meta.w=2\n");

    StrokeInst s;
    memset(&s, 0, sizeof(s));
    // ctrl.xy = 圆心；ctrl.z = a0；ctrl.w = sweep（sweep=0 走 t=0 分支，整圈都画）
    s.ctrl = (blood_f32x4){ 128.0f, 128.0f, 0.0f, 0.0f };
    // end_w.x = 半径；end_w.z = 半宽 hw；end_w.w 在 arc 模式不参与
    s.end_w = (blood_f32x4){ 60.0f, 0.0f, 4.0f, 0.0f };
    // arc.x/y = s0/s1（0..1 全段）；arc.z = feather（0 关闭淡出）；arc.w = period（虚线周期）
    s.arc = ui_f16x4(0.0f, 1.0f, 0.0f, 0.0f);
    s.ink = ui_f16x4(0.0f, 1.0f, 0.0f, 1.0f);
    // meta.x = clip（无）；meta.y = 虚线 duty；meta.z = bit0 caps / bit4 dashed 均关；meta.w = 2 → arc
    s.meta = (blood_u32x4){ 0xFFFFFFFFu, 0u, 0u, 2u };

    render_only(g, NULL, 0u, NULL, 0u, &s, 1u, NULL, 0u);
    ui_gpu_read_pixels(g, g_px, (uint64_t)W * H * 4u);

    // 纯绿(cov=1)只出现在核心带：cov = saturate((hw + 0.5*aa - d) / aa)，aa = 0.75/scale
    //   → d ≤ hw - 0.5*aa = 4 - 0.375 时 cov = 1
    // 核心带面积 = 2πr × 2×(hw - 0.5*aa) = 2π×60×7.25 ≈ 2733
    // （不能用外边界 2hw+aa，那会把渐变区也算成全绿，导致必然偏低）
    const double ring = 2.0 * 3.14159265358979 * 60.0 * 2.0 * (4.0 - 0.5 * 0.75);

    uint64_t grn = 0u, bg = 0u, other = 0u;
    count_rgba(0u, 255u, 0u, 255u, 1, &grn, &bg, &other);

    print_px("ring-top", 128u, 68u);
    print_px("center", 128u, 128u);
    print_px("far-corner", 20u, 20u);
    printf("    green=%llu (ring band analytic %.0f, %.1f%%)  bg=%llu  other=%llu\n",
           (unsigned long long)grn, ring, (double)grn / ring * 100.0,
           (unsigned long long)bg, (unsigned long long)other);

    bool ok = true;
    char detail[192];
    if (!px_near(128u, 68u, 0, 255, 0, 255, 2)) {
        ok = false;
        snprintf(detail, sizeof detail, "ring top is not green");
    } else if (!px_near(128u, 128u, BG_B, BG_G, BG_R, BG_A, 0)) {
        ok = false;
        snprintf(detail, sizeof detail, "center is not clear (ring should be hollow)");
    } else if (!px_near(20u, 20u, BG_B, BG_G, BG_R, BG_A, 0)) {
        ok = false;
        snprintf(detail, sizeof detail, "far corner is not clear");
    } else if (grn < (uint64_t)(ring * 0.97) || grn > (uint64_t)(ring * 1.03)) {
        ok = false;
        snprintf(detail, sizeof detail, "green count outside [97%%,103%%] of core ring band");
    } else {
        snprintf(detail, sizeof detail, "hollow ring, ink exact");
    }
    verdict("STROKE", ok, detail);
}

// --------------------------------------------------------------- [3] IMAGE
static void scene_image(UiGpu *g) {
    printf("\n[3] IMAGE —— 4×4 纯蓝(RGBA 0,0,255,255) 拉伸到 (64,64,128,128)\n");

    uint8_t tex[4u * 4u * 4u];
    for (uint32_t i = 0u; i < 4u * 4u; i++) {
        tex[i * 4u + 0u] = 0u;
        tex[i * 4u + 1u] = 0u;
        tex[i * 4u + 2u] = 255u;
        tex[i * 4u + 3u] = 255u;
    }
    uint32_t slot = ui_gpu_upload_image(g, 1u, tex, (uint64_t)sizeof(tex), 4u, 4u);
    if (slot == 0u) {
        verdict("IMAGE", false, "ui_gpu_upload_image returned 0");
        return;
    }
    printf("    upload ok, slot=%u\n", slot);

    ImageInst m;
    memset(&m, 0, sizeof(m));
    m.rect = (blood_f32x4){ 64.0f, 64.0f, 128.0f, 128.0f };
    m.clip = (blood_f32x4){ 0.0f, 0.0f, 0.0f, 0.0f };
    m.uv = (blood_f32x4){ 0.0f, 0.0f, 1.0f, 1.0f };
    m.tint = ui_f16x4(1.0f, 1.0f, 1.0f, 1.0f);
    m.image = slot;
    m.flags = 0u;

    render_only(g, NULL, 0u, NULL, 0u, NULL, 0u, &m, 1u);
    ui_gpu_read_pixels(g, g_px, (uint64_t)W * H * 4u);

    // 采样器 s1 = LINEAR+CLAMP，4×4 同色拉伸后中心仍是原色。读取为 BGRA，蓝 → 255,0,0。
    uint64_t blu = 0u, bg = 0u, other = 0u;
    count_rgba(255u, 0u, 0u, 255u, 1, &blu, &bg, &other);

    print_px("center", 128u, 128u);
    print_px("quad-corner-in", 66u, 66u);
    print_px("outside", 20u, 20u);
    printf("    blue=%llu (expect 16384)  bg=%llu  other=%llu\n",
           (unsigned long long)blu, (unsigned long long)bg, (unsigned long long)other);

    bool ok = true;
    char detail[192];
    if (!px_near(128u, 128u, 255, 0, 0, 255, 1)) {
        ok = false;
        snprintf(detail, sizeof detail, "center is not the uploaded blue");
    } else if (!px_near(20u, 20u, BG_B, BG_G, BG_R, BG_A, 0)) {
        ok = false;
        snprintf(detail, sizeof detail, "outside quad is not clear");
    } else if (blu < 16000u || blu > 16400u) {
        ok = false;
        snprintf(detail, sizeof detail, "blue count %llu far from 16384", (unsigned long long)blu);
    } else {
        snprintf(detail, sizeof detail, "texture path + tint exact");
    }
    verdict("IMAGE", ok, detail);
}

// ------------------------------------------------------------ [4] VIBRANCY
static void scene_vibrancy(UiGpu *g) {
    printf("\n[4] VIBRANCY —— kind=1 孔洞打穿 (64,64,128,128)\n");

    QuadInst q;
    memset(&q, 0, sizeof(q));
    q.rect = (blood_f32x4){ 64.0f, 64.0f, 128.0f, 128.0f };
    q.clip = (blood_f32x4){ 0.0f, 0.0f, 0.0f, 0.0f };
    q.kind = 1u;                       // 1 → ps_vibrancy + blend ZERO/INV_SRC_ALPHA
    q.flags = 0u;
    q.radii = ui_f16x4(0.0f, 0.0f, 0.0f, 0.0f);
    q.border = ui_f16x4(0.0f, 0.0f, 0.0f, 0.0f);
    q.fill = ui_f16x4(0.0f, 0.0f, 0.0f, 0.0f);
    q.second_ink = ui_f16x4(0.0f, 0.0f, 0.0f, 0.0f);
    q.shadow = ui_f16x4(0.0f, 0.0f, 0.0f, 0.0f);

    render_only(g, &q, 1u, NULL, 0u, NULL, 0u, NULL, 0u);
    ui_gpu_read_pixels(g, g_px, (uint64_t)W * H * 4u);

    // vibrancy_fs 返回 (0,0,0,fill_cov)，配 ZERO/INV_SRC_ALPHA → dst = (1-fill_cov)*dst。
    // clear 色 alpha=255，所以区域内应被擦成全 0。
    uint64_t hole = 0u, bg = 0u, other = 0u;
    count_rgba(0u, 0u, 0u, 0u, 0, &hole, &bg, &other);

    print_px("hole-center", 128u, 128u);
    print_px("outside", 20u, 20u);
    printf("    hole(0,0,0,0)=%llu  bg=%llu  other=%llu\n",
           (unsigned long long)hole, (unsigned long long)bg, (unsigned long long)other);

    bool ok = true;
    char detail[192];
    if (!px_near(128u, 128u, 0, 0, 0, 0, 0)) {
        ok = false;
        snprintf(detail, sizeof detail, "hole center is not fully erased");
    } else if (!px_near(20u, 20u, BG_B, BG_G, BG_R, BG_A, 0)) {
        ok = false;
        snprintf(detail, sizeof detail, "outside hole is not clear (blend leaked)");
    } else if (other != 0u) {
        // 允许边界 AA 像素，但数量必须小
        if (other > 2000u) {
            ok = false;
            snprintf(detail, sizeof detail, "%llu unexpected pixels (AA edge only expected)",
                     (unsigned long long)other);
        } else {
            snprintf(detail, sizeof detail, "hole punched, %llu AA edge pixels",
                     (unsigned long long)other);
        }
    } else {
        snprintf(detail, sizeof detail, "ZERO/INV_SRC_ALPHA blend correct");
    }
    verdict("VIBRANCY", ok, detail);
}

// ----------------------------------------------------------------- [5] GRAY
static void scene_gray(UiGpu *g) {
    printf("\n[5] GRAY —— 0.5 灰全屏 quad，测离屏 RT 是否做 sRGB 编码\n");

    QuadInst q;
    memset(&q, 0, sizeof(q));
    q.rect = (blood_f32x4){ 0.0f, 0.0f, (float)W, (float)H };
    q.clip = (blood_f32x4){ 0.0f, 0.0f, 0.0f, 0.0f };
    q.kind = 0u;
    q.flags = 0u;
    q.radii = ui_f16x4(0.0f, 0.0f, 0.0f, 0.0f);
    q.border = ui_f16x4(0.0f, 0.0f, 0.0f, 0.0f);
    q.fill = ui_f16x4(0.5f, 0.5f, 0.5f, 1.0f);
    q.second_ink = ui_f16x4(0.0f, 0.0f, 0.0f, 0.0f);
    q.shadow = ui_f16x4(0.0f, 0.0f, 0.0f, 0.0f);

    render_only(g, &q, 1u, NULL, 0u, NULL, 0u, NULL, 0u);
    ui_gpu_read_pixels(g, g_px, (uint64_t)W * H * 4u);

    const uint8_t *p = at(128u, 128u);
    print_px("center", 128u, 128u);

    // create_target_offscreen 在 B8G8R8A8_TYPELESS 资源上建 UNORM_SRGB 的 RTV，
    // 所以 shader 输出的线性 0.5 会被硬件编码成 sRGB 188 —— 这是预期值，不是异常。
    // 若读到 128（线性直存），说明 sRGB RTV 没生效，与本项目后端代码不符。
    int v = (int)p[0];
    bool is_srgb = (v >= 186 && v <= 190);
    bool is_linear = (v >= 127 && v <= 129);

    char detail[192];
    snprintf(detail, sizeof detail, "readback=%d  => %s", v,
             is_srgb ? "sRGB RTV active (expected: UNORM_SRGB view over TYPELESS)"
                     : (is_linear ? "LINEAR store — sRGB RTV NOT active" : "unexpected value"));

    printf("    %s\n", detail);
    printf("    意义：换到窗口态时后缓冲只能是 UNORM（不能 TYPELESS，故不能建 sRGB 视图），\n"
           "          这条数据决定了「离屏 sRGB 渲染 + CopyResource 到后缓冲」是否为唯一正解。\n");

    // 只有两种情况都不成立才算 FAIL；两种都是有效信息。
    verdict("GRAY", is_linear || is_srgb, detail);
}

int main(void) {
    UiWinSurface surf;
    memset(&surf, 0, sizeof(surf));
    surf.kind = UI_WIN_SURFACE_HEADLESS;
    surf.prefer_warp = false;

    UiGpu *g = ui_gpu_create(&surf, W, H, 1.0f);
    if (!g) {
        printf("FAIL: ui_gpu_create returned NULL\n");
        return 1;
    }
    printf("device: is_warp=%d  surface=%llux%llu\n", (int)ui_gpu_is_warp(g),
           (unsigned long long)(ui_gpu_read_pixels(g, NULL, 0) >> 32),
           (unsigned long long)(ui_gpu_read_pixels(g, NULL, 0) & 0xFFFFFFFFu));

    g_px = malloc((size_t)W * H * 4u);
    if (!g_px) return 1;

    scene_tri(g);
    scene_stroke(g);
    scene_image(g);
    scene_vibrancy(g);
    scene_gray(g);

    free(g_px);
    ui_gpu_destroy(g);

    printf("\n================ A6 SUMMARY ================\n");
    printf("  PASS %d   FAIL %d\n", g_pass, g_fail);
    printf("%s\n", g_fail == 0 ? "A6 ALL PASSED" : "A6 HAS FAILURES");
    return g_fail == 0 ? 0 : 1;
}
