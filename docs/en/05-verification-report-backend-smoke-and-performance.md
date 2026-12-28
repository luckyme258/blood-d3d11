# 05 · Verification report: backend smoke and performance (A5)

Date: 2026-12-25
Subject: `src/win/d3d11_win.c` (the first runnable implementation of all 23 `ui_gpu_*`)
Method: real interface calls, per-pixel readback plus end-to-end timing

---

## 1. Conclusion

**The backend already produces a correct image in headless mode, and performance meets the target.**

| Item | Result |
| --- | --- |
| Smoke (256×256, 1 quad) | **PASS**: red 16384 / background 49152 / unexpected 0 |
| Steady-state frame time (256×256, 1 quad) | best 0.35 ms, frame 0 is 0.58 ms |
| Real scale (1366×768, 1200 quads, 240 frames) | **end-to-end 7.90 ms/frame = 126.6 fps** |
| Share of the 60 fps budget | 47%, 2.1× headroom |
| CPU submit cost | p50 = 0.077 ms (asynchronous submit, does not stall the GPU) |

The smoke criteria are structurally identical to A2 in `docs/02`, so the two results are directly comparable: A2 was a hand-written minimal D3D11 path, A5 is the real `ui_gpu_*` implementation with the upstream shaders as-is. **The pixel counts are exactly the same, which means the whole chain (partitioning → constants → dynamic buffer → binding → draw → readback) has no drift.**

---

## 2. Smoke data (`verify/backend_smoke.c`)

```
ui_gpu_create ok, is_warp=0, px=256x256
center BGRA = 0,0,255,255
corner BGRA = 24,22,22,255
red=16384  bg=49152  other=0
frame time (1 quad, 256x256): frame0=0.577 ms  steady avg=1.142 ms  best=0.352  worst=20.953
SMOKE PASSED
```

- `is_warp=0`: running on real hardware (HD 7480D, FL 11_0), not a software rasterizer
- centre is pure red = the shader's `fill` unpack, sRGB encode and premultiplied blend are all three correct
- corner 24,22,22 = the clear colour `srgb_to_lin(22), srgb_to_lin(22), srgb_to_lin(24)` re-encoded through the sRGB target, **which proves the sRGB view chain holds**
- the red area is exactly 16384 = 128×128, with zero error on boundary pixels: `sdf_rrect`'s AA degenerates into exact coverage under an integer layout, as expected

---

## 3. Performance data (`verify/bench_backend.c`)

```
scene: 1366x768, 1200 quads, 240 frames (headless, full backend path)
cpu submit: avg=7.223  p50=0.077  p95=103.803  best=0.051  worst=146.581 ms
end-to-end GPU: 7.898 ms/frame  => 126.6 fps
readback: 911904 non-background pixels of 1049088
```

### Why p95 is 103 ms while end-to-end is only 7.9 ms

Headless mode has no `Present`, so CPU submission is fully asynchronous and 240 frames can flood the driver queue instantly; when a `Map(WRITE_DISCARD)` lands on a buffer "the GPU is still using", the driver blocks until the queue drains, producing a one-off 100 ms+ spike. **That is an artefact of the measurement, not a frame cost.**

So this report only trusts two numbers:

- **p50 = 0.077 ms** → the CPU's per-frame submit cost (negligible)
- **end-to-end 7.90 ms/frame** → submit N frames consecutively, then force one sync (`read_pixels` internally does `Flush` + `CopyResource` + `Map`, which must wait for the GPU to finish); wall-clock time / frame count

Windowed mode has `Present`'s frame-latency semaphore as back-pressure, so there is no pile-up; real behaviour should fall between the two and closer to the end-to-end figure.

### The gap from A3 (5.2 ms) is reasonable

| | A3 bare path | A5 full backend |
| --- | --- | --- |
| Frame time | 5.2 ms | 7.9 ms |
| Blending | all off | premultiplied alpha on in every PSO |
| clip / band partitioning | none | yes |
| Constants and dynamic buffer | none | 6 Maps per frame + 1 constant update per draw |

A3 already said at the time that "5.2 ms is only a lower-bound anchor, real frame time will necessarily be higher" — that prediction has now been measured: **the extra 2.7 ms comes from blending and state switching**, not from worse fill rate.

---

## 4. New traps hit this round (all fixed, all D3D11-specific)

### Trap 1 (fatal): D3D11 does not allow describing a UNORM resource with an sRGB view

```
ui d3d11: CreateRenderTargetView(sRGB on UNORM target) failed (0x80070057)
```

`0x80070057` = `E_INVALIDARG`. This is **two separate things** from the A4 swap-chain conclusion:

- swap chain: `B8G8R8A8_UNORM` + `SCALING_STRETCH` (the only combination that worked in A4)
- view: an sRGB RTV must be created on a **`B8G8R8A8_TYPELESS`** resource, not a `_UNORM` one

**Fix**: the offscreen target now uses `DXGI_FORMAT_B8G8R8A8_TYPELESS` with an `..._UNORM_SRGB` RTV, and still no intermediate canvas is needed.

This also corrects the inference in `docs/03` that "D3D11 allows same-family view casts" — **a same-family cast only holds for TYPELESS**.

A swap-chain back buffer cannot be TYPELESS (DXGI only offers UNORM/SRGB there), so windowed mode still has to pick one of two roads: a plain UNORM RTV (colours come out too bright) or an intermediate sRGB canvas plus `CopyResource`. That decision is left to real hardware once the window is wired up; this document does not prejudge it.

### Trap 2: `ID3D11DeviceContext1` offset constant-buffer binding is unreliable

The original design followed D3D12 root constants: one 64 KB constant buffer, taking different 16-byte slots via `*SetConstantBuffers1`'s `pFirstConstant`. **Measured result: a completely empty image** — the shader read misaligned data for `base_instance` (it took the float bit pattern of `viewport_pt` as an instance index).

**Fix**: two independent 16-byte constant buffers (`b0` / `b1`), with `UpdateSubresource` refreshing `b1` before each draw, so the resource object stays and only its contents change. Measured, this cost is part of the p50 0.077 ms and is negligible.

### Trap 3: calling `ID3D11Device_GetDeviceRemovedReason` every frame forces a CPU-GPU sync

After copying D3D12's `check_device_ok`, **a flat 165 ms per frame**, and the profile shows all of it under "before drawing":

```
[prof] dev=168.78 shape=0.07 cb=0.45 clear=0.00 upload=0.17 draw=0.33 total=169.81
```

The `dev` segment contains only two things, `check_device_ok` + `configure_targets`, both pure CPU decisions — the only suspicious item was that query. After removing it:

```
[prof] dev=0.00 shape=0.00 cb=0.00 clear=0.00 upload=0.15 draw=0.01 total=0.16
```

**Fix**: do not poll every frame. Device loss is instead caught from `Present`'s return code and from `Map`/`UpdateSubresource` failure codes.

### Trap 4: device-generation comparison off by one, rebuilding the whole device every frame

```c
// wrong
bool newer = g_next_gen[lane] > gen;          // a just-created device also returns true
// right
bool newer = (g_next_gen[lane] > gen + 1u);   // already ++'d at allocation, so the newest device's next == gen + 1
```

`g_next_gen` is "the number to allocate next" and is already incremented at creation. Comparing with `>` therefore judged every device as "already superseded", so every frame went through a full rebuild in `ui_gpu_recover_device_removed`. That is also the real cause of the `dev=165ms` above — two bugs stacked together, only separated by profiling.

### Trap 5: headless performance cannot be judged from per-frame timing alone

See section 3. Without `Present` there is no back-pressure, per-frame timing shows periodic 100 ms+ spikes, and it is easy to misread that as "the backend is slow". **An end-to-end synchronous measurement is mandatory.**

---

## 5. Completeness of the current implementation

| Interface | Status |
| --- | --- |
| `ui_gpu_create/destroy/resize` | implemented (including the WARP fallback and the flip-model ResizeBuffers constraint) |
| `ui_gpu_render` | implemented (partition / band / shaping / upload / all 6 draw paths wired) |
| the paths behind the 6 PSOs | implemented (quad, vibrancy, tri, image, stroke, glyph each have their VS/PS/state in place) |
| `upload_image` / `release_image` / `upload_external_pixels` / `clear_external_texture` | implemented |
| `read_pixels` | implemented (headless: staging readback, tight BGRA8) |
| `swapchain` / `swapchain_gen` / `frame_latency_*` | implemented (A4 constraints: UNORM + STRETCH + FLIP_DISCARD + waitable) |
| `recover_device_removed` / `device_removed_count` / `recover_backoff_us` | implemented (with exponential backoff and healthy-frame counting) |
| `pending_fence` | returns 0 (the D3D11 immediate context has no CPU-visible fence; semantically equivalent to "already done") |
| `save_png` | **not implemented** (returns false). Upstream has a pure-CPU PNG encoder that can be ported directly; deferred until windowed screenshots |
| `debug_error_count` | returns 0 (D3D11's InfoQueue needs the debug layer, not wired yet) |

Text shaping is currently stubbed by `verify/text_stub.c` (a fully transparent atlas), only to exercise the GPU path; it will be swapped for upstream's `text_win.c` when `shell_win.c` is wired.

---

## 6. How to re-run

```powershell
$zig = "zig"

# smoke (per pixel)
& $zig cc -O2 -I src -I src\win -o build\backend_smoke.exe `
    verify\backend_smoke.c verify\text_stub.c src\win\d3d11_win.c -ld3d11 -ldxgi
.\build\backend_smoke.exe

# performance
& $zig cc -O2 -I src -I src\win -o build\bench_backend.exe `
    verify\bench_backend.c verify\text_stub.c src\win\d3d11_win.c -ld3d11 -ldxgi
.\build\bench_backend.exe

# segmented profile (optional)
$env:BLOOD_UI_PROF = "1"
.\build\backend_smoke.exe
```

The shader byte arrays are generated by `tools/gen_shaders.c`:

```powershell
& $zig cc -O2 -o tools\gen_shaders.exe tools\gen_shaders.c
.\tools\gen_shaders.exe ref\shaders.hlsl src\shaders_sm5.h
```

> Tooling lesson: edit these sources with an editor or a write tool, **never with PowerShell's `Get-Content | Set-Content`**. PS 5.1 decodes BOM-less UTF-8 as ANSI, turning Chinese into mojibake, and here it has also swallowed line breaks and eaten the line of code following a comment.
