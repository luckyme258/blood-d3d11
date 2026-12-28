# blood-ui core requirements

> Goal: get Blood's `pkg/ui` running on this machine (AMD A4-5300 / Radeon HD 7480D, D3D11 only).
>
> Route: implement a D3D11 render backend ourselves and swap it in for the official D3D12 backend in a fork.
>
> This document defines only *what* to do and *how we know it is done*; it contains no implementation detail.

---

## 1. Why this exists

Blood's Windows backend today is D3D12 + DXIL only. This machine's iGPU is VLIW4, **has no D3D12 driver**, and the only path left is the WARP software rasteriser — software rendering on a dual-core CPU is as good as unusable.

The official README requires a Haswell/Zen-class CPU; this machine's A4-5300 (2012 Trinity) is outside that range. The CPU instruction-set problem was already fixed upstream (PR #3519 lowered the baseline to x86-64), so **the only remaining blocker is the render backend**.

## 2. Why the cost is bounded

This is not "rewrite a GUI"; it is "fill in an interface that is already defined". Three grounds:

### 2.1 The backend interface is clean

`pkg/ui/win/ui_win.h` defines a set of graphics-API-agnostic functions, 18 of them, all prefixed `ui_gpu_`:

```
ui_gpu_create / destroy / resize / pending_fence
ui_gpu_render(quads, tris, runs, text, strokes, images, clips, sidebar_w, flags)
ui_gpu_set_icon_run_prefix
ui_gpu_register_face / upload_image / release_image
ui_gpu_upload_external_pixels / clear_external_texture
ui_gpu_text / read_pixels / save_png
ui_gpu_swapchain / swapchain_gen
```

**Not one function name contains `d3d12`.** The header comment calls it the "Owned D3D12 renderer", but the interface itself is neutral.

### 2.2 The window layer does not know about D3D12

In `shell_win.c` (156 KB: Win32 window, message loop, IME, DirectComposition) the string "d3d12" appears **once, and only as a file name**.

In other words: the window layer reaches the backend only through `ui_gpu_*`. Swapping the renderer costs the window layer zero lines.

### 2.3 DXGI is shared by D3D11 and D3D12

`ui_gpu_swapchain()` returns `IDXGISwapChain3*`, and all three surface modes (headless / DComp / HWND) are built on DXGI. That code can be adapted from the D3D12 implementation rather than written from scratch.

## 3. Core requirements

### R1 Implement the D3D11 backend

Add `src\d3d11_win.c` implementing all 18 `ui_gpu_*` functions from `ui_win.h`, with signatures and semantics identical to the D3D12 version.

Change no declaration in `ui_win.h`.

### R2 Support three surface modes

| Mode | Purpose | Requirement |
|---|---|---|
| `UI_WIN_SURFACE_HEADLESS` | off-screen render + readback, for automated verification | required, B8G8R8A8_UNORM_SRGB |
| `UI_WIN_SURFACE_DCOMP` | present through DirectComposition | required, premultiplied alpha, returns IDXGISwapChain3 |
| `UI_WIN_SURFACE_HWND` | flip swapchain bound directly to an HWND | required |

### R3 Consume every instance type

`ui_gpu_render` receives six kinds of data per call, each with its own draw path:

| Input | Meaning | Shader |
|---|---|---|
| `QuadInst` | rectangular blocks, rounded corners, glass/vibrancy | `vs` + `quad_fs` / `vibrancy_fs` |
| `TriInst` | triangles (custom shapes) | `tri_fs` |
| `TextRun` + `text_bytes` | text (glyph indices + atlas coordinates) | `glyph_fs` |
| `StrokeInst` | strokes | `stroke_fs` |
| `ImageInst` | images | `image_fs` |
| `ClipRect` | clip rectangles | not drawn itself; applies to the paths above |

Text layout belongs to the atlas side (`UiText` produced by `text_win.c`); the backend only does **sampling and upload**, never re-layout.

### R4 Bring the shaders down to SM 5.0

The existing shaders are compiled to DXIL by `dxc -T vs_6_0 / ps_6_0`, which D3D11 cannot consume.

`shaders.hlsl` must be compiled to SM 5.0 DXBC with `fxc` and embedded as a header. Six pixel-shader entries:

```
quad_fs / vibrancy_fs / tri_fs / glyph_fs / stroke_fs / image_fs
```

If SM6-only syntax blocks compilation, record the exact error and estimate the rewrite size.

### R5 Packaging and swap-in

Fork the upstream repo and make two changes:

1. add `pkg/ui/win/d3d11_win.c`
2. in `pkg/ui/package.blood`, replace `win/d3d12_win.c` with `win/d3d11_win.c` in the Windows `c_sources`

**Change nothing else**, so the conflict surface against upstream stays minimal.

## 4. Non-goals

- No changes to any `.blood` code in `pkg/ui`
- No new visual effects; not trying to look better than the D3D12 version
- No rewriting of window, IME, text layout or accessibility (all reused from the official implementation)
- Not trying to beat D3D12 in performance; the goal is **usable**, and clearly faster than WARP
- No PR to upstream (it does not accept external PRs); an issue only after verification passes

## 5. Hard constraints

1. **The target hardware is D3D feature level 11_0 only**; no plan may depend on FL 11_1+ features (logical ROPs, independent blend factors)
2. **No RAM upgrade** — this machine has a single 8 GB DDR3-1600 module in single-channel mode, and that will not change; optimisation must happen in software
3. **Verification must be self-evident from the program** — frame times and pixel differences need numbers, not eyeballing
4. **No impact on existing projects** — this project is independent of myzig/watchTV and other repos, and references upstream source read-only
5. **No concurrent compilation during GPU rendering** — this machine has two cores and has previously frozen and rebooted when software decoding ran alongside a build

## 6. Acceptance criteria

In order; do not start the next until the previous passes:

| # | Criterion | How it is judged |
|---|---|---|
| A1 | all 6 shader entries compile to SM 5.0 with `fxc` | zero compile errors, .cso produced |
| A2 | `d3d11_win.c` compiles and matches `ui_win.h` exactly | zero warnings (including `/W4`) |
| A3 | headless mode produces an image | `ui_gpu_save_png` writes a PNG with the right dimensions |
| A4 | pixel-identical to the D3D12 version | same scene rendered by both, per-pixel diff, difference rate < 0.1 % |
| A5 | official smoke tests pass | `smoke_win.c` and `smoke_shell_win.c` run through |
| A6 | a real window shows content without dropping frames | 1366×768, static UI frame time < 16.7 ms, with measured numbers |

## 7. Known risks

| Risk | Impact | Response |
|---|---|---|
| shaders use SM6-only syntax | R4 doubles | verify with A1 first; reassess only if it fails |
| `ui_win.h` interface drifts upstream | the fork must follow | track only this one header; bounded cost |
| no Windows SDK on this machine, hence no `fxc` | shaders cannot be compiled | use the system `d3dcompiler_47.dll` + a small program calling `D3DCompile`, or install only the SDK component |
| D3D11 driver quality on VLIW4 | unknown rendering errors | built-in pixel diffing, located one by one |
| single-channel memory bandwidth | large translucent/blurred areas drop frames | product optimisation, does not block backend acceptance |

## 8. Relationship to upstream

- Upstream does not accept external PRs, but does accept issues carrying patches
- This project is an "external fork experiment" and does not expect to be merged
- If verification succeeds it becomes evidence for an issue: **proof that the Windows backend really is replaceable**, which pushes for making `c_sources` selectable
