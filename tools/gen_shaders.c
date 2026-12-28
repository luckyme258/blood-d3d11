// 把 ref/shaders.hlsl 编译成 Shader Model 5.0 字节码，生成 src/shaders_sm5.h。
// 只依赖系统 d3dcompiler_47.dll（无 Windows SDK / fxc / dxc）。
//
// 与上游 build-dxil.sh 的差异：
//   - vs_6_0/ps_6_0  ->  vs_5_0/ps_5_0
//   - 去掉 -Qstrip_reflect：D3D11 需要 reflection 拿 cbuffer 布局
//   - 保留 -O3 (-WX 在 D3DCompile 侧无对应项，改用 STRICTNESS)
//
// Build:  zig cc -O2 -o gen_shaders.exe tools\gen_shaders.c
// Run:    gen_shaders.exe ref\shaders.hlsl src\shaders_sm5.h

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

#define FLAG_STRICTNESS 0x00000800u
#define FLAG_OPT3       0x00008000u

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

/* 注意：顺序与 d3d11_win.c 里的 shader 表一致 */
static const struct { const char *entry; const char *target; } k_specs[] = {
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
    /* ClearType 3x1 双图集（上游 dev 分支新增；追加在末尾，保持既有下标不变） */
    { "glyph_ct_vs", "vs_5_0" },
    { "glyph_ct_fs", "ps_5_0" },
};

static void emit_array(FILE *out, const char *entry, const unsigned char *data, size_t len)
{
    char up[64];
    size_t i;
    for (i = 0; entry[i] && i < sizeof(up) - 1; i++) {
        char c = entry[i];
        up[i] = (c >= 'a' && c <= 'z') ? (char)(c - 'a' + 'A') : c;
    }
    up[i] = 0;

    fprintf(out, "\n#define SH_%s_LEN %zuu\n", up, len);
    fprintf(out, "static const unsigned char SH_%s[SH_%s_LEN] = {\n", up, up);
    for (size_t k = 0; k < len; k++) {
        if (k % 16u == 0u) fprintf(out, "    ");
        fprintf(out, "0x%02X,", data[k]);
        if (k % 16u == 15u || k + 1u == len) fprintf(out, "\n");
        else fprintf(out, " ");
    }
    fprintf(out, "};\n");
}

int main(int argc, char **argv)
{
    const char *hlsl = (argc > 1) ? argv[1] : "ref\\shaders.hlsl";
    const char *hdr  = (argc > 2) ? argv[2] : "src\\shaders_sm5.h";

    size_t src_len = 0;
    char *src = read_all(hlsl, &src_len);
    if (!src) {
        fprintf(stderr, "cannot read %s\n", hlsl);
        return 2;
    }

    HMODULE mod = LoadLibraryA("d3dcompiler_47.dll");
    if (!mod) {
        fprintf(stderr, "cannot load d3dcompiler_47.dll (err %lu)\n", (unsigned long)GetLastError());
        return 2;
    }
    PFN_D3DCompile compile = (PFN_D3DCompile)(void *)GetProcAddress(mod, "D3DCompile");
    if (!compile) {
        fprintf(stderr, "D3DCompile not found\n");
        return 2;
    }

    FILE *out = fopen(hdr, "wb");
    if (!out) {
        fprintf(stderr, "cannot write %s\n", hdr);
        return 2;
    }
    fprintf(out, "/* 由 tools/gen_shaders.c 生成，勿手改。\n");
    fprintf(out, " * 源：%s（%zu 字节）\n", hlsl, src_len);
    fprintf(out, " * 目标：vs_5_0 / ps_5_0，D3DCOMPILE_ENABLE_STRICTNESS | OPTIMIZATION_LEVEL3，保留 reflection。\n");
    fprintf(out, " */\n#pragma once\n#include <stdint.h>\n");

    const int n = (int)(sizeof(k_specs) / sizeof(k_specs[0]));
    int fail = 0;
    for (int i = 0; i < n; i++) {
        ID3DBlob *code = NULL, *err = NULL;
        HRESULT hr = compile(src, src_len, hlsl, NULL, NULL,
                             k_specs[i].entry, k_specs[i].target,
                             FLAG_STRICTNESS | FLAG_OPT3, 0, &code, &err);
        if (SUCCEEDED(hr) && code) {
            size_t len = (size_t)code->lpVtbl->GetBufferSize(code);
            emit_array(out, k_specs[i].entry, (const unsigned char *)code->lpVtbl->GetBufferPointer(code), len);
            printf("[ OK ] %-12s %-7s %7zu bytes\n", k_specs[i].entry, k_specs[i].target, len);
        } else {
            printf("[FAIL] %-12s %-7s hr=0x%08lX\n", k_specs[i].entry, k_specs[i].target, (unsigned long)hr);
            if (err) {
                const char *msg = (const char *)err->lpVtbl->GetBufferPointer(err);
                if (msg) printf("        %.*s\n", 400, msg);
            }
            fail++;
        }
        if (code) code->lpVtbl->Release(code);
        if (err)  err->lpVtbl->Release(err);
    }
    fclose(out);
    free(src);

    if (fail) {
        printf("\n%d 个 shader 失败，头文件不完整\n", fail);
        return 1;
    }
    printf("\n已写入 %s\n", hdr);
    return 0;
}
