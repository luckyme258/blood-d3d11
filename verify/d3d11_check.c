// End-to-end check: compile shaders.hlsl to SM 5.0 AND create the objects on
// the real local D3D11 hardware device. Compiling is not the same as loading.
//
// Build: zig cc -O2 -o d3d11_check.exe d3d11_check.c -ld3d11 -ld3dcompiler
// Run:   d3d11_check.exe ..\ref\shaders.hlsl

#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <stdlib.h>

#define FLAG_STRICTNESS 0x00000800u
#define FLAG_OPT3       0x00008000u

/* zig's mingw sysroot ships no libd3dcompiler.a, so bind it at runtime. */
typedef HRESULT (WINAPI *PFN_D3DCompile)(
    const void *pSrcData, SIZE_T SrcDataSize, const char *pSourceName,
    const D3D_SHADER_MACRO *pDefines, void *pInclude,
    const char *pEntrypoint, const char *pTarget,
    UINT Flags1, UINT Flags2,
    ID3DBlob **ppCode, ID3DBlob **ppErrorMsgs);

static char *read_all(const char *path, size_t *out_len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0) { fclose(f); return NULL; }
    char *buf = (char *)malloc((size_t)n + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t got = fread(buf, 1, (size_t)n, f);
    fclose(f);
    buf[got] = 0;
    *out_len = got;
    return buf;
}

static const char *fl_name(D3D_FEATURE_LEVEL fl)
{
    switch (fl) {
    case D3D_FEATURE_LEVEL_11_0: return "11_0";
    case D3D_FEATURE_LEVEL_10_1: return "10_1";
    case D3D_FEATURE_LEVEL_10_0: return "10_0";
    case D3D_FEATURE_LEVEL_9_3:  return "9_3";
    case D3D_FEATURE_LEVEL_9_2:  return "9_2";
    case D3D_FEATURE_LEVEL_9_1:  return "9_1";
    default: return "unknown";
    }
}

int main(int argc, char **argv)
{
    const char *hlsl = (argc > 1) ? argv[1] : "shaders.hlsl";
    size_t src_len = 0;
    char *src = read_all(hlsl, &src_len);
    if (!src) { printf("cannot read %s\n", hlsl); return 2; }
    printf("source : %s (%zu bytes)\n", hlsl, src_len);

    HMODULE dc = LoadLibraryA("d3dcompiler_47.dll");
    PFN_D3DCompile D3DCompile = dc ? (PFN_D3DCompile)(void *)GetProcAddress(dc, "D3DCompile") : NULL;
    if (!D3DCompile) { printf("cannot bind D3DCompile from d3dcompiler_47.dll\n"); return 2; }

    /* ---- 1. create the hardware device ---- */
    D3D_FEATURE_LEVEL want[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };
    ID3D11Device        *dev  = NULL;
    ID3D11DeviceContext *ctx  = NULL;
    D3D_FEATURE_LEVEL   got   = (D3D_FEATURE_LEVEL)0;
    HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0,
                                   want, 3, D3D11_SDK_VERSION,
                                   &dev, &got, &ctx);
    printf("\nDEVICE (hardware)\n");
    if (FAILED(hr)) {
        printf("  [FAIL] D3D11CreateDevice hr=0x%08lX\n", (unsigned long)hr);
        free(src);
        return 1;
    }
    IDXGIDevice *dxdev = NULL;
    IDXGIAdapter *adapter = NULL;
    IDXGIAdapter1 *adapter1 = NULL;
    if (SUCCEEDED(dev->lpVtbl->QueryInterface(dev, &IID_IDXGIDevice, (void **)&dxdev))) {
        if (SUCCEEDED(dxdev->lpVtbl->GetAdapter(dxdev, &adapter))) {
            if (SUCCEEDED(adapter->lpVtbl->QueryInterface(adapter, &IID_IDXGIAdapter1, (void **)&adapter1))) {
                DXGI_ADAPTER_DESC1 d;
                if (SUCCEEDED(adapter1->lpVtbl->GetDesc1(adapter1, &d))) {
                    printf("  adapter     : %ls\n", d.Description);
                    printf("  vendor/device: 0x%04X / 0x%04X\n", d.VendorId, d.DeviceId);
                    printf("  dedicated   : %llu MB   shared: %llu MB\n",
                           (unsigned long long)(d.DedicatedVideoMemory / (1024 * 1024)),
                           (unsigned long long)(d.SharedSystemMemory / (1024 * 1024)));
                }
            }
        }
    }
    printf("  feature lvl : %s\n", fl_name(got));
    if (adapter1) adapter1->lpVtbl->Release(adapter1);
    if (adapter)  adapter->lpVtbl->Release(adapter);
    if (dxdev)    dxdev->lpVtbl->Release(dxdev);

    /* ---- 2. compile + create each shader object ---- */
    static const struct { const char *entry; const char *target; int is_vs; } specs[] = {
        { "quad_vs",     "vs_5_0", 1 },
        { "quad_fs",     "ps_5_0", 0 },
        { "vibrancy_fs", "ps_5_0", 0 },
        { "tri_vs",      "vs_5_0", 1 },
        { "tri_fs",      "ps_5_0", 0 },
        { "glyph_vs",    "vs_5_0", 1 },
        { "glyph_fs",    "ps_5_0", 0 },
        { "stroke_vs",   "vs_5_0", 1 },
        { "stroke_fs",   "ps_5_0", 0 },
        { "image_vs",    "vs_5_0", 1 },
        { "image_fs",    "ps_5_0", 0 },
    };
    const int n = (int)(sizeof(specs) / sizeof(specs[0]));
    int ok = 0, fail = 0;

    printf("\nSHADERS (compile to 5_0 + create on device)\n");
    for (int i = 0; i < n; i++) {
        ID3DBlob *code = NULL, *err = NULL;
        hr = D3DCompile(src, src_len, hlsl, NULL, NULL, specs[i].entry, specs[i].target,
                        FLAG_STRICTNESS | FLAG_OPT3, 0, &code, &err);
        if (FAILED(hr) || !code) {
            printf("  [FAIL] %-12s compile hr=0x%08lX\n", specs[i].entry, (unsigned long)hr);
            if (err) {
                const char *m = (const char *)err->lpVtbl->GetBufferPointer(err);
                if (m) printf("         %.400s\n", m);
            }
            fail++;
            if (err) err->lpVtbl->Release(err);
            continue;
        }
        HRESULT hrc = E_FAIL;
        if (specs[i].is_vs) {
            ID3D11VertexShader *sh = NULL;
            hrc = dev->lpVtbl->CreateVertexShader(dev, code->lpVtbl->GetBufferPointer(code),
                                                  code->lpVtbl->GetBufferSize(code), NULL, &sh);
            if (SUCCEEDED(hrc) && sh) { sh->lpVtbl->Release(sh); }
        } else {
            ID3D11PixelShader *sh = NULL;
            hrc = dev->lpVtbl->CreatePixelShader(dev, code->lpVtbl->GetBufferPointer(code),
                                                 code->lpVtbl->GetBufferSize(code), NULL, &sh);
            if (SUCCEEDED(hrc) && sh) { sh->lpVtbl->Release(sh); }
        }
        if (SUCCEEDED(hrc)) {
            printf("  [ OK ] %-12s %-7s %6zu bytes -> created\n",
                   specs[i].entry, specs[i].target,
                   (size_t)code->lpVtbl->GetBufferSize(code));
            ok++;
        } else {
            printf("  [FAIL] %-12s %-7s created hr=0x%08lX\n",
                   specs[i].entry, specs[i].target, (unsigned long)hrc);
            fail++;
        }
        code->lpVtbl->Release(code);
        if (err) err->lpVtbl->Release(err);
    }

    printf("\nsummary: %d/%d usable (created on hardware device), %d failed\n", ok, n, fail);
    ctx->lpVtbl->Release(ctx);
    dev->lpVtbl->Release(dev);
    free(src);
    return fail ? 1 : 0;
}
