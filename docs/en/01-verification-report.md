# A1 verification report: shaders downgraded from SM 6.0 to SM 5.0

Date: 2026-12-25
Target: upstream `pkg/ui/win/shaders.hlsl` (33,984 bytes, `ref/shaders.hlsl`, not one character changed)
Machine: Lenovo Erazer T425, AMD A4-5300 + Radeon HD 7480D

---

## 1. Conclusion (first)

**11/11 passed, zero failures.**

All 11 upstream shader entries compile down to `vs_5_0` / `ps_5_0` with `D3DCompile`, and **all of them were created as shader objects on this machine's real D3D11 hardware device**.

That means:

1. **The shader source needs no change at all** to run on SM 5.0; there is no hard dependency on SM6-only syntax (wave intrinsics, 64-bit ops, the SM6 resource model).
2. The local D3D11 hardware device works, feature level **11_0**, matching the constraint assumed in the docs.
3. The whole chain **needs no Windows SDK, no fxc.exe, no dxc.exe** — the system's own `d3dcompiler_47.dll` is enough.

The biggest unknown in the original plan — "shader downgrade takes 2–3 days and may be blocked by syntax incompatibility" — is now **closed**: it costs 0 days and carries no risk.

---

## 2. Measured environment

```
adapter      : AMD Radeon HD 7480D
vendor/device: 0x1002 / 0x9993
dedicated    : 750 MB      shared: 3456 MB
feature lvl  : 11_0
```

- The hardware device (`D3D_DRIVER_TYPE_HARDWARE`) was created successfully, no fallback to WARP.
- Feature level 11_0, no dependence on 11_1 features.
- Local toolchain: `zig` (zig cc compiles C and ships mingw headers plus d3d11/dxgi import libraries); no Windows SDK, no fxc, no dxc.

---

## 3. Method: why we bypass dxc

Upstream `build-dxil.sh` does:

```
dxc -T <vs_6_0|ps_6_0> -E <entry> -O3 -WX -Qstrip_debug -Qstrip_reflect -Fo <out> shaders.hlsl
```

`dxc` is not available here, and installing the Windows SDK (which contains dxc) means hundreds of MB. The equivalent path used instead:

| Upstream dxc | Substitute used here |
| --- | --- |
| `-T vs_6_0` / `-T ps_6_0` | `-T vs_5_0` / `-T ps_5_0` |
| `-O3` | `D3DCOMPILE_OPTIMIZATION_LEVEL3` (0x8000) |
| `-WX` (warnings as errors) | `D3DCOMPILE_ENABLE_STRICTNESS` (0x0800) |
| `-Qstrip_debug` | not needed; release carries no debug info by default |
| `-Qstrip_reflect` | **must not be added** — D3D11 needs reflection to read the constant-buffer layout (see risk 3) |
| dxc.exe | `D3DCompile` exported by `d3dcompiler_47.dll`, via runtime `LoadLibrary` + `GetProcAddress` |
| — | no `-D` macros, no extra `-I` (same as upstream) |

Note: `d3dcompiler_47.dll` tops out at SM 5.1 and **cannot compile SM 6**. So this substitute serves this project's downgrade path only; it cannot reproduce upstream's DXIL artifacts.

---

## 4. The two verification programs

Both live under `verify/`; sources and build products are reproducible.

### 4.1 `dcompile_check.c` — compile only

```powershell
& zig cc -O2 -o verify\dcompile_check.exe verify\dcompile_check.c
& verify\dcompile_check.exe ref\shaders.hlsl
```

Result:

```
[ OK ] quad_vs      vs_5_0     2728 bytes DXBC
[ OK ] quad_fs      ps_5_0    19908 bytes DXBC
[ OK ] vibrancy_fs  ps_5_0     6924 bytes DXBC
[ OK ] tri_vs       vs_5_0     2372 bytes DXBC
[ OK ] tri_fs       ps_5_0     8456 bytes DXBC
[ OK ] glyph_vs     vs_5_0     2944 bytes DXBC
[ OK ] glyph_fs     ps_5_0     7280 bytes DXBC
[ OK ] stroke_vs    vs_5_0     2560 bytes DXBC
[ OK ] stroke_fs    ps_5_0    20408 bytes DXBC
[ OK ] image_vs     vs_5_0     2252 bytes DXBC
[ OK ] image_fs     ps_5_0     5440 bytes DXBC

summary: 11/11 passed, 0 failed (targets: vs_5_0 / ps_5_0)
```

### 4.2 `d3d11_check.c` — compile + real device creation (the key step)

Compiling is not the same as the device accepting it. This step is the evidence that it "can run on this machine".

```powershell
& zig cc -O2 -o verify\d3d11_check.exe verify\d3d11_check.c -ld3d11 -ldxgi
& verify\d3d11_check.exe ref\shaders.hlsl
```

Result:

```
DEVICE (hardware)
  adapter     : AMD Radeon HD 7480D
  vendor/device: 0x1002 / 0x9993
  dedicated   : 750 MB   shared: 3456 MB
  feature lvl : 11_0

SHADERS (compile to 5_0 + create on device)
  [ OK ] quad_vs ... [ OK ] image_fs  (11 项全 OK，均 created)

summary: 11/11 usable (created on hardware device), 0 failed
```

(The `[ OK ]` line is printed by the program in Chinese; it reads "all 11 OK, each created".)

All 11 shader objects were created by `CreateVertexShader` / `CreatePixelShader` and released immediately, with no leak path.

### 4.3 Build pitfall hit

zig's mingw sysroot **has no `libd3dcompiler.a`**; `-ld3dcompiler` fails with `unable to find dynamic system library`.
Workaround: do not link the library; fetch the `D3DCompile` function pointer from `d3dcompiler_47.dll` at runtime. `-ld3d11` and `-ldxgi` do work.

---

## 5. What this proves and what it does not

**Proved**

- the shader source compiles to SM 5.0 with zero changes;
- the local hardware D3D11 device can be created, FL 11_0;
- the device accepts the shader objects (format, signature and instruction set are all legal);
- the verification repeats without any SDK / fxc / dxc.

**Not proved (must be added later)**

1. **Pixel-level semantic equivalence** — compiling does not mean SM5 and SM6 agree per pixel on float precision, interpolation and sampling boundaries. Once the backend has `ui_gpu_read_pixels` + headless working, run a per-pixel diff of D3D12/WARP against D3D11 on the same draw data (acceptance items A4/A5).
2. **Constant-buffer layout** — the reflection produced by `D3DCompile` must be read by the D3D11 backend to build `ID3D11Buffer`; that code is not written yet.
3. **Real render frame time** — this machine is a UMA iGPU with single-channel DDR3-1600; "the shader runs" does not mean the frame rate is enough. That only becomes meaningful once the whole render path works.

---

## 6. Risks (by severity)

| # | Risk | State | Response |
| --- | --- | --- | --- |
| 1 | tiny SM5 vs SM6 differences in float/interpolation make pixels mismatch | unknown, waits for A4 | diff with a tolerance threshold rather than strict equality; differences concentrate in `vibrancy_fs`'s multi-sampling |
| 2 | `stroke_fs` (20,408 bytes) and `quad_fs` (19,908 bytes) have high instruction counts; the iGPU may struggle | unknown | ship first, then decide on splitting shaders or lowering precision from frame times |
| 3 | following upstream's `-Qstrip_reflect` habit leaves D3D11 without cbuffer layout and crashes | identified | the main backend **must drop that flag** and keep reflection |
| 4 | `d3dcompiler_47.dll` cannot compile SM 6; comparing against upstream DXIL later needs dxc | known | compare against the DXIL already produced on the WARP/D3D12 side, or install the SDK temporarily |
| 5 | concurrent compilation during GPU rendering freezes this machine (past incident) | known | serialise verification and builds; never run `zig build` while rendering |

---

## 7. Correction to the estimate

Original estimate: device + swapchain 3–5 days / six draw paths 5–8 days / **shader downgrade 2–3 days** / text GPU side 3–4 days / three surfaces + debugging 5–7 days ≈ 3–4 weeks.

The shader downgrade now goes from "2–3 days and may fail" to "**verified, only porting left**", saving 2–3 days outright and removing the single largest technical uncertainty. The remaining work centres entirely on **D3D11 device/surface setup** and **translating pipeline state for the six draw paths**.

---

## 8. Next steps (suggested order)

1. `docs/02-backend-interface-list.md`: map each of the 18 `ui_gpu_*` functions to D3D11 objects and call sequences, marking which can be carried over directly and which must be rewritten.
2. Minimal headless loop: `ui_gpu_create(HEADLESS)` → draw a solid quad → `ui_gpu_read_pixels` back, proving device + buffer + draw + readback are all connected.
3. Only then discuss `package.blood` integration and landing the fork.
