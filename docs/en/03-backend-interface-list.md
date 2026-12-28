# 03 · Backend interface list: 23 `ui_gpu_*` mapped to D3D11

Date: 2026-12-25
Basis: upstream `pkg/ui/win/ui_win.h`, `pkg/ui/win/d3d12_win.c` (2,162 lines), `pkg/ui/package.blood`, `pkg/ui/mac/ui_types.h`

---

## 0. First, correct a number

Earlier notes said "18 `ui_gpu_*`"; the real count is **23**. Confirmed by checking every function exported from `ui_win.h` against `d3d12_win.c`.

```
create  destroy  resize  pending_fence  set_icon_run_prefix  render
register_face  upload_image  release_image  upload_external_pixels
clear_external_texture  text  read_pixels  save_png
swapchain  swapchain_gen  frame_latency_handle  note_frame_latency_ready
is_warp  device_removed_count  recover_backoff_us  recover_device_removed
debug_error_count
```

The 5 extra functions beyond "18" are all device-recovery and diagnostics (`frame_latency_handle`, `note_frame_latency_ready`, `is_warp`, `device_removed_count`, `recover_backoff_us`, `recover_device_removed`, `debug_error_count`). This does not change the effort estimate, but the interface list must be 23.

---

## 1. Blast radius (verified, tiny)

In the `windows` section of `pkg/ui/package.blood`, only two places:

```diff
- c_sources: [..., "win/d3d12_win.c", "win/text_win.c", "win/shell_win.c", "win/uia_win.c"]
+ c_sources: [..., "win/d3d11_win.c",  "win/text_win.c", "win/shell_win.c", "win/uia_win.c"]
- libs: ["d3d12", "dxgi", "dwrite", ...]
+ libs: ["d3d11", "dxgi", "dwrite", ...]
```

`c_flags` stay as they are, and `-DCOBJMACROS` is especially useful here — it lets C code call COM through macros such as `ID3D11Device_CreateBuffer(dev, ...)` instead of hand-writing vtable slots (MyZig hit "one wrong vtable slot and it crashes"; COBJMACROS sidesteps that).

---

## 2. D3D12 → D3D11 concept mapping

| In D3D12 | D3D11 counterpart | Impact |
| --- | --- | --- |
| Root signature (5 params) | **Does not exist**; just `VSSetConstantBuffers` / `PSSetShaderResources` / `PSSetSamplers` | Shorter code, but you must guarantee b0/b1/t0..t7/s0..s1 are bound correctly every frame |
| Descriptor heap (SRV table) | **Does not exist**; bind SRV pointers directly | A few extra CPU calls per frame, negligible |
| 6 PSOs | 6 groups (VS + PS + BlendState + RasterizerState + DepthStencilState, InputLayout always NULL) | D3D11 keeps state separate; raster/depth can be shared, only blend needs 2 copies |
| Command list + allocator + fence ring | **Immediate context** | 3 rings gone, fence management gone, code volume drops off a cliff |
| Resource barrier | **None** (the D3D11 runtime handles hazards implicitly) | No hand-written transitions for upload/sample/RT switches |
| Root constants (b1, 4×32bit) | **Constant buffer** b1, 16 bytes | D3D11 has no root constants, so it must go through a CB |
| Swapchain Present(1,0) | `Present(1,0)` identical | Same |
| `B8G8R8A8_UNORM_SRGB` RTV | See trap A in §8, **cannot be given to the swapchain directly** | The biggest trap in this project |

Net effect: the D3D11 backend will be much shorter than `d3d12_win.c`, because barriers, descriptor heaps and command lists all disappear. But **not one line of drawing logic changes** — partitioning, banding, sorting and the instance-offset semantics of `DrawInstanced` are identical.

---

## 3. Pipeline state (copied field by field from `make_pso`)

```
BlendEnable            = TRUE (all 6 PSOs enable it)
plain PSO:
  SrcBlend             = ONE
  DestBlend            = INV_SRC_ALPHA
  SrcBlendAlpha        = ONE
  DestBlendAlpha       = INV_SRC_ALPHA
  BlendOp / BlendOpAlpha = ADD
vibrancy PSO:
  SrcBlend             = ZERO        ← the only difference
  SrcBlendAlpha        = ZERO
  DestBlend(Alpha)     = INV_SRC_ALPHA
RenderTargetWriteMask  = ALL
SampleMask             = UINT_MAX
FillMode               = SOLID
CullMode               = NONE
FrontCounterClockwise  = FALSE
DepthClipEnable        = FALSE
DepthEnable            = FALSE
StencilEnable          = FALSE
PrimitiveTopologyType  = TRIANGLE
NumRenderTargets       = 1
RTVFormat[0]           = B8G8R8A8_UNORM_SRGB
SampleDesc             = {1, 0}
```

D3D11 counterparts: **2 BlendStates** (plain / vibrancy), **1 RasterizerState**, **1 DepthStencilState (all off)**, InputLayout passed as `NULL`.

Note the blending is **premultiplied alpha** (`ONE / INV_SRC_ALPHA`), not `SRC_ALPHA / INV_SRC_ALPHA`. The shader output is already premultiplied; this must not be changed.

---

## 4. Resource binding table

| Slot | Contents | Struct / format | Update rate |
| --- | --- | --- | --- |
| b0 | `FrameUniforms` | 16B: `viewport_pt(float2)`, `scale(float)`, `frame_ix(u32)` | per frame |
| b1 | `DrawCB` | 16B: `base_instance`, `clip_count`, `image_flags`, `draw_pad` | **per draw** |
| t0 | `QuadInst` | 80B × MAX_QUADS(4096) | per frame |
| t1 | `TriInst` | 64B × MAX_TRIS(4096) | per frame |
| t2 | `GlyphInst` | 32B × MAX_GLYPHS(32768) | per frame |
| t3 | `ClipRect` | 32B × MAX_CLIPS(16384) | per frame |
| t4 | `StrokeInst` | 64B × MAX_STROKES(4096) | per frame |
| t5 | `ImageInst` | 64B × MAX_IMAGE_INSTS(1024) | per frame |
| t6 | glyph atlas | `R8_UNORM` 2048×2048 | dirty-row upload |
| t7 | image texture | `R8G8B8A8_UNORM(_SRGB)` | on demand + dummy fallback |
| s0 | glyph sampler | `MIN_MAG_MIP_POINT` + `CLAMP` | once |
| s1 | image sampler | `MIN_MAG_MIP_LINEAR` + `CLAMP` | once |

**Two easy mistakes**:

1. **s0 must be POINT**, not LINEAR. The glyph atlas needs nearest-neighbour sampling to stay crisp; my A1 verification program bound LINEAR for convenience, and the real backend must not.
2. **t7 needs a dummy texture**. Upstream uses `SRV_SLOT_DUMMY` because `image_fs` declares t7, and some drivers warn or even crash at draw time when it is unbound. In D3D11, binding a 1×1 texture is enough.

Struct layouts are pinned by `_Static_assert` in `mac/ui_types.h`; include that header instead of redefining them.

---

## 5. The six draw paths

| PSO | VS / PS | Instance buffer | Special handling |
| --- | --- | --- | --- |
| quad | `quad_vs` / `quad_fs` | t0 | group **contiguously** by `kind == 1` (vibrancy), switch PSO once per group |
| vibrancy | `quad_vs` / `vibrancy_fs` | t0 | same, only the PSO switches to ZERO blending |
| tri | `tri_vs` / `tri_fs` | t1 | — |
| glyph | `glyph_vs` / `glyph_fs` | t2 | drawn band by band |
| stroke | `stroke_vs` / `stroke_fs` | t4 | drawn band by band |
| image | `image_vs` / `image_fs` | t5 | group **contiguously** by `image` id, switch t7's SRV and set `image_flags` (premul bit) per group |

Uniform call shape:

```c
DrawInstanced(6, count, 0, first);   // startVertex=0, startInstance=first
```

`first` goes through `StartInstanceLocation`, and the shader computes `iid = base_instance + inst_id`. **D3D11's `DrawInstanced` supports a non-zero `StartInstanceLocation` but requires feature level ≥ 11_0** — this machine is exactly 11_0, so it works. This must be remembered: dropping to FL 10_1 would break this instance-offset scheme.

Within each layer (base / overlay) the order is fixed: **quads → tris → images → strokes → glyphs**, looping over bands.

---

## 6. The 23 functions, one by one

| Function | D3D11 implementation notes | Difficulty |
| --- | --- | --- |
| `create` | `D3D11CreateDevice` (FL 11_0 preferred, `D3D_DRIVER_TYPE_WARP` when `prefer_warp`) + build all 6 shader/state groups + all instance buffers + atlas textures + target | rework (headless skeleton exists) |
| `destroy` | Release every COM object + `free` | direct |
| `resize` | Rebuild target texture/RTV/swapchain; **under the flip model `ResizeBuffers` must use the same buffer count as creation** (trap 12); skip when the client area is 0 while minimised (trap 13) | rework |
| `pending_fence` | D3D11 has no fence ring; use `D3D11_QUERY_EVENT` or just return 0 ("already done") | simplified |
| `set_icon_run_prefix` | Plain field assignment, consumed and cleared at the top of `render` | direct |
| **`render`** | The core: partition → build instances → upload → bind state → two layers × per-band draws → Present. **Partition/sort/band logic reuses `ui_clips.h` unchanged** | rework (largest single piece, 358 lines) |
| `register_face` | Forward to `ui_text_register_face(g->text, ...)` | direct |
| `upload_image` | Create `R8G8B8A8` texture + SRV, store at `images[image-1]` | direct |
| `release_image` | Release texture + SRV, clear the slot | direct |
| `upload_external_pixels` | Create/update external texture slots (NV12 etc.), record `premul` | rework |
| `clear_external_texture` | Release the slot | direct |
| `text` | `return g->text` | direct |
| `read_pixels` | headless: `CopyResource` into staging + `Map` (skeleton works); window mode: render offscreen then read | **verified** |
| `save_png` | Reuse upstream's PNG encoder (`PngBitW` from line 1906 of `d3d12_win.c`) | copy over |
| `swapchain` | Return `IDXGISwapChain3*` (DXGI is shared) | direct |
| `swapchain_gen` | Monotonic counter, ++ on rebuild | direct |
| `frame_latency_handle` | Waitable object: `DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT` on `CreateSwapChainForHwnd` | rework |
| `note_frame_latency_ready` | Field assignment | direct |
| `is_warp` | `shared->is_warp` | direct |
| `device_removed_count` | Counter | direct |
| `recover_backoff_us` | Exponential backoff 50 ms → 2000 ms | direct |
| `recover_device_removed` | Rebuild device and all resources; the atlas needs `ui_text_mark_all_dirty` | rework |
| `debug_error_count` | D3D11 has no InfoQueue; return 0 (or read the `D3D11_CREATE_DEVICE_DEBUG` message callback) | may stay empty |

**"direct" = a dozen lines; "rework" = real work but a clear path; nothing needs a redesign.**

---

## 7. Upstream files to reuse verbatim (not one character changed)

| File | Role | Why not touch it |
| --- | --- | --- |
| `win/ui_clips.h` | `ui_partition_*_banded`, `ui_band_mask_*`, `ui_run_band`, `ui_stroke_band` | Pure-CPU partition/band algorithms, entirely graphics-API agnostic; changing them creates a fork |
| `win/text_win.c` | DirectWrite rasterisation + 2048² R8 atlas + shaping cache | Nothing to do with D3D; it only talks through `ui_text_*` |
| `win/shell_win.c` | window, IME, DComp, event pump (156 KB) | Only calls `ui_gpu_*`, does not care whether the backend is 11 or 12 |
| `win/uia_win.c` | accessibility | same as above |
| `linux/wayland_stubs.c` | cross-platform stub symbols | must be compiled along |

Which means **the D3D11 backend only rewrites one file, `d3d12_win.c`**; the other four compile unchanged.

---

## 8. Three traps already known to blow up (from MyZig's measurements on this same machine)

The user has a complete D3D11 implementation and a 138 KB trap log in `<upstream-checkout>`; three of its entries apply directly to this machine, and **they are the part this project should absorb first**.

### Trap A (fatal): this machine's driver rejects sRGB swapchain formats, and only accepts STRETCH

The measured environment is exactly the same one (AMD HD 7480D):

> Under the flip model, `R8G8B8A8_UNORM_SRGB` / `B8G8R8A8_UNORM_SRGB` × `SCALING_NONE`/`STRETCH` × `FLIP_SEQUENTIAL`/`FLIP_DISCARD`: **all eight combinations return `0x887A0001` (DXGI_ERROR_INVALID_CALL)**; the two UNORM variants pass all eight.

**A4 re-measurement (`04-验证报告-swapchain.md`): there are two restrictions, and they are independent.**

| Constraint | Measured |
| --- | --- |
| sRGB formats | `*_UNORM_SRGB` **rejected 0/32** |
| `DXGI_SCALING_NONE` | **rejected 0/32** |

The only usable shape: `B8G8R8A8_UNORM` (or `R8G8B8A8_UNORM`) + `SCALING_STRETCH` + `FLIP_DISCARD/FLIP_SEQUENTIAL` + 2/3 buffers.

**Main route (copy upstream; A4 already proved it matches)**:

1. swapchain `B8G8R8A8_UNORM` + `STRETCH` + `FLIP_DISCARD`
2. describe the back buffer with a `B8G8R8A8_UNORM_SRGB` **view** for the RTV — **but D3D11 requires that view to sit on a `B8G8R8A8_TYPELESS` resource** (A5: a UNORM resource + sRGB view returns `0x80070057`)
3. PSO/OM target sRGB
4. the offscreen target therefore always uses a TYPELESS resource; no intermediate canvas needed

**Fallback route (only when the view cast fails or colours are visibly off)**: build your own `R8G8B8A8_UNORM_SRGB` persistent canvas → draw → `CopyResource` into the UNORM back buffer. MyZig already verified this path.

**headless is unaffected** — an offscreen RT is not a swapchain, so it can use sRGB directly. The A2/A3 conclusions still hold.

**One environment trap on the side (must read)**: the agent process here runs in **Session 0** (`whoami` = `nt authority\system`) while DWM lives in session 1. In Session 0 every swapchain returns `0x887A0022` (`DXGI_ERROR_NOT_CURRENTLY_AVAILABLE`), **independent of format — if everything returns this code, it is a session problem**. Window-related verification must launch across sessions with `verify/session1_run.exe`.

### Trap B: flip triple buffering + only forwarding this frame's dirty region = ghosting after scrolling

The flip model rotates 3 back buffers. Copying only this frame's dirty region into "the current one" leaves the other two showing the old picture, and `Present` puts the old picture on screen.

Countermeasure: **keep one "dirty region accumulated since the last present" ledger per back buffer**, fill in the rest and clear before presenting; when the whole screen is repainted, mark all three as missing the full frame. This trap only bites when doing partial-redraw optimisation, but the ledger has to be reserved in the structure now.

### Trap C: batch glyph uploads to the atlas packing granularity

Uploading glyph by glyph with `UpdateSubresource` costs 300 calls on a cold start. The correct granularity is "one shelf at a time" — glyphs are packed per shelf, all sharing the same top `y`; sort by `y`, then `x`, and merge blocks with the same `y` and a horizontal gap ≤ 4 into one strip. Measured: 300 calls drop to 7, at the cost of +50 % upload volume (74 KB).

Two implementation points: `UpdateSubresource`'s `SrcRowPitch` can point straight at atlas memory (pitch = atlas width × 4), so no contiguous staging buffer is needed; and the flush must happen **before** the "early-out when this frame has no dirty region" check.

---

## 9. A3's performance conclusion must be corrected

A3's 5.2 ms is a **no-blending** path, while upstream actually **enables `ONE/INV_SRC_ALPHA` blending in all 6 PSOs**, and the RT is sRGB (which costs encoding work). Therefore:

- **the real frame time is certainly above 5.2 ms**; how much above needs a re-measurement once the backend works
- 5.2 ms can only serve as "the lower bound for geometry plus the instanced pipeline", not as a frame-budget baseline
- how much of the 16.7 ms budget for 60 fps is left is currently unknown

This was already written into `02-验证报告-headless.md` as a boundary note, but at the time it looked "optional" when it is in fact "required" — the severity must be raised.

---

## 10. Implementation order

1. ~~`swapchain` format feasibility probe~~ **done (A4, see `04-验证报告-swapchain.md`)**. Conclusion: UNORM + STRETCH is the only usable shape and it matches the upstream configuration; windows cannot be tested from Session 0, so cross-session launch is required.
2. **Complete the headless path** (next step): wire `ui_clips.h` partitioning + the 6 paths + the real atlas onto the verified skeleton, get it running, then attach the window.
3. **HWND swapchain**: UNORM back buffer + sRGB RTV view; only fall back to the canvas route if that fails.
4. **DComp surface**: transparent clear + `SwapChainForComposition` (A4 already proved composition works in session 1).
5. **`recover_device_removed`** and the waitable object to close it out.

## 11. The 3 hot-reload ABIs master added (added 2026-12-26)

Upstream master added 3 more `ui_gpu_*` at `ref/ui_win.h:197-203`, and this backend implements them (an increment on top of the original 23; the counting convention stays 23+3):

| Function | Where it lands on the D3D11 side |
| --- | --- |
| `ui_gpu_set_shader_ready_cb` | callback once the worker thread's state lands (`UiGpu.shader_cb`) |
| `ui_gpu_reload_shaders_async` | copy the sources to the heap + worker compiles 11 entry points, the newest request supersedes older ones |
| `ui_gpu_shader_reload_status` | pack gen + state << 32 + elapsed_ms << 36 + msg_len << 52 and return it |

Differences: the compile targets are `vs_5_0`/`ps_5_0` (upstream writes 5.1; this machine only does SM5), and the candidates are swapped into `UiWinShared`'s 11 shader slots at the start of the next frame on the UI thread (this backend has no PSOs). Criteria and numbers in `24-D11适配-HLSL热重载.md`.
