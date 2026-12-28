// Verify that pkg/ui/win/shaders.hlsl compiles to Shader Model 5.0 (DXBC).
// Uses only the system d3dcompiler_47.dll -- no Windows SDK, no fxc.exe required.
//
// Build:  zig cc -O2 -o dcompile_check.exe dcompile_check.c
// Run:    dcompile_check.exe ..\ref\shaders.hlsl

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct ID3DBlob ID3DBlob;
typedef struct ID3DBlobVtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(ID3DBlob *, const void *, void **);
    ULONG   (STDMETHODCALLTYPE *AddRef)(ID3DBlob *);
    ULONG   (STDMETHODCALLTYPE *Release)(ID3DBlob *);
    void   *(STDMETHODCALLTYPE *GetBufferPointer)(ID3DBlob *);
    SIZE_T  (STDMETHODCALLTYPE *GetBufferSize)(ID3DBlob *);
} ID3DBlobVtbl;
struct ID3DBlob { const ID3DBlobVtbl *lpVtbl; };

typedef struct { const char *Name; const char *Definition; } ShaderMacro;

typedef HRESULT (WINAPI *PFN_D3DCompile)(
    const void *pSrcData, SIZE_T SrcDataSize, const char *pSourceName,
    const ShaderMacro *pDefines, void *pInclude,
    const char *pEntrypoint, const char *pTarget,
    UINT Flags1, UINT Flags2,
    ID3DBlob **ppCode, ID3DBlob **ppErrorMsgs);

#define FLAG_STRICTNESS 0x00000800u   /* D3DCOMPILE_ENABLE_STRICTNESS */
#define FLAG_OPT3       0x00008000u   /* D3DCOMPILE_OPTIMIZATION_LEVEL3 */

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

int main(int argc, char **argv)
{
    const char *hlsl = (argc > 1) ? argv[1] : "shaders.hlsl";
    size_t src_len = 0;
    char *src = read_all(hlsl, &src_len);
    if (!src) {
        printf("cannot read %s\n", hlsl);
        return 2;
    }
    printf("source : %s (%zu bytes)\n", hlsl, src_len);

    HMODULE mod = LoadLibraryA("d3dcompiler_47.dll");
    if (!mod) {
        printf("cannot load d3dcompiler_47.dll (err %lu)\n", (unsigned long)GetLastError());
        return 2;
    }
    PFN_D3DCompile compile = (PFN_D3DCompile)(void *)GetProcAddress(mod, "D3DCompile");
    if (!compile) {
        printf("D3DCompile not found in d3dcompiler_47.dll\n");
        return 2;
    }

    static const struct { const char *entry; const char *target; } specs[] = {
        { "quad_vs",     "vs_5_0" },
        { "quad_fs",     "ps_5_0" },
        { "vibrancy_fs", "ps_5_0" },
        { "tri_vs",      "vs_5_0" },
        { "tri_fs",      "ps_5_0" },
        { "glyph_vs",    "vs_5_0" },
        { "glyph_fs",    "ps_5_0" },
        { "stroke_vs",   "vs_5_0" },
        { "stroke_fs",   "ps_5_0" },
        { "image_vs",    "vs_5_0" },
        { "image_fs",    "ps_5_0" },
    };
    const int n = (int)(sizeof(specs) / sizeof(specs[0]));
    int ok = 0, fail = 0;

    for (int i = 0; i < n; i++) {
        ID3DBlob *code = NULL, *err = NULL;
        HRESULT hr = compile(src, src_len, hlsl, NULL, NULL,
                             specs[i].entry, specs[i].target,
                             FLAG_STRICTNESS | FLAG_OPT3, 0, &code, &err);
        if (SUCCEEDED(hr) && code) {
            printf("[ OK ] %-12s %-7s  %6zu bytes DXBC\n",
                   specs[i].entry, specs[i].target,
                   (size_t)code->lpVtbl->GetBufferSize(code));
            ok++;
        } else {
            printf("[FAIL] %-12s %-7s  hr=0x%08lX\n",
                   specs[i].entry, specs[i].target, (unsigned long)hr);
            if (err) {
                const char *msg = (const char *)err->lpVtbl->GetBufferPointer(err);
                if (msg) {
                    const char *p = msg;
                    int lines = 0;
                    while (*p && lines < 12) {
                        const char *e = p;
                        while (*e && *e != '\n') e++;
                        printf("        %.*s\n", (int)(e - p), p);
                        p = (*e == '\n') ? e + 1 : e;
                        lines++;
                    }
                }
            }
            fail++;
        }
        if (code) code->lpVtbl->Release(code);
        if (err)  err->lpVtbl->Release(err);
    }

    printf("\nsummary: %d/%d passed, %d failed (targets: vs_5_0 / ps_5_0)\n", ok, n, fail);
    free(src);
    return fail ? 1 : 0;
}
