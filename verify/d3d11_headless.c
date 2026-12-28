// A2 / headless minimal loop: prove device + buffer + draw + readback works.
// Draws one solid quad with the REAL upstream quad_vs/quad_fs (SM 5.0) into an
// offscreen R8G8B8A8_UNORM target, copies to staging, reads back the pixels and
// verifies geometry AND colour numerically.
//
// Expected result is computed independently in C, not taken from the shader.

#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FLAG_STRICTNESS 0x00000800u
#define FLAG_OPT3       0x00008000u

typedef HRESULT (WINAPI *PFN_D3DCompile)(
    const void *pSrcData, SIZE_T SrcDataSize, const char *pSourceName,
    const D3D_SHADER_MACRO *pDefines, void *pInclude,
    const char *pEntrypoint, const char *pTarget,
    UINT Flags1, UINT Flags2,
    ID3DBlob **ppCode, ID3DBlob **ppErrorMsgs);

/* ---- must match shaders.hlsl byte for byte ---- */
typedef struct {
    float rect[4];
    float clip[4];
    UINT  kind;
    UINT  flags;
    UINT  radii[2];
    UINT  border[2];
    UINT  fill[2];
    UINT  second_ink[2];
    UINT  shadow[2];
} QuadInst;

typedef struct { float viewport[2]; float scale; UINT frame_ix; } FrameCB;
typedef struct { UINT base_instance, clip_count, image_flags, draw_pad; } DrawCB;

/* f16 bit patterns we need */
#define F16_0   0x0000u
#define F16_1   0x3C00u

#define TEX_W 256
#define TEX_H 256

static char *read_all(const char *path, size_t *out_len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    if (n <= 0) { fclose(f); return NULL; }
    char *b = (char *)malloc((size_t)n + 1);
    if (!b) { fclose(f); return NULL; }
    size_t got = fread(b, 1, (size_t)n, f); fclose(f);
    b[got] = 0; *out_len = got; return b;
}

#define CK(expr, label) do { HRESULT _hr = (expr); \
    if (FAILED(_hr)) { printf("  [FAIL] %s hr=0x%08lX\n", label, (unsigned long)_hr); goto done; } \
    else printf("  [ ok ] %s\n", label); } while (0)

int main(int argc, char **argv)
{
    const char *hlsl = (argc > 1) ? argv[1] : "..\\ref\\shaders.hlsl";
    int rc = 1;
    size_t src_len = 0;
    char *src = read_all(hlsl, &src_len);
    if (!src) { printf("cannot read %s\n", hlsl); return 2; }
    printf("source: %s (%zu bytes)\n\n", hlsl, src_len);

    HMODULE dc = LoadLibraryA("d3dcompiler_47.dll");
    PFN_D3DCompile D3DCompile = dc ? (PFN_D3DCompile)(void *)GetProcAddress(dc, "D3DCompile") : NULL;
    if (!D3DCompile) { printf("no D3DCompile\n"); return 2; }

    ID3D11Device *dev = NULL;
    ID3D11DeviceContext *ctx = NULL;
    D3D_FEATURE_LEVEL fl = (D3D_FEATURE_LEVEL)0;
    ID3DBlob *vsb = NULL, *psb = NULL, *err = NULL;
    ID3D11VertexShader *vs = NULL;
    ID3D11PixelShader  *ps = NULL;
    ID3D11Texture2D    *tex = NULL, *stage = NULL;
    ID3D11RenderTargetView *rtv = NULL;
    ID3D11Buffer *cb_frame = NULL, *cb_draw = NULL, *sb_quads = NULL;
    ID3D11ShaderResourceView *srv_quads = NULL;
    ID3D11SamplerState *samp = NULL;
    ID3D11RasterizerState *rs = NULL;

    D3D_FEATURE_LEVEL want[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };

    printf("1. device\n");
    CK(D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, want, 3,
                         D3D11_SDK_VERSION, &dev, &fl, &ctx), "D3D11CreateDevice");
    printf("       feature level %04X\n", (unsigned)fl);

    printf("\n2. shaders (SM 5.0)\n");
    CK(D3DCompile(src, src_len, hlsl, NULL, NULL, "quad_vs", "vs_5_0",
                  FLAG_STRICTNESS | FLAG_OPT3, 0, &vsb, &err), "D3DCompile quad_vs");
    CK(D3DCompile(src, src_len, hlsl, NULL, NULL, "quad_fs", "ps_5_0",
                  FLAG_STRICTNESS | FLAG_OPT3, 0, &psb, &err), "D3DCompile quad_fs");
    CK(dev->lpVtbl->CreateVertexShader(dev, vsb->lpVtbl->GetBufferPointer(vsb),
        vsb->lpVtbl->GetBufferSize(vsb), NULL, &vs), "CreateVertexShader");
    CK(dev->lpVtbl->CreatePixelShader(dev, psb->lpVtbl->GetBufferPointer(psb),
        psb->lpVtbl->GetBufferSize(psb), NULL, &ps), "CreatePixelShader");

    printf("\n3. target %dx%d R8G8B8A8_UNORM + staging\n", TEX_W, TEX_H);
    {
        D3D11_TEXTURE2D_DESC d;
        memset(&d, 0, sizeof(d));
        d.Width = TEX_W; d.Height = TEX_H; d.MipLevels = 1; d.ArraySize = 1;
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_RENDER_TARGET;
        CK(dev->lpVtbl->CreateTexture2D(dev, &d, NULL, &tex), "CreateTexture2D target");
        d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        CK(dev->lpVtbl->CreateTexture2D(dev, &d, NULL, &stage), "CreateTexture2D staging");
        CK(dev->lpVtbl->CreateRenderTargetView(dev, (ID3D11Resource *)tex, NULL, &rtv),
           "CreateRenderTargetView");
    }

    printf("\n4. constants + QuadInst buffer\n");
    {
        FrameCB f; f.viewport[0] = (float)TEX_W; f.viewport[1] = (float)TEX_H; f.scale = 1.0f; f.frame_ix = 0;
        DrawCB  g; g.base_instance = 0; g.clip_count = 0; g.image_flags = 0; g.draw_pad = 0;

        D3D11_BUFFER_DESC bd; D3D11_SUBRESOURCE_DATA sd;
        memset(&bd, 0, sizeof(bd)); memset(&sd, 0, sizeof(sd));
        bd.ByteWidth = 16; bd.Usage = D3D11_USAGE_IMMUTABLE; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        sd.pSysMem = &f;
        CK(dev->lpVtbl->CreateBuffer(dev, &bd, &sd, &cb_frame), "CreateBuffer FrameCB (b0)");
        sd.pSysMem = &g;
        CK(dev->lpVtbl->CreateBuffer(dev, &bd, &sd, &cb_draw), "CreateBuffer DrawCB (b1)");

        /* one opaque red square at (64,64) size 128x128, no radius/clip/border/shadow */
        QuadInst q; memset(&q, 0, sizeof(q));
        q.rect[0] = 64.0f; q.rect[1] = 64.0f; q.rect[2] = 128.0f; q.rect[3] = 128.0f;
        q.kind = 0; q.flags = 0;
        /* fill lanes: v.x low16 = r, v.x high16 = g, v.y low16 = b, v.y high16 = a */
        q.fill[0] = (F16_0 << 16) | F16_1;   /* r=1.0 g=0.0 */
        q.fill[1] = (F16_1 << 16) | F16_0;   /* b=0.0 a=1.0 */

        memset(&bd, 0, sizeof(bd));
        bd.ByteWidth = sizeof(QuadInst); bd.Usage = D3D11_USAGE_IMMUTABLE;
        bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        bd.StructureByteStride = sizeof(QuadInst);
        memset(&sd, 0, sizeof(sd)); sd.pSysMem = &q;
        CK(dev->lpVtbl->CreateBuffer(dev, &bd, &sd, &sb_quads), "CreateBuffer QuadInst (t0)");
        printf("       sizeof(QuadInst)=%zu (expect 80)\n", sizeof(QuadInst));
        CK(dev->lpVtbl->CreateShaderResourceView(dev, (ID3D11Resource *)sb_quads, NULL, &srv_quads),
           "CreateShaderResourceView quads");
    }

    printf("\n5. states\n");
    {
        D3D11_SAMPLER_DESC sdsc; memset(&sdsc, 0, sizeof(sdsc));
        sdsc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sdsc.AddressU = sdsc.AddressV = sdsc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sdsc.MaxLOD = D3D11_FLOAT32_MAX;
        CK(dev->lpVtbl->CreateSamplerState(dev, &sdsc, &samp), "CreateSamplerState");

        D3D11_RASTERIZER_DESC rd; memset(&rd, 0, sizeof(rd));
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;      /* remove winding as a failure variable */
        rd.DepthClipEnable = TRUE;
        CK(dev->lpVtbl->CreateRasterizerState(dev, &rd, &rs), "CreateRasterizerState (cull none)");
    }

    printf("\n6. draw\n");
    {
        float clear[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        D3D11_VIEWPORT vp; vp.TopLeftX = 0; vp.TopLeftY = 0;
        vp.Width = (float)TEX_W; vp.Height = (float)TEX_H; vp.MinDepth = 0.0f; vp.MaxDepth = 1.0f;

        ctx->lpVtbl->ClearRenderTargetView(ctx, rtv, clear);
        ctx->lpVtbl->OMSetRenderTargets(ctx, 1, &rtv, NULL);
        ctx->lpVtbl->RSSetViewports(ctx, 1, &vp);
        ctx->lpVtbl->RSSetState(ctx, rs);
        ctx->lpVtbl->IASetInputLayout(ctx, NULL);
        ctx->lpVtbl->IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        ctx->lpVtbl->VSSetShader(ctx, vs, NULL, 0);
        ctx->lpVtbl->PSSetShader(ctx, ps, NULL, 0);
        ctx->lpVtbl->VSSetConstantBuffers(ctx, 0, 1, &cb_frame);
        ctx->lpVtbl->PSSetConstantBuffers(ctx, 0, 1, &cb_frame);
        ctx->lpVtbl->VSSetConstantBuffers(ctx, 1, 1, &cb_draw);
        ctx->lpVtbl->PSSetConstantBuffers(ctx, 1, 1, &cb_draw);
        ctx->lpVtbl->VSSetShaderResources(ctx, 0, 1, &srv_quads);
        ctx->lpVtbl->PSSetShaderResources(ctx, 0, 1, &srv_quads);
        ctx->lpVtbl->VSSetSamplers(ctx, 0, 1, &samp);
        ctx->lpVtbl->PSSetSamplers(ctx, 0, 1, &samp);

        ctx->lpVtbl->DrawInstanced(ctx, 6, 1, 0, 0);
        printf("  [ ok ] DrawInstanced(6 verts, 1 inst)\n");
        ctx->lpVtbl->CopyResource(ctx, (ID3D11Resource *)stage, (ID3D11Resource *)tex);
    }

    printf("\n7. readback + verify\n");
    {
        D3D11_MAPPED_SUBRESOURCE m;
        CK(ctx->lpVtbl->Map(ctx, (ID3D11Resource *)stage, 0, D3D11_MAP_READ, 0, &m), "Map staging");

        const unsigned char *p = (const unsigned char *)m.pData;
        /* shader draws rect (64,64)+(128,128); pixel centres decide inclusion */
        int x0 = 64, y0 = 64, x1 = 191, y1 = 191;   /* inclusive, expected red */
        long inside = 0, inside_red = 0, outside = 0, outside_black = 0, other = 0;

        for (int y = 0; y < TEX_H; y++) {
            const unsigned int *row = (const unsigned int *)(p + (size_t)y * m.RowPitch);
            for (int x = 0; x < TEX_W; x++) {
                unsigned int px = row[x];
                unsigned char r = (unsigned char)(px & 0xFF);
                unsigned char g = (unsigned char)((px >> 8) & 0xFF);
                unsigned char b = (unsigned char)((px >> 16) & 0xFF);
                unsigned char a = (unsigned char)((px >> 24) & 0xFF);
                int is_in = (x >= x0 && x <= x1 && y >= y0 && y <= y1);
                int is_red   = (r == 255 && g == 0 && b == 0 && a == 255);
                int is_black = (r == 0 && g == 0 && b == 0 && a == 255);
                if (is_in) { inside++; if (is_red) inside_red++; }
                else       { outside++; if (is_black) outside_black++; }
                if (is_in ? !is_red : !is_black) {
                    if (other < 6)
                        printf("       unexpected (%3d,%3d) = %3u,%3u,%3u,%3u\n", x, y, r, g, b, a);
                    other++;
                }
            }
        }
        unsigned int c = ((const unsigned int *)(p + (size_t)128 * m.RowPitch))[128];
        printf("       centre (128,128) = %u,%u,%u,%u\n",
               c & 0xFF, (c >> 8) & 0xFF, (c >> 16) & 0xFF, (c >> 24) & 0xFF);
        printf("       corner (4,4)     = %u,%u,%u,%u\n",
               ((const unsigned int *)(p + 4 * m.RowPitch))[4] & 0xFF,
               (((const unsigned int *)(p + 4 * m.RowPitch))[4] >> 8) & 0xFF,
               (((const unsigned int *)(p + 4 * m.RowPitch))[4] >> 16) & 0xFF,
               (((const unsigned int *)(p + 4 * m.RowPitch))[4] >> 24) & 0xFF);
        printf("       expected inside = %d px, got red = %ld\n", (x1 - x0 + 1) * (y1 - y0 + 1), inside_red);
        printf("       outside = %ld px, got black = %ld\n", outside, outside_black);
        printf("       unexpected px = %ld\n", other);

        int ok = (other == 0) && (inside_red == (long)(x1 - x0 + 1) * (y1 - y0 + 1));
        printf("\n  %s\n", ok ? "PASS: geometry and colour match exactly"
                             : "FAIL: pixel mismatch");
        ctx->lpVtbl->Unmap(ctx, (ID3D11Resource *)stage, 0);
        if (ok) rc = 0;
    }

done:
    if (err) err->lpVtbl->Release(err);
    if (rs) rs->lpVtbl->Release(rs);
    if (samp) samp->lpVtbl->Release(samp);
    if (srv_quads) srv_quads->lpVtbl->Release(srv_quads);
    if (sb_quads) sb_quads->lpVtbl->Release(sb_quads);
    if (cb_draw) cb_draw->lpVtbl->Release(cb_draw);
    if (cb_frame) cb_frame->lpVtbl->Release(cb_frame);
    if (rtv) rtv->lpVtbl->Release(rtv);
    if (stage) stage->lpVtbl->Release(stage);
    if (tex) tex->lpVtbl->Release(tex);
    if (ps) ps->lpVtbl->Release(ps);
    if (vs) vs->lpVtbl->Release(vs);
    if (psb) psb->lpVtbl->Release(psb);
    if (vsb) vsb->lpVtbl->Release(vsb);
    if (ctx) ctx->lpVtbl->Release(ctx);
    if (dev) dev->lpVtbl->Release(dev);
    free(src);
    return rc;
}
