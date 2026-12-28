// A3 / throughput: same pipeline as d3d11_headless but at the real panel size
// (1366x768) with a realistic quad count, timed on the GPU with timestamp queries.
//
// Answers the only remaining question: is this fast enough on A4-5300 + HD 7480D?
// Build: zig cc -O2 -o bench.exe bench.c -ld3d11 -ldxgi

#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define FLAG_STRICTNESS 0x00000800u
#define FLAG_OPT3       0x00008000u

typedef HRESULT (WINAPI *PFN_D3DCompile)(
    const void *pSrcData, SIZE_T SrcDataSize, const char *pSourceName,
    const D3D_SHADER_MACRO *pDefines, void *pInclude,
    const char *pEntrypoint, const char *pTarget,
    UINT Flags1, UINT Flags2,
    ID3DBlob **ppCode, ID3DBlob **ppErrorMsgs);

typedef struct {
    float rect[4]; float clip[4];
    UINT kind, flags;
    UINT radii[2], border[2], fill[2], second_ink[2], shadow[2];
} QuadInst;

typedef struct { float viewport[2]; float scale; UINT frame_ix; } FrameCB;
typedef struct { UINT base_instance, clip_count, image_flags, draw_pad; } DrawCB;

#define F16_0 0x0000u
#define F16_H(x) ((UINT)(x))
#define W 1366
#define H 768
#define NQ 1200
#define FRAMES 240

static char *read_all(const char *p, size_t *n)
{
    FILE *f = fopen(p, "rb"); if (!f) return NULL;
    fseek(f, 0, SEEK_END); long s = ftell(f); fseek(f, 0, SEEK_SET);
    if (s <= 0) { fclose(f); return NULL; }
    char *b = malloc((size_t)s + 1);
    size_t g = fread(b, 1, (size_t)s, f); fclose(f); b[g] = 0; *n = g; return b;
}

/* f16 for a 0..255 byte value: exact enough, and round-trips to the same byte */
static UINT f16_from_u8(unsigned v)
{
    float f = (float)v / 255.0f;
    /* convert float -> half by hand (values are all in [0,1], normal or zero) */
    if (f == 0.0f) return 0;
    int e; float m = frexpf(f, &e);      /* f = m * 2^e, m in [0.5,1) */
    int exp = e - 1 + 15;
    unsigned mant = (unsigned)((m * 2.0f - 1.0f) * 1024.0f + 0.5f);
    if (mant >= 1024) { mant = 0; exp++; }
    return ((unsigned)(exp & 0x1F) << 10) | (mant & 0x3FF);
}

int main(int argc, char **argv)
{
    const char *hlsl = (argc > 1) ? argv[1] : "..\\ref\\shaders.hlsl";
    size_t src_len = 0;
    char *src = read_all(hlsl, &src_len);
    if (!src) { printf("cannot read %s\n", hlsl); return 2; }

    HMODULE dc = LoadLibraryA("d3dcompiler_47.dll");
    PFN_D3DCompile D3DCompile = dc ? (PFN_D3DCompile)(void *)GetProcAddress(dc, "D3DCompile") : NULL;
    if (!D3DCompile) { printf("no D3DCompile\n"); return 2; }

    ID3D11Device *dev = NULL; ID3D11DeviceContext *ctx = NULL;
    D3D_FEATURE_LEVEL fl = (D3D_FEATURE_LEVEL)0;
    D3D_FEATURE_LEVEL want[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1 };
    HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, want, 2,
                                   D3D11_SDK_VERSION, &dev, &fl, &ctx);
    if (FAILED(hr)) { printf("device failed 0x%08lX\n", (unsigned long)hr); return 1; }

    ID3DBlob *vsb = NULL, *psb = NULL, *err = NULL;
    if (FAILED(D3DCompile(src, src_len, hlsl, NULL, NULL, "quad_vs", "vs_5_0",
                          FLAG_STRICTNESS | FLAG_OPT3, 0, &vsb, &err))) { printf("quad_vs fail\n"); return 1; }
    if (FAILED(D3DCompile(src, src_len, hlsl, NULL, NULL, "quad_fs", "ps_5_0",
                          FLAG_STRICTNESS | FLAG_OPT3, 0, &psb, &err))) { printf("quad_fs fail\n"); return 1; }
    ID3D11VertexShader *vs = NULL; ID3D11PixelShader *ps = NULL;
    dev->lpVtbl->CreateVertexShader(dev, vsb->lpVtbl->GetBufferPointer(vsb),
        vsb->lpVtbl->GetBufferSize(vsb), NULL, &vs);
    dev->lpVtbl->CreatePixelShader(dev, psb->lpVtbl->GetBufferPointer(psb),
        psb->lpVtbl->GetBufferSize(psb), NULL, &ps);

    D3D11_TEXTURE2D_DESC td; memset(&td, 0, sizeof(td));
    td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D *tex = NULL; dev->lpVtbl->CreateTexture2D(dev, &td, NULL, &tex);
    ID3D11RenderTargetView *rtv = NULL;
    dev->lpVtbl->CreateRenderTargetView(dev, (ID3D11Resource *)tex, NULL, &rtv);

    FrameCB fcb; fcb.viewport[0] = (float)W; fcb.viewport[1] = (float)H; fcb.scale = 1.0f; fcb.frame_ix = 0;
    DrawCB  dcb; dcb.base_instance = 0; dcb.clip_count = 0; dcb.image_flags = 0; dcb.draw_pad = 0;

    D3D11_BUFFER_DESC bd; D3D11_SUBRESOURCE_DATA sd; memset(&bd, 0, sizeof(bd));
    bd.ByteWidth = 16; bd.Usage = D3D11_USAGE_IMMUTABLE; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    ID3D11Buffer *cb0 = NULL, *cb1 = NULL;
    sd.pSysMem = &fcb; dev->lpVtbl->CreateBuffer(dev, &bd, &sd, &cb0);
    sd.pSysMem = &dcb; dev->lpVtbl->CreateBuffer(dev, &bd, &sd, &cb1);

    /* NQ quads on a grid covering the panel, distinct colours */
    QuadInst *qs = (QuadInst *)calloc(NQ, sizeof(QuadInst));
    int cols = 40, rows = (NQ + cols - 1) / cols;
    float cw = (float)W / cols, ch = (float)H / rows;
    for (int i = 0; i < NQ; i++) {
        int cx = i % cols, cy = i / cols;
        qs[i].rect[0] = cx * cw + 2; qs[i].rect[1] = cy * ch + 2;
        qs[i].rect[2] = cw - 4;      qs[i].rect[3] = ch - 4;
        qs[i].kind = 0; qs[i].flags = 0;
        unsigned r = (unsigned)(i * 37 % 256), g = (unsigned)(i * 91 % 256), b = (unsigned)(i * 53 % 256);
        qs[i].fill[0] = (f16_from_u8(g) << 16) | f16_from_u8(r);
        qs[i].fill[1] = (f16_from_u8(255) << 16) | f16_from_u8(b);
    }
    memset(&bd, 0, sizeof(bd));
    bd.ByteWidth = NQ * sizeof(QuadInst); bd.Usage = D3D11_USAGE_IMMUTABLE;
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bd.StructureByteStride = sizeof(QuadInst);
    ID3D11Buffer *sb = NULL; ID3D11ShaderResourceView *srv = NULL;
    memset(&sd, 0, sizeof(sd)); sd.pSysMem = qs;
    dev->lpVtbl->CreateBuffer(dev, &bd, &sd, &sb);
    dev->lpVtbl->CreateShaderResourceView(dev, (ID3D11Resource *)sb, NULL, &srv);

    D3D11_SAMPLER_DESC sdp; memset(&sdp, 0, sizeof(sdp));
    sdp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sdp.AddressU = sdp.AddressV = sdp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sdp.MaxLOD = D3D11_FLOAT32_MAX;
    ID3D11SamplerState *samp = NULL; dev->lpVtbl->CreateSamplerState(dev, &sdp, &samp);

    D3D11_RASTERIZER_DESC rd; memset(&rd, 0, sizeof(rd));
    rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE; rd.DepthClipEnable = TRUE;
    ID3D11RasterizerState *rs = NULL; dev->lpVtbl->CreateRasterizerState(dev, &rd, &rs);

    /* timestamp queries; mingw declares Begin/End/GetData against ID3D11Asynchronous */
    D3D11_QUERY_DESC qd; memset(&qd, 0, sizeof(qd));
    qd.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
    ID3D11Query *qDisRaw = NULL; dev->lpVtbl->CreateQuery(dev, &qd, &qDisRaw);
    qd.Query = D3D11_QUERY_TIMESTAMP;
    ID3D11Query *qARaw = NULL, *qBRaw = NULL;
    dev->lpVtbl->CreateQuery(dev, &qd, &qARaw);
    dev->lpVtbl->CreateQuery(dev, &qd, &qBRaw);
    ID3D11Asynchronous *qDis = (ID3D11Asynchronous *)qDisRaw;
    ID3D11Asynchronous *qA   = (ID3D11Asynchronous *)qARaw;
    ID3D11Asynchronous *qB   = (ID3D11Asynchronous *)qBRaw;

    D3D11_VIEWPORT vp = { 0, 0, (float)W, (float)H, 0.0f, 1.0f };
    float clear[4] = { 0.0f, 0.0f, 0.0f, 1.0f };

    ctx->lpVtbl->OMSetRenderTargets(ctx, 1, &rtv, NULL);
    ctx->lpVtbl->RSSetViewports(ctx, 1, &vp);
    ctx->lpVtbl->RSSetState(ctx, rs);
    ctx->lpVtbl->IASetInputLayout(ctx, NULL);
    ctx->lpVtbl->IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->lpVtbl->VSSetShader(ctx, vs, NULL, 0);
    ctx->lpVtbl->PSSetShader(ctx, ps, NULL, 0);
    ctx->lpVtbl->VSSetConstantBuffers(ctx, 0, 1, &cb0);
    ctx->lpVtbl->PSSetConstantBuffers(ctx, 0, 1, &cb0);
    ctx->lpVtbl->VSSetConstantBuffers(ctx, 1, 1, &cb1);
    ctx->lpVtbl->PSSetConstantBuffers(ctx, 1, 1, &cb1);
    ctx->lpVtbl->VSSetShaderResources(ctx, 0, 1, &srv);
    ctx->lpVtbl->PSSetShaderResources(ctx, 0, 1, &srv);
    ctx->lpVtbl->VSSetSamplers(ctx, 0, 1, &samp);
    ctx->lpVtbl->PSSetSamplers(ctx, 0, 1, &samp);

    /* warm up */
    for (int i = 0; i < 20; i++) {
        ctx->lpVtbl->ClearRenderTargetView(ctx, rtv, clear);
        ctx->lpVtbl->DrawInstanced(ctx, 6, NQ, 0, 0);
    }
    ctx->lpVtbl->Flush(ctx);

    printf("bench: %dx%d, %d quads/frame, %d frames, FL %04X\n\n", W, H, NQ, FRAMES, (unsigned)fl);

    LARGE_INTEGER t0, t1, freq; QueryPerformanceFrequency(&freq);

    /* ---- GPU time; two passes: clear+draw, and draw only ---- */
    for (int pass = 0; pass < 2; pass++) {
        ctx->lpVtbl->Begin(ctx, qDis);
        ctx->lpVtbl->End(ctx, qA);
        QueryPerformanceCounter(&t0);
        for (int i = 0; i < FRAMES; i++) {
            if (pass == 0) ctx->lpVtbl->ClearRenderTargetView(ctx, rtv, clear);
            ctx->lpVtbl->DrawInstanced(ctx, 6, NQ, 0, 0);
        }
        ctx->lpVtbl->End(ctx, qB);
        ctx->lpVtbl->End(ctx, qDis);
        QueryPerformanceCounter(&t1);

        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj;
        UINT64 ta = 0, tb = 0;
        ctx->lpVtbl->Flush(ctx);
        while (ctx->lpVtbl->GetData(ctx, qDis, &dj, sizeof(dj), 0) == S_FALSE) Sleep(0);
        while (ctx->lpVtbl->GetData(ctx, qA, &ta, sizeof(ta), 0) == S_FALSE) Sleep(0);
        while (ctx->lpVtbl->GetData(ctx, qB, &tb, sizeof(tb), 0) == S_FALSE) Sleep(0);

        double cpu_ms = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)freq.QuadPart;
        double gpu_ms = (dj.Disjoint || dj.Frequency == 0) ? -1.0
                      : (double)(tb - ta) * 1000.0 / (double)dj.Frequency;
        printf("%s (%d frames)\n", pass == 0 ? "clear + draw" : "draw only", FRAMES);
        printf("  GPU total   : %8.2f ms   -> %6.3f ms/frame  %7.1f fps\n",
               gpu_ms, gpu_ms / FRAMES, 1000.0 * FRAMES / gpu_ms);
        printf("  CPU submit  : %8.3f ms   -> %6.1f us/frame (async queue, not a frame cost)\n\n",
               cpu_ms, cpu_ms * 1000.0 / FRAMES);
    }

    /* ---- single frame, isolated ---- */
    {
        double best = 1e9, sum = 0;
        double lastFreq = 0.0;
        int good = 0;
        for (int i = 0; i < 60; i++) {
            ctx->lpVtbl->Begin(ctx, qDis);
            ctx->lpVtbl->End(ctx, qA);
            ctx->lpVtbl->DrawInstanced(ctx, 6, NQ, 0, 0);
            ctx->lpVtbl->End(ctx, qB);
            ctx->lpVtbl->End(ctx, qDis);
            ctx->lpVtbl->Flush(ctx);

            UINT64 ta = 0, tb = 0;
            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj;
            while (ctx->lpVtbl->GetData(ctx, qDis, &dj, sizeof(dj), 0) == S_FALSE) Sleep(0);
            while (ctx->lpVtbl->GetData(ctx, qA, &ta, sizeof(ta), 0) == S_FALSE) Sleep(0);
            while (ctx->lpVtbl->GetData(ctx, qB, &tb, sizeof(tb), 0) == S_FALSE) Sleep(0);
            if (dj.Disjoint || dj.Frequency == 0 || tb <= ta) continue;
            double ms = (double)(tb - ta) * 1000.0 / (double)dj.Frequency;
            if (ms < best) best = ms;
            sum += ms;
            lastFreq = (double)dj.Frequency;
            good++;
        }
        if (good)
            printf("isolated frame (%d samples): avg %.3f ms, best %.3f ms  (query freq %.0f Hz)\n",
                   good, sum / good, best, lastFreq);
        else
            printf("isolated frame: no valid samples\n");
    }

    ctx->lpVtbl->Flush(ctx);
    printf("\ndone\n");
    if (qB) qB->lpVtbl->Release(qB);
    if (qA) qA->lpVtbl->Release(qA);
    if (qDis) qDis->lpVtbl->Release(qDis);
    if (rs) rs->lpVtbl->Release(rs);
    if (samp) samp->lpVtbl->Release(samp);
    if (srv) srv->lpVtbl->Release(srv);
    if (sb) sb->lpVtbl->Release(sb);
    if (cb1) cb1->lpVtbl->Release(cb1);
    if (cb0) cb0->lpVtbl->Release(cb0);
    if (rtv) rtv->lpVtbl->Release(rtv);
    if (tex) tex->lpVtbl->Release(tex);
    if (ps) ps->lpVtbl->Release(ps);
    if (vs) vs->lpVtbl->Release(vs);
    if (psb) psb->lpVtbl->Release(psb);
    if (vsb) vsb->lpVtbl->Release(vsb);
    if (ctx) ctx->lpVtbl->Release(ctx);
    if (dev) dev->lpVtbl->Release(dev);
    free(qs); free(src);
    return 0;
}
