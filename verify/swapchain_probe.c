// A4: which swapchain formats does this machine actually accept?
//
// Uses CreateSwapChainForComposition -- no HWND at all, nothing appears on screen.
// (First attempt used a hidden HWND and got 0x887A0022 DXGI_ERROR_NOT_CURRENTLY_AVAILABLE
//  for all 64 combos, because flip-model swapchains require a *visible* window. That was a
//  flaw in the probe, not a driver limitation.)
//
// Build: zig cc -O2 -o swapchain_probe.exe swapchain_probe.c -ld3d11 -ldxgi

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <stdio.h>

int main(void)
{
    ID3D11Device *dev = NULL; ID3D11DeviceContext *ctx = NULL;
    D3D_FEATURE_LEVEL want[] = { D3D_FEATURE_LEVEL_11_0 }, fl = (D3D_FEATURE_LEVEL)0;
    HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, want, 1,
                                   D3D11_SDK_VERSION, &dev, &fl, &ctx);
    if (FAILED(hr)) { printf("D3D11CreateDevice failed 0x%08lX\n", (unsigned long)hr); return 2; }

    IDXGIFactory2 *f2 = NULL;
    hr = CreateDXGIFactory2(0, &IID_IDXGIFactory2, (void **)&f2);
    if (FAILED(hr) || !f2) { printf("CreateDXGIFactory2 failed 0x%08lX\n", (unsigned long)hr); return 2; }

    IDXGIDevice *dxd = NULL; IDXGIAdapter *ad = NULL; IDXGIAdapter1 *ad1 = NULL;
    if (SUCCEEDED(dev->lpVtbl->QueryInterface(dev, &IID_IDXGIDevice, (void **)&dxd)) &&
        SUCCEEDED(dxd->lpVtbl->GetAdapter(dxd, &ad)) &&
        SUCCEEDED(ad->lpVtbl->QueryInterface(ad, &IID_IDXGIAdapter1, (void **)&ad1))) {
        DXGI_ADAPTER_DESC1 d;
        if (SUCCEEDED(ad1->lpVtbl->GetDesc1(ad1, &d)))
            printf("adapter: %ls  vendor 0x%04X device 0x%04X\n", d.Description, d.VendorId, d.DeviceId);
    }
    printf("mode: CreateSwapChainForComposition (no window)\n\n");

    static const struct { const char *n; DXGI_FORMAT f; } fmts[] = {
        { "R8G8B8A8_UNORM     ", DXGI_FORMAT_R8G8B8A8_UNORM },
        { "R8G8B8A8_UNORM_SRGB", DXGI_FORMAT_R8G8B8A8_UNORM_SRGB },
        { "B8G8R8A8_UNORM     ", DXGI_FORMAT_B8G8R8A8_UNORM },
        { "B8G8R8A8_UNORM_SRGB", DXGI_FORMAT_B8G8R8A8_UNORM_SRGB },
    };
    static const struct { const char *n; DXGI_SWAP_EFFECT e; } effs[] = {
        { "FLIP_DISCARD   ", DXGI_SWAP_EFFECT_FLIP_DISCARD },
        { "FLIP_SEQUENTIAL", DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL },
    };
    static const struct { const char *n; DXGI_SCALING s; } scls[] = {
        { "STRETCH", DXGI_SCALING_STRETCH },
        { "NONE   ", DXGI_SCALING_NONE },
    };
    static const struct { const char *n; DXGI_ALPHA_MODE a; } alphas[] = {
        { "PREMULTIPLIED", DXGI_ALPHA_MODE_PREMULTIPLIED },
        { "IGNORE       ", DXGI_ALPHA_MODE_IGNORE },
    };

    int ok = 0, total = 0;
    int fmt_ok[4] = { 0 }, fmt_tot[4] = { 0 };

    for (int f = 0; f < 4; f++) {
        printf("=== %s ===\n", fmts[f].n);
        for (int b = 2; b <= 3; b++) {
            for (int e = 0; e < 2; e++) {
                for (int s = 0; s < 2; s++) {
                    for (int a = 0; a < 2; a++) {
                        DXGI_SWAP_CHAIN_DESC1 d;
                        memset(&d, 0, sizeof(d));
                        d.Width = 64; d.Height = 64;
                        d.Format = fmts[f].f;
                        d.Stereo = FALSE;
                        d.SampleDesc.Count = 1;
                        d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
                        d.BufferCount = b;
                        d.Scaling = scls[s].s;
                        d.SwapEffect = effs[e].e;
                        d.AlphaMode = alphas[a].a;
                        d.Flags = 0;

                        IDXGISwapChain1 *sc = NULL;
                        HRESULT r = f2->lpVtbl->CreateSwapChainForComposition(f2, (IUnknown *)dev, &d, NULL, &sc);
                        int good = SUCCEEDED(r) && sc != NULL;
                        printf("  buf=%d %s %s %s -> %s (0x%08lX)\n",
                               b, effs[e].n, scls[s].n, alphas[a].n,
                               good ? "OK  " : "FAIL", (unsigned long)r);
                        total++; fmt_tot[f]++;
                        if (good) { ok++; fmt_ok[f]++; }
                        if (sc) sc->lpVtbl->Release(sc);
                    }
                }
            }
        }
        printf("\n");
    }

    printf("=== summary ===\n");
    for (int f = 0; f < 4; f++)
        printf("  %s : %2d/%2d accepted%s\n", fmts[f].n, fmt_ok[f], fmt_tot[f],
               fmt_ok[f] == 0 ? "   <-- REJECTED ENTIRELY" : (fmt_ok[f] == fmt_tot[f] ? "   (all)" : ""));
    printf("  total: %d/%d\n", ok, total);

    if (ad1) ad1->lpVtbl->Release(ad1);
    if (ad) ad->lpVtbl->Release(ad);
    if (dxd) dxd->lpVtbl->Release(dxd);
    if (f2) f2->lpVtbl->Release(f2);
    if (ctx) ctx->lpVtbl->Release(ctx);
    if (dev) dev->lpVtbl->Release(dev);
    return 0;
}
