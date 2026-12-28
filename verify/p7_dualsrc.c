// verify/p7_dualsrc.c -- gate probe for the ClearType work (docs/27 C1 prerequisite).
//
// Question: does this machine's D3D11 hardware path (HD 7480D, FL 11_0) support the
// dual-source blend that upstream's ClearType glyph pipeline depends on?
//
// Upstream (ref/shaders.hlsl, "ClearType 3x1 dual-source glyph pipeline") pairs its PS with
//   SrcBlend = ONE, DestBlend = INV_SRC1_COLOR, SrcBlendAlpha = ZERO, DestBlendAlpha = ONE
// i.e. the destination is attenuated by the coverage carried in SV_Target1. So the test must
// use exactly that config, not an arbitrary SRC1_* combination.
//
// PS (fixed for every pass): t0 = (0,0,0,0) premultiplied black ink, t1 = (0.5,0.5,0.5,1) mask.
// Passes on an 8x8 R8G8B8A8_UNORM offscreen RT, all after clearing to GREEN (0,1,0,1):
//   A clear only                    -> green            (clear + readback path)
//   B draw, blending off            -> black, a=0       (draw + t0 reaches the RT)
//   C draw, upstream ClearType blend-> half green ~128  (t1 read by the blender)  <-- the gate
//   D draw, SRC1_COLOR as src, ZERO -> grey ~128        (secondary: t1 as source factor)
//
// Readback is R8G8B8A8_UNORM, memory order R,G,B,A; channels are named explicitly on print so a
// misread cannot masquerade as a result.
//
// Build: zig cc -O2 -o build\p7_dualsrc.exe verify\p7_dualsrc.c -ld3d11 -ldxgi
//        (d3dcompiler_47.dll is loaded at runtime: zig's mingw ships no import lib for it,
//         same trick as tools/gen_shaders.c)
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <string.h>

static const char *kVS =
    "struct VSOut { float4 pos : SV_Position; };\n"
    "VSOut main(uint id : SV_VertexID) {\n"
    "  float2 p[3] = { float2(-1,-1), float2(-1,3), float2(3,-1) };\n"
    "  VSOut o; o.pos = float4(p[id], 0.0, 1.0); return o;\n"
    "}\n";

static const char *kPS =
    "struct PSOut { float4 t0 : SV_Target0; float4 t1 : SV_Target1; };\n"
    "PSOut main() {\n"
    "  PSOut o;\n"
    "  o.t0 = float4(0.0, 0.0, 0.0, 0.0);\n"      // premultiplied black ink
    "  o.t1 = float4(0.5, 0.5, 0.5, 1.0);\n"      // 50% coverage mask
    "  return o;\n"
    "}\n";

typedef HRESULT (WINAPI *PFN_D3DCompile)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *,
                                        ID3DInclude *, LPCSTR, LPCSTR, UINT, UINT,
                                        ID3DBlob **, ID3DBlob **);
static PFN_D3DCompile g_compile;

#define CHK(hr, what) do { HRESULT _h = (hr); if (FAILED(_h)) { \
    printf("FAIL %s hr=0x%08lX\n", what, (unsigned long)_h); return 2; } } while (0)

typedef struct { unsigned r, g, b, a; unsigned nonuniform, total; } Readback;

static Readback read_pass(ID3D11DeviceContext *ctx, ID3D11Texture2D *rt,
                          ID3D11RenderTargetView *rtv, ID3D11Texture2D *stg,
                          ID3D11VertexShader *vs, ID3D11PixelShader *ps,
                          ID3D11BlendState *bs) {
    Readback rb;
    memset(&rb, 0, sizeof(rb));
    FLOAT green[4] = { 0.0f, 1.0f, 0.0f, 1.0f };
    ctx->lpVtbl->ClearRenderTargetView(ctx, rtv, green);
    if (bs == (ID3D11BlendState *)1) { // sentinel: draw with blending OFF
        bs = NULL;
    } else if (bs == NULL) {          // no draw at all
        goto read;
    }
    {
        ID3D11RenderTargetView *rtvs[1] = { rtv };
        ctx->lpVtbl->OMSetRenderTargets(ctx, 1, rtvs, NULL); // RT1 intentionally unbound
        ctx->lpVtbl->OMSetBlendState(ctx, bs, NULL, 0xFFFFFFFF);
        D3D11_VIEWPORT vp = { 0.0f, 0.0f, 8.0f, 8.0f, 0.0f, 1.0f };
        ctx->lpVtbl->RSSetViewports(ctx, 1, &vp);
        ctx->lpVtbl->IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->lpVtbl->VSSetShader(ctx, vs, NULL, 0);
        ctx->lpVtbl->PSSetShader(ctx, ps, NULL, 0);
        ctx->lpVtbl->Draw(ctx, 3, 0);
    }
read:
    ctx->lpVtbl->CopyResource(ctx, (ID3D11Resource *)stg, (ID3D11Resource *)rt);
    D3D11_MAPPED_SUBRESOURCE m;
    memset(&m, 0, sizeof(m));
    if (FAILED(ctx->lpVtbl->Map(ctx, (ID3D11Resource *)stg, 0, D3D11_MAP_READ, 0, &m))) {
        printf("FAIL Map(staging)\n");
        return rb;
    }
    const unsigned char *p0 = (const unsigned char *)m.pData;
    rb.r = p0[0]; rb.g = p0[1]; rb.b = p0[2]; rb.a = p0[3];
    for (unsigned y = 0; y < 8; y++) {
        const unsigned char *row = (const unsigned char *)m.pData + (size_t)y * m.RowPitch;
        for (unsigned x = 0; x < 8; x++) {
            const unsigned char *p = row + (size_t)x * 4;
            rb.total++;
            if (!(p[0] == rb.r && p[1] == rb.g && p[2] == rb.b && p[3] == rb.a)) rb.nonuniform++;
        }
    }
    ctx->lpVtbl->Unmap(ctx, (ID3D11Resource *)stg, 0);
    return rb;
}

static ID3D11BlendState *make_blend(ID3D11Device *dev, D3D11_BLEND src, D3D11_BLEND dst,
                                   D3D11_BLEND srcA, D3D11_BLEND dstA) {
    D3D11_BLEND_DESC bd;
    memset(&bd, 0, sizeof(bd));
    bd.RenderTarget[0].BlendEnable = TRUE;
    bd.RenderTarget[0].SrcBlend = src;
    bd.RenderTarget[0].DestBlend = dst;
    bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].SrcBlendAlpha = srcA;
    bd.RenderTarget[0].DestBlendAlpha = dstA;
    bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    ID3D11BlendState *bs = NULL;
    if (FAILED(dev->lpVtbl->CreateBlendState(dev, &bd, &bs))) return NULL;
    return bs;
}

static void show(const char *label, Readback r) {
    printf("%-26s -> R=%3u G=%3u B=%3u A=%3u  nonuniform=%u/%u\n",
           label, r.r, r.g, r.b, r.a, r.nonuniform, r.total);
}

static int close_to(unsigned v, unsigned want, unsigned tol) {
    return (v + tol >= want) && (v <= want + tol);
}

int main(void) {
    ID3D11Device *dev = NULL;
    ID3D11DeviceContext *ctx = NULL;
    D3D_FEATURE_LEVEL fl = 0;
    HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT, NULL, 0,
                                   D3D11_SDK_VERSION, &dev, &fl, &ctx);
    CHK(hr, "D3D11CreateDevice");
    printf("device fl=0x%X\n", (unsigned)fl);

    HMODULE dcc = LoadLibraryA("d3dcompiler_47.dll");
    if (!dcc) { printf("FAIL LoadLibrary(d3dcompiler_47.dll) err=%lu\n", (unsigned long)GetLastError()); return 2; }
    g_compile = (PFN_D3DCompile)(void *)GetProcAddress(dcc, "D3DCompile");
    if (!g_compile) { printf("FAIL GetProcAddress(D3DCompile)\n"); return 2; }

    D3D11_TEXTURE2D_DESC td;
    memset(&td, 0, sizeof(td));
    td.Width = 8; td.Height = 8; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D *rt = NULL;
    CHK(dev->lpVtbl->CreateTexture2D(dev, &td, NULL, &rt), "CreateTexture2D(rt)");
    ID3D11RenderTargetView *rtv = NULL;
    CHK(dev->lpVtbl->CreateRenderTargetView(dev, (ID3D11Resource *)rt, NULL, &rtv),
        "CreateRenderTargetView");

    ID3DBlob *vsb = NULL, *psb = NULL, *err = NULL;
    hr = g_compile(kVS, strlen(kVS), "p7_vs", NULL, NULL, "main", "vs_5_0", 0, 0, &vsb, &err);
    if (FAILED(hr)) { printf("FAIL D3DCompile(vs) hr=0x%08lX\n", (unsigned long)hr); return 2; }
    err = NULL;
    hr = g_compile(kPS, strlen(kPS), "p7_ps", NULL, NULL, "main", "ps_5_0", 0, 0, &psb, &err);
    if (FAILED(hr)) {
        printf("FAIL D3DCompile(ps) hr=0x%08lX %s\n", (unsigned long)hr,
               err ? (const char *)err->lpVtbl->GetBufferPointer(err) : "");
        return 2;
    }
    printf("compiled: vs_5_0 %u B, ps_5_0 %u B\n",
           (unsigned)vsb->lpVtbl->GetBufferSize(vsb), (unsigned)psb->lpVtbl->GetBufferSize(psb));

    ID3D11VertexShader *vs = NULL;
    ID3D11PixelShader *ps = NULL;
    CHK(dev->lpVtbl->CreateVertexShader(dev, vsb->lpVtbl->GetBufferPointer(vsb),
                                        vsb->lpVtbl->GetBufferSize(vsb), NULL, &vs), "CreateVertexShader");
    CHK(dev->lpVtbl->CreatePixelShader(dev, psb->lpVtbl->GetBufferPointer(psb),
                                       psb->lpVtbl->GetBufferSize(psb), NULL, &ps), "CreatePixelShader");

    // Upstream ClearType config, verbatim.
    ID3D11BlendState *ct = make_blend(dev, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC1_COLOR,
                                      D3D11_BLEND_ZERO, D3D11_BLEND_ONE);
    ID3D11BlendState *src1 = make_blend(dev, D3D11_BLEND_SRC1_COLOR, D3D11_BLEND_ZERO,
                                        D3D11_BLEND_ONE, D3D11_BLEND_ZERO);
    if (!ct || !src1) { printf("FAIL CreateBlendState\n"); return 2; }

    D3D11_TEXTURE2D_DESC sd = td;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *stg = NULL;
    CHK(dev->lpVtbl->CreateTexture2D(dev, &sd, NULL, &stg), "CreateTexture2D(staging)");

    Readback a = read_pass(ctx, rt, rtv, stg, vs, ps, NULL);                              // no draw
    Readback b = read_pass(ctx, rt, rtv, stg, vs, ps, (ID3D11BlendState *)1);             // blend off
    Readback c = read_pass(ctx, rt, rtv, stg, vs, ps, ct);                                // upstream
    Readback d = read_pass(ctx, rt, rtv, stg, vs, ps, src1);                              // src1 as src

    show("A clear only", a);
    show("B draw, blending off", b);
    show("C draw, upstream CT blend", c);
    show("D draw, SRC1_COLOR as src", d);

    int okA = close_to(a.r, 0, 2) && close_to(a.g, 255, 2) && close_to(a.b, 0, 2);
    int okB = close_to(b.r, 0, 2) && close_to(b.g, 0, 2) && close_to(b.b, 0, 2) && close_to(b.a, 0, 2);
    int okC = close_to(c.r, 0, 2) && close_to(c.g, 128, 3) && close_to(c.b, 0, 2);   // green halved by t1
    int okD = close_to(d.r, 128, 3) && close_to(d.g, 128, 3) && close_to(d.b, 128, 3); // t1 used as source
    printf("A=%s B=%s C=%s D=%s\n", okA ? "green-ok" : "green-BAD", okB ? "black-ok" : "black-BAD",
           okC ? "dst-attenuated-ok" : "dst-NOT-attenuated",
           okD ? "t1-as-src-ok" : "t1-as-src-BAD");
    printf("DUALSRC=%s\n", (okA && okB && okC) ? "OK" : "NO");

    stg->lpVtbl->Release(stg);
    src1->lpVtbl->Release(src1);
    ct->lpVtbl->Release(ct);
    ps->lpVtbl->Release(ps);
    vs->lpVtbl->Release(vs);
    psb->lpVtbl->Release(psb);
    vsb->lpVtbl->Release(vsb);
    rtv->lpVtbl->Release(rtv);
    rt->lpVtbl->Release(rt);
    ctx->lpVtbl->Release(ctx);
    dev->lpVtbl->Release(dev);
    return 0;
}
