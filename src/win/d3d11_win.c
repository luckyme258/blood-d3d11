// Blood pkg/ui 的 D3D11 渲染后端。
//
// 上游 Windows 后端（d3d12_win.c）只支持 D3D12 + DXIL；本文件用同一套 HLSL（降到 SM 5.0）
// 和同一份 CPU 侧布局代码（ui_clips.h）实现 ui_win.h 里 23 个 ui_gpu_* 接口。
//
// 与 D3D12 版的差异（全部是 API 差异，不含设计改动）：
//   - 根签名 -> 常量缓冲 b0 / b1（b1 用一次 Map 的大 ring + SetConstantBuffers1 取偏移）
//   - 描述符堆 -> 直接 PSSetShaderResources / PSSetSamplers 绑定
//   - PSO -> VS/PS/Blend/Rasterizer/DepthStencil 分开的状态对象，绘制时组合
//   - 显式 command list/allocator/fence -> immediate context 顺序提交
//   - 资源屏障 -> 无（D3D11 运行时自己跟踪）
//   - InputLayout 为 NULL：5 个 VS 只吃 SV_VertexID / SV_InstanceID
//
// 交换链约束（A4 实测，见 docs/04-验证报告-swapchain.md）：
//   只能 UNORM 格式 + SCALING_STRETCH + FLIP_DISCARD/SEQUENTIAL；
//   sRGB 只用在 RTV 视图层描述 UNORM 后缓冲。
//
// 关键语义差异（务必注意）：
//   DrawInstanced 的 StartInstanceLocation 在 D3D11 里会计入 SV_InstanceID，
//   而 shader 已经把 base_instance 加了一次。因此这里一律传 StartInstanceLocation = 0，
//   偏移只通过 b1.base_instance 传递，避免实例索引翻倍。

#define COBJMACROS
#include "ui_win.h"
#include "../ui_clips.h"
#include "shaders_sm5.h"

#include <windows.h>
#include <d3d11_1.h>
#include <dxgi1_6.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <emmintrin.h>

#define SWAPCHAIN_BUFFERS     3u
#define SWAPCHAIN_MAX_LATENCY 1u
#define FRAME_LATENCY_WAIT_MS 100u
#define MAX_QUADS          4096u
#define MAX_TRIS           4096u
#define MAX_GLYPHS        32768u
#define MAX_RUNS           4096u   // M2 剔除用的文字 run 暂存上限
#define MAX_CLIPS         16384u
_Static_assert(MAX_CLIPS == UI_CLIP_CAP, "MAX_CLIPS must match ui_clips.h UI_CLIP_CAP");
#define MAX_STROKES        4096u
#define MAX_IMAGE_INSTS    1024u
#define MAX_IMAGES          256u
#define MAX_IMAGE_DIM     16384u
#define UI_ATLAS_DIM       2048u

// b1 的 ring：一个大常量缓冲切成 N 个 16 字节槽，靠 SetConstantBuffers1 的偏移取用。
// 4096 个槽恰好是 D3D11 常量缓冲 64KB 上限。
#define CB_SLOTS 4096u
#define CB_SLOT_BYTES 16u

#define RECOVER_HEALTHY_PRESENTS 30u

// F1：GPU fence 环。D3D11 没有 D3D12 那种 fence 对象，用 D3D11_QUERY_EVENT 环近似：
// 每次提交后 End 一个 event query 并给 token 自增；ui_gpu_pending_fence 用
// GetData(DONOTFLUSH) 判断该 token 是否已完成。槽位必须是 2 的幂（token & (N-1) 定位）。
#define FENCE_SLOTS 4u

#define COM_RELEASE(p) do { if (p) { IUnknown_Release((IUnknown *)(p)); (p) = NULL; } } while (0)


static uint64_t now_us(void) {
    static LARGE_INTEGER freq = { 0 };
    if (freq.QuadPart <= 0) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER ctr = { 0 };
    if (!QueryPerformanceCounter(&ctr) || freq.QuadPart <= 0 || ctr.QuadPart <= 0) return 0uLL;
    uint64_t ticks = (uint64_t)ctr.QuadPart;
    uint64_t f = (uint64_t)freq.QuadPart;
    return (ticks / f) * 1000000uLL + ((ticks % f) * 1000000uLL) / f;
}

// -----------------------------------------------------------------------------
// 进程级共享设备 + 编译好的 shader + 状态对象
// -----------------------------------------------------------------------------
typedef struct UiWinShared {
    IDXGIFactory2      *factory;
    ID3D11Device       *device;
    ID3D11DeviceContext *ctx;      // 同时 QI 到 ID3D11DeviceContext1
    ID3D11DeviceContext1 *ctx1;
    SRWLOCK              shader_mu;   // F3：保护 shader 槽位换代（热重载候选 → 生效）

    ID3D11VertexShader *vs_quad;
    ID3D11VertexShader *vs_tri;
    ID3D11VertexShader *vs_glyph;
    ID3D11VertexShader *vs_stroke;
    ID3D11VertexShader *vs_image;

    ID3D11PixelShader  *ps_quad;
    ID3D11PixelShader  *ps_vibrancy;
    ID3D11PixelShader  *ps_tri;
    ID3D11PixelShader  *ps_glyph;
    ID3D11PixelShader  *ps_stroke;
    ID3D11PixelShader  *ps_image;

    ID3D11BlendState        *blend_opaque;   // ONE / INV_SRC_ALPHA
    ID3D11BlendState        *blend_vibrancy; // ZERO / INV_SRC_ALPHA
    ID3D11RasterizerState   *rast;
    // ClearType 3x1（docs/27 第 4 步）：ONE / INV_SRC1_COLOR，t1 是每通道衰减因子。
    // 设备不支持 dual-source 时 blend_ct 保持 NULL，CT 路径整体关闭、全部走灰度（C6）。
    ID3D11BlendState        *blend_ct;
    ID3D11VertexShader      *vs_glyph_ct;
    ID3D11PixelShader       *ps_glyph_ct;
    ID3D11RasterizerState   *rast_clip;   // M2：ScissorEnable=TRUE 的同款状态
    ID3D11DepthStencilState *ds_off;
    ID3D11SamplerState      *samp_point;
    ID3D11SamplerState      *samp_linear;

    bool     is_warp;
    uint32_t ref_count;
    uint64_t generation;
} UiWinShared;

static SRWLOCK      g_dev_lock = SRWLOCK_INIT;
static UiWinShared *g_current[2] = { NULL, NULL };
static uint64_t     g_next_gen[2] = { 1uLL, 1uLL };

static void shared_destroy(UiWinShared *s) {
    if (!s) return;
    COM_RELEASE(s->samp_linear);
    COM_RELEASE(s->samp_point);
    COM_RELEASE(s->ds_off);
    COM_RELEASE(s->rast);
    COM_RELEASE(s->rast_clip);
    COM_RELEASE(s->blend_ct);
    COM_RELEASE(s->blend_vibrancy);
    COM_RELEASE(s->blend_opaque);
    COM_RELEASE(s->ps_glyph_ct);
    COM_RELEASE(s->ps_image);
    COM_RELEASE(s->ps_stroke);
    COM_RELEASE(s->ps_glyph);
    COM_RELEASE(s->ps_tri);
    COM_RELEASE(s->ps_vibrancy);
    COM_RELEASE(s->ps_quad);
    COM_RELEASE(s->vs_glyph_ct);
    COM_RELEASE(s->vs_image);
    COM_RELEASE(s->vs_stroke);
    COM_RELEASE(s->vs_glyph);
    COM_RELEASE(s->vs_tri);
    COM_RELEASE(s->vs_quad);
    COM_RELEASE(s->ctx1);
    COM_RELEASE(s->ctx);
    COM_RELEASE(s->device);
    COM_RELEASE(s->factory);
    free(s);
}

static bool create_states(UiWinShared *s) {
    D3D11_BLEND_DESC bd;
    memset(&bd, 0, sizeof(bd));
    bd.AlphaToCoverageEnable = FALSE;
    bd.IndependentBlendEnable = FALSE;
    D3D11_RENDER_TARGET_BLEND_DESC *rt = &bd.RenderTarget[0];
    rt->BlendEnable = TRUE;
    rt->SrcBlend = D3D11_BLEND_ONE;
    rt->DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    rt->BlendOp = D3D11_BLEND_OP_ADD;
    rt->SrcBlendAlpha = D3D11_BLEND_ONE;
    rt->DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    rt->BlendOpAlpha = D3D11_BLEND_OP_ADD;
    rt->RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;

    if (FAILED(ID3D11Device_CreateBlendState(s->device, &bd, &s->blend_opaque))) {
        fprintf(stderr, "ui d3d11: CreateBlendState(opaque) failed\n");
        return false;
    }
    rt->SrcBlend = D3D11_BLEND_ZERO;
    rt->SrcBlendAlpha = D3D11_BLEND_ZERO;
    if (FAILED(ID3D11Device_CreateBlendState(s->device, &bd, &s->blend_vibrancy))) {
        fprintf(stderr, "ui d3d11: CreateBlendState(vibrancy) failed\n");
        return false;
    }

    // ClearType 3x1：t0 是墨（src）、t1 是每通道衰减因子（src1）。设备不支持 dual-source
    // 时 CreateBlendState 会失败，这里不阻断初始化，只是把 CT 路径整体关掉（C6）。
    rt->SrcBlend       = D3D11_BLEND_ONE;
    rt->DestBlend      = D3D11_BLEND_INV_SRC1_COLOR;
    rt->SrcBlendAlpha  = D3D11_BLEND_ZERO;
    rt->DestBlendAlpha = D3D11_BLEND_ONE;
    if (FAILED(ID3D11Device_CreateBlendState(s->device, &bd, &s->blend_ct))) {
        s->blend_ct = NULL;
        fprintf(stderr, "ui d3d11: dual-source blend unavailable, ClearType stays off\n");
    }

    // 对照 D3D12：FillMode SOLID / CullMode NONE / FrontCCW FALSE / DepthClip FALSE / MSAA off。
    // 注意 D3D11 的默认光栅化状态带背面剔除，必须显式关掉（MyZig 坑 2）。
    D3D11_RASTERIZER_DESC rd;
    memset(&rd, 0, sizeof(rd));
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.FrontCounterClockwise = FALSE;
    rd.DepthBias = 0;
    rd.DepthBiasClamp = 0.0f;
    rd.SlopeScaledDepthBias = 0.0f;
    rd.DepthClipEnable = FALSE;
    rd.ScissorEnable = FALSE;
    rd.MultisampleEnable = FALSE;
    rd.AntialiasedLineEnable = FALSE;
    if (FAILED(ID3D11Device_CreateRasterizerState(s->device, &rd, &s->rast))) {
        fprintf(stderr, "ui d3d11: CreateRasterizerState failed\n");
        return false;
    }

    // M2：同一个光栅状态，只把 ScissorEnable 打开 —— 脏矩形局部重绘时用它把绘制裁到矩形里。
    // 注意 ClearRenderTargetView 不受 scissor 影响，所以局部重绘的"清底"用矩形 quad 画。
    rd.ScissorEnable = TRUE;
    if (FAILED(ID3D11Device_CreateRasterizerState(s->device, &rd, &s->rast_clip))) {
        fprintf(stderr, "ui d3d11: CreateRasterizerState(scissor) failed\n");
        return false;
    }

    D3D11_DEPTH_STENCIL_DESC dd;
    memset(&dd, 0, sizeof(dd));
    dd.DepthEnable = FALSE;
    dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    dd.DepthFunc = D3D11_COMPARISON_ALWAYS;
    dd.StencilEnable = FALSE;
    if (FAILED(ID3D11Device_CreateDepthStencilState(s->device, &dd, &s->ds_off))) {
        fprintf(stderr, "ui d3d11: CreateDepthStencilState failed\n");
        return false;
    }

    D3D11_SAMPLER_DESC sd;
    memset(&sd, 0, sizeof(sd));
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(ID3D11Device_CreateSamplerState(s->device, &sd, &s->samp_point))) {
        fprintf(stderr, "ui d3d11: CreateSamplerState(point) failed\n");
        return false;
    }
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    if (FAILED(ID3D11Device_CreateSamplerState(s->device, &sd, &s->samp_linear))) {
        fprintf(stderr, "ui d3d11: CreateSamplerState(linear) failed\n");
        return false;
    }
    return true;
}

static bool is_software_adapter(IDXGIAdapter *ad) {
    if (!ad) return false;
    DXGI_ADAPTER_DESC desc;
    if (FAILED(IDXGIAdapter_GetDesc(ad, &desc))) return false;
    return desc.VendorId == 0x1414u; // Microsoft Basic Render Driver (WARP)
}

static bool create_shaders(UiWinShared *s) {
    struct { ID3D11VertexShader **out; const unsigned char *code; size_t len; } vss[6] = {
        { &s->vs_quad,   SH_QUAD_VS,   SH_QUAD_VS_LEN },
        { &s->vs_tri,    SH_TRI_VS,    SH_TRI_VS_LEN },
        { &s->vs_glyph,  SH_GLYPH_VS,  SH_GLYPH_VS_LEN },
        { &s->vs_stroke, SH_STROKE_VS, SH_STROKE_VS_LEN },
        { &s->vs_image,  SH_IMAGE_VS,  SH_IMAGE_VS_LEN },
        { &s->vs_glyph_ct, SH_GLYPH_CT_VS, SH_GLYPH_CT_VS_LEN },
    };
    struct { ID3D11PixelShader **out; const unsigned char *code; size_t len; } pss[7] = {
        { &s->ps_quad,     SH_QUAD_FS,     SH_QUAD_FS_LEN },
        { &s->ps_vibrancy, SH_VIBRANCY_FS, SH_VIBRANCY_FS_LEN },
        { &s->ps_tri,      SH_TRI_FS,      SH_TRI_FS_LEN },
        { &s->ps_glyph,    SH_GLYPH_FS,    SH_GLYPH_FS_LEN },
        { &s->ps_stroke,   SH_STROKE_FS,   SH_STROKE_FS_LEN },
        { &s->ps_image,    SH_IMAGE_FS,    SH_IMAGE_FS_LEN },
        { &s->ps_glyph_ct, SH_GLYPH_CT_FS, SH_GLYPH_CT_FS_LEN },
    };
    for (size_t i = 0; i < 6u; i++) {
        if (FAILED(ID3D11Device_CreateVertexShader(s->device, vss[i].code, vss[i].len, NULL, vss[i].out))) {
            fprintf(stderr, "ui d3d11: CreateVertexShader[%zu] failed\n", i);
            return false;
        }
    }
    for (size_t i = 0; i < 7u; i++) {
        if (FAILED(ID3D11Device_CreatePixelShader(s->device, pss[i].code, pss[i].len, NULL, pss[i].out))) {
            fprintf(stderr, "ui d3d11: CreatePixelShader[%zu] failed\n", i);
            return false;
        }
    }
    return true;
}

static UiWinShared *shared_create_new(bool prefer_warp, uint64_t generation) {
    UiWinShared *s = calloc(1u, sizeof(UiWinShared));
    if (!s) return NULL;
    s->generation = generation;
    s->ref_count = 1u;

    static const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0,
    };
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    D3D_FEATURE_LEVEL got = 0;
    D3D_DRIVER_TYPE dt = prefer_warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE;

    HRESULT hr = D3D11CreateDevice(
        NULL, dt, NULL, flags, levels, (UINT)(sizeof(levels) / sizeof(levels[0])),
        D3D11_SDK_VERSION, &s->device, &got, &s->ctx
    );
    if (FAILED(hr) && !prefer_warp) {
        // 没有可用硬件设备时退 WARP，保证 headless CI 仍能出图（与上游策略一致）。
        hr = D3D11CreateDevice(
            NULL, D3D_DRIVER_TYPE_WARP, NULL, flags, levels,
            (UINT)(sizeof(levels) / sizeof(levels[0])),
            D3D11_SDK_VERSION, &s->device, &got, &s->ctx
        );
    }
    if (FAILED(hr) || !s->device || !s->ctx) {
        fprintf(stderr, "ui d3d11: D3D11CreateDevice failed (0x%08lx)\n", (unsigned long)hr);
        shared_destroy(s);
        return NULL;
    }
    if (got < D3D_FEATURE_LEVEL_10_0) {
        fprintf(stderr, "ui d3d11: feature level too low (%u)\n", (unsigned)got);
        shared_destroy(s);
        return NULL;
    }
    (void)ID3D11Device_QueryInterface(s->device, &IID_ID3D11DeviceContext1, (void **)&s->ctx1);

    IDXGIDevice *dxgi_dev = NULL;
    IDXGIAdapter *ad = NULL;
    if (SUCCEEDED(ID3D11Device_QueryInterface(s->device, &IID_IDXGIDevice, (void **)&dxgi_dev))) {
        if (SUCCEEDED(IDXGIDevice_GetAdapter(dxgi_dev, &ad))) {
            s->is_warp = is_software_adapter(ad);
            COM_RELEASE(ad);
        }
        COM_RELEASE(dxgi_dev);
    }
    if (prefer_warp) s->is_warp = true;

    if (!create_shaders(s) || !create_states(s)) {
        shared_destroy(s);
        return NULL;
    }
    return s;
}

static UiWinShared *shared_acquire(bool prefer_warp) {
    int lane = prefer_warp ? 1 : 0;
    AcquireSRWLockExclusive(&g_dev_lock);
    UiWinShared *s = g_current[lane];
    if (s) {
        s->ref_count++;
    } else {
        s = shared_create_new(prefer_warp, g_next_gen[lane]);
        if (s) {
            g_current[lane] = s;
            g_next_gen[lane]++;
        }
    }
    ReleaseSRWLockExclusive(&g_dev_lock);
    return s;
}

// F3：worker 线程要在编译期间持有设备（不然 UI 线程换设备/销毁时会悬空）。
static void shared_retain(UiWinShared *s) {
    if (!s) return;
    AcquireSRWLockExclusive(&g_dev_lock);
    s->ref_count++;
    ReleaseSRWLockExclusive(&g_dev_lock);
}

static void shared_release(UiWinShared *s, bool prefer_warp) {
    if (!s) return;
    int lane = prefer_warp ? 1 : 0;
    bool destroy = false;
    AcquireSRWLockExclusive(&g_dev_lock);
    if (s->ref_count > 0u) s->ref_count--;
    if (s->ref_count == 0u) {
        if (g_current[lane] == s) g_current[lane] = NULL;
        destroy = true;
    }
    ReleaseSRWLockExclusive(&g_dev_lock);
    if (destroy) shared_destroy(s);
}

static bool shared_has_newer_gen(uint64_t gen, bool prefer_warp) {
    int lane = prefer_warp ? 1 : 0;
    AcquireSRWLockShared(&g_dev_lock);
    // g_next_gen 是"下一个要分配的编号"，所以编号为 gen 的设备仍是最新时，g_next_gen == gen + 1。
    // 只有 g_next_gen 越过 gen + 1 才说明别处已经换过设备。
    bool newer = (g_next_gen[lane] > gen + 1u);
    ReleaseSRWLockShared(&g_dev_lock);
    return newer;
}

// -----------------------------------------------------------------------------
// 每实例状态
// -----------------------------------------------------------------------------
// -----------------------------------------------------------------------------
// ClearType 双图集（上游 2026-12-26 ABI，差距与计划见 docs/27）
// -----------------------------------------------------------------------------
// 新 ABI 只出现在带 BLOOD_WIN_TITLEBAR_NO_F11 的头里（0.0.23 的 pkg/ui/win/ui_win.h 没有），
// 用它在编译期分叉：旧工具链走原 A8 单图集路径，新头才编 ClearType 这一套。
#if defined(BLOOD_WIN_TITLEBAR_NO_F11)
#define UI_HAVE_CLEARTYPE_ABI 1
#else
#define UI_HAVE_CLEARTYPE_ABI 0
#endif

#if UI_HAVE_CLEARTYPE_ABI
// 进程级配置：SPI 系统字体平滑设置 + BLOOD_UI_CLEARTYPE 环境变量（0=强关，1=强开含 headless）。
typedef struct UiCtCfg {
    bool     os_enabled;
    bool     bgr;
    uint32_t contrast; // 1000..2200（gamma = contrast * 0.001f，默认 1400）
    int      env_mode; // -1 未设，0 强关，1 强开
} UiCtCfg;

static SRWLOCK g_ct_lock = SRWLOCK_INIT;
static UiCtCfg g_ct_cfg = { false, false, 1400u, -1 };

static uint32_t ct_clamp_contrast(uint32_t fsc) {
    if (fsc == 0u) return 1400u;
    if (fsc < 1000u) return 1000u;
    if (fsc > 2200u) return 2200u;
    return fsc;
}

// 契约：全局函数、无 UiGpu* 参数；写进程级配置，下一次 ui_gpu_frame 生效（同上游 d3d12 做法）。
void ui_gpu_refresh_cleartype(void) {
    BOOL  fs = FALSE;
    UINT  fst = 0u;
    UINT  fsc = 1400u;
    UINT  fso = FE_FONTSMOOTHINGORIENTATIONRGB;
    bool  got_fs = SystemParametersInfoW(SPI_GETFONTSMOOTHING, 0u, &fs, 0u) != FALSE;
    bool  got_fst = SystemParametersInfoW(SPI_GETFONTSMOOTHINGTYPE, 0u, &fst, 0u) != FALSE;
    if (!SystemParametersInfoW(SPI_GETFONTSMOOTHINGCONTRAST, 0u, &fsc, 0u)) fsc = 1400u;
    if (!SystemParametersInfoW(SPI_GETFONTSMOOTHINGORIENTATION, 0u, &fso, 0u)) {
        fso = FE_FONTSMOOTHINGORIENTATIONRGB;
    }
    char  buf[8];
    DWORD en = GetEnvironmentVariableA("BLOOD_UI_CLEARTYPE", buf, (DWORD)sizeof(buf));
    int   env_mode = -1;
    if (en == 1u && buf[0] == '0') env_mode = 0;
    else if (en == 1u && buf[0] == '1') env_mode = 1;

    AcquireSRWLockExclusive(&g_ct_lock);
    g_ct_cfg.os_enabled = got_fs && got_fst && (fs != FALSE) && (fst == FE_FONTSMOOTHINGCLEARTYPE);
    g_ct_cfg.bgr = (fso == FE_FONTSMOOTHINGORIENTATIONBGR);
    g_ct_cfg.contrast = ct_clamp_contrast((uint32_t)fsc);
    g_ct_cfg.env_mode = env_mode;
    ReleaseSRWLockExclusive(&g_ct_lock);
}

static void ct_read_cfg(bool *out_os_en, bool *out_bgr, uint32_t *out_contrast, int *out_env_mode) {
    AcquireSRWLockShared(&g_ct_lock);
    bool     os_en = g_ct_cfg.os_enabled;
    bool     bgr = g_ct_cfg.bgr;
    uint32_t contrast = g_ct_cfg.contrast;
    int      env_mode = g_ct_cfg.env_mode;
    ReleaseSRWLockShared(&g_ct_lock);
    if (out_os_en) *out_os_en = os_en;
    if (out_bgr) *out_bgr = bgr;
    if (out_contrast) *out_contrast = contrast;
    if (out_env_mode) *out_env_mode = env_mode;
}
#endif // UI_HAVE_CLEARTYPE_ABI

typedef struct UiGpu {
    UiWinShared *shared;
    uint64_t     dev_gen;
    UiWinSurface surf;
    bool         headless;
    uint32_t     width_pt, height_pt;
    uint32_t     px_w, px_h;
    float        scale;
    UiText      *text;
    uint64_t     frame_ix;
    // 显存账（UI_D3D11_ATLAS_STAT=N，docs/31）：每 N 帧打一次固定分配与累计上载。
    uint32_t     stat_every;
    uint64_t     stat_frames;

    ID3D11Buffer             *buf_quads, *buf_tris, *buf_glyphs, *buf_clips, *buf_strokes, *buf_imgs;
    ID3D11ShaderResourceView *srv_quads, *srv_tris, *srv_glyphs, *srv_clips, *srv_strokes, *srv_imgs;
    ID3D11Buffer             *cb_frame;   // b0：FrameUniforms（16B）
    ID3D11Buffer             *cb_draw;    // b1：DrawCB（16B），每个 draw 前 UpdateSubresource

    ID3D11Texture2D          *atlas_tex;
    ID3D11ShaderResourceView *atlas_srv;
#if UI_HAVE_CLEARTYPE_ABI
    // ClearType 双图集（docs/27 §2.1）：atlas_tex 是 A8 覆盖度图集，这里是对应的 RGBA8 伴随图集。
    // 惰性创建：只有文本对象真的分配了 atlas_rgba 才建；overlay 表面永不创建（契约要求 0 字节）。
    ID3D11Texture2D          *atlas_tex_rgba;
    ID3D11ShaderResourceView *atlas_srv_rgba;
    bool                      is_overlay;
    bool                      ct_frame;                  // 本帧走 3x1 ClearType
    uint32_t                  ct_bits[MAX_GLYPHS / 32u]; // 每 GlyphInst 1 bit，由 text 侧填
    uint32_t                  ct_pad;                    // DrawCB.draw_pad：低 16 位对比度、bit16 = BGR、
                                                               // bit17..24 底色 sRGB、bit25..26 极性（0 auto / 1 light / 2 dark）
    // run 级极性（docs/30 §6 第 1 条）：每 GlyphInst 1 字节，0 = run 没声明（auto），1 = on-light，2 = on-dark。
    // 形状阶段按 run 填写，绘制时 CT 段再按它二次切段，同屏混排就不用退回"整帧 auto"了。
    uint8_t                   run_pol[MAX_GLYPHS];
    bool                      pol_forced;                // UI_D3D11_CT_POL 强制：忽略 run 级极性（调参入口仍要能压过一切）
    uint32_t                  atlas_rgba_uploads;        // 伴随图集上传次数（判据 C4）
    uint64_t                  atlas_rgba_rows;           // 伴随图集累计行数（判据 C4）
#endif

    ID3D11Texture2D          *image_tex[MAX_IMAGES];
    ID3D11ShaderResourceView *image_srv[MAX_IMAGES];
    struct {
        ID3D11Texture2D          *tex;
        ID3D11ShaderResourceView *srv;
        bool                      premul;
    } externals[UI_MAX_EXTERNAL];
    ID3D11ShaderResourceView *dummy_srv;

    ID3D11Texture2D          *target_tex;
    ID3D11RenderTargetView   *target_rtv;

    IDXGISwapChain3          *swapchain;
    ID3D11Texture2D          *sc_tex[SWAPCHAIN_BUFFERS];
    ID3D11RenderTargetView   *sc_rtv[SWAPCHAIN_BUFFERS];
    uint64_t                  swapchain_gen;
    bool                      swapchain_waitable;
    bool                      frame_latency_ready;
    HANDLE                    frame_latency_handle;

    QuadInst   *quads;
    TriInst    *tris;
    GlyphInst  *glyphs;
    ClipRect   *clips;
    StrokeInst *strokes;
    ImageInst  *imgs;
    uint32_t    prev_clip_count;
    uint32_t    icon_run_prefix;

    uint32_t device_removed_count;
    uint64_t recover_backoff_us;
    uint64_t next_recover_us;
    uint32_t healthy_presents;
    bool     device_lost;
    // ---- M1：静态帧跳过（设计与判据见 docs/19 §5）----
    // 把每帧入参（quads/tris/runs/text/strokes/images/clips + 各 count + ic_prefix
    // + sidebar_w_pt + flags）存成一份快照，与上一帧逐字节比对；完全一致就整帧跳过
    // （不 clear、不 draw、不 CopyResource、不 Present），target_tex 仍持有正确内容。
    bool     shape_bulk;      // UI_D3D11_SHAPE_BULK=1 时退回「逐 band 一次整表整形」（测量与逃生开关）
    bool     skip_static;     // UI_D3D11_SKIP_STATIC!=0 时开启（默认开，"0" 关）
    bool     have_prev;       // 上一帧真的画完过，快照有效
    uint64_t content_epoch;   // 内容变化计数：任何上载都自增，让跳过资格失效
    uint64_t prev_epoch;
    uint8_t *blob_prev;       // 上一帧入参快照（头 + 七个数组，布局见 FrameLayout）
    size_t   prev_cap;
    size_t   prev_len;
    uint64_t skip_frames;     // 自证用：跳过 / 总计
    uint64_t total_frames;

    // ---- M2：脏矩形局部重绘（docs/19 §5 第二格）----
    bool     dirty_on;        // UI_D3D11_DIRTY!=0 时开启（默认开，"0" 关）
    bool     partial;         // 本帧是否走局部重绘
    int      scissor[4];      // 本帧脏矩形，像素坐标 x0/y0/x1/y1（右下开区间）
    uint64_t partial_frames;  // 自证用
    uint64_t full_frames;
    QuadInst   *cq;           // 剔除后的几何暂存（局部重绘时用）
    TriInst    *ct;
    StrokeInst *cs;
    ImageInst  *ci;
    TextRun    *cr;

    // ---- M3：状态机（docs/19 §5 第三格）----
    // need_full 是"下一帧必须整帧重画"的唯一权威：resize / 设备重建 / 从最小化恢复 /
    // 被遮挡后恢复都置位，M1 跳过与 M2 局部都必须让路。
    bool     need_full;
    bool     minimized_skip;      // 上一帧是在最小化状态下被直接丢弃的
    bool     occluded;            // 上一次 Present 返回 DXGI_STATUS_OCCLUDED
    uint64_t full_forced_frames;  // 自证：被 need_full 强制整帧的帧数
    uint64_t minimized_frames;    // 自证：最小化期间直接返回的帧数

    // ---- F1：GPU fence（D3D11_QUERY_EVENT 环，语义对齐上游 d3d12_win.c:556）----
    // 上游 RenderQueue 用 pending_fence 判断"这次提交的 native fence 能不能回收
    // retired 纹理代"：返回 token 表示还在飞，返回 0 表示已完成。恒返回 0（旧实现）
    // 等于告诉调用方"GPU 已经空了"，会在纹理代仍被在飞命令采样时就回收。
    ID3D11Query *fence_q[FENCE_SLOTS];
    uint64_t     fence_q_tok[FENCE_SLOTS];  // 该槽最近一次 End 的 token（0 = 空槽）
    uint64_t     fence_seq;                 // 已 End 的最大 token
    uint64_t     fence_armed;               // 自证：一共 End 过多少次
    uint64_t     fence_pending_hits;        // 自证：被判为"在飞"的查询次数

    // ---- F3：HLSL 热重载 ----
    // 状态机与上游 d3d12 版一致：IDLE(0) / BUSY(1) / OK(2) / ERROR(3)，
    // 打包方式见 ui_gpu_shader_reload_status 注释。
    SRWLOCK             shader_mu;
    CONDITION_VARIABLE  shader_cv;
    HANDLE              shader_thread;
    bool                shader_shutdown;
    char               *shader_pending_src;   // 已拷贝进堆的待编译源码（长度为 0 表示空）
    size_t              shader_pending_len;
    uint64_t            shader_pending_seq;   // 该请求的序号（用于 latest-request-wins）
    uint64_t            shader_req_seq;       // 最新一次请求的序号
    uint64_t            shader_gen;           // 每次状态切换自增（与上游 shader_reload_gen 同义）
    uint32_t            shader_state;
    uint32_t            shader_ms;            // 上次编译耗时（毫秒）
    char                shader_msg[512];
    void              (*shader_cb)(void *);
    void               *shader_cb_ctx;
    ID3D11VertexShader *cand_vs[6];           // 待 UI 线程提交的候选（顺序同 k_vs_entries）
    ID3D11PixelShader  *cand_ps[7];
    uint64_t            cand_gen;             // 非 0 表示有候选等待提交
    uint64_t            shader_commit_seen;   // 自证：累计提交过几轮候选
} UiGpu;

// 实现在"帧间 diff"一节（ui_gpu_render 之前）；create/resize/recover/上载都在它前面，
// 所以这里前置声明。
static void content_touch(UiGpu *g);
static void fence_arm(UiGpu *g);

static ID3D11Buffer *create_structured(UiWinShared *s, uint32_t count, uint32_t stride, ID3D11ShaderResourceView **out_srv) {
    D3D11_BUFFER_DESC bd;
    memset(&bd, 0, sizeof(bd));
    bd.ByteWidth = count * stride;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bd.StructureByteStride = stride;
    ID3D11Buffer *buf = NULL;
    if (FAILED(ID3D11Device_CreateBuffer(s->device, &bd, NULL, &buf)) || !buf) return NULL;

    D3D11_SHADER_RESOURCE_VIEW_DESC sd;
    memset(&sd, 0, sizeof(sd));
    sd.Format = DXGI_FORMAT_UNKNOWN;
    sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
    sd.BufferEx.FirstElement = 0u;
    sd.BufferEx.NumElements = count;
    sd.BufferEx.Flags = 0u;
    if (FAILED(ID3D11Device_CreateShaderResourceView(s->device, (ID3D11Resource *)buf, &sd, out_srv))) {
        COM_RELEASE(buf);
        return NULL;
    }
    return buf;
}

static bool create_gpu_objects(UiGpu *g) {
    UiWinShared *s = g->shared;
    g->buf_quads   = create_structured(s, MAX_QUADS,       sizeof(QuadInst),   &g->srv_quads);
    g->buf_tris    = create_structured(s, MAX_TRIS,        sizeof(TriInst),    &g->srv_tris);
    g->buf_glyphs  = create_structured(s, MAX_GLYPHS,      sizeof(GlyphInst),  &g->srv_glyphs);
    g->buf_clips   = create_structured(s, MAX_CLIPS,       sizeof(ClipRect),   &g->srv_clips);
    g->buf_strokes = create_structured(s, MAX_STROKES,     sizeof(StrokeInst), &g->srv_strokes);
    g->buf_imgs    = create_structured(s, MAX_IMAGE_INSTS, sizeof(ImageInst),  &g->srv_imgs);
    if (!g->buf_quads || !g->buf_tris || !g->buf_glyphs || !g->buf_clips || !g->buf_strokes || !g->buf_imgs) {
        fprintf(stderr, "ui d3d11: structured buffer creation failed\n");
        return false;
    }

    D3D11_BUFFER_DESC cbd;
    memset(&cbd, 0, sizeof(cbd));
    cbd.ByteWidth = CB_SLOT_BYTES;
    cbd.Usage = D3D11_USAGE_DEFAULT;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(ID3D11Device_CreateBuffer(s->device, &cbd, NULL, &g->cb_frame)) || !g->cb_frame) {
        fprintf(stderr, "ui d3d11: frame constant buffer creation failed\n");
        return false;
    }
    if (FAILED(ID3D11Device_CreateBuffer(s->device, &cbd, NULL, &g->cb_draw)) || !g->cb_draw) {
        fprintf(stderr, "ui d3d11: draw constant buffer creation failed\n");
        return false;
    }

    D3D11_TEXTURE2D_DESC td;
    memset(&td, 0, sizeof(td));
    td.Width = UI_ATLAS_DIM;
    td.Height = UI_ATLAS_DIM;
    td.MipLevels = 1u;
    td.ArraySize = 1u;
    td.Format = DXGI_FORMAT_R8_UNORM;
    td.SampleDesc.Count = 1u;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(ID3D11Device_CreateTexture2D(s->device, &td, NULL, &g->atlas_tex)) || !g->atlas_tex) {
        fprintf(stderr, "ui d3d11: atlas texture creation failed\n");
        return false;
    }
    if (FAILED(ID3D11Device_CreateShaderResourceView(s->device, (ID3D11Resource *)g->atlas_tex, NULL, &g->atlas_srv))) {
        fprintf(stderr, "ui d3d11: atlas SRV creation failed\n");
        return false;
    }

    // t7 的安全兜底：1x1 透明 RGBA8。
    {
        uint8_t px[4] = { 0u, 0u, 0u, 0u };
        D3D11_SUBRESOURCE_DATA init = { .pSysMem = px, .SysMemPitch = 4u, .SysMemSlicePitch = 4u };
        D3D11_TEXTURE2D_DESC dd2 = td;
        dd2.Width = 1u;
        dd2.Height = 1u;
        dd2.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        ID3D11Texture2D *dummy = NULL;
        if (FAILED(ID3D11Device_CreateTexture2D(s->device, &dd2, &init, &dummy))) return false;
        HRESULT hr = ID3D11Device_CreateShaderResourceView(s->device, (ID3D11Resource *)dummy, NULL, &g->dummy_srv);
        COM_RELEASE(dummy);
        if (FAILED(hr)) return false;
    }
    return true;
}

static void release_gpu_objects(UiGpu *g, bool release_shared) {
    for (uint32_t i = 0u; i < MAX_IMAGES; i++) {
        COM_RELEASE(g->image_srv[i]);
        COM_RELEASE(g->image_tex[i]);
    }
    for (uint32_t i = 0u; i < UI_MAX_EXTERNAL; i++) {
        COM_RELEASE(g->externals[i].srv);
        COM_RELEASE(g->externals[i].tex);
    }
    COM_RELEASE(g->dummy_srv);
    COM_RELEASE(g->atlas_srv);
    COM_RELEASE(g->atlas_tex);
#if UI_HAVE_CLEARTYPE_ABI
    COM_RELEASE(g->atlas_srv_rgba);
    COM_RELEASE(g->atlas_tex_rgba);
#endif
    COM_RELEASE(g->cb_draw);
    COM_RELEASE(g->cb_frame);
    COM_RELEASE(g->srv_imgs);  COM_RELEASE(g->buf_imgs);
    COM_RELEASE(g->srv_strokes); COM_RELEASE(g->buf_strokes);
    COM_RELEASE(g->srv_clips); COM_RELEASE(g->buf_clips);
    COM_RELEASE(g->srv_glyphs); COM_RELEASE(g->buf_glyphs);
    COM_RELEASE(g->srv_tris);  COM_RELEASE(g->buf_tris);
    COM_RELEASE(g->srv_quads); COM_RELEASE(g->buf_quads);
    for (uint32_t i = 0u; i < FENCE_SLOTS; i++) { COM_RELEASE(g->fence_q[i]); g->fence_q_tok[i] = 0uLL; }
    g->fence_seq = 0uLL;
    for (uint32_t i = 0u; i < SWAPCHAIN_BUFFERS; i++) COM_RELEASE(g->sc_rtv[i]);
    COM_RELEASE(g->swapchain);
    COM_RELEASE(g->target_rtv);
    COM_RELEASE(g->target_tex);
    if (g->frame_latency_handle) {
        CloseHandle(g->frame_latency_handle);
        g->frame_latency_handle = NULL;
    }
    if (release_shared && g->shared) {
        shared_release(g->shared, g->surf.prefer_warp);
        g->shared = NULL;
    }
}

// -----------------------------------------------------------------------------
// 目标（离屏 RT / 交换链）
// -----------------------------------------------------------------------------
static bool create_target_offscreen(UiGpu *g) {
    if (g->px_w == 0u || g->px_h == 0u) return false;
    UiWinShared *s = g->shared;

    // 关键：资源必须是 TYPELESS，才能用 sRGB 格式的 RTV 视图描述它。
    // 本机实测（AMD HD 7480D / Win11）：UNORM 资源 + sRGB RTV 直接返回 0x80070057(E_INVALIDARG)。
    D3D11_TEXTURE2D_DESC td;
    memset(&td, 0, sizeof(td));
    td.Width = g->px_w;
    td.Height = g->px_h;
    td.MipLevels = 1u;
    td.ArraySize = 1u;
    td.Format = DXGI_FORMAT_B8G8R8A8_TYPELESS;
    td.SampleDesc.Count = 1u;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    HRESULT hr = ID3D11Device_CreateTexture2D(s->device, &td, NULL, &g->target_tex);
    if (FAILED(hr) || !g->target_tex) {
        fprintf(stderr, "ui d3d11: CreateTexture2D(target %ux%u) failed (0x%08lx)\n", g->px_w, g->px_h, (unsigned long)hr);
        return false;
    }

    D3D11_RENDER_TARGET_VIEW_DESC rd;
    memset(&rd, 0, sizeof(rd));
    rd.Format = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    hr = ID3D11Device_CreateRenderTargetView(s->device, (ID3D11Resource *)g->target_tex, &rd, &g->target_rtv);
    if (FAILED(hr)) {
        fprintf(stderr, "ui d3d11: CreateRenderTargetView(sRGB on UNORM target) failed (0x%08lx)\n", (unsigned long)hr);
        return false;
    }
    return true;
}

static bool create_swapchain(UiGpu *g) {
    if (g->px_w == 0u || g->px_h == 0u) return false;
    UiWinShared *s = g->shared;
    if (!s->factory) {
        IDXGIDevice *dxgi_dev = NULL;
        IDXGIAdapter *ad = NULL;
        IDXGIFactory2 *fac = NULL;
        if (FAILED(ID3D11Device_QueryInterface(s->device, &IID_IDXGIDevice, (void **)&dxgi_dev))) {
            fprintf(stderr, "ui d3d11: swapchain: QI IDXGIDevice failed\n");
            return false;
        }
        HRESULT hr = IDXGIDevice_GetAdapter(dxgi_dev, &ad);
        if (SUCCEEDED(hr)) hr = IDXGIAdapter_GetParent(ad, &IID_IDXGIFactory2, (void **)&fac);
        COM_RELEASE(ad);
        COM_RELEASE(dxgi_dev);
        if (FAILED(hr) || !fac) {
            fprintf(stderr, "ui d3d11: swapchain: GetParent(IDXGIFactory2) failed 0x%08lx\n", (unsigned long)hr);
            return false;
        }
        s->factory = fac;
    }

    DXGI_SWAP_CHAIN_DESC1 scd;
    memset(&scd, 0, sizeof(scd));
    scd.Width = g->px_w;
    scd.Height = g->px_h;
    scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;       // A4 实测：sRGB 格式必被拒
    scd.SampleDesc.Count = 1u;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = SWAPCHAIN_BUFFERS;
    scd.Scaling = DXGI_SCALING_STRETCH;            // A4 实测：SCALING_NONE 必被拒
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    scd.AlphaMode = (g->surf.kind == UI_WIN_SURFACE_DCOMP) ? DXGI_ALPHA_MODE_PREMULTIPLIED
                                                           : DXGI_ALPHA_MODE_IGNORE;
    scd.Flags = (UINT)DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;

    IDXGISwapChain1 *sc1 = NULL;
    HRESULT hr;
    if (g->surf.kind == UI_WIN_SURFACE_DCOMP) {
        hr = IDXGIFactory2_CreateSwapChainForComposition(s->factory, (IUnknown *)s->device, &scd, NULL, &sc1);
    } else {
        if (!g->surf.hwnd) {
            fprintf(stderr, "ui d3d11: swapchain: hwnd is NULL\n");
            return false;
        }
        hr = IDXGIFactory2_CreateSwapChainForHwnd(s->factory, (IUnknown *)s->device, (HWND)g->surf.hwnd, &scd, NULL, NULL, &sc1);
    }
    bool waitable = true;
    if (FAILED(hr) || !sc1) {
        COM_RELEASE(sc1);
        scd.Flags = 0u;
        waitable = false;
        if (g->surf.kind == UI_WIN_SURFACE_DCOMP) {
            hr = IDXGIFactory2_CreateSwapChainForComposition(s->factory, (IUnknown *)s->device, &scd, NULL, &sc1);
        } else {
            hr = IDXGIFactory2_CreateSwapChainForHwnd(s->factory, (IUnknown *)s->device, (HWND)g->surf.hwnd, &scd, NULL, NULL, &sc1);
        }
    }
    if (FAILED(hr) || !sc1) {
        fprintf(stderr, "ui d3d11: CreateSwapChain failed (0x%08lx) %ux%u fmt=%u buffers=%u effect=%u scaling=%u flags=0x%x\n",
                (unsigned long)hr, scd.Width, scd.Height, (unsigned)scd.Format, scd.BufferCount,
                (unsigned)scd.SwapEffect, (unsigned)scd.Scaling, scd.Flags);
        COM_RELEASE(sc1);
        return false;
    }
    hr = IDXGISwapChain1_QueryInterface(sc1, &IID_IDXGISwapChain3, (void **)&g->swapchain);
    COM_RELEASE(sc1);
    if (FAILED(hr) || !g->swapchain) {
        fprintf(stderr, "ui d3d11: swapchain: QI IDXGISwapChain3 failed 0x%08lx\n", (unsigned long)hr);
        return false;
    }

    g->swapchain_waitable = waitable;
    g->frame_latency_ready = false;
    if (waitable) {
        if (SUCCEEDED(IDXGISwapChain3_SetMaximumFrameLatency(g->swapchain, SWAPCHAIN_MAX_LATENCY))) {
            HANDLE fh = IDXGISwapChain3_GetFrameLatencyWaitableObject(g->swapchain);
            if (fh) {
                g->frame_latency_handle = fh;   // DXGI 拥有该句柄，不能 CloseHandle
                g->frame_latency_ready = true;
            }
        }
    }

    // A8 实测（2026-12-25）：本机（Radeon HD 7480D，FL 11_0）上 CreateSwapChainForHwnd
    // 接受 BufferCount=3 并返回成功，但实际只给 1 个后缓冲 —— GetBuffer(1) 返回
    // 0x887A0001（DXGI_ERROR_INVALID_CALL）。结构体布局已逐字段核对（sizeof=48、偏移全对），
    // 传入参数也正确（Format=87 UNORM、Effect=4 FLIP_DISCARD、Scaling=0 STRETCH），
    // 因此这是驱动/系统对该 flip 配置的限制，不是调用方错误。
    //
    // 结论：**不预取全部后缓冲**。flip 模型的标准做法是每帧取
    // GetCurrentBackBufferIndex 再按需 GetBuffer；本后端也只写当前后缓冲
    // （离屏 sRGB 画布 CopyResource 过去），所以既不需要后缓冲 RTV，
    // 也不需要长期持有后缓冲引用。见 ui_gpu_render 的呈现段。
    {
        ID3D11Texture2D *probe = NULL;
        HRESULT phr = IDXGISwapChain3_GetBuffer(g->swapchain, 0u, &IID_ID3D11Texture2D, (void **)&probe);
        if (FAILED(phr) || !probe) {
            fprintf(stderr, "ui d3d11: swapchain: GetBuffer(0) failed 0x%08lx\n", (unsigned long)phr);
            return false;
        }
        COM_RELEASE(probe);
    }
    g->swapchain_gen++;
    return true;
}

static void drop_targets(UiGpu *g) {
    for (uint32_t i = 0u; i < SWAPCHAIN_BUFFERS; i++) {
        COM_RELEASE(g->sc_rtv[i]);
        COM_RELEASE(g->sc_tex[i]);
    }
    COM_RELEASE(g->swapchain);
    g->swapchain_gen++;
    COM_RELEASE(g->target_rtv);
    COM_RELEASE(g->target_tex);
    if (g->frame_latency_handle) {
        // DXGI 持有的 waitable 句柄随 swapchain 一起失效，这里只清指针，不 CloseHandle。
        g->frame_latency_handle = NULL;
    }
    g->swapchain_waitable = false;
    g->frame_latency_ready = false;
}

static bool configure_targets(UiGpu *g) {
    if (g->px_w == 0u || g->px_h == 0u) {
        fprintf(stderr, "ui d3d11: configure: zero size %ux%u\n", g->px_w, g->px_h);
        return false;
    }
    // 两种模式都持有离屏 sRGB 画布：headless 直接读它，窗口态位拷贝到后缓冲后 Present。
    if (!g->target_tex && !create_target_offscreen(g)) {
        fprintf(stderr, "ui d3d11: configure: create_target_offscreen failed (%ux%u)\n", g->px_w, g->px_h);
        return false;
    }
    if (g->headless) return true;
    if (!g->swapchain && !create_swapchain(g)) {
        fprintf(stderr, "ui d3d11: configure: create_swapchain failed kind=%d hwnd=%p\n",
                (int)g->surf.kind, g->surf.hwnd);
        return false;
    }
    return true;
}

// -----------------------------------------------------------------------------
// 上传：图集 / 图片 / 外部纹理
// -----------------------------------------------------------------------------
#if UI_HAVE_CLEARTYPE_ABI
// 惰性创建 RGBA8 伴随图集：只在文本对象真的分配了 atlas_rgba（ClearType 真生效）时才建；
// overlay 表面永不创建。设备丢失重建后由下一帧再次惰性建。
static void ensure_atlas_rgba(UiGpu *g) {
    if (!g || g->atlas_tex_rgba || g->is_overlay) return;
    if (!ui_text_atlas_rgba(g->text)) return;
    D3D11_TEXTURE2D_DESC td;
    memset(&td, 0, sizeof(td));
    td.Width = UI_ATLAS_DIM;
    td.Height = UI_ATLAS_DIM;
    td.MipLevels = 1u;
    td.ArraySize = 1u;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1u;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(ID3D11Device_CreateTexture2D(g->shared->device, &td, NULL, &g->atlas_tex_rgba)) ||
        !g->atlas_tex_rgba) {
        COM_RELEASE(g->atlas_tex_rgba);
        return;
    }
    if (FAILED(ID3D11Device_CreateShaderResourceView(
            g->shared->device, (ID3D11Resource *)g->atlas_tex_rgba, NULL, &g->atlas_srv_rgba))) {
        COM_RELEASE(g->atlas_tex_rgba);
        return;
    }
}

static void upload_atlas_rgba_rows(UiGpu *g, uint32_t y0, uint32_t rows) {
    if (!g->atlas_tex_rgba || rows == 0u) return;
    const uint8_t *src = ui_text_atlas_rgba(g->text);
    if (!src) return;
    D3D11_BOX box = { 0u, y0, 0u, UI_ATLAS_DIM, y0 + rows, 1u };
    ID3D11DeviceContext_UpdateSubresource(
        g->shared->ctx, (ID3D11Resource *)g->atlas_tex_rgba, 0u, &box,
        src + (size_t)y0 * UI_ATLAS_DIM * 4u, UI_ATLAS_DIM * 4u, 0u
    );
    g->atlas_rgba_uploads++;
    g->atlas_rgba_rows += rows;
}
#endif // UI_HAVE_CLEARTYPE_ABI

static void upload_atlas_rows(UiGpu *g, uint32_t y0, uint32_t rows) {
    if (rows == 0u || !g->atlas_tex) return;
    const uint8_t *src = ui_text_atlas(g->text);
    if (!src) return;
    D3D11_BOX box = { 0u, y0, 0u, UI_ATLAS_DIM, y0 + rows, 1u };
    // SrcRowPitch 直接指图集内存（行距 = UI_ATLAS_DIM），不做中间拷贝。
    ID3D11DeviceContext_UpdateSubresource(
        g->shared->ctx, (ID3D11Resource *)g->atlas_tex, 0u, &box,
        src + (size_t)y0 * UI_ATLAS_DIM, UI_ATLAS_DIM, 0u
    );
}

uint32_t ui_gpu_upload_image(UiGpu *g, uint32_t image, const uint8_t *rgba, uint64_t len, uint32_t w, uint32_t h) {
    if (getenv("UI_D3D11_TRACE")) {
        fprintf(stderr, "ui_gpu_upload_image: g=%p shared=%p rgba=%p image=%u len=%llu w=%u h=%u\n",
                (void *)g, g ? (void *)g->shared : NULL, (const void *)rgba,
                image, (unsigned long long)len, w, h);
    }
    if (!g || !g->shared || !rgba) return 0u;
    if (w == 0u || h == 0u || w > MAX_IMAGE_DIM || h > MAX_IMAGE_DIM) return 0u;
    if (len < (uint64_t)w * (uint64_t)h * 4uLL) return 0u;

    // image == 0 表示「自动分配第一个空槽」，返回值即槽号（1-based），拿不到才返回 0。
    // 上游 d3d12_win.c 就是这个语义 —— 当成非法值直接拒会让 upload_image 永远返回 none。
    uint32_t idx;
    if (image == 0u) {
        idx = UINT32_MAX;
        for (uint32_t i = 0u; i < MAX_IMAGES; i++) {
            if (!g->image_tex[i]) { idx = i; break; }
        }
        if (idx == UINT32_MAX) return 0u;
    } else if (image <= MAX_IMAGES) {
        idx = image - 1u;
    } else {
        return 0u;
    }

    COM_RELEASE(g->image_srv[idx]);
    COM_RELEASE(g->image_tex[idx]);
    D3D11_TEXTURE2D_DESC td;
    memset(&td, 0, sizeof(td));
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1u;
    td.ArraySize = 1u;
    // sRGB 与上游一致：采样时由硬件做 sRGB→linear，纯 UNORM 会让图片发灰变亮。
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    td.SampleDesc.Count = 1u;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init = { .pSysMem = rgba, .SysMemPitch = w * 4u, .SysMemSlicePitch = w * h * 4u };
    HRESULT hr = ID3D11Device_CreateTexture2D(g->shared->device, &td, &init, &g->image_tex[idx]);
    if (FAILED(hr)) {
        if (getenv("UI_D3D11_TRACE")) {
            fprintf(stderr, "ui_gpu_upload_image: CreateTexture2D(%ux%u) failed 0x%08lx\n",
                    w, h, (unsigned long)hr);
        }
        return 0u;
    }
    hr = ID3D11Device_CreateShaderResourceView(g->shared->device, (ID3D11Resource *)g->image_tex[idx], NULL, &g->image_srv[idx]);
    if (FAILED(hr)) {
        if (getenv("UI_D3D11_TRACE")) {
            fprintf(stderr, "ui_gpu_upload_image: CreateShaderResourceView failed 0x%08lx\n", (unsigned long)hr);
        }
        COM_RELEASE(g->image_tex[idx]);
        return 0u;
    }
    content_touch(g);   // 图片内容变了（入参里只有 image 句柄，看不出像素差异）
    return idx + 1u;
}

void ui_gpu_release_image(UiGpu *g, uint32_t image) {
    if (!g || image < 1u || image > MAX_IMAGES) return;
    COM_RELEASE(g->image_srv[image - 1u]);
    COM_RELEASE(g->image_tex[image - 1u]);
    content_touch(g);
}

bool ui_gpu_upload_external_pixels(
    UiGpu *g, uint32_t slot,
    const uint8_t *pixels, uint64_t pixels_len,
    uint32_t w, uint32_t h, uint32_t row_bytes, uint32_t order
) {
    if (!g || !g->shared || !pixels || slot < 1u || slot > UI_MAX_EXTERNAL) return false;
    if (w == 0u || h == 0u || w > MAX_IMAGE_DIM || h > MAX_IMAGE_DIM) return false;
    if (row_bytes < w * 4u) return false;
    if (pixels_len < (uint64_t)row_bytes * (uint64_t)h) return false;

    uint32_t idx = slot - 1u;
    // PixelOrder（ui_types.h:301）：0 = RGBA8，1 = BGRA8。直接选对应 DXGI 格式即可 ——
    // shader 统一按 RGBA 采样，通道重排与 sRGB→linear 都由硬件做，不需要 CPU 交换。
    // （旧实现把 0 当 BGRA 做交换，方向正好反了，且漏了 sRGB。）
    DXGI_FORMAT fmt = (order == 1u) ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB
                                    : DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;

    COM_RELEASE(g->externals[idx].srv);
    COM_RELEASE(g->externals[idx].tex);
    D3D11_TEXTURE2D_DESC td;
    memset(&td, 0, sizeof(td));
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1u;
    td.ArraySize = 1u;
    td.Format = fmt;
    td.SampleDesc.Count = 1u;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init = { .pSysMem = pixels, .SysMemPitch = row_bytes, .SysMemSlicePitch = (UINT)(row_bytes * h) };
    HRESULT hr = ID3D11Device_CreateTexture2D(g->shared->device, &td, &init, &g->externals[idx].tex);
    if (FAILED(hr)) return false;
    hr = ID3D11Device_CreateShaderResourceView(g->shared->device, (ID3D11Resource *)g->externals[idx].tex, NULL, &g->externals[idx].srv);
    if (FAILED(hr)) {
        COM_RELEASE(g->externals[idx].tex);
        return false;
    }
    g->externals[idx].premul = (order == 2u);
    content_touch(g);   // 同一 slot 换了像素但入参不变，必须让静态跳过失效
    return true;
}

bool ui_gpu_clear_external_texture(UiGpu *g, uint32_t slot) {
    if (!g || slot < 1u || slot > UI_MAX_EXTERNAL) return false;
    COM_RELEASE(g->externals[slot - 1u].srv);
    COM_RELEASE(g->externals[slot - 1u].tex);
    content_touch(g);
    return true;
}

// -----------------------------------------------------------------------------
// 生命周期
// -----------------------------------------------------------------------------
static bool alloc_cpu_copies(UiGpu *g) {
    g->quads   = calloc(MAX_QUADS, sizeof(QuadInst));
    g->tris    = calloc(MAX_TRIS, sizeof(TriInst));
    g->glyphs  = calloc(MAX_GLYPHS, sizeof(GlyphInst));
    g->clips   = calloc(MAX_CLIPS, sizeof(ClipRect));
    g->strokes = calloc(MAX_STROKES, sizeof(StrokeInst));
    g->imgs    = calloc(MAX_IMAGE_INSTS, sizeof(ImageInst));
    // M2：剔除后的暂存（局部重绘用；不参与 GPU 上传，只是搬运源）
    g->cq      = calloc(MAX_QUADS, sizeof(QuadInst));
    g->ct      = calloc(MAX_TRIS, sizeof(TriInst));
    g->cs      = calloc(MAX_STROKES, sizeof(StrokeInst));
    g->ci      = calloc(MAX_IMAGE_INSTS, sizeof(ImageInst));
    g->cr      = calloc(MAX_RUNS, sizeof(TextRun));
    return g->quads && g->tris && g->glyphs && g->clips && g->strokes && g->imgs &&
           g->cq && g->ct && g->cs && g->ci && g->cr;
}

static void free_cpu_copies(UiGpu *g) {
    free(g->cr);      g->cr = NULL;
    free(g->ci);      g->ci = NULL;
    free(g->cs);      g->cs = NULL;
    free(g->ct);      g->ct = NULL;
    free(g->cq);      g->cq = NULL;
    free(g->imgs);    g->imgs = NULL;
    free(g->strokes); g->strokes = NULL;
    free(g->clips);   g->clips = NULL;
    free(g->glyphs);  g->glyphs = NULL;
    free(g->tris);    g->tris = NULL;
    free(g->quads);   g->quads = NULL;
}

UiGpu *ui_gpu_create(const UiWinSurface *surf, uint32_t width_pt, uint32_t height_pt, float scale) {
    if (!surf || width_pt == 0u || height_pt == 0u) return NULL;
    UiGpu *g = calloc(1u, sizeof(UiGpu));
    if (!g) return NULL;
    g->surf = *surf;
#if UI_HAVE_CLEARTYPE_ABI
    // overlay HUD 表面按契约禁用 ClearType（伴随图集 0 字节）
    g->is_overlay = surf->is_overlay;
    ui_gpu_refresh_cleartype();
#endif
    // DCOMP 表面没有 HWND 时无法建交换链（CreateSwapChainForComposition 也要目标），
    // 此时按离屏画布处理：纯渲染 + 读回。这条分支同时让"透明底 alpha<255"可被判据覆盖。
    g->headless = (surf->kind == UI_WIN_SURFACE_HEADLESS) ||
                  (surf->kind == UI_WIN_SURFACE_DCOMP && surf->hwnd == NULL);
    g->width_pt = width_pt;
    g->height_pt = height_pt;
    g->scale = (scale > 0.0f) ? scale : 1.0f;
    g->skip_static = true;
    g->dirty_on = true;
    {
        const char *skip_env = getenv("UI_D3D11_SKIP_STATIC");
        if (skip_env && skip_env[0] == '0' && skip_env[1] == '\0') g->skip_static = false;
        const char *dirty_env = getenv("UI_D3D11_DIRTY");
        if (dirty_env && dirty_env[0] == '0' && dirty_env[1] == '\0') g->dirty_on = false;
    }
    g->px_w = (uint32_t)lroundf((float)width_pt * g->scale);
    g->px_h = (uint32_t)lroundf((float)height_pt * g->scale);
    if (g->px_w == 0u) g->px_w = 1u;
    if (g->px_h == 0u) g->px_h = 1u;

    g->text = ui_text_create(g->scale);
    if (!g->text) {
        fprintf(stderr, "ui d3d11: ui_text_create failed\n");
        free(g);
        return NULL;
    }
    g->shared = shared_acquire(surf->prefer_warp);
    if (!g->shared) {
        fprintf(stderr, "ui d3d11: shared_acquire failed\n");
        ui_text_destroy(g->text);
        free(g);
        return NULL;
    }
    g->dev_gen = g->shared->generation;

    if (!alloc_cpu_copies(g)) {
        fprintf(stderr, "ui d3d11: CPU copy allocation failed\n");
        release_gpu_objects(g, true);
        free_cpu_copies(g);
        ui_text_destroy(g->text);
        free(g);
        return NULL;
    }
    if (!create_gpu_objects(g)) {
        fprintf(stderr, "ui d3d11: create_gpu_objects failed\n");
        release_gpu_objects(g, true);
        free_cpu_copies(g);
        ui_text_destroy(g->text);
        free(g);
        return NULL;
    }
    if (!configure_targets(g)) {
        fprintf(stderr, "ui d3d11: configure_targets failed (%ux%u)\n", g->px_w, g->px_h);
        release_gpu_objects(g, true);
        free_cpu_copies(g);
        ui_text_destroy(g->text);
        free(g);
        return NULL;
    }
    return g;
}

// F3：热重载 worker 的收尾实现在文件后段（HLSL 热重载一节），这里先给声明。
static void shader_shutdown_join(UiGpu *g);

void ui_gpu_destroy(UiGpu *g) {
    if (!g) return;
    // F3：先停 worker，再释放 shared/device。顺序不能反：否则 worker 可能去
    //     retain 一个刚被本函数释放掉的 UiWinShared（use-after-free，实测会崩）。
    shader_shutdown_join(g);
#if UI_HAVE_CLEARTYPE_ABI
    // 判据 C2/C4 的自证出口：UI_D3D11_ATLAS_STAT=1 时打出伴随图集的实际用量。
    // 必须在 release_gpu_objects 之前打：释放会把纹理指针清空、计数清零，读数会恒为 0。
    if (getenv("UI_D3D11_ATLAS_STAT")) {
        fprintf(stderr,
                "ui d3d11: ct atlas overlay=%d tex=%p uploads=%u rows=%llu\n",
                g->is_overlay ? 1 : 0, (void *)g->atlas_tex_rgba,
                g->atlas_rgba_uploads, (unsigned long long)g->atlas_rgba_rows);
    }
#endif
    release_gpu_objects(g, true);
    free_cpu_copies(g);
    if (g->skip_static && g->total_frames > 0u) {
        fprintf(stderr, "ui d3d11: static skip %llu/%llu frames (%.1f%%)\n",
                (unsigned long long)g->skip_frames, (unsigned long long)g->total_frames,
                100.0 * (double)g->skip_frames / (double)g->total_frames);
    }
    if (g->fence_armed > 0u) {
        fprintf(stderr, "ui d3d11: fence %llu arms, %llu pending probes\n",
                (unsigned long long)g->fence_armed, (unsigned long long)g->fence_pending_hits);
    }
    if (g->dirty_on && (g->partial_frames + g->full_frames) > 0u) {
        fprintf(stderr, "ui d3d11: dirty partial %llu/%llu frames (%.1f%%)\n",
                (unsigned long long)g->partial_frames,
                (unsigned long long)(g->partial_frames + g->full_frames),
                100.0 * (double)g->partial_frames / (double)(g->partial_frames + g->full_frames));
    }
    free(g->blob_prev);
    g->blob_prev = NULL;
    g->prev_cap = 0u;
    g->prev_len = 0u;
    g->have_prev = false;
    if (g->text) ui_text_destroy(g->text);
    free(g);
}

bool ui_gpu_resize(UiGpu *g, uint32_t width_pt, uint32_t height_pt, float scale) {
    if (!g || width_pt == 0u || height_pt == 0u) return false;
    uint32_t nw = (uint32_t)lroundf((float)width_pt * ((scale > 0.0f) ? scale : g->scale));
    uint32_t nh = (uint32_t)lroundf((float)height_pt * ((scale > 0.0f) ? scale : g->scale));
    if (nw == 0u) nw = 1u;
    if (nh == 0u) nh = 1u;
    if (nw == g->px_w && nh == g->px_h && scale == g->scale) return true;

    g->width_pt = width_pt;
    g->height_pt = height_pt;
    if (scale > 0.0f) g->scale = scale;
    g->px_w = nw;
    g->px_h = nh;
    ui_text_set_scale(g->text, g->scale);

    if (g->swapchain) {
        // flip 模型的 ResizeBuffers 必须传创建时的 buffer count（MyZig 坑 12）。
        ID3D11DeviceContext_OMSetRenderTargets(g->shared->ctx, 0u, NULL, NULL);
        for (uint32_t i = 0u; i < SWAPCHAIN_BUFFERS; i++) {
            COM_RELEASE(g->sc_rtv[i]);
            COM_RELEASE(g->sc_tex[i]);
        }
        UINT flags = g->swapchain_waitable ? (UINT)DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT : 0u;
        HRESULT hr = IDXGISwapChain3_ResizeBuffers(g->swapchain, SWAPCHAIN_BUFFERS, nw, nh, DXGI_FORMAT_B8G8R8A8_UNORM, flags);
        if (FAILED(hr)) {
            fprintf(stderr, "ui d3d11: ResizeBuffers failed (0x%08lx)\n", (unsigned long)hr);
            COM_RELEASE(g->swapchain);
            return false;
        }
        // 不重建后缓冲 RTV、也不预取后缓冲：本机只给 1 个后缓冲（见 create_swapchain
        // 的 A8 实测注释），每帧由 ui_gpu_render 按当前索引按需 GetBuffer。
        g->swapchain_gen++;
    }
    // 窗口态也持有离屏 sRGB 画布：它是唯一的渲染目标，Present 前位拷贝到后缓冲。
    COM_RELEASE(g->target_rtv);
    COM_RELEASE(g->target_tex);
    // 尺寸变了：上一帧快照作废，下一次必须真画
    g->need_full = true;   // M3：换过目标，后缓冲/离屏画布内容都不再可信
    g->have_prev = false;
    content_touch(g);
    if (!create_target_offscreen(g)) return false;
    return true;
}

// -----------------------------------------------------------------------------
// 回读与诊断
// -----------------------------------------------------------------------------
uint64_t ui_gpu_read_pixels(UiGpu *g, uint8_t *dst, uint64_t dst_cap) {
    if (!g) return 0uLL;
    if (getenv("UI_D3D11_TRACE")) {
        fprintf(stderr, "read_pixels: px=%ux%u dst=%p cap=%llu target=%p\n",
                g->px_w, g->px_h, (void *)dst, (unsigned long long)dst_cap, (void *)g->target_tex);
    }
    if (!dst || dst_cap == 0uLL) return ((uint64_t)g->px_w << 32) | (uint64_t)g->px_h;
    // 窗口态同样可读：渲染先落离屏 target_tex，再 CopyResource 到后缓冲 Present，
    // 所以两种模式下 target_tex 都在。上游 d3d12_win.c 也只判 target_tex、不判 headless。
    if (!g->target_tex) return 0uLL;

    UiWinShared *s = g->shared;
    D3D11_TEXTURE2D_DESC td;
    ID3D11Texture2D_GetDesc(g->target_tex, &td);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0u;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    td.MiscFlags = 0u;
    ID3D11Texture2D *staging = NULL;
    if (FAILED(ID3D11Device_CreateTexture2D(s->device, &td, NULL, &staging)) || !staging) return 0uLL;
    ID3D11DeviceContext_CopyResource(s->ctx, (ID3D11Resource *)staging, (ID3D11Resource *)g->target_tex);
    ID3D11DeviceContext_Flush(s->ctx);

    D3D11_MAPPED_SUBRESOURCE ms;
    memset(&ms, 0, sizeof(ms));
    if (FAILED(ID3D11DeviceContext_Map(s->ctx, (ID3D11Resource *)staging, 0u, D3D11_MAP_READ, 0u, &ms))) {
        COM_RELEASE(staging);
        return 0uLL;
    }
    uint32_t tight = g->px_w * 4u;
    uint64_t need = (uint64_t)tight * (uint64_t)g->px_h;
    uint64_t copy = dst_cap < need ? dst_cap : need;
    uint32_t rows = (uint32_t)(copy / tight);
    for (uint32_t y = 0u; y < rows; y++) {
        memcpy(dst + (size_t)y * tight, (const uint8_t *)ms.pData + (size_t)y * ms.RowPitch, tight);
    }
    ID3D11DeviceContext_Unmap(s->ctx, (ID3D11Resource *)staging, 0u);
    COM_RELEASE(staging);
    uint64_t out_bytes = (uint64_t)rows * (uint64_t)tight;
    if (getenv("UI_D3D11_TRACE")) {
        fprintf(stderr, "read_pixels: out=%llu rows=%u tight=%u need=%llu\n",
                (unsigned long long)out_bytes, rows, tight, (unsigned long long)need);
    }
    return out_bytes;
}

static int g_dumped_bmp = 0;

// 把当前帧回读成 24 位 BMP（自下而上、4 字节行对齐）。
// 为什么要它：桌面截图（BitBlt 全屏）在窗口被遮挡或没有 DWM 的会话里会截到别的窗口，
// 而这条走 target_tex → staging → CPU，只依赖 GPU 上真实渲染出来的像素。
// target_tex 是 B8G8R8A8 家族（见 configure_targets），字节序正好是 BMP 要的 BGR，无需交换。
static void d3d11_dump_bmp_once(UiGpu *g, const char *path) {
    if (!g || g->px_w == 0u || g->px_h == 0u) return;
    uint32_t w = g->px_w, h = g->px_h;
    uint64_t n = (uint64_t)w * (uint64_t)h * 4u;
    uint8_t *px = (uint8_t *)malloc((size_t)n);
    if (!px) { fprintf(stderr, "ui d3d11: dump_bmp: alloc failed\n"); return; }
    uint64_t got = ui_gpu_read_pixels(g, px, n);
    if (got < n) {
        fprintf(stderr, "ui d3d11: dump_bmp: read %llu of %llu\n",
                (unsigned long long)got, (unsigned long long)n);
        free(px);
        return;
    }

    const uint32_t row = w * 3u;
    const uint32_t pad = (4u - (row % 4u)) % 4u;
    const uint32_t stride = row + pad;
    const uint32_t img = stride * h;
    const uint32_t fsize = 54u + img;

    uint8_t hdr[54];
    memset(hdr, 0, sizeof(hdr));
    hdr[0] = 'B'; hdr[1] = 'M';
    memcpy(hdr + 2, &fsize, 4);
    uint32_t off = 54u;
    memcpy(hdr + 10, &off, 4);
    uint32_t ihs = 40u;
    memcpy(hdr + 14, &ihs, 4);
    memcpy(hdr + 18, &w, 4);
    memcpy(hdr + 22, &h, 4);
    uint16_t planes = 1u, bpp = 24u;
    memcpy(hdr + 26, &planes, 2);
    memcpy(hdr + 28, &bpp, 2);
    memcpy(hdr + 34, &img, 4);

    FILE *f = fopen(path, "wb");
    if (!f) { fprintf(stderr, "ui d3d11: dump_bmp: fopen failed\n"); free(px); return; }
    fwrite(hdr, 1, sizeof(hdr), f);
    uint8_t *line = (uint8_t *)calloc(1, stride);
    if (!line) { fclose(f); free(px); return; }
    for (int32_t y = (int32_t)h - 1; y >= 0; y--) {
        const uint8_t *src = px + (size_t)y * w * 4u;
        for (uint32_t x = 0u; x < w; x++) {
            line[x * 3u + 0u] = src[x * 4u + 0u];
            line[x * 3u + 1u] = src[x * 4u + 1u];
            line[x * 3u + 2u] = src[x * 4u + 2u];
        }
        fwrite(line, 1, stride, f);
    }
    free(line);
    fclose(f);
    free(px);
    fprintf(stderr, "ui d3d11: dump_bmp: %s %ux%u\n", path, w, h);
}

// -----------------------------------------------------------------------------
// PNG 导出（从上游 d3d12_win.c 1906–2095 行整段移植，纯 CPU、零额外 SDK 依赖）
// 为什么自己写：不加载 WIC（首次调用会长期持有 DLL/COM 句柄），也不引入 zlib，
// 单块 fixed-Huffman deflate 就足以把 UI 截图压到可用体积。
// -----------------------------------------------------------------------------
static void png_put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

static uint32_t png_crc32_of(uint32_t crc, const uint8_t *p, uint64_t n) {
    static uint32_t tab[256];
    static bool tab_ready = false;
    if (!tab_ready) {
        for (uint32_t i = 0u; i < 256u; i++) {
            uint32_t c = i;
            for (uint32_t k = 0u; k < 8u; k++) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1u)) : (c >> 1u);
            tab[i] = c;
        }
        tab_ready = true;
    }
    uint32_t c = crc ^ 0xFFFFFFFFu;
    for (uint64_t i = 0u; i < n; i++) c = tab[(c ^ p[i]) & 0xFFu] ^ (c >> 8u);
    return c ^ 0xFFFFFFFFu;
}

static bool png_write_chunk(FILE *fp, const char *type, const uint8_t *data, uint32_t len) {
    uint8_t head[8];
    png_put_be32(head, len);
    memcpy(head + 4, type, 4u);
    uint32_t crc = png_crc32_of(png_crc32_of(0u, head + 4, 4u), data, len);
    uint8_t tail[4];
    png_put_be32(tail, crc);
    return fwrite(head, 1u, 8u, fp) == 8u && (len == 0u || fwrite(data, 1u, len, fp) == len) &&
           fwrite(tail, 1u, 4u, fp) == 4u;
}

typedef struct {
    uint8_t *out;
    size_t   cap;
    size_t   len;
    uint32_t bits;
    uint32_t nbits;
    bool     full;
} PngBitW;

static void png_bw_put(PngBitW *bw, uint32_t val, uint32_t n) {
    if (bw->full) return;
    bw->bits |= val << bw->nbits;
    bw->nbits += n;
    while (bw->nbits >= 8u) {
        if (bw->len >= bw->cap) { bw->full = true; bw->nbits = 0u; bw->bits = 0u; return; }
        bw->out[bw->len++] = (uint8_t)bw->bits;
        bw->bits >>= 8u;
        bw->nbits -= 8u;
    }
}

static void png_bw_huff(PngBitW *bw, uint32_t code, uint32_t n) {
    uint32_t rev = 0u;
    for (uint32_t i = 0u; i < n; i++) rev = (rev << 1u) | ((code >> i) & 1u);
    png_bw_put(bw, rev, n);
}

static void png_bw_sym(PngBitW *bw, uint32_t sym) {
    if (sym <= 143u)      png_bw_huff(bw, 0x30u + sym, 8u);
    else if (sym <= 255u) png_bw_huff(bw, 0x190u + (sym - 144u), 9u);
    else if (sym <= 279u) png_bw_huff(bw, sym - 256u, 7u);
    else                  png_bw_huff(bw, 0xC0u + (sym - 280u), 8u);
}

static uint32_t png_adler32_of(const uint8_t *p, size_t n) {
    uint32_t a = 1u, b = 0u;
    size_t i = 0u;
    while (i < n) {
        size_t chunk = n - i;
        if (chunk > 5552u) chunk = 5552u;
        for (size_t k = 0u; k < chunk; k++) { a += p[i + k]; b += a; }
        a %= 65521u;
        b %= 65521u;
        i += chunk;
    }
    return (b << 16u) | a;
}

// 单块 RFC 1950/1951 fixed-Huffman LZ77 deflate。cap 用尽返回 0（调用方改用 STORED）。
static size_t png_zlib_deflate_fixed(const uint8_t *src, size_t n, uint8_t *out, size_t cap, uint32_t adler) {
    static const uint16_t lbase[29] = {
        3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
        35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
    };
    static const uint8_t lext[29] = {
        0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
        3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
    };
    static const uint16_t dbase[30] = {
        1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
        257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
    };
    static const uint8_t dext[30] = {
        0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
        7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
    };
    enum { HASH_BITS = 14, HASH_SIZE = 1 << HASH_BITS, HASH_MASK = HASH_SIZE - 1 };
    if (cap < 10u) return 0u;
    uint32_t *ht = calloc((size_t)HASH_SIZE, sizeof(uint32_t));
    if (!ht) return 0u;
    out[0] = 0x78u;
    out[1] = 0x01u;
    PngBitW bw;
    memset(&bw, 0, sizeof(bw));
    bw.out = out + 2;
    bw.cap = cap - 6u;
    png_bw_put(&bw, 3u, 3u);   // BFINAL=1, BTYPE=01 (fixed Huffman)
    size_t i = 0u;
    while (i < n && !bw.full) {
        size_t best_len = 0u, best_dist = 0u;
        if (i + 3u <= n) {
            uint32_t h = ((uint32_t)src[i] << 16u) | ((uint32_t)src[i + 1u] << 8u) | src[i + 2u];
            h = (h * 0x1E35A7BDu) >> (32u - HASH_BITS);
            uint32_t prev1 = ht[h & HASH_MASK];
            ht[h & HASH_MASK] = (uint32_t)(i + 1u);   // 1-based，0 表示空
            if (prev1 > 0u) {
                size_t p = (size_t)(prev1 - 1u);
                size_t dist = i - p;
                if (dist >= 1u && dist <= 32768u &&
                    src[p] == src[i] && src[p + 1u] == src[i + 1u] && src[p + 2u] == src[i + 2u]) {
                    size_t lim = n - i;
                    if (lim > 258u) lim = 258u;
                    size_t ml = 3u;
                    while (ml < lim && src[p + ml] == src[i + ml]) ml++;
                    best_len = ml;
                    best_dist = dist;
                }
            }
        }
        if (best_len >= 3u) {
            uint32_t li = 0u;
            while (li < 28u && best_len >= (size_t)lbase[li + 1u]) li++;
            png_bw_sym(&bw, 257u + li);
            if (lext[li]) png_bw_put(&bw, (uint32_t)(best_len - lbase[li]), lext[li]);
            uint32_t di = 0u;
            while (di < 29u && best_dist >= (size_t)dbase[di + 1u]) di++;
            png_bw_huff(&bw, di, 5u);
            if (dext[di]) png_bw_put(&bw, (uint32_t)(best_dist - dbase[di]), dext[di]);
            i += best_len;
        } else {
            png_bw_sym(&bw, src[i++]);
        }
    }
    free(ht);
    png_bw_sym(&bw, 256u);
    if (bw.nbits > 0u) png_bw_put(&bw, 0u, 8u - bw.nbits);
    if (bw.full) return 0u;
    size_t total = 2u + bw.len;
    png_put_be32(out + total, adler);
    return total + 4u;
}

// RGBA8 写 PNG（8 位真彩 + alpha，Sub 滤波）
static bool write_png_rgba(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h) {
    if (!path || !rgba || w == 0u || h == 0u || (size_t)w > (SIZE_MAX - 1u) / 4u) return false;
    int wlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
    if (wlen <= 0) return false;
    size_t bpr = (size_t)w * 4u;
    size_t row = bpr + 1u;
    if ((size_t)h > SIZE_MAX / row) return false;
    size_t raw_len = row * (size_t)h;
    if (raw_len > 0x7FFFFFFFu) return false;
    size_t blocks = (raw_len + 65534u) / 65535u;
    size_t z_cap = 2u + raw_len + blocks * 5u + 4u;
    if (z_cap > 0x7FFFFFFFu) return false;
    uint8_t *raw = malloc(raw_len);
    uint8_t *z = malloc(z_cap);
    wchar_t *wpath = malloc((size_t)wlen * sizeof(wchar_t));
    if (!raw || !z || !wpath) { free(raw); free(z); free(wpath); return false; }
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wpath, wlen) <= 0) {
        free(raw); free(z); free(wpath);
        return false;
    }
    // PNG Sub 滤波（1）：UI 的平涂色块与水平渐变压完基本是零游程。
    for (uint32_t y = 0u; y < h; y++) {
        uint8_t *dst = raw + (size_t)y * row;
        const uint8_t *src = rgba + (size_t)y * bpr;
        dst[0] = 1u;
        for (size_t x = 0u; x < bpr; x++) dst[1u + x] = (uint8_t)(src[x] - (x >= 4u ? src[x - 4u] : 0u));
    }
    uint32_t adler = png_adler32_of(raw, raw_len);
    size_t o = png_zlib_deflate_fixed(raw, raw_len, z, z_cap, adler);
    if (o == 0u) {
        // 压缩失败退回 STORED 块，保证一定写得出来
        z[0] = 0x78u;
        z[1] = 0x01u;
        o = 2u;
        size_t left = raw_len, pos = 0u;
        while (left > 0u) {
            uint16_t n = (uint16_t)(left > 65535u ? 65535u : left);
            z[o++] = left <= 65535u ? 1u : 0u;
            uint16_t nn = (uint16_t)~n;
            z[o++] = (uint8_t)n; z[o++] = (uint8_t)(n >> 8u);
            z[o++] = (uint8_t)nn; z[o++] = (uint8_t)(nn >> 8u);
            memcpy(z + o, raw + pos, n);
            o += n;
            pos += n;
            left -= n;
        }
        png_put_be32(z + o, adler);
        o += 4u;
    }
    free(raw);
    FILE *fp = NULL;
    (void)_wfopen_s(&fp, wpath, L"wb");
    free(wpath);
    bool ok = fp != NULL;
    if (ok) {
        static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' };
        uint8_t ihdr[13];
        png_put_be32(ihdr, w);
        png_put_be32(ihdr + 4, h);
        ihdr[8] = 8u; ihdr[9] = 6u; ihdr[10] = 0u; ihdr[11] = 0u; ihdr[12] = 0u;
        static const uint8_t srgb_intent[1] = { 0u };
        ok = fwrite(sig, 1u, 8u, fp) == 8u && png_write_chunk(fp, "IHDR", ihdr, 13u) &&
             png_write_chunk(fp, "sRGB", srgb_intent, 1u) &&
             png_write_chunk(fp, "IDAT", z, (uint32_t)o) && png_write_chunk(fp, "IEND", NULL, 0u);
        ok = fclose(fp) == 0 && ok;
    }
    free(z);
    return ok;
}

// ---- F2：PNG 直通 alpha（linear 空间反预乘）----
// 回读是「sRGB 编码、线性预乘」的 BGRA8（ref/ui_win.h:191）；而 ABI 要求 save_png
// 输出「straight-alpha RGBA8 sRGB PNG (unpremultiplied in linear space)」（同文件 :195）。
// 做法：sRGB 码 → 线性，除以线性 alpha 去预乘，再编码回 sRGB。编码侧查表（16384 项，
// 误差 ≤1 码）避免每像素 powf；alpha==255 的像素（UI 绝大多数）整条跳过。
static uint8_t g_unpremul_lut[16384];
static bool    g_unpremul_lut_ready = false;

static uint8_t lin_to_srgb8_lut(float x) {
    if (!(x > 0.0f)) return 0u;
    if (x >= 1.0f) return 255u;
    if (!g_unpremul_lut_ready) {
        for (uint32_t i = 0u; i < 16384u; i++) {
            float v = (float)i / 16383.0f;
            float s = (v <= 0.0031308f) ? (v * 12.92f) : (1.055f * powf(v, 1.0f / 2.4f) - 0.055f);
            int32_t c = (int32_t)lroundf(s * 255.0f);
            g_unpremul_lut[i] = (uint8_t)(c < 0 ? 0 : (c > 255 ? 255 : c));
        }
        g_unpremul_lut_ready = true;
    }
    uint32_t idx = (uint32_t)(x * 16383.0f + 0.5f);
    if (idx > 16383u) idx = 16383u;
    return g_unpremul_lut[idx];
}

// 就地反预乘（BGRA8，通道顺序不变）。返回值 = 真正被改写的像素数，用于自证。
static uint32_t unpremul_bgra(uint8_t *px, size_t total) {
    uint32_t touched = 0u;
    for (size_t i = 0u; i + 3u < total; i += 4u) {
        uint32_t a = px[i + 3u];
        if (a == 255u) continue;
        if (a == 0u) {
            px[i + 0u] = 0u; px[i + 1u] = 0u; px[i + 2u] = 0u;
            touched++;
            continue;
        }
        float al = (float)a / 255.0f;
        for (uint32_t k = 0u; k < 3u; k++) {
            float lin = ui_win_srgb_to_lin(px[i + k]) / al;
            px[i + k] = lin_to_srgb8_lut(lin);
        }
        touched++;
    }
    return touched;
}

bool ui_gpu_save_png(UiGpu *g, const char *path) {
    // 移植上游纯 CPU PNG 编码器（d3d12_win.c 1906–2095 行），见上方 png_* 一组。
    //       回读仍走 ui_gpu_read_pixels（PNG 与像素数字两条验收都能用）。
    (void)g;
    (void)path;
    if (g && path && path[0] && g->target_tex) {
        uint64_t dims = ui_gpu_read_pixels(g, NULL, 0uLL);
        uint32_t w = (uint32_t)(dims >> 32), h = (uint32_t)(dims & 0xFFFFFFFFuLL);
        if (w != 0u && h != 0u) {
            size_t total = (size_t)w * (size_t)h * 4u;
            uint8_t *px = (uint8_t *)malloc(total);
            if (px) {
                bool ok = ui_gpu_read_pixels(g, px, total) == (uint64_t)total;
                if (ok) {
                    // ABI 要求直通 alpha（linear 反预乘，ref/ui_win.h:195）：先在 BGRA 上反预乘
                    uint32_t touched = unpremul_bgra(px, total);
                    for (size_t i = 0u; i < total; i += 4u) {
                        uint8_t bc = px[i + 0u];
                        px[i + 0u] = px[i + 2u];
                        px[i + 2u] = bc;
                    }
                    if (touched) fprintf(stderr, "ui d3d11: save_png unpremul %u/%zu px\n",
                                         touched, total / 4u);
                    ok = write_png_rgba(path, px, w, h);
                }
                free(px);
                if (ok) return true;
            }
        }
    }
    return false;
}

bool ui_gpu_is_warp(const UiGpu *g) { return g && g->shared && g->shared->is_warp; }
uint64_t ui_gpu_device_removed_count(const UiGpu *g) { return g ? g->device_removed_count : 0uLL; }
uint64_t ui_gpu_recover_backoff_us(const UiGpu *g) { return g ? g->recover_backoff_us : 0uLL; }

bool ui_gpu_recover_device_removed(UiGpu *g) {
    if (!g) return false;
    if (g->shared && g->shared->device) {
        HRESULT reason = ID3D11Device_GetDeviceRemovedReason(g->shared->device);
        if (reason == S_OK && !shared_has_newer_gen(g->dev_gen, g->surf.prefer_warp)) return true;
    }
    drop_targets(g);
    release_gpu_objects(g, true);
    g->shared = shared_acquire(g->surf.prefer_warp);
    if (!g->shared) {
        g->device_lost = true;
        return false;
    }
    g->dev_gen = g->shared->generation;
    g->device_removed_count++;
    if (!create_gpu_objects(g) || !configure_targets(g)) {
        release_gpu_objects(g, true);
        g->device_lost = true;
        return false;
    }
    g->device_lost = false;
    g->next_recover_us = 0uLL;
    g->healthy_presents = 0u;
    ui_text_mark_all_dirty(g->text);
    g->have_prev = false;   // 设备/目标重建过，上一帧快照作废
    g->need_full = true;    // M3：设备换了，必须整帧
    content_touch(g);
    return true;
}

uint64_t ui_gpu_debug_error_count(const UiGpu *g) {
    (void)g;
    return 0uLL;   // D3D11 没有 InfoQueue；调试信息走 ID3D11InfoQueue（需 D3D11_CREATE_DEVICE_DEBUG），暂不接
}

// -----------------------------------------------------------------------------
// 设备健康与恢复退避
// -----------------------------------------------------------------------------
static void note_recover_failed(UiGpu *g) {
    uint64_t us = g->recover_backoff_us ? g->recover_backoff_us * 2u : 100000uLL;
    if (us > 30000000uLL) us = 30000000uLL;
    g->recover_backoff_us = us;
    g->next_recover_us = now_us() + us;
}

static bool check_device_ok(UiGpu *g) {
    if (!g) return false;
    bool need_recover = g->device_lost;
    if (!g->shared || !g->shared->device) {
        need_recover = true;
    } else if (shared_has_newer_gen(g->dev_gen, g->surf.prefer_warp)) {
        need_recover = true;
    }
    // 注意：不要在这里每帧调用 ID3D11Device_GetDeviceRemovedReason。
    // 本机实测它会把 CPU 同步到 GPU（每帧 +165ms），而设备丢失已经通过 Present 的返回码
    // 和 Map/UpdateSubresource 的失败码捕获，不需要额外轮询。
    if (!need_recover) return true;
    uint64_t now = now_us();
    if (g->next_recover_us != 0uLL && now < g->next_recover_us) return false;
    return ui_gpu_recover_device_removed(g);
}

// -----------------------------------------------------------------------------
// 常量缓冲
//
// 不用 D3D11.1 的 SetConstantBuffers1 偏移绑定：老驱动（含本机 AMD legacy）对
// pFirstConstant 的支持不可靠，实测会导致 shader 读到错位数据。改成两个 16 字节
// 常量缓冲 + UpdateSubresource，这是 D3D11 上最兼容且开销很小的做法。
// -----------------------------------------------------------------------------
static void cb_begin_frame(UiGpu *g) { (void)g; }

static void cb_end_frame(UiGpu *g) { (void)g; }

static void cb_set_frame_uniforms(UiGpu *g, float vx, float vy, float scale, uint32_t frame_ix) {
    if (!g->cb_frame) return;
    float v[4];
    v[0] = vx;
    v[1] = vy;
    v[2] = scale;
    *(uint32_t *)(v + 3) = frame_ix;
    ID3D11DeviceContext_UpdateSubresource(g->shared->ctx, (ID3D11Resource *)g->cb_frame, 0u, NULL, v, 0u, 0u);
}

static void set_draw_cb(UiGpu *g, uint32_t base_inst, uint32_t clip_cnt, uint32_t img_flags, uint32_t pad) {
    if (!g->cb_draw) return;
    uint32_t v[4];
    v[0] = base_inst;
    v[1] = clip_cnt;
    v[2] = img_flags;
    v[3] = pad;
    ID3D11DeviceContext_UpdateSubresource(g->shared->ctx, (ID3D11Resource *)g->cb_draw, 0u, NULL, v, 0u, 0u);
}

// -----------------------------------------------------------------------------
// 绑定与绘制
// -----------------------------------------------------------------------------
static void bind_common(UiGpu *g) {
    ID3D11DeviceContext *c = g->shared->ctx;
    UiWinShared *s = g->shared;
    ID3D11DeviceContext_IASetInputLayout(c, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(c, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_IASetVertexBuffers(c, 0u, 0u, NULL, NULL, NULL);
    ID3D11DeviceContext_IASetIndexBuffer(c, NULL, DXGI_FORMAT_UNKNOWN, 0u);

    ID3D11ShaderResourceView *srvs[6] = {
        g->srv_quads, g->srv_tris, g->srv_glyphs, g->srv_clips, g->srv_strokes, g->srv_imgs
    };
    ID3D11DeviceContext_VSSetShaderResources(c, 0u, 6u, srvs);
    ID3D11DeviceContext_PSSetShaderResources(c, 0u, 6u, srvs);
    ID3D11DeviceContext_PSSetShaderResources(c, 6u, 1u, &g->atlas_srv);
    ID3D11DeviceContext_PSSetShaderResources(c, 7u, 1u, &g->dummy_srv);
    // t8 = ClearType 伴随图集（RGBA8）；没建时绑 dummy，保证槽位始终有效。
    // 旧工具链（0.0.23 的 ui_win.h，无 CT ABI）没有 atlas_srv_rgba，这里只绑 dummy。
#if UI_HAVE_CLEARTYPE_ABI
    {
        ID3D11ShaderResourceView *ct_srv = g->atlas_srv_rgba ? g->atlas_srv_rgba : g->dummy_srv;
        ID3D11DeviceContext_PSSetShaderResources(c, 8u, 1u, &ct_srv);
    }
#else
    {
        ID3D11ShaderResourceView *ct_srv = g->dummy_srv;
        ID3D11DeviceContext_PSSetShaderResources(c, 8u, 1u, &ct_srv);
    }
#endif

    ID3D11SamplerState *samps[2] = { s->samp_point, s->samp_linear };
    ID3D11DeviceContext_PSSetSamplers(c, 0u, 2u, samps);

    ID3D11DeviceContext_VSSetConstantBuffers(c, 0u, 1u, &g->cb_frame);
    ID3D11DeviceContext_VSSetConstantBuffers(c, 1u, 1u, &g->cb_draw);
    ID3D11DeviceContext_PSSetConstantBuffers(c, 0u, 1u, &g->cb_frame);
    ID3D11DeviceContext_PSSetConstantBuffers(c, 1u, 1u, &g->cb_draw);

    ID3D11DeviceContext_OMSetBlendState(c, s->blend_opaque, NULL, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(c, s->ds_off, 0u);
    ID3D11DeviceContext_RSSetState(c, g->partial ? s->rast_clip : s->rast);
}

static void draw_quads(UiGpu *g, uint32_t first, uint32_t count, uint32_t clip_cnt) {
    ID3D11DeviceContext *c = g->shared->ctx;
    uint32_t i = first, end = first + count;
    while (i < end) {
        bool is_vib = (g->quads[i].kind == 1u);
        uint32_t j = i + 1u;
        while (j < end && (g->quads[j].kind == 1u) == is_vib) j++;
        ID3D11DeviceContext_VSSetShader(c, g->shared->vs_quad, NULL, 0u);
        ID3D11DeviceContext_PSSetShader(c, is_vib ? g->shared->ps_vibrancy : g->shared->ps_quad, NULL, 0u);
        ID3D11DeviceContext_OMSetBlendState(c, is_vib ? g->shared->blend_vibrancy : g->shared->blend_opaque, NULL, 0xFFFFFFFFu);
        set_draw_cb(g, i, clip_cnt, 0u, 0u);
        // StartInstanceLocation 必须传 0：偏移已经通过 b1.base_instance 传入，
        // D3D11 下两者相加会让实例索引翻倍。
        ID3D11DeviceContext_DrawInstanced(c, 6u, j - i, 0u, 0u);
        i = j;
    }
}

static void draw_simple(UiGpu *g, ID3D11VertexShader *vs, ID3D11PixelShader *ps,
                        uint32_t first, uint32_t count, uint32_t clip_cnt) {
    if (count == 0u) return;
    ID3D11DeviceContext *c = g->shared->ctx;
    ID3D11DeviceContext_VSSetShader(c, vs, NULL, 0u);
    ID3D11DeviceContext_PSSetShader(c, ps, NULL, 0u);
    ID3D11DeviceContext_OMSetBlendState(c, g->shared->blend_opaque, NULL, 0xFFFFFFFFu);
    set_draw_cb(g, first, clip_cnt, 0u, 0u);
    ID3D11DeviceContext_DrawInstanced(c, 6u, count, 0u, 0u);
}

// 显存账（UI_D3D11_ATLAS_STAT=N，docs/31 §2）：把后端自己分配的固定纹理算清楚打印出来。
// 目的不是"跑得快"，而是让"图集多大 / CT 伴随图集建没建 / 目标纹理多大"这类只在创建时
// 才知道的事实有数字可对，而不是靠读代码猜。
static void atlas_stat_print(UiGpu *g) {
    const uint64_t r8 = (uint64_t)UI_ATLAS_DIM * (uint64_t)UI_ATLAS_DIM;
    uint64_t rgba = 0u;
    int rgba_tex = 0;
#if UI_HAVE_CLEARTYPE_ABI
    rgba_tex = g->atlas_tex_rgba ? 1 : 0;
    if (g->atlas_tex_rgba) rgba = r8 * 4u;
#endif
    const uint64_t target = (uint64_t)g->px_w * (uint64_t)g->px_h * 4u;
    const uint64_t total = r8 + rgba + target;
    uint32_t uploads = 0u;
    uint64_t rows = 0u;
#if UI_HAVE_CLEARTYPE_ABI
    uploads = g->atlas_rgba_uploads;
    rows = g->atlas_rgba_rows;
#endif
    fprintf(stderr,
            "ui d3d11: atlas-stat frame=%llu dim=%u r8=%llu rgba_tex=%d rgba=%llu target=%llu total=%llu "
            "rgba_uploads=%u rgba_rows=%llu overlay=%d\n",
            (unsigned long long)g->stat_frames, UI_ATLAS_DIM, (unsigned long long)r8, rgba_tex,
            (unsigned long long)rgba, (unsigned long long)target, (unsigned long long)total,
            uploads, (unsigned long long)rows,
#if UI_HAVE_CLEARTYPE_ABI
            g->is_overlay ? 1 : 0
#else
            0
#endif
    );
}

static void draw_images(UiGpu *g, uint32_t first, uint32_t count, uint32_t clip_cnt) {
    if (count == 0u) return;
    ID3D11DeviceContext *c = g->shared->ctx;
    uint32_t i = first, end = first + count;
    while (i < end) {
        uint32_t raw = g->imgs[i].image;
        uint32_t j = i + 1u;
        while (j < end && g->imgs[j].image == raw) j++;
        ID3D11ShaderResourceView *srv = NULL;
        uint32_t img_flags = 0u;
        if ((raw & UI_IMAGE_EXTERNAL) != 0u) {
            uint32_t es = raw & ~UI_IMAGE_EXTERNAL;
            if (es >= 1u && es <= UI_MAX_EXTERNAL && g->externals[es - 1u].srv) {
                srv = g->externals[es - 1u].srv;
                img_flags = g->externals[es - 1u].premul ? 1u : 0u;
            }
        } else if (raw >= 1u && raw <= MAX_IMAGES && g->image_srv[raw - 1u]) {
            srv = g->image_srv[raw - 1u];
        }
        if (srv) {
            ID3D11DeviceContext_VSSetShader(c, g->shared->vs_image, NULL, 0u);
            ID3D11DeviceContext_PSSetShader(c, g->shared->ps_image, NULL, 0u);
            ID3D11DeviceContext_PSSetShaderResources(c, 7u, 1u, &srv);
            ID3D11DeviceContext_OMSetBlendState(c, g->shared->blend_opaque, NULL, 0xFFFFFFFFu);
            set_draw_cb(g, i, clip_cnt, img_flags, 0u);
            ID3D11DeviceContext_DrawInstanced(c, 6u, j - i, 0u, 0u);
        }
        i = j;
    }
    // 立刻恢复 t7 兜底，避免后续 draw 读到被释放的纹理。
    ID3D11DeviceContext_PSSetShaderResources(c, 7u, 1u, &g->dummy_srv);
}

#if UI_HAVE_CLEARTYPE_ABI
// 逐字形 CT 位：形状阶段由文字引擎填写（ui_text_set_ct_mask）。
static bool glyph_ct_get(const UiGpu *g, uint32_t i) {
    return ((g->ct_bits[i >> 5u] >> (i & 31u)) & 1u) != 0u;
}
#endif

// 强制极性（UI_D3D11_CT_POL=1|2）只在有 CT ABI 的构建里存在；a6/a7 用桩头没有这个字段。
#if UI_HAVE_CLEARTYPE_ABI
#define UI_POL_FORCED(gp) ((gp)->pol_forced)
#else
#define UI_POL_FORCED(gp) false
#endif

// 单个字形实例的 run 极性（没有 CT ABI 的构建恒 0 = auto）。
static uint8_t run_pol_at(const UiGpu *g, uint32_t i) {
#if UI_HAVE_CLEARTYPE_ABI
    return g->run_pol[i];
#else
    (void)g; (void)i;
    return 0u;
#endif
}

// 灰度字形绘制：同样按 run 极性切段，把 pol / bg 经 draw_pad 传进 glyph_fs（docs/30 §6 第 2 条）。
// 之前这里一次整段 pad=0，glyph_fs 只认 clip_ix>>30（没人写）→ 灰度路径恒 auto、底色恒 0.94/0.06。
static void draw_glyphs_plain(UiGpu *g, uint32_t first, uint32_t count, uint32_t clip_cnt,
                              uint32_t ct_pad) {
    if (count == 0u) return;
    UiWinShared *s = g->shared;
    ID3D11DeviceContext *c = s->ctx;
    const uint32_t pad_nopol = ct_pad & ~(3u << 25);
    ID3D11DeviceContext_VSSetShader(c, s->vs_glyph, NULL, 0u);
    ID3D11DeviceContext_PSSetShader(c, s->ps_glyph, NULL, 0u);
    ID3D11DeviceContext_OMSetBlendState(c, s->blend_opaque, NULL, 0xFFFFFFFFu);
    uint32_t i = first, end = first + count;
    while (i < end) {
        uint8_t pol = run_pol_at(g, i);
        uint32_t j = i + 1u;
        while (j < end && run_pol_at(g, j) == pol) j++;
        set_draw_cb(g, i, clip_cnt, 0u, UI_POL_FORCED(g) ? ct_pad : (pad_nopol | ((uint32_t)pol << 25)));
        ID3D11DeviceContext_DrawInstanced(c, 6u, j - i, 0u, 0u);
        i = j;
    }
}

// 字形绘制：CT 帧里按逐字形位把实例段切开，分别走灰度 / 亚像素两套 PSO
// （镜像上游 d3d12_win.c 的 draw_glyphs）。CT 段画完立刻恢复不透明混合。
static void draw_glyphs(UiGpu *g, uint32_t first, uint32_t count, uint32_t clip_cnt,
                        bool use_ct, uint32_t ct_pad) {
    if (count == 0u) return;
#if UI_HAVE_CLEARTYPE_ABI
    UiWinShared *s = g->shared;
    if (use_ct && s->vs_glyph_ct && s->ps_glyph_ct && s->blend_ct) {
        // 这个局部变量只在 CT 分支里用；上轮"清死符号"误删过一次（当时用旧 ui_win.h 编译，
        // CT 整块被 #if 关掉，-Wall 看不到引用），dev 树一编就 16 个 undeclared identifier。
        ID3D11DeviceContext *c = s->ctx;
        if (getenv("UI_D3D11_CT_TRACE")) fprintf(stderr, "ui d3d11: ct-enter first=%u count=%u clip=%u\n", first, count, clip_cnt);
        // 同屏 run 级极性（docs/30 §6 第 1 条）：pol 位（bit25..26）改成**按段**算，
        // 段键 = (CT 位, run 极性)。run 没声明极性（0）就退回整帧 pad 的语义（auto）。
        // UI_D3D11_CT_POL 强制时整帧一个数，压过 run 级（调参入口必须能压过一切）。
        const uint32_t pad_nopol = ct_pad & ~(3u << 25);
        uint32_t i = first, end = first + count;
        while (i < end) {
            bool is_ct = glyph_ct_get(g, i);
            uint8_t pol = run_pol_at(g, i);
            uint32_t j = i + 1u;
            while (j < end && glyph_ct_get(g, j) == is_ct && run_pol_at(g, j) == pol) j++;
            if (is_ct) {
                uint32_t pad = UI_POL_FORCED(g) ? ct_pad : (pad_nopol | ((uint32_t)pol << 25));
                ID3D11DeviceContext_VSSetShader(c, s->vs_glyph_ct, NULL, 0u);
                ID3D11DeviceContext_PSSetShader(c, s->ps_glyph_ct, NULL, 0u);
                ID3D11DeviceContext_OMSetBlendState(c, s->blend_ct, NULL, 0xFFFFFFFFu);
                set_draw_cb(g, i, clip_cnt, 0u, pad);
                if (getenv("UI_D3D11_CT_TRACE")) fprintf(stderr, "ui d3d11: ct-draw seg first=%u n=%u pol=%u pad=0x%x blend=%p vs=%p ps=%p\n", i, j - i, (unsigned)pol, pad, (void *)s->blend_ct, (void *)s->vs_glyph_ct, (void *)s->ps_glyph_ct);
            } else {
                ID3D11DeviceContext_VSSetShader(c, s->vs_glyph, NULL, 0u);
                ID3D11DeviceContext_PSSetShader(c, s->ps_glyph, NULL, 0u);
                ID3D11DeviceContext_OMSetBlendState(c, s->blend_opaque, NULL, 0xFFFFFFFFu);
                set_draw_cb(g, i, clip_cnt, 0u, UI_POL_FORCED(g) ? ct_pad : (pad_nopol | ((uint32_t)pol << 25)));
            }
            ID3D11DeviceContext_DrawInstanced(c, 6u, j - i, 0u, 0u);
            i = j;
        }
        ID3D11DeviceContext_OMSetBlendState(c, s->blend_opaque, NULL, 0xFFFFFFFFu);
        return;
    }
    (void)ct_pad;
#else
    (void)use_ct;
    (void)ct_pad;
#endif
    draw_glyphs_plain(g, first, count, clip_cnt, ct_pad);
}

typedef struct UiGlyphBand {
    uint32_t band;
    uint32_t first;
    uint32_t count;
} UiGlyphBand;

// run 声明的衬底极性（TextRun.align 的 UI_RUN_ON_LIGHT / UI_RUN_ON_DARK），与 draw_pad 的 pol 位同语义：
// 0 = 没声明（着色器自己按墨色亮度判断），1 = on-light（底色 0.94），2 = on-dark（底色 0.06）。
static uint8_t run_pol_of(const TextRun *tr) {
    if ((tr->align & UI_RUN_ON_LIGHT) != 0u) return 1u;
    if ((tr->align & UI_RUN_ON_DARK) != 0u) return 2u;
    return 0u;
}


// run 级极性缓冲（docs/30 §6 第 1 条）。没有 CT ABI 的构建（A6/A7 这类用 src 桩头文件编的探针）
// 根本没有这块内存，返回 NULL 即退回旧的整帧极性逻辑。
static uint8_t *run_pol_buf(UiGpu *g) {
#if UI_HAVE_CLEARTYPE_ABI
    return g->run_pol;
#else
    (void)g;
    return NULL;
#endif
}
static uint32_t shape_layer_glyphs(
    UiGpu *g,
    UiText *text,
    const TextRun *runs, uint32_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    bool overlay, uint32_t max_band, const uint32_t run_mask[UI_BAND_MASK_WORDS],
    GlyphInst *glyphs, uint32_t start,
    ClipRect *clips, uint32_t *clip_count, uint32_t fb_cn,
    UiGlyphBand *out_bands, uint32_t *out_band_n,
    uint8_t *pol_out
) {
    *out_band_n = 0u;
    // 逃生/测量开关：UI_D3D11_SHAPE_BULK=1 时退回旧的「每个 band 一次整表整形」，
    // 不填 pol_out（run 级极性无效，退回整帧极性）。p18 用它给同一场景量两条路的时间。
    const bool bulk = g && g->shape_bulk;
    // 逐 run 调形状（run_count=1），拿到「这个 run 的字形落在 [first,first+n)」，
    // 顺手把它的极性写进 pol_out（docs/30 §6 第 1 条：C 侧按 run 分段）。
    // 引擎内部本来就是逐 run 循环，所以外层拆开的代价只是每 run 一次函数调用。
    uint32_t cur = start;
    if (max_band == 0u) {
        if (bulk) {
            return ui_text_shape(
                text, runs, run_count, text_bytes, text_len, overlay,
                glyphs, start, MAX_GLYPHS, clips, clip_count, MAX_CLIPS, fb_cn
            );
        }
        uint32_t total = 0u;
        for (uint32_t i = 0u; i < run_count; i++) {
            const TextRun *tr = &runs[i];
            if (cur >= MAX_GLYPHS) break;
            uint32_t n = ui_text_shape(
                text, tr, 1u, text_bytes, text_len, overlay,
                glyphs, cur, MAX_GLYPHS, clips, clip_count, MAX_CLIPS, fb_cn
            );
            if (n > 0u) {
                if (pol_out) memset(pol_out + cur, run_pol_of(tr), n);
                cur += n;
                total += n;
            }
        }
        return total;
    }
    uint32_t bn = 0u;
    for (uint32_t b = ui_band_mask_next(run_mask, 0u); b <= max_band; b = ui_band_mask_next(run_mask, b + 1u)) {
        if (cur >= MAX_GLYPHS) break;
        if (bulk) {
            uint32_t n = ui_text_shape_band(
                text, runs, run_count, text_bytes, text_len, overlay, b,
                glyphs, cur, MAX_GLYPHS, clips, clip_count, MAX_CLIPS, fb_cn
            );
            if (n > 0u) {
                out_bands[bn++] = (UiGlyphBand){ .band = b, .first = cur, .count = n };
                cur += n;
            }
            continue;
        }
        uint32_t seg_start = cur, seg_n = 0u;
        for (uint32_t i = 0u; i < run_count; i++) {
            const TextRun *tr = &runs[i];
            if (cur >= MAX_GLYPHS) break;
            uint32_t n = ui_text_shape_band(
                text, tr, 1u, text_bytes, text_len, overlay, b,
                glyphs, cur, MAX_GLYPHS, clips, clip_count, MAX_CLIPS, fb_cn
            );
            if (n > 0u) {
                if (pol_out) memset(pol_out + cur, run_pol_of(tr), n);
                cur += n;
                seg_n += n;
            }
        }
        if (seg_n > 0u) {
            out_bands[bn++] = (UiGlyphBand){ .band = b, .first = seg_start, .count = seg_n };
        }
    }
    *out_band_n = bn;
    return cur - start;
}

// 是否可以直接上传 strokes（base 在 overlay 之前、clip 槽全有效、层内 band 非递减）。
static bool strokes_direct_banded(
    const StrokeInst *strokes, uint32_t sn, uint64_t stroke_count, uint32_t cap, uint32_t fb_cn,
    uint32_t *out_base, uint32_t *out_base_max_band, uint32_t base_mask[UI_BAND_MASK_WORDS],
    uint32_t *out_ov_max_band, uint32_t ov_mask[UI_BAND_MASK_WORDS]
) {
    uint32_t bm[UI_BAND_MASK_WORDS] = { 0 };
    uint32_t om[UI_BAND_MASK_WORDS] = { 0 };
    bool seen_ov = false;
    uint32_t base = 0u, base_max = 0u, ov_max = 0u, prev_b = 0u;
    for (uint32_t i = 0u; i < sn; i++) {
        if (!clip_ok(strokes[i].meta[0], fb_cn)) return false;
        uint32_t b = ui_stroke_band(&strokes[i]);
        if ((strokes[i].meta[2] & UI_STROKE_OVERLAY) != 0u) {
            if (!seen_ov) {
                seen_ov = true;
                prev_b = 0u;
            }
            if (b < prev_b) return false;
            prev_b = b;
            if (b > ov_max) ov_max = b;
            ui_band_mask_set(om, b);
        } else if (seen_ov) {
            return false;
        } else {
            if (b < prev_b) return false;
            prev_b = b;
            if (b > base_max) base_max = b;
            ui_band_mask_set(bm, b);
            base++;
        }
    }
    if (seen_ov && stroke_count > cap) return false;
    memcpy(base_mask, bm, sizeof(bm));
    memcpy(ov_mask, om, sizeof(om));
    *out_base = base;
    *out_base_max_band = base_max;
    *out_ov_max_band = ov_max;
    return true;
}

static void draw_layer(
    UiGpu *g,
    uint32_t max_band, const uint32_t mask[UI_BAND_MASK_WORDS],
    uint32_t q_first, uint32_t q_count,
    uint32_t t_first, uint32_t t_count,
    uint32_t i_first, uint32_t i_count,
    const StrokeInst *s_src, uint32_t s_first, uint32_t s_count,
    uint32_t ig_first, uint32_t ig_count,
    const UiGlyphBand *ig_bands, uint32_t ig_band_n,
    uint32_t g_first, uint32_t g_count,
    const UiGlyphBand *g_bands, uint32_t g_band_n,
    uint32_t clip_cnt,
    bool use_ct, uint32_t ct_pad
) {
    UiWinShared *s = g->shared;
    if (max_band == 0u) {
        draw_quads(g, q_first, q_count, clip_cnt);
        draw_simple(g, s->vs_tri, s->ps_tri, t_first, t_count, clip_cnt);
        draw_images(g, i_first, i_count, clip_cnt);
        draw_simple(g, s->vs_stroke, s->ps_stroke, s_first, s_count, clip_cnt);
        draw_glyphs(g, ig_first, ig_count, clip_cnt, use_ct, ct_pad);
        draw_glyphs(g, g_first, g_count, clip_cnt, use_ct, ct_pad);
        return;
    }
    uint32_t qi = q_first, qe = q_first + q_count;
    uint32_t ti = t_first, te = t_first + t_count;
    uint32_t ii = i_first, ie = i_first + i_count;
    uint32_t si = s_first, se = s_first + s_count;
    uint32_t igi = 0u, gi = 0u;
    for (uint32_t b = ui_band_mask_next(mask, 0u); b <= max_band; b = ui_band_mask_next(mask, b + 1u)) {
        if (qi < qe && ui_draw_band(g->quads[qi].flags) == b) {
            uint32_t q_end = ui_quad_band_end(g->quads, qi, qe, b);
            draw_quads(g, qi, q_end - qi, clip_cnt);
            qi = q_end;
        }
        if (ti < te && ui_tri_band(&g->tris[ti]) == b) {
            uint32_t t_end = ui_tri_band_end(g->tris, ti, te, b);
            draw_simple(g, s->vs_tri, s->ps_tri, ti, t_end - ti, clip_cnt);
            ti = t_end;
        }
        if (ii < ie && ui_draw_band(g->imgs[ii].flags) == b) {
            uint32_t i_end = ui_image_band_end(g->imgs, ii, ie, b);
            draw_images(g, ii, i_end - ii, clip_cnt);
            ii = i_end;
        }
        if (si < se && ui_stroke_band(&s_src[si]) == b) {
            uint32_t s_end = ui_stroke_band_end(s_src, si, se, b);
            draw_simple(g, s->vs_stroke, s->ps_stroke, si, s_end - si, clip_cnt);
            si = s_end;
        }
        if (igi < ig_band_n && ig_bands[igi].band == b) {
            draw_glyphs(g, ig_bands[igi].first, ig_bands[igi].count, clip_cnt, use_ct, ct_pad);
            igi++;
        }
        if (gi < g_band_n && g_bands[gi].band == b) {
            draw_glyphs(g, g_bands[gi].first, g_bands[gi].count, clip_cnt, use_ct, ct_pad);
            gi++;
        }
    }
}

// -----------------------------------------------------------------------------
// 每帧上传：把 CPU 侧数组灌进 dynamic 结构化缓冲
// -----------------------------------------------------------------------------
static bool upload_frame_data(
    UiGpu *g,
    uint32_t qn, uint32_t tn, uint32_t gn, uint32_t cn_upload, uint32_t sn, uint32_t in_n,
    const StrokeInst *s_src
) {
    ID3D11DeviceContext *c = g->shared->ctx;
    D3D11_MAPPED_SUBRESOURCE ms;
    struct { ID3D11Buffer *buf; const void *src; size_t bytes; } jobs[6] = {
        { g->buf_quads,   g->quads,   (size_t)qn * sizeof(QuadInst) },
        { g->buf_tris,    g->tris,    (size_t)tn * sizeof(TriInst) },
        { g->buf_glyphs,  g->glyphs,  (size_t)gn * sizeof(GlyphInst) },
        { g->buf_clips,   g->clips,   (size_t)cn_upload * sizeof(ClipRect) },
        { g->buf_strokes, s_src,      (size_t)sn * sizeof(StrokeInst) },
        { g->buf_imgs,    g->imgs,    (size_t)in_n * sizeof(ImageInst) },
    };
    for (size_t i = 0; i < 6u; i++) {
        if (jobs[i].bytes == 0u) continue;
        if (FAILED(ID3D11DeviceContext_Map(c, (ID3D11Resource *)jobs[i].buf, 0u, D3D11_MAP_WRITE_DISCARD, 0u, &ms))) {
            return false;
        }
        memcpy(ms.pData, jobs[i].src, jobs[i].bytes);
        ID3D11DeviceContext_Unmap(c, (ID3D11Resource *)jobs[i].buf, 0u);
    }
    return true;
}

// -----------------------------------------------------------------------------
// 帧延迟等待
// -----------------------------------------------------------------------------
static void wait_frame_latency(UiGpu *g, uint32_t ms) {
    if (!g->frame_latency_handle || !g->frame_latency_ready) return;
    DWORD r = WaitForSingleObject(g->frame_latency_handle, ms);
    if (r == WAIT_OBJECT_0 || r == WAIT_TIMEOUT) g->frame_latency_ready = false;
}

// -----------------------------------------------------------------------------
// 渲染主入口
// -----------------------------------------------------------------------------
// -----------------------------------------------------------------------------
// M1：帧间 diff（静态帧跳过）
//
// 只回答一个问题："这一帧画出来，会和上一帧一模一样吗？"
// 做法：把入参存成一份快照，与上一帧逐字节比对（不哈希 —— 没有碰撞问题，
// 且实测比算哈希还快）。只做整帧跳过；"哪块变了"是 M2（scissor 局部重绘）。
//
// 代价提醒：比对要读约 96 KB/帧（1200 quad 场景），所以实现细节很要紧，
// 见 blob_bytes_equal 与 docs/18 §3 的本机数字。
// -----------------------------------------------------------------------------
typedef struct FrameBlobHdr {
    uint32_t quad_count, tri_count, run_count, stroke_count, image_count, clip_count;
    uint32_t icon_prefix, reserved;
    uint64_t text_len, flags;
    float    sidebar_w_pt, pad;
} FrameBlobHdr;

#define BLOB_ALIGN8(n) (((n) + 7u) & ~(size_t)7u)

static size_t blob_array_len(size_t count, size_t elem) {
    return BLOB_ALIGN8(count * elem);
}

// 逐字节相等判断。
// 不用 memcmp：zig 自带的 compiler-rt 版 memcmp 是标量逐字节循环，本机（A4-5300）
// 实测 96 KB 要 ~80 µs，正好把静态帧跳过的收益吃光；SSE2 一次比 16 字节，
// 同样 96 KB 实测 ~6 µs（数字见 verify/micro_mem.c 与 docs/20 §4）。
static bool blob_bytes_equal(const void *pa, const void *pb, size_t n) {
    const uint8_t *a = (const uint8_t *)pa;
    const uint8_t *b = (const uint8_t *)pb;
    size_t i = 0u;
#if defined(__SSE2__)
    for (; i + 16u <= n; i += 16u) {
        __m128i va = _mm_loadu_si128((const __m128i *)(const void *)(a + i));
        __m128i vb = _mm_loadu_si128((const __m128i *)(const void *)(b + i));
        if (_mm_movemask_epi8(_mm_cmpeq_epi8(va, vb)) != 0xFFFF) return false;
    }
#endif
    for (; i + 8u <= n; i += 8u) {
        uint64_t x, y;
        memcpy(&x, a + i, 8u);
        memcpy(&y, b + i, 8u);
        if (x != y) return false;
    }
    for (; i < n; i++) if (a[i] != b[i]) return false;
    return true;
}

// 拷贝也走 SSE2：理由同 blob_bytes_equal（zig 的 compiler-rt memcpy 同样是标量循环）。
static void blob_bytes_copy(void *pd, const void *ps, size_t n) {
    uint8_t *d = (uint8_t *)pd;
    const uint8_t *s = (const uint8_t *)ps;
    size_t i = 0u;
#if defined(__SSE2__)
    for (; i + 16u <= n; i += 16u) {
        __m128i v = _mm_loadu_si128((const __m128i *)(const void *)(s + i));
        _mm_storeu_si128((__m128i *)(void *)(d + i), v);
    }
#endif
    for (; i + 8u <= n; i += 8u) memcpy(d + i, s + i, 8u);
    for (; i < n; i++) d[i] = s[i];
}

// 一帧的全部入参：只有这些参与了绘制（ic_prefix 也算，它决定 run 的分层方式）。
typedef struct FrameInputs {
    const QuadInst   *quads;   uint32_t quad_count;
    const TriInst    *tris;    uint32_t tri_count;
    const TextRun    *runs;    uint32_t run_count;
    const uint8_t    *text;    uint64_t text_len;
    const StrokeInst *strokes; uint32_t stroke_count;
    const ImageInst  *images;  uint32_t image_count;
    const ClipRect   *clips;   uint32_t clip_count;
    uint32_t icon_prefix;
    float    sidebar_w_pt;
    uint64_t flags;
} FrameInputs;

// 快照布局：固定头 + 七个数组，各自 8 字节对齐、顺序固定。
typedef struct FrameLayout {
    size_t off[7];
    size_t len[7];
    size_t total;
    FrameBlobHdr hdr;
} FrameLayout;

static const void *frame_input_ptr(const FrameInputs *in, int i) {
    switch (i) {
    case 0:  return in->quads;
    case 1:  return in->tris;
    case 2:  return in->runs;
    case 3:  return in->text;
    case 4:  return in->strokes;
    case 5:  return in->images;
    default: return in->clips;
    }
}

static size_t frame_input_elem(int i) {
    switch (i) {
    case 0:  return sizeof(QuadInst);
    case 1:  return sizeof(TriInst);
    case 2:  return sizeof(TextRun);
    case 3:  return 1u;
    case 4:  return sizeof(StrokeInst);
    case 5:  return sizeof(ImageInst);
    default: return sizeof(ClipRect);
    }
}

static size_t frame_input_count(const FrameInputs *in, int i) {
    if (frame_input_ptr(in, i) == NULL) return 0u;   // 指针为空就当 0 个，NULL 不参与比对
    switch (i) {
    case 0:  return in->quad_count;
    case 1:  return in->tri_count;
    case 2:  return in->run_count;
    case 3:  return (size_t)in->text_len;
    case 4:  return in->stroke_count;
    case 5:  return in->image_count;
    default: return in->clip_count;
    }
}

// 布局只由各数组的元素个数决定：同一份入参必然算出同一个布局。
static void frame_layout_build(const FrameInputs *in, FrameLayout *L) {
    memset(L, 0, sizeof(*L));
    L->hdr.quad_count   = in->quad_count;
    L->hdr.tri_count    = in->tri_count;
    L->hdr.run_count    = in->run_count;
    L->hdr.stroke_count = in->stroke_count;
    L->hdr.image_count  = in->image_count;
    L->hdr.clip_count   = in->clip_count;
    L->hdr.icon_prefix  = in->icon_prefix;
    L->hdr.text_len     = (in->text && in->text_len) ? in->text_len : 0uLL;
    L->hdr.flags        = in->flags;
    L->hdr.sidebar_w_pt = isfinite(in->sidebar_w_pt) ? in->sidebar_w_pt : 0.0f;
    size_t off = sizeof(FrameBlobHdr);
    for (int i = 0; i < 7; i++) {
        L->off[i] = off;
        L->len[i] = blob_array_len(frame_input_count(in, i), frame_input_elem(i));
        off += L->len[i];
    }
    L->total = off;
}

// 与上一帧快照逐字节比对：静态帧只读一遍调用方数组 + 读一遍快照，不写任何东西。
static bool frame_inputs_equal(UiGpu *g, const FrameInputs *in) {
    FrameLayout L;
    frame_layout_build(in, &L);
    if (!g->blob_prev || g->prev_len != L.total) return false;
    if (!blob_bytes_equal(g->blob_prev, &L.hdr, sizeof(L.hdr))) return false;
    for (int i = 0; i < 7; i++) {
        if (L.len[i] == 0u) continue;
        if (!blob_bytes_equal(g->blob_prev + L.off[i], frame_input_ptr(in, i), L.len[i])) return false;
    }
    return true;
}

// 帧末：这一帧真的画完了 → 把入参存成"上一帧快照"，下一帧才有资格跳过。
static void frame_inputs_store(UiGpu *g, const FrameInputs *in) {
    FrameLayout L;
    frame_layout_build(in, &L);
    g->have_prev = false;
    if (L.total == 0u || L.total > (size_t)64u * 1024u * 1024u) return;
    if (L.total > g->prev_cap) {
        uint8_t *p = (uint8_t *)realloc(g->blob_prev, L.total);
        if (!p) return;
        g->blob_prev = p;
        g->prev_cap = L.total;
    }
    blob_bytes_copy(g->blob_prev, &L.hdr, sizeof(L.hdr));
    for (int i = 0; i < 7; i++) {
        if (L.len[i] == 0u) continue;
        blob_bytes_copy(g->blob_prev + L.off[i], frame_input_ptr(in, i), L.len[i]);
    }
    g->prev_len   = L.total;
    g->prev_epoch = g->content_epoch;
    g->have_prev  = true;
}

// 任何"内容变了但入参没变"的操作都要走这里（上载图片/外部纹理/字体），
// 否则下一帧会拿旧画面冒充新画面。
static void content_touch(UiGpu *g) {
    if (g) g->content_epoch++;
}

// -----------------------------------------------------------------------------
// M2：脏矩形（只用上一帧快照做差分，不向上游要任何新接口）
//
// 限制（刻意保守）：只有"改动全部落在 quads 里"的帧才走局部重绘。
// 文字/描边/三角形/图片/裁剪栈任何一处变化都退回整帧 —— 这几块要么带整形副作用，
// 要么改动面太小不值得为它冒漏画风险。这条限制写在 docs/20 §7，M3 再放开。
// -----------------------------------------------------------------------------
typedef struct DirtyBox {
    float x0, y0, x1, y1;
    bool  any;
} DirtyBox;

static void dirty_add(DirtyBox *b, float x0, float y0, float x1, float y1) {
    if (!(x1 > x0) || !(y1 > y0)) return;
    if (!b->any) {
        b->x0 = x0; b->y0 = y0; b->x1 = x1; b->y1 = y1;
        b->any = true;
        return;
    }
    if (x0 < b->x0) b->x0 = x0;
    if (y0 < b->y0) b->y0 = y0;
    if (x1 > b->x1) b->x1 = x1;
    if (y1 > b->y1) b->y1 = y1;
}

// quad 的可视范围：本体 + 解析阴影（Wallace 高斯盒阴影，spread ≈ 3σ，向下偏 shadow.y）。
static void dirty_add_quad(DirtyBox *b, const QuadInst *q) {
    float x = q->rect.x, y = q->rect.y, w = q->rect.z, h = q->rect.w;
    float sigma = (float)q->shadow.x;
    float dy    = (float)q->shadow.y;
    float pad   = 2.0f;                       // 外沿 AA 留一点余量
    if (sigma > 0.01f) pad += 3.0f * sigma;   // 阴影扩散
    if (dy < 0.0f) pad -= dy;
    dirty_add(b, x - pad, y - pad, x + w + pad, y + h + pad + (dy > 0.0f ? dy : 0.0f));
}

// 与上一帧快照逐元素比 quads，同时把变化项（旧位置 ∪ 新位置）并进脏盒。
// 返回 false 表示"不能走局部重绘"（其它数组有任何变化、或快照不可用）。
static bool dirty_quads_only(UiGpu *g, const FrameInputs *in, DirtyBox *box) {
    FrameLayout L;
    frame_layout_build(in, &L);
    if (!g->blob_prev || g->prev_len != L.total) return false;
    // 除 quads 外的任何数组/标量变化 → 整帧（保守）
    if (!blob_bytes_equal(g->blob_prev, &L.hdr, sizeof(L.hdr))) {
        // 头里混了各 count 与标量：count 变了肯定不能局部；标量变了也一律整帧
        return false;
    }
    for (int i = 1; i < 7; i++) {           // 0 = quads，单独处理
        if (L.len[i] == 0u) continue;
        if (!blob_bytes_equal(g->blob_prev + L.off[i], frame_input_ptr(in, i), L.len[i])) return false;
    }
    if (L.len[0] == 0u) return false;

    const uint8_t *pq = g->blob_prev + L.off[0];
    bool changed = false;
    for (uint32_t i = 0u; i < in->quad_count; i++) {
        const void *cur = (const uint8_t *)in->quads + (size_t)i * sizeof(QuadInst);
        const void *old = pq + (size_t)i * sizeof(QuadInst);
        if (blob_bytes_equal(cur, old, sizeof(QuadInst))) continue;
        changed = true;
        dirty_add_quad(box, (const QuadInst *)old);   // 旧位置也要重画（它得被擦掉）
        dirty_add_quad(box, &in->quads[i]);
    }
    return changed;
}

// quad 是否可能画到脏矩形里（本体或阴影范围内）
static bool quad_hits_rect(const QuadInst *q, float x0, float y0, float x1, float y1) {
    DirtyBox b;
    b.any = false;
    dirty_add_quad(&b, q);
    if (!b.any) return false;
    return !(b.x1 <= x0 || b.x0 >= x1 || b.y1 <= y0 || b.y0 >= y1);
}

static bool rect_hits(const blood_f32x4 *r, float x0, float y0, float x1, float y1) {
    return !(r->x + r->z <= x0 || r->x >= x1 || r->y + r->w <= y0 || r->y >= y1);
}

// 一个从 (0,0) 起、w×h pt 的整块区域是否掺和进脏矩形（给"注入的底色 quad"用）
static bool dirty_hits_topleft_rect(UiGpu *g, float w_pt, float h_pt) {
    float s = (g->scale > 0.0f) ? g->scale : 1.0f;
    blood_f32x4 r = { 0.0f, 0.0f, w_pt, h_pt };
    return rect_hits(&r,
                     (float)g->scissor[0] / s - 2.0f, (float)g->scissor[1] / s - 2.0f,
                     (float)g->scissor[2] / s + 2.0f, (float)g->scissor[3] / s + 2.0f);
}

// 窗口是否最小化（只有 HWND 模式才可能）。IsIconic 对别的线程的窗口同样有效。
static bool window_minimized(const UiGpu *g) {
    if (!g || g->surf.kind != UI_WIN_SURFACE_HWND || !g->surf.hwnd) return false;
    return IsIconic((HWND)g->surf.hwnd) != 0;
}

// -----------------------------------------------------------------------------
// F1：GPU fence（D3D11_QUERY_EVENT 环）
// -----------------------------------------------------------------------------
// D3D11 的 immediate context 只有顺序提交，没有 D3D12 那种可直接读完成值的 fence
// 对象。这里轮换 N 个 D3D11_QUERY_EVENT：每次提交后 End 一个 query 并让 token 自增，
// 查询侧用 GetData(D3D11_ASYNC_GETDATA_DONOTFLUSH) 回读，S_OK 表示 GPU 已经推进过
// 那一次 End。语义与上游 d3d12_win.c:556 对齐：0 = 已完成，token 本身 = 还在飞。
static void fence_arm(UiGpu *g) {
    if (!g || !g->shared || !g->shared->device || !g->shared->ctx) return;
    uint64_t tok = g->fence_seq + 1uLL;
    uint32_t slot = (uint32_t)(tok & (uint64_t)(FENCE_SLOTS - 1u));
    if (!g->fence_q[slot]) {
        D3D11_QUERY_DESC qd;
        memset(&qd, 0, sizeof(qd));
        qd.Query = D3D11_QUERY_EVENT;
        qd.MiscFlags = 0u;
        if (FAILED(ID3D11Device_CreateQuery(g->shared->device, &qd, &g->fence_q[slot]))) {
            g->fence_q[slot] = NULL;   // 造不出来就不 arm：pending_fence 退回"已完成"的旧行为
            return;
        }
    }
    ID3D11DeviceContext_End(g->shared->ctx, (ID3D11Asynchronous *)g->fence_q[slot]);
    g->fence_q_tok[slot] = tok;
    g->fence_seq = tok;
    g->fence_armed++;
}

// -----------------------------------------------------------------------------
// F3：HLSL 热重载（ABI 见 ref/ui_win.h:197-203）
// -----------------------------------------------------------------------------
// 与上游 d3d12 版只有一处结构性差别：候选对象落在"进程级 shared 的 shader 槽"，
// 而不是每窗口的 PSO 槽——本后端一个进程只有一个 D3D11 设备，shader 本来就是共享的。
// 换代动作（候选 -> 生效）不在 worker 里做，而是推迟到 UI 线程下一帧开头
// （shader_commit），避免在飞帧还绑着即将 Release 的对象。状态机、打包方式、
// 最新请求覆盖、X3501 视为"入口不存在"、成功时不把 warning 当错误（X4000 等）
// 全部与上游一致。
//
// 编译目标用 SM 5.0（vs_5_0 / ps_5_0）：上游 d3d12 用 5.1，但本机 d3dcompiler_47
// 只能编到 SM5，且 D3D11 FL11_0 设备本来也不接受 5.1 的 DXBC。
#define SHADER_VS_COUNT 6u
#define SHADER_PS_COUNT 7u
#define MAX_SHADER_SRC_BYTES (8uLL << 20)
#define UI_D3DCOMPILE_OPT_L3 (1u << 15)   // D3DCOMPILE_OPTIMIZATION_LEVEL3

typedef HRESULT (WINAPI *UiPfnD3DCompile)(
    LPCVOID pSrcData, SIZE_T SrcDataSize, LPCSTR pSourceName,
    const void *pDefines, void *pInclude, LPCSTR pEntrypoint, LPCSTR pTarget,
    UINT Flags1, UINT Flags2, ID3DBlob **ppCode, ID3DBlob **ppErrorMsgs);

static SRWLOCK         g_d3dc_lock = SRWLOCK_INIT;
static bool            g_d3dc_tried = false;
static UiPfnD3DCompile g_d3dc_fn = NULL;

// 进程内只加载一次并常驻：ID3DBlob 的 vtable 就在 d3dcompiler_47.dll 里，
// FreeLibrary 会留下悬空指针，所以永不卸载。
static UiPfnD3DCompile load_d3dcompile(void) {
    AcquireSRWLockExclusive(&g_d3dc_lock);
    if (!g_d3dc_tried) {
        g_d3dc_tried = true;
        HMODULE mod = LoadLibraryExW(L"d3dcompiler_47.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!mod) mod = LoadLibraryW(L"d3dcompiler_47.dll");   // 老系统不认 SEARCH_SYSTEM32
        if (mod) g_d3dc_fn = (UiPfnD3DCompile)(void *)GetProcAddress(mod, "D3DCompile");
    }
    UiPfnD3DCompile fn = g_d3dc_fn;
    ReleaseSRWLockExclusive(&g_d3dc_lock);
    return fn;
}

static const void *blob_data(ID3DBlob *b) {
    return (b && b->lpVtbl) ? b->lpVtbl->GetBufferPointer(b) : NULL;
}
static size_t blob_size(ID3DBlob *b) {
    return (b && b->lpVtbl) ? b->lpVtbl->GetBufferSize(b) : 0u;
}
static void blob_release(ID3DBlob *b) {
    if (b && b->lpVtbl) b->lpVtbl->Release(b);
}

// FXC 的诊断里挑第一条 ": error " 的消息体（去掉文件行号前缀与换行）。
static void copy_shader_diag(const char *raw, char *dst, size_t cap) {
    if (!dst || cap == 0u) return;
    dst[0] = 0;
    if (!raw) {
        snprintf(dst, cap, "%s", "shader compile error");
        return;
    }
    const char *p = strstr(raw, ": error ");
    if (p) p += 2;
    else p = raw;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    size_t n = 0u;
    while (p[n] && p[n] != '\r' && p[n] != '\n' && n + 1u < cap) n++;
    if (n == 0u) {
        snprintf(dst, cap, "%s", raw);
        return;
    }
    memcpy(dst, p, n);
    dst[n] = 0;
}

// FXC 对"入口不存在"报 error X3501；这不算语法错误，只是这份源码没定义该入口。
static bool is_missing_entrypoint_only(const char *raw) {
    if (!raw) return false;
    if (!strstr(raw, "X3501")) return false;
    const char *p = raw;
    while ((p = strstr(p, ": error ")) != NULL) {
        p += 8;
        if (strncmp(p, "X3501", 5) != 0) return false;
    }
    return true;
}

typedef enum { UI_COMPILE_OK = 0, UI_COMPILE_MISSING = 1, UI_COMPILE_ERR = 2 } UiCompileRes;

// 纯内存编译（pInclude = NULL，pSourceName 固定 "shaders.hlsl"），只取 DXBC。
// 与上游一致：SUCCEEDED(hr) 且有 code 就是成功——FXC 对 warning（如 X4000）也会回 err blob，
// 那不是失败，不能当错误处理（否则原样重载 shaders.hlsl 会误报 ERROR）。
static UiCompileRes compile_hlsl_entry(
    UiPfnD3DCompile fn, const char *src, size_t len,
    const char *entry, const char *target,
    ID3DBlob **out_blob, char *diag, size_t diag_cap
) {
    *out_blob = NULL;
    ID3DBlob *code = NULL, *err = NULL;
    HRESULT hr = fn(src, len, "shaders.hlsl", NULL, NULL, entry, target,
                    UI_D3DCOMPILE_OPT_L3, 0u, &code, &err);
    if (SUCCEEDED(hr) && code && blob_size(code) > 0u) {
        blob_release(err);
        *out_blob = code;
        return UI_COMPILE_OK;
    }
    blob_release(code);
    const char *raw = (const char *)blob_data(err);
    UiCompileRes res = UI_COMPILE_ERR;
    if (raw && is_missing_entrypoint_only(raw)) {
        res = UI_COMPILE_MISSING;
    } else if (raw && raw[0]) {
        copy_shader_diag(raw, diag, diag_cap);
    } else if (diag && diag_cap > 0u) {
        snprintf(diag, diag_cap, "%s (%s) compile failed (0x%08lX)",
                 entry, target, (unsigned long)hr);
    }
    blob_release(err);
    return res;
}

// 入口顺序与 ref/shaders.hlsl、draw_* 的绑定点一一对应。
static const char *const k_vs_entries[SHADER_VS_COUNT] = {
    "quad_vs", "tri_vs", "glyph_vs", "stroke_vs", "image_vs", "glyph_ct_vs"
};
static const char *const k_ps_entries[SHADER_PS_COUNT] = {
    "quad_fs", "vibrancy_fs", "tri_fs", "glyph_fs", "stroke_fs", "image_fs", "glyph_ct_fs"
};

#define SHADER_TARGET_VS "vs_5_0"
#define SHADER_TARGET_PS "ps_5_0"

// worker：串行编译，最新的请求赢（旧请求在拿到源码前就被标记 superseded 丢弃）。
static DWORD WINAPI shader_worker_proc(LPVOID param) {
    UiGpu *g = (UiGpu *)param;
    for (;;) {
        AcquireSRWLockExclusive(&g->shader_mu);
        while (!g->shader_shutdown && !g->shader_pending_src) {
            (void)SleepConditionVariableSRW(&g->shader_cv, &g->shader_mu, INFINITE, 0u);
        }
        if (g->shader_shutdown) {
            ReleaseSRWLockExclusive(&g->shader_mu);
            return 0u;
        }
        char  *src = g->shader_pending_src;
        size_t len = g->shader_pending_len;
        uint64_t my_seq = g->shader_pending_seq;
        g->shader_pending_src = NULL;
        g->shader_pending_len = 0u;
        bool superseded = (my_seq != g->shader_req_seq);
        UiWinShared *s = g->shared;
        uint64_t dev_gen = g->dev_gen;
        if (s) shared_retain(s);
        ReleaseSRWLockExclusive(&g->shader_mu);
        if (s && !s->device) {
            // 设备已被回收（竞态兜底）：按错误落地，绝不碰 D3D 对象。
            AcquireSRWLockExclusive(&g->shader_mu);
            if (my_seq == g->shader_req_seq && !g->shader_shutdown) {
                g->shader_state = 3u;
                g->shader_ms = 0u;
                snprintf(g->shader_msg, sizeof(g->shader_msg), "%s", "renderer device unavailable");
                g->shader_gen++;
            }
            ReleaseSRWLockExclusive(&g->shader_mu);
            free(src);
            shared_release(s, g->surf.prefer_warp);
            continue;
        }
        if (superseded || !s) {
            free(src);
            if (s) shared_release(s, g->surf.prefer_warp);
            continue;
        }

        uint64_t t0 = now_us();
        ID3DBlob *vsb[SHADER_VS_COUNT], *psb[SHADER_PS_COUNT];
        memset(vsb, 0, sizeof(vsb));
        memset(psb, 0, sizeof(psb));
        char diag[512];
        diag[0] = 0;
        bool failed = false;

        UiPfnD3DCompile fn = load_d3dcompile();
        if (!fn) {
            snprintf(diag, sizeof(diag), "%s", "d3dcompiler_47.dll unavailable");
            failed = true;
        }
        if (!failed) {
            for (uint32_t i = 0u; i < SHADER_VS_COUNT; i++) {
                if (compile_hlsl_entry(fn, src, len, k_vs_entries[i], SHADER_TARGET_VS,
                                       &vsb[i], diag, sizeof(diag)) == UI_COMPILE_ERR) {
                    failed = true;
                    break;
                }
            }
        }
        if (!failed) {
            for (uint32_t i = 0u; i < SHADER_PS_COUNT; i++) {
                if (compile_hlsl_entry(fn, src, len, k_ps_entries[i], SHADER_TARGET_PS,
                                       &psb[i], diag, sizeof(diag)) == UI_COMPILE_ERR) {
                    failed = true;
                    break;
                }
            }
        }
        // 配对规则（镜像上游 k_ui_pso_specs）：quad 允许 quad_fs 或 vibrancy_fs；
        // 其余四组必须成对出现，否则必然有一路绘制绑不上 shader。
        if (!failed) {
            bool any = false;
            for (uint32_t i = 0u; i < SHADER_VS_COUNT; i++) if (vsb[i]) any = true;
            for (uint32_t i = 0u; i < SHADER_PS_COUNT; i++) if (psb[i]) any = true;
            if (!any) {
                snprintf(diag, sizeof(diag), "%s", "no supported shader entry points found");
                failed = true;
            } else if ((psb[0] || psb[1]) && !vsb[0]) {
                snprintf(diag, sizeof(diag), "%s", "ps requires matching quad_vs");
                failed = true;
            } else if (vsb[0] && !psb[0] && !psb[1]) {
                snprintf(diag, sizeof(diag), "%s", "quad_vs requires quad_fs or vibrancy_fs");
                failed = true;
            }
            if (!failed) {
                for (uint32_t i = 1u; i < SHADER_VS_COUNT; i++) {
                    if (psb[i + 1u] && !vsb[i]) {
                        snprintf(diag, sizeof(diag), "%s requires matching %s",
                                 k_ps_entries[i + 1u], k_vs_entries[i]);
                        failed = true;
                        break;
                    }
                    if (vsb[i] && !psb[i + 1u]) {
                        snprintf(diag, sizeof(diag), "%s requires matching %s",
                                 k_vs_entries[i], k_ps_entries[i + 1u]);
                        failed = true;
                        break;
                    }
                }
            }
        }

        // 造设备对象（候选，未生效）。某个入口在这份源码里不存在就保留基线对象。
        ID3D11VertexShader *cvs[SHADER_VS_COUNT];
        ID3D11PixelShader  *cps[SHADER_PS_COUNT];
        memset(cvs, 0, sizeof(cvs));
        memset(cps, 0, sizeof(cps));
        if (!failed) {
            ID3D11Device *dev = s->device;
            for (uint32_t i = 0u; i < SHADER_VS_COUNT && !failed; i++) {
                if (!vsb[i]) continue;
                if (FAILED(ID3D11Device_CreateVertexShader(dev, blob_data(vsb[i]),
                                                           blob_size(vsb[i]), NULL, &cvs[i]))) {
                    snprintf(diag, sizeof(diag), "%s: CreateVertexShader failed", k_vs_entries[i]);
                    failed = true;
                }
            }
            for (uint32_t i = 0u; i < SHADER_PS_COUNT && !failed; i++) {
                if (!psb[i]) continue;
                if (FAILED(ID3D11Device_CreatePixelShader(dev, blob_data(psb[i]),
                                                          blob_size(psb[i]), NULL, &cps[i]))) {
                    snprintf(diag, sizeof(diag), "%s: CreatePixelShader failed", k_ps_entries[i]);
                    failed = true;
                }
            }
        }
        for (uint32_t i = 0u; i < SHADER_VS_COUNT; i++) blob_release(vsb[i]);
        for (uint32_t i = 0u; i < SHADER_PS_COUNT; i++) blob_release(psb[i]);

        uint32_t ms = (uint32_t)((now_us() - t0 + 999u) / 1000u);

        AcquireSRWLockExclusive(&g->shader_mu);
        bool stale = (my_seq != g->shader_req_seq) || g->shader_shutdown ||
                     (g->shared != s) || (g->dev_gen != dev_gen);
        if (failed || stale) {
            for (uint32_t i = 0u; i < SHADER_VS_COUNT; i++) COM_RELEASE(cvs[i]);
            for (uint32_t i = 0u; i < SHADER_PS_COUNT; i++) COM_RELEASE(cps[i]);
            if (!stale) {
                g->shader_state = 3u;
                g->shader_ms = ms;
                snprintf(g->shader_msg, sizeof(g->shader_msg), "%s",
                         diag[0] ? diag : "shader compile error");
                g->shader_gen++;
            }
        } else {
            // 之前的候选还没提交就被新候选取代：直接丢掉旧的。
            for (uint32_t i = 0u; i < SHADER_VS_COUNT; i++) COM_RELEASE(g->cand_vs[i]);
            for (uint32_t i = 0u; i < SHADER_PS_COUNT; i++) COM_RELEASE(g->cand_ps[i]);
            for (uint32_t i = 0u; i < SHADER_VS_COUNT; i++) g->cand_vs[i] = cvs[i];
            for (uint32_t i = 0u; i < SHADER_PS_COUNT; i++) g->cand_ps[i] = cps[i];
            g->cand_gen = my_seq;
            g->shader_state = 2u;
            g->shader_ms = ms;
            snprintf(g->shader_msg, sizeof(g->shader_msg), "Shaders reloaded (%u ms)", ms);
            g->shader_gen++;
        }
        void (*cb)(void *) = g->shader_cb;
        void *cb_ctx = g->shader_cb_ctx;
        ReleaseSRWLockExclusive(&g->shader_mu);

        free(src);
        shared_release(s, g->surf.prefer_warp);
        if (cb) cb(cb_ctx);
    }
}

// UI 线程：把候选换进 shared 的 shader 槽（在 ui_gpu_render 开头调用）。
static void shader_commit(UiGpu *g, UiWinShared *s) {
    if (!g || !s) return;
    AcquireSRWLockExclusive(&g->shader_mu);
    if (g->cand_gen == 0uLL) {
        ReleaseSRWLockExclusive(&g->shader_mu);
        return;
    }
    ID3D11VertexShader *vs[SHADER_VS_COUNT];
    ID3D11PixelShader  *ps[SHADER_PS_COUNT];
    memcpy(vs, g->cand_vs, sizeof(vs));
    memcpy(ps, g->cand_ps, sizeof(ps));
    memset(g->cand_vs, 0, sizeof(g->cand_vs));
    memset(g->cand_ps, 0, sizeof(g->cand_ps));
    g->cand_gen = 0uLL;
    g->shader_commit_seen++;
    ReleaseSRWLockExclusive(&g->shader_mu);

    AcquireSRWLockExclusive(&s->shader_mu);
    // 只换这份源码里真的定义了的入口；其余槽保留基线。
    if (vs[0]) { COM_RELEASE(s->vs_quad);   s->vs_quad   = vs[0]; vs[0] = NULL; }
    if (vs[1]) { COM_RELEASE(s->vs_tri);    s->vs_tri    = vs[1]; vs[1] = NULL; }
    if (vs[2]) { COM_RELEASE(s->vs_glyph);  s->vs_glyph  = vs[2]; vs[2] = NULL; }
    if (vs[3]) { COM_RELEASE(s->vs_stroke); s->vs_stroke = vs[3]; vs[3] = NULL; }
    if (vs[4]) { COM_RELEASE(s->vs_image);  s->vs_image  = vs[4]; vs[4] = NULL; }
    if (vs[5]) { COM_RELEASE(s->vs_glyph_ct); s->vs_glyph_ct = vs[5]; vs[5] = NULL; }
    if (ps[0]) { COM_RELEASE(s->ps_quad);     s->ps_quad     = ps[0]; ps[0] = NULL; }
    if (ps[1]) { COM_RELEASE(s->ps_vibrancy); s->ps_vibrancy = ps[1]; ps[1] = NULL; }
    if (ps[2]) { COM_RELEASE(s->ps_tri);      s->ps_tri      = ps[2]; ps[2] = NULL; }
    if (ps[3]) { COM_RELEASE(s->ps_glyph);    s->ps_glyph    = ps[3]; ps[3] = NULL; }
    if (ps[4]) { COM_RELEASE(s->ps_stroke);   s->ps_stroke   = ps[4]; ps[4] = NULL; }
    if (ps[5]) { COM_RELEASE(s->ps_image);    s->ps_image    = ps[5]; ps[5] = NULL; }
    if (ps[6]) { COM_RELEASE(s->ps_glyph_ct); s->ps_glyph_ct = ps[6]; ps[6] = NULL; }
    ReleaseSRWLockExclusive(&s->shader_mu);

    for (uint32_t i = 0u; i < SHADER_VS_COUNT; i++) COM_RELEASE(vs[i]);
    for (uint32_t i = 0u; i < SHADER_PS_COUNT; i++) COM_RELEASE(ps[i]);
}

static void shader_shutdown_join(UiGpu *g) {
    if (!g) return;
    if (g->shader_thread) {
        AcquireSRWLockExclusive(&g->shader_mu);
        g->shader_shutdown = true;
        WakeAllConditionVariable(&g->shader_cv);
        ReleaseSRWLockExclusive(&g->shader_mu);
        WaitForSingleObject(g->shader_thread, 30000u);
        CloseHandle(g->shader_thread);
        g->shader_thread = NULL;
    }
    free(g->shader_pending_src);
    g->shader_pending_src = NULL;
    g->shader_pending_len = 0u;
    for (uint32_t i = 0u; i < SHADER_VS_COUNT; i++) { COM_RELEASE(g->cand_vs[i]); g->cand_vs[i] = NULL; }
    for (uint32_t i = 0u; i < SHADER_PS_COUNT; i++) { COM_RELEASE(g->cand_ps[i]); g->cand_ps[i] = NULL; }
    g->cand_gen = 0uLL;
}

void ui_gpu_set_shader_ready_cb(UiGpu *g, void (*cb)(void *), void *ctx) {
    if (!g) return;
    AcquireSRWLockExclusive(&g->shader_mu);
    g->shader_cb = cb;
    g->shader_cb_ctx = ctx;
    ReleaseSRWLockExclusive(&g->shader_mu);
}

bool ui_gpu_reload_shaders_async(UiGpu *g, const uint8_t *hlsl_src, uint64_t len) {
    if (!g || !hlsl_src || len == 0uLL || len > MAX_SHADER_SRC_BYTES) return false;
    char *copy = (char *)malloc((size_t)len + 1u);
    if (!copy) return false;
    memcpy(copy, hlsl_src, (size_t)len);
    copy[len] = 0;

    AcquireSRWLockExclusive(&g->shader_mu);
    if (g->shader_shutdown || !g->shared || !g->shared->device) {
        ReleaseSRWLockExclusive(&g->shader_mu);
        free(copy);
        return false;
    }
    if (!g->shader_thread) {
        HANDLE th = CreateThread(NULL, 0u, shader_worker_proc, g, 0u, NULL);
        if (!th) {
            ReleaseSRWLockExclusive(&g->shader_mu);
            free(copy);
            return false;
        }
        g->shader_thread = th;
    }
    free(g->shader_pending_src);           // 还没被 worker 取走的旧请求直接覆盖
    g->shader_pending_src = copy;
    g->shader_pending_len = (size_t)len;
    g->shader_req_seq++;
    g->shader_pending_seq = g->shader_req_seq;
    g->shader_state = 1u;                  // BUSY（gen 只在该次结果落地时自增，与上游一致）
    g->shader_ms = 0u;
    g->shader_msg[0] = 0;
    ReleaseSRWLockExclusive(&g->shader_mu);
    WakeConditionVariable(&g->shader_cv);
    return true;
}

uint64_t ui_gpu_shader_reload_status(UiGpu *g, uint8_t *msg_out, uint64_t msg_cap) {
    if (!g) return 0uLL;
    uint64_t packed = 0uLL;
    AcquireSRWLockExclusive(&g->shader_mu);
    uint64_t msg_len = 0uLL;
    if (msg_out && msg_cap > 0uLL) {
        size_t n = strlen(g->shader_msg);
        if (n > 4095u) n = 4095u;
        if (n >= (size_t)msg_cap) n = (size_t)msg_cap - 1u;
        if (n > 0u) memcpy(msg_out, g->shader_msg, n);
        msg_out[n] = 0;
        msg_len = (uint64_t)n;
    }
    uint64_t ms = (uint64_t)g->shader_ms;
    if (ms > 0xFFFFuLL) ms = 0xFFFFuLL;
    packed = (g->shader_gen & 0xFFFFFFFFuLL)
           | ((uint64_t)(g->shader_state & 0xFu) << 32)
           | (ms << 36)
           | ((msg_len & 0xFFFuLL) << 52);
    ReleaseSRWLockExclusive(&g->shader_mu);
    return packed;
}

uint64_t ui_gpu_render(
    UiGpu *g,
    const QuadInst *quads, uint32_t quad_count,
    const TriInst *tris, uint32_t tri_count,
    const TextRun *runs, uint32_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    const StrokeInst *strokes, uint32_t stroke_count,
    const ImageInst *images, uint32_t image_count,
    const ClipRect *clips, uint32_t clip_count,
    float sidebar_w_pt,
    uint64_t flags
) {
    if (!g) return 0uLL;
    uint32_t ic_prefix = g->icon_run_prefix;
    g->icon_run_prefix = 0u;
    if (ic_prefix > run_count) ic_prefix = run_count;
    // F3：热重载候选在这里换成生效的 shader（UI 线程、帧首，且早于任何绘制绑定）。
    shader_commit(g, g->shared);
    uint64_t t0 = now_us();

    // ---- M1：静态帧跳过 ----
    // 三条同时成立才允许整帧跳过：
    //   ① 上一帧真的画完过（have_prev）② 期间没有任何上载（epoch 未变）
    //   ③ 这一帧的入参与上一帧逐字节相同
    FrameInputs fin;
    memset(&fin, 0, sizeof(fin));
    fin.quads   = quads;      fin.quad_count   = quad_count;
    fin.tris    = tris;       fin.tri_count    = tri_count;
    fin.runs    = runs;       fin.run_count    = run_count;
    fin.text    = text_bytes; fin.text_len     = text_len;
    fin.strokes = strokes;    fin.stroke_count = stroke_count;
    fin.images  = images;     fin.image_count  = image_count;
    fin.clips   = clips;      fin.clip_count   = clip_count;
    fin.icon_prefix  = ic_prefix;
    fin.sidebar_w_pt = sidebar_w_pt;
    fin.flags        = flags;
    // ---- M3：最小化期间不做任何 GPU 提交（最小化窗口上 Present 会失败或空转），
    //          并记住"恢复后必须整帧"：换链是 FLIP_DISCARD，恢复时后缓冲内容未定义。
    if (window_minimized(g)) {
        g->minimized_skip = true;
        g->need_full = true;
        g->minimized_frames++;
        return 0uLL;
    }
    if (g->minimized_skip) { g->minimized_skip = false; g->need_full = true; }

    if (g->skip_static && !g->need_full) {
        g->total_frames++;
        if (g->have_prev && g->prev_epoch == g->content_epoch && frame_inputs_equal(g, &fin)) {
            g->skip_frames++;
            return 0uLL;   // 整帧跳过：不 clear、不 draw、不 CopyResource、不 Present
        }
    }
    // ---- M2：脏矩形判定（必须在清掉 have_prev 之前做，要用上一帧快照）----
    g->partial = false;
    if (g->dirty_on && !g->need_full && g->surf.kind != UI_WIN_SURFACE_DCOMP &&
        g->have_prev && g->prev_epoch == g->content_epoch) {
        DirtyBox box;
        box.any = false;
        if (dirty_quads_only(g, &fin, &box) && box.any) {
            float s = (g->scale > 0.0f) ? g->scale : 1.0f;
            int x0 = (int)floorf(box.x0 * s), y0 = (int)floorf(box.y0 * s);
            int x1 = (int)ceilf(box.x1 * s),  y1 = (int)ceilf(box.y1 * s);
            if (x0 < 0) x0 = 0;
            if (y0 < 0) y0 = 0;
            if (x1 > (int)g->px_w) x1 = (int)g->px_w;
            if (y1 > (int)g->px_h) y1 = (int)g->px_h;
            if (x1 > x0 && y1 > y0) {
                double area = (double)(x1 - x0) * (double)(y1 - y0);
                double full = (double)g->px_w * (double)g->px_h;
                // 脏区超过 55% 就不值得走局部：多一趟状态切换还不如整屏
                if (area <= 0.55 * full) {
                    g->scissor[0] = x0; g->scissor[1] = y0;
                    g->scissor[2] = x1; g->scissor[3] = y1;
                    g->partial = true;
                }
            }
        }
    }
    if (g->dirty_on) { if (g->partial) g->partial_frames++; else g->full_frames++; }
    if (g->need_full) g->full_forced_frames++;
    // 这里不清 need_full：清位放在帧末"真画成功"之后，否则中途上载/建目标失败会让
    // 下一帧丢掉"必须整帧"的要求，留下未定义的后缓冲内容。
    // 走到这里说明本帧要真画：先撤销"上一帧有效"的资格，画成功后在帧末重新提交
    g->have_prev = false;

    if (!check_device_ok(g) || !configure_targets(g)) return 0uLL;
    // 显存账（docs/31）：UI_D3D11_ATLAS_STAT=N → 每 N 帧打一行；未设或非数字视为关。
    {
        const char *e_stat = getenv("UI_D3D11_ATLAS_STAT");
        g->stat_every = (e_stat && e_stat[0] >= '1' && e_stat[0] <= '9') ? (uint32_t)atoi(e_stat) : 0u;
    }
    bool use_offscreen = g->headless || ((flags & UI_PRESENT_OFFSCREEN) != 0u);
    if (!use_offscreen) wait_frame_latency(g, FRAME_LATENCY_WAIT_MS);
    uint64_t t_dev = now_us();
#if UI_HAVE_CLEARTYPE_ABI
    // ClearType 本帧开关（docs/27 §2.2）：overlay 禁用、BLOOD_UI_CLEARTYPE=0 强关、1 强开；
    // 否则跟随系统 SPI 设置（headless 不开，因为没有真实桌面背景可混）。
    // bg 必须不透明：DCOMP 合成表面是透明底，混色会欠定，故此路径一概不开。
    g->ct_frame = false;
    {
        bool     ct_os_en = false;
        bool     ct_bgr = false;
        uint32_t ct_contrast = 1400u;
        int      ct_env = -1;
        ct_read_cfg(&ct_os_en, &ct_bgr, &ct_contrast, &ct_env);
        // DrawCB.draw_pad：低 16 位对比度（上游语义：0 → 1400，clamp 1000..2200），bit16 = BGR 面板
        uint32_t pad_c = ct_contrast == 0u ? 1400u
                       : (ct_contrast < 1000u ? 1000u : (ct_contrast > 2200u ? 2200u : ct_contrast));
        // 极性（draw_pad bit25..26）：只有当所有声明了衬底极性的 run 口径一致时才采用，
        // 混排（同一帧里既有 on-light 又有 on-dark）保持 0，让 shader 按墨色亮度自己判断。
        // 极性与底色原先写死在 shader 里（pol 恒 0、bg 恒 0.94/0.06），实测等于没接线：
        // TextRun.align 的 UI_RUN_ON_LIGHT / UI_RUN_ON_DARK 从来没被读过。
        uint32_t pad_pol = 0u, pad_bg = 0u;
        {
            uint32_t n_light = 0u, n_dark = 0u;
            for (uint32_t i = 0u; i < run_count; i++) {
                if ((runs[i].align & UI_RUN_ON_LIGHT) != 0u) n_light++;
                else if ((runs[i].align & UI_RUN_ON_DARK) != 0u) n_dark++;
            }
            if (n_light > 0u && n_dark == 0u) pad_pol = 1u;
            else if (n_dark > 0u && n_light == 0u) pad_pol = 2u;
        }
        // 验证/调参入口：UI_D3D11_CT_POL=1|2 强制极性，UI_D3D11_CT_BG=1..255 直接给衬底亮度。
        // pol_forced 记下"是否被强制"：强制时绘制不按 run 极性分段（调参入口必须能压过一切）。
        g->pol_forced = false;
        {
            const char *e_pol = getenv("UI_D3D11_CT_POL");
            if (e_pol && (e_pol[0] == '1' || e_pol[0] == '2') && e_pol[1] == '\0') {
                pad_pol = (uint32_t)(e_pol[0] - '0');
                g->pol_forced = true;
            }
            const char *e_bg = getenv("UI_D3D11_CT_BG");
            if (e_bg && e_bg[0] != '\0') {
                long v = strtol(e_bg, NULL, 10);
                if (v > 0 && v < 256) pad_bg = (uint32_t)v;
            }
        }
        g->ct_pad = pad_c | (ct_bgr ? 0x10000u : 0u) | (pad_bg << 17) | (pad_pol << 25);
        if (getenv("UI_D3D11_CT_TRACE")) {
            fprintf(stderr, "ui d3d11: ct-pad=0x%x contrast=%u bgr=%d bg=%u pol=%u\n",
                    g->ct_pad, pad_c, ct_bgr ? 1 : 0, pad_bg, pad_pol);
        }
        bool bg_opaque = (g->surf.kind != UI_WIN_SURFACE_DCOMP);
        bool ct_allowed = !g->is_overlay && ct_env != 0 && bg_opaque
                       && (ct_env == 1 || (!g->headless && ct_os_en));
        bool has_text = runs && run_count > ic_prefix && text_bytes && text_len > 0u;
        g->ct_frame = ct_allowed && has_text;
        ui_text_set_cleartype(g->text, g->ct_frame);
        if (getenv("UI_D3D11_CT_TRACE")) {
            fprintf(stderr,
                    "ui d3d11: ct env=%d os=%d opaque=%d allowed=%d frame=%d overlay=%d headless=%d kind=%d\n",
                    ct_env, ct_os_en ? 1 : 0, bg_opaque ? 1 : 0, ct_allowed ? 1 : 0,
                    g->ct_frame ? 1 : 0, g->is_overlay ? 1 : 0, g->headless ? 1 : 0,
                    (int)g->surf.kind);
        }
    }
#endif
    ui_text_begin_frame(g->text);

    // 1. quads 分区（base 段在前、overlay 段在后，各段按 band 排序）
    uint32_t qn = 0u;
    if (g->partial) {
        // 局部重绘的清底：与整帧 clear 同色，画成一个正好覆盖脏矩形的 quad。
        // alpha=1 → 预乘 alpha 的 ONE/INV_SRC_ALPHA 等价于直接覆盖写。
        float s = (g->scale > 0.0f) ? g->scale : 1.0f;
        QuadInst cq;
        memset(&cq, 0, sizeof(cq));
        cq.rect = (blood_f32x4){
            (float)g->scissor[0] / s, (float)g->scissor[1] / s,
            (float)(g->scissor[2] - g->scissor[0]) / s,
            (float)(g->scissor[3] - g->scissor[1]) / s
        };
        cq.fill = ui_f16x4(ui_win_srgb_to_lin(22u), ui_win_srgb_to_lin(22u),
                           ui_win_srgb_to_lin(24u), 1.0f);
        if (qn < MAX_QUADS) g->quads[qn++] = cq;
    }
    if (isfinite(sidebar_w_pt) && sidebar_w_pt > 0.0f &&
        (!g->partial || dirty_hits_topleft_rect(g, sidebar_w_pt, (float)g->height_pt))) {
        QuadInst bg;
        memset(&bg, 0, sizeof(bg));
        bg.rect = (blood_f32x4){ 0.0f, 0.0f, sidebar_w_pt, (float)g->height_pt };
        bg.fill = ui_f16x4(ui_win_srgb_to_lin(24u), ui_win_srgb_to_lin(24u), ui_win_srgb_to_lin(26u), 1.0f);
        g->quads[qn++] = bg;
    }
    uint32_t fb_cn = clips ? (clip_count < MAX_CLIPS ? clip_count : MAX_CLIPS) : 0u;
    if (fb_cn > 0u) memcpy(g->clips, clips, (size_t)fb_cn * sizeof(ClipRect));

    // M2：局部重绘时把"肯定画不进脏矩形"的图元剔除掉。
    // 省的是 CPU 提交与顶点着色，不是像素 —— 像素由 scissor 省。
    if (g->partial && g->cq && g->ct && g->ci && g->cr) {
        float s = (g->scale > 0.0f) ? g->scale : 1.0f;
        float rx0 = (float)g->scissor[0] / s - 2.0f;
        float ry0 = (float)g->scissor[1] / s - 2.0f;
        float rx1 = (float)g->scissor[2] / s + 2.0f;
        float ry1 = (float)g->scissor[3] / s + 2.0f;
        uint32_t nq = 0u, nt = 0u, ni = 0u, nr = 0u, nic = 0u;
        for (uint32_t i = 0u; i < quad_count && nq < MAX_QUADS; i++)
            if (quad_hits_rect(&quads[i], rx0, ry0, rx1, ry1)) g->cq[nq++] = quads[i];
        for (uint32_t i = 0u; i < tri_count && nt < MAX_TRIS; i++) {
            const TriInst *t = &tris[i];
            float mnx = t->a.x, mxx = t->a.x, mny = t->a.y, mxy = t->a.y;
            if (t->b.x < mnx) mnx = t->b.x;
            if (t->b.x > mxx) mxx = t->b.x;
            if (t->c.x < mnx) mnx = t->c.x;
            if (t->c.x > mxx) mxx = t->c.x;
            if (t->b.y < mny) mny = t->b.y;
            if (t->b.y > mxy) mxy = t->b.y;
            if (t->c.y < mny) mny = t->c.y;
            if (t->c.y > mxy) mxy = t->c.y;
            if (!(mxx <= rx0 || mnx >= rx1 || mxy <= ry0 || mny >= ry1)) g->ct[nt++] = *t;
        }
        for (uint32_t i = 0u; i < image_count && ni < MAX_IMAGE_INSTS; i++)
            if (rect_hits(&images[i].rect, rx0, ry0, rx1, ry1)) g->ci[ni++] = images[i];
        // 文字：图标段（前 ic_prefix 条）与调用手段分开过滤，保持"图标 run 在最前"的语义
        if (runs && run_count && run_count <= MAX_RUNS) {
            for (uint32_t i = 0u; i < ic_prefix; i++)
                if (rect_hits(&runs[i].rect, rx0, ry0, rx1, ry1)) g->cr[nr++] = runs[i];
            nic = nr;
            for (uint32_t i = ic_prefix; i < run_count; i++)
                if (rect_hits(&runs[i].rect, rx0, ry0, rx1, ry1)) g->cr[nr++] = runs[i];
            runs = g->cr;
            run_count = nr;
            ic_prefix = nic;
        }
        quads = g->cq;   quad_count = nq;
        tris = g->ct;    tri_count = nt;
        images = g->ci;  image_count = ni;
    }

    uint32_t base_mask[UI_BAND_MASK_WORDS], ov_mask[UI_BAND_MASK_WORDS];
    uint32_t part_base_m[UI_BAND_MASK_WORDS], part_ov_m[UI_BAND_MASK_WORDS];
    uint32_t part_base_q = 0u, base_q_max = 0u, ov_q = 0u, ov_q_max = 0u;
    uint32_t q_cap = (MAX_QUADS > qn) ? (MAX_QUADS - qn) : 0u;
    ui_partition_quads_banded(quads, quad_count, fb_cn, g->quads + qn, q_cap,
        &part_base_q, &base_q_max, base_mask, &ov_q, &ov_q_max, ov_mask);
    if (qn > 0u) ui_band_mask_set(base_mask, 0u);
    uint32_t base_q = qn + part_base_q;
    qn = base_q + ov_q;

    // 2. images
    uint32_t base_i = 0u, base_i_max = 0u, ov_i = 0u, ov_i_max = 0u;
    ui_partition_images_banded(images, image_count, fb_cn, g->imgs, MAX_IMAGE_INSTS,
        &base_i, &base_i_max, part_base_m, &ov_i, &ov_i_max, part_ov_m);
    ui_band_mask_or(base_mask, part_base_m);
    ui_band_mask_or(ov_mask, part_ov_m);
    uint32_t in_n = base_i + ov_i;

    // 3. tris
    uint32_t base_t = 0u, base_t_max = 0u, ov_t = 0u, ov_t_max = 0u;
    ui_partition_tris_banded(tris, tri_count, fb_cn, g->tris, MAX_TRIS,
        &base_t, &base_t_max, part_base_m, &ov_t, &ov_t_max, part_ov_m);
    ui_band_mask_or(base_mask, part_base_m);
    ui_band_mask_or(ov_mask, part_ov_m);
    uint32_t tn = base_t + ov_t;

    // 4. strokes
    uint32_t sn = strokes ? (stroke_count < MAX_STROKES ? stroke_count : MAX_STROKES) : 0u;
    uint32_t base_s = 0u, base_s_max = 0u, ov_s = 0u, ov_s_max = 0u;
    bool strokes_sorted = true;
    if (sn > 0u) {
        strokes_sorted = strokes_direct_banded(strokes, sn, stroke_count, MAX_STROKES, fb_cn,
            &base_s, &base_s_max, part_base_m, &ov_s_max, part_ov_m);
        if (strokes_sorted) {
            ov_s = sn - base_s;
            ui_band_mask_or(base_mask, part_base_m);
            ui_band_mask_or(ov_mask, part_ov_m);
        } else {
            ui_partition_strokes_banded(strokes, stroke_count, fb_cn, g->strokes, MAX_STROKES,
                &base_s, &base_s_max, part_base_m, &ov_s, &ov_s_max, part_ov_m);
            ui_band_mask_or(base_mask, part_base_m);
            ui_band_mask_or(ov_mask, part_ov_m);
            sn = base_s + ov_s;
        }
    }

    // 5. 文本 run 的 band 预扫描
    uint32_t base_r_mask[UI_BAND_MASK_WORDS] = { 0 }, ov_r_mask[UI_BAND_MASK_WORDS] = { 0 };
    uint32_t base_r_max = 0u, ov_r_max = 0u;
    if (runs && text_bytes) {
        for (uint32_t i = 0u; i < run_count; i++) {
            const TextRun *tr = &runs[i];
            if (tr->size_milli == 0u || tr->byte_len == 0u || tr->rgba[3] == 0u) continue;
            uint32_t rb = ui_run_band(tr);
            if ((tr->align & UI_RUN_OVERLAY) != 0u) {
                ui_band_mask_set(ov_r_mask, rb);
                if (rb > ov_r_max) ov_r_max = rb;
            } else {
                ui_band_mask_set(base_r_mask, rb);
                if (rb > base_r_max) base_r_max = rb;
            }
        }
        ui_band_mask_or(base_mask, base_r_mask);
        ui_band_mask_or(ov_mask, ov_r_mask);
    }

    uint32_t base_max_band = base_q_max;
    if (base_i_max > base_max_band) base_max_band = base_i_max;
    if (base_t_max > base_max_band) base_max_band = base_t_max;
    if (base_s_max > base_max_band) base_max_band = base_s_max;
    if (base_r_max > base_max_band) base_max_band = base_r_max;

    uint32_t ov_max_band = ov_q_max;
    if (ov_i_max > ov_max_band) ov_max_band = ov_i_max;
    if (ov_t_max > ov_max_band) ov_max_band = ov_t_max;
    if (ov_s_max > ov_max_band) ov_max_band = ov_s_max;
    if (ov_r_max > ov_max_band) ov_max_band = ov_r_max;

    // 6. 文字整形
    uint32_t cn = fb_cn;
    UiGlyphBand base_g_bands[UI_MAX_DRAW_BAND + 1u];
    UiGlyphBand ov_g_bands[UI_MAX_DRAW_BAND + 1u];
    uint32_t base_g_band_n = 0u, ov_g_band_n = 0u;
    const TextRun *caller_runs = runs ? (runs + ic_prefix) : NULL;
    // 逃生/测量开关：UI_D3D11_SHAPE_BULK=1 退回逐 band 整表整形（p18 用它给同一场景量两条路）。
    {
        const char *e_bulk = getenv("UI_D3D11_SHAPE_BULK");
        g->shape_bulk = e_bulk && e_bulk[0] != 0 && !(e_bulk[0] == 0x30 && e_bulk[1] == 0);
    }
#if UI_HAVE_CLEARTYPE_ABI
    // 形状前挂上"每字形是否可走 3x1"的位图（text 侧写），形状后摘掉（同上游 d3d12）。
    if (g->ct_frame) ui_text_set_ct_mask(g->text, g->ct_bits, MAX_GLYPHS);
#endif
    uint32_t caller_rn = run_count - ic_prefix;
    uint32_t base_g = shape_layer_glyphs(g, 
        g->text, caller_runs, caller_rn, text_bytes, text_len, false, base_max_band, base_r_mask,
        g->glyphs, 0u, g->clips, &cn, fb_cn, base_g_bands, &base_g_band_n, run_pol_buf(g)
    );
    uint32_t ov_g = shape_layer_glyphs(g, 
        g->text, caller_runs, caller_rn, text_bytes, text_len, true, ov_max_band, ov_r_mask,
        g->glyphs, base_g, g->clips, &cn, fb_cn, ov_g_bands, &ov_g_band_n, run_pol_buf(g)
    );
    UiGlyphBand base_ig_bands[UI_MAX_DRAW_BAND + 1u];
    UiGlyphBand ov_ig_bands[UI_MAX_DRAW_BAND + 1u];
    uint32_t base_ig_band_n = 0u, ov_ig_band_n = 0u;
    uint32_t base_ig = 0u, ov_ig = 0u;
    if (ic_prefix > 0u && runs) {
        base_ig = shape_layer_glyphs(g, 
            g->text, runs, ic_prefix, text_bytes, text_len, false, base_max_band, base_r_mask,
            g->glyphs, base_g + ov_g, g->clips, &cn, fb_cn, base_ig_bands, &base_ig_band_n, run_pol_buf(g)
        );
        ov_ig = shape_layer_glyphs(g, 
            g->text, runs, ic_prefix, text_bytes, text_len, true, ov_max_band, ov_r_mask,
            g->glyphs, base_g + ov_g + base_ig, g->clips, &cn, fb_cn, ov_ig_bands, &ov_ig_band_n, run_pol_buf(g)
        );
    }
    uint32_t gn = base_g + ov_g + base_ig + ov_ig;
#if UI_HAVE_CLEARTYPE_ABI
    if (g->ct_frame) ui_text_set_ct_mask(g->text, NULL, 0u);
    if (getenv("UI_D3D11_CT_TRACE")) {
        {
            uint32_t setb = 0u;
            for (uint32_t i = 0u; i < gn; i++) if (glyph_ct_get(g, i)) setb++;
            fprintf(stderr, "ui d3d11: ct glyphs=%u ct_set=%u ct_atlas_rgba=%p\n", gn, setb,
                    (void *)ui_text_atlas_rgba(g->text));
        }
    }
#endif
    uint32_t upload_cn = cn;
    if (cn < g->prev_clip_count) {
        memset(g->clips + cn, 0, (size_t)(g->prev_clip_count - cn) * sizeof(ClipRect));
        upload_cn = g->prev_clip_count;
    }
    g->prev_clip_count = cn;
    uint64_t t_shape = now_us();

    // 7. 目标与上传
    // 渲染目标永远是离屏 sRGB 画布：后缓冲只能建非 sRGB 视图（本机驱动限制，A4/A5 实测），
    // 直渲到后缓冲会丢掉硬件 sRGB 编码，画面整体偏暗（0.5 会存成 128 而非 188）。
    // 窗口态在 Present 前用 CopyResource 做同族位拷贝，数值不变。
    ID3D11DeviceContext *c = g->shared->ctx;
    if (!g->target_rtv) return 0uLL;
    ID3D11RenderTargetView *rtv = g->target_rtv;

    uint32_t dy0 = 0u, dy1 = 0u;
    bool atlas_dirty = ui_text_take_dirty(g->text, &dy0, &dy1);
    if (atlas_dirty && dy1 > dy0) upload_atlas_rows(g, dy0, dy1 - dy0);
#if UI_HAVE_CLEARTYPE_ABI
    // 伴随图集：先惰性建纹理，再按脏行区间上传一次（判据 C4：每帧 ≤1 次）
    if (g->ct_frame) {
        ensure_atlas_rgba(g);
        uint32_t ry0 = 0u, ry1 = 0u;
        if (ui_text_take_dirty_rgba(g->text, &ry0, &ry1) && ry1 > ry0) {
            upload_atlas_rgba_rows(g, ry0, ry1 - ry0);
        }
    }
#endif

    cb_begin_frame(g);
    cb_set_frame_uniforms(g, (float)g->width_pt, (float)g->height_pt, g->scale, (uint32_t)g->frame_ix++);
    uint64_t t_cb = now_us();

    float clear_rgba[4];
    uint64_t tp0_up = now_us();
    if (g->surf.kind == UI_WIN_SURFACE_DCOMP) {
        // 合成模式要透明底；位拷贝会把 alpha=0 原样带到后缓冲。
        clear_rgba[0] = 0.0f; clear_rgba[1] = 0.0f; clear_rgba[2] = 0.0f; clear_rgba[3] = 0.0f;
    } else {
        clear_rgba[0] = ui_win_srgb_to_lin(22u);
        clear_rgba[1] = ui_win_srgb_to_lin(22u);
        clear_rgba[2] = ui_win_srgb_to_lin(24u);
        clear_rgba[3] = 1.0f;
    }
    ID3D11DeviceContext_OMSetRenderTargets(c, 1u, &rtv, NULL);
    // 局部重绘时不能整屏 clear：清底由注入的矩形 quad 完成（ClearRenderTargetView 不吃 scissor）
    if (!g->partial) ID3D11DeviceContext_ClearRenderTargetView(c, rtv, clear_rgba);

    D3D11_VIEWPORT vp = { 0.0f, 0.0f, (float)g->px_w, (float)g->px_h, 0.0f, 1.0f };
    ID3D11DeviceContext_RSSetViewports(c, 1u, &vp);
    if (g->partial) {
        D3D11_RECT sr;
        sr.left = (LONG)g->scissor[0];
        sr.top = (LONG)g->scissor[1];
        sr.right = (LONG)g->scissor[2];
        sr.bottom = (LONG)g->scissor[3];
        ID3D11DeviceContext_RSSetScissorRects(c, 1u, &sr);
    }

    if (!upload_frame_data(g, qn, tn, gn, upload_cn, sn, in_n, strokes_sorted ? strokes : g->strokes)) {
        cb_end_frame(g);
        return 0uLL;
    }
    uint64_t tp1 = now_us();

    // ClearType 是否可走采样侧：本帧开关 + 伴随图集 + CT 着色器/混合态都在
#if UI_HAVE_CLEARTYPE_ABI
    bool ct_use = g->ct_frame && g->atlas_srv_rgba != NULL &&
                   g->shared->vs_glyph_ct && g->shared->ps_glyph_ct && g->shared->blend_ct;
    uint32_t ct_pad = g->ct_pad;
    if (getenv("UI_D3D11_CT_TRACE")) fprintf(stderr, "ui d3d11: ct-usebits frame=%d srv=%p vs=%p ps=%p blend=%p use=%d\n", g->ct_frame ? 1 : 0, (void *)g->atlas_srv_rgba, (void *)g->shared->vs_glyph_ct, (void *)g->shared->ps_glyph_ct, (void *)g->shared->blend_ct, ct_use ? 1 : 0);
#else
    bool ct_use = false;
    uint32_t ct_pad = 0u;
#endif
    bind_common(g);
    draw_layer(
        g, base_max_band, base_mask,
        0u, base_q, 0u, base_t, 0u, base_i, strokes_sorted ? strokes : g->strokes, 0u, base_s,
        base_g + ov_g, base_ig, base_ig_bands, base_ig_band_n,
        0u, base_g, base_g_bands, base_g_band_n, cn, ct_use, ct_pad
    );
    draw_layer(
        g, ov_max_band, ov_mask,
        base_q, ov_q, base_t, ov_t, base_i, ov_i, strokes_sorted ? strokes : g->strokes, base_s, ov_s,
        base_g + ov_g + base_ig, ov_ig, ov_ig_bands, ov_ig_band_n,
        base_g, ov_g, ov_g_bands, ov_g_band_n, cn, ct_use, ct_pad
    );

    if (g->stat_every && (++g->stat_frames % (uint64_t)g->stat_every) == 0u) atlas_stat_print(g);

    cb_end_frame(g);

    {
        static int prof = -1;
        if (prof < 0) prof = getenv("BLOOD_UI_PROF") ? 1 : 0;
        if (prof) {
            uint64_t tp2 = now_us();
            fprintf(stderr, "[prof] dev=%.2f shape=%.2f cb=%.2f clear=%.2f upload=%.2f draw=%.2f total=%.2f\n",
                    (double)(t_dev - t0) / 1000.0,
                    (double)(t_shape - t_dev) / 1000.0,
                    (double)(t_cb - t_shape) / 1000.0,
                    (double)(tp0_up - t_cb) / 1000.0,
                    (double)(tp1 - tp0_up) / 1000.0,
                    (double)(tp2 - tp1) / 1000.0,
                    (double)(tp2 - t0) / 1000.0);
        }
    }

    // 只要持有后缓冲就先位拷贝：DCOMP 模式下 use_offscreen 为真（由 shell present），
    // 若把拷贝也关在里面，合成器会看到空后缓冲。
    // 后缓冲按需取、用完即放：本机只给 1 个后缓冲（见 create_swapchain 的 A8 实测注释），
    // 预取并长期持有会在 GetBuffer(1) 处失败。
    if (g->swapchain && g->target_tex) {
        UINT bb = IDXGISwapChain3_GetCurrentBackBufferIndex(g->swapchain);
        ID3D11Texture2D *cur = NULL;
        if (SUCCEEDED(IDXGISwapChain3_GetBuffer(g->swapchain, bb, &IID_ID3D11Texture2D, (void **)&cur)) && cur) {
            ID3D11DeviceContext_CopyResource(c, (ID3D11Resource *)cur, (ID3D11Resource *)g->target_tex);
            COM_RELEASE(cur);
        }
    }
    // 一次性 dump：放在 CopyResource 之后、Present 之前，读的是已经画完的 target_tex。
    // UI_D3D11_DUMP_BMP=<绝对路径> 触发，只写第一帧。
    if (!g_dumped_bmp) {
        const char *dump = getenv("UI_D3D11_DUMP_BMP");
        if (dump && *dump) { g_dumped_bmp = 1; d3d11_dump_bmp_once(g, dump); }
    }
    if (!use_offscreen && g->swapchain) {
        HRESULT phr = IDXGISwapChain3_Present(g->swapchain, 1u, 0u);
        if (phr == DXGI_ERROR_DEVICE_REMOVED || phr == DXGI_ERROR_DEVICE_RESET) {
            g->frame_latency_ready = false;
            g->device_lost = true;
            note_recover_failed(g);
            return 0uLL;
        }
        if (phr == (HRESULT)DXGI_STATUS_OCCLUDED) {
            // 被遮挡不是错误：记下来，恢复可见时强制整帧（后缓冲内容可能已旧）
            g->occluded = true;
            g->need_full = true;
        } else {
            g->occluded = false;
        }
        if (SUCCEEDED(phr)) g->frame_latency_ready = false;
    } else {
        // headless 不在这里 Flush：ui_gpu_read_pixels 会自己 Flush 再 CopyResource，
        // 每帧 Flush 会在没有 DWM 的会话里造成明显的提交等待。
    }

    // F1：这一帧的命令都提交完了，给一个 event query 当"fence token"。
    // 必须在 Present/CopyResource 之后 arm，否则 token 覆盖不到呈现本身。
    fence_arm(g);

    if (g->recover_backoff_us != 0uLL) {
        g->healthy_presents++;
        if (g->healthy_presents >= RECOVER_HEALTHY_PRESENTS) {
            g->recover_backoff_us = 0uLL;
            g->next_recover_us = 0uLL;
            g->healthy_presents = 0u;
        }
    }

    // M1：这一帧真的画完了 → 把入参存成"上一帧快照"，下一帧才有资格跳过
    if (g->skip_static || g->dirty_on) frame_inputs_store(g, &fin);
    g->need_full = false;   // 这一帧真画完了，整帧要求已满足

    uint64_t t1 = now_us();
    return t1 >= t0 ? (t1 - t0) : 0uLL;
}

// -----------------------------------------------------------------------------
// 其余接口
// -----------------------------------------------------------------------------
bool ui_gpu_register_face(UiGpu *g, uint32_t face, const uint8_t *spec, uint64_t spec_len, uint32_t weight) {
    if (!g) return false;
    bool ok = ui_text_register_face(g->text, face, spec, spec_len, weight);
    // 字体内容变了但 TextRun 里的 face id 不变 → 同一份入参会烤出不同字形，必须作废快照
    if (ok) content_touch(g);
    return ok;
}

UiText *ui_gpu_text(UiGpu *g) { return g ? g->text : NULL; }
void   *ui_gpu_swapchain(UiGpu *g) { return g ? (void *)g->swapchain : NULL; }
uint64_t ui_gpu_swapchain_gen(const UiGpu *g) { return g ? g->swapchain_gen : 0uLL; }

void *ui_gpu_frame_latency_handle(const UiGpu *g) {
    return (g && g->frame_latency_ready) ? (void *)g->frame_latency_handle : NULL;
}

void ui_gpu_note_frame_latency_ready(UiGpu *g) {
    if (!g) return;
    g->frame_latency_ready = g->swapchain_waitable && g->frame_latency_handle != NULL;
}

// F1：D3D11 fence 查询（fence_arm 见 ui_gpu_render 上方）。0 = 已完成，token = 还在飞。
uint64_t ui_gpu_pending_fence(UiGpu *g, uint64_t token) {
    if (!g || !g->shared || !g->shared->ctx || g->device_lost) return 0uLL;
    uint64_t want = token ? token : g->fence_seq;
    if (want == 0uLL) return 0uLL;
    if (want > g->fence_seq) return want;   // 未来 token：无从判断，按上游语义保守报在飞
    uint32_t slot = (uint32_t)(want & (uint64_t)(FENCE_SLOTS - 1u));
    if (g->fence_q_tok[slot] != want) return 0uLL;   // 槽位已被更新的提交覆盖 -> 这次早已完成
    ID3D11Query *q = g->fence_q[slot];
    if (!q) return 0uLL;
    BOOL done = FALSE;
    HRESULT hr = ID3D11DeviceContext_GetData(g->shared->ctx, (ID3D11Asynchronous *)q,
                                            &done, sizeof(done), D3D11_ASYNC_GETDATA_DONOTFLUSH);
    if (hr == S_OK && done) return 0uLL;
    if (hr == (HRESULT)DXGI_ERROR_DEVICE_REMOVED || hr == (HRESULT)DXGI_ERROR_DEVICE_RESET) {
        return 0uLL;   // 设备没了，别再让调用方等一个永远不会完成的提交
    }
    g->fence_pending_hits++;
    return want;
}

void ui_gpu_set_icon_run_prefix(UiGpu *g, uint32_t count) {
    if (g) g->icon_run_prefix = count;
}
