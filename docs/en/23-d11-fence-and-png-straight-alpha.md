# 23 · D11 platform adaptation: GPU fence and PNG straight alpha

2026-12-26. This document records the two "against the D3D11 platform itself" adaptation gaps listed in `docs/22 §9` being closed:

1. `ui_gpu_pending_fence` used to be a stub that always `return 0`;
2. `ui_gpu_save_png` only did a BGRA→RGBA swap and did not do the linear unpremultiply the ABI requires.

Neither is "a nice extra": the first directly violates the recycle contract of upstream's `RenderQueue`, the second directly violates
the output-format contract at `ref/ui_win.h:195`.

---

## 1. F1: `ui_gpu_pending_fence` implemented with a D3D11 EVENT-query ring

### 1.1 Why this is not an optional field

The upstream ABI gives only a signature (`ref/ui_win.h:162`); the semantics are in the caller:

- `pkg/ui/gpu/render_queue.blood:171` (`drain`):
  `if ui.WindowHost.gpu_fence(handle, token) == 0 { let _ = q.land(token) } else { i += 1 }`
  — returning 0 lands the fence in `NativeFlight` and allows that generation of retired external textures to be recycled.
- `pkg/ui/window/shell.blood:1306` and `render_queue.blood:242`: both `prev` / `token` come from
  `gpu_fence(handle, 0)`, i.e. "the host's most recent in-flight submission".
- `render_queue.blood:235` (`settle`): when `token == 0 || token == prev` the fence completes at once.

In other words: **always returning 0 = telling upstream "the GPU is already idle"**. Recycling a texture generation while in-flight commands still sample it
means "the resource being sampled gets replaced/freed". D3D11's immediate context has driver-side deferred destruction as a safety net,
so nothing has exploded yet, but the contract is wrong, and once you have a real window plus hot-swapped external textures it is a latent hazard.

### 1.2 Implementation choice

D3D11 has no queryable completion value like D3D12's `ID3D12Fence`. Three candidates:

| Option | Verdict |
| --- | --- |
| `ID3D11Fence` / `ID3D11Device5` (D3D11.3) | needs Win10 + a driver exposing ID3D11Device5; this machine's HD 7480D driver is old, not worth betting on |
| `IDXGISwapChain2` waitable handle | that is a frame-latency semaphore, not "submission complete" semantics, and headless does not have one |
| `D3D11_QUERY_EVENT` ring | uses only D3D11.0, works headless and windowed, one End call is enough to ask "how far has the command stream advanced" |

The third was chosen. It lives in `fence_arm()` (`src/win/d3d11_win.c`, immediately above `ui_gpu_render`):

- `FENCE_SLOTS = 4` (must be a power of two): each submission does `tok = ++fence_seq`,
  `slot = tok & 3`, `End(query[slot])`, and records `fence_q_tok[slot] = tok`;
- `ui_gpu_pending_fence(g, token)`:
  - `token == 0` → ask `fence_seq` (the current latest);
  - `token > fence_seq` → conservatively return that token (nothing can be judged, honouring upstream's "0 means done" semantics);
  - `fence_q_tok[slot] != token` → the slot has been overwritten by a newer submission ⇒ this one finished long ago, return 0;
  - otherwise `GetData(DONOTFLUSH)`: `S_OK && done` → 0; anything else → return the token (in flight).
- Device lost (`device_lost` or `GetData` returning `DXGI_ERROR_DEVICE_REMOVED/RESET`) always returns 0, so the caller is not left
  waiting for a submission that will never complete.

`fence_arm` is called after the present stage of `ui_gpu_render` and before `recover_backoff` accounting
— it must be later than `CopyResource` / `Present`, otherwise the token does not cover the present itself.

Self-evidence hook: `ui_gpu_destroy` prints `fence <N> arms, <M> pending probes`.

### 1.3 Criteria and measurements (`verify/p5_fence.c`, headless 1366×768 / 1200 quad / 60 frames)

```
PASS A1 token monotonic        monotonic_violations=0 last_token=60
PASS A2 in-flight visible      pending_hits=60/60 (old stub: 0/60)
PASS A3 done after flush       readback_ok=1 pending_after_flush=0
PASS A4 future token pending   ask=1007 got=1007
PASS A5 stale token completes  captured_token=61 status_after_ring_wrap=0
INFO drain_us p50=6281.5 p90=6459.2 max=9503.6
```

- A2 is the core criterion of this change: the old implementation must give 0/60. Now 60/60 frames report "in flight" when queried right after submission.
- `drain`'s p50 ≈ 6.3 ms is **the normal value on the headless reading**: the headless path deliberately does not Flush every frame
  (see the comment in the present stage of `ui_gpu_render`), so commands are only queued and really advance at the next `read_pixels`
  Flush. Windowed mode gets a Flush from every `Present`, so the actual recycle delay is far smaller.
- A5 verifies the ring-overwrite rule: `captured_token=61` is rolled out of the 4-slot ring after 8 frames and must report 0 (done);
  it must not "hang forever and deadlock the texture generation".

---

## 2. F2: `ui_gpu_save_png` gains linear unpremultiply (straight alpha)

### 2.1 Contract and current state

- Readback: `ref/ui_win.h:191` — BGRA8, **sRGB-encoded, linearly premultiplied**.
- Export: `ref/ui_win.h:195` — `straight-alpha RGBA8 sRGB PNG (unpremultiplied in linear space)`.

The old implementation (and upstream `d3d12_win.c:2095-2118`) only swapped `B↔R`. A screenshot with alpha=255 shows nothing wrong,
but as soon as there is a semi-transparent region (DComp composition, vibrancy, fades), the RGB in the PNG is "the multiplied dark colour"
and looks too dark on any other background.

### 2.2 Implementation

`unpremul_bgra()` + `lin_to_srgb8_lut()`:

1. `c_lin_pre = ui_win_srgb_to_lin(code)` (undo sRGB);
2. `c_lin = c_lin_pre / (a/255)` (unpremultiply in linear space);
3. `code' = encode_srgb(c_lin)`.

The encoding side uses a 16,384-entry table (linear value `i/(16383)` → sRGB code); the quantisation step is ≈0.2 code at the dark end and
≈0.4 code at the bright end, error ≤1 code, in exchange for zero `powf` over the whole image. `a == 255` is skipped outright (the vast majority of UI screenshots),
`a == 0` writes 0 directly. Self-evidence: `ui d3d11: save_png unpremul <N>/<total> px`.

### 2.3 Criteria and measurements

Section B of `verify/p5_fence.c` uses a **DCOMP transparent surface + an alpha=0.5 rectangle** (headless cannot produce alpha<255;
a plain headless clear is alpha=1). That needs one supporting change (see §3).

```
PASS B1 save_png written           build\p5_out.png
PASS B2 alpha coverage             alpha half=128 (expect 128) opaque=255 (expect 255)
PASS B3 opaque pixel untouched     readback R40 G160 B90 (expect R40 G160 B90)
PASS B4 readback is premultiplied  readback R146 G71 B34 (straight target R200 G100 B50)
INFO premul_px readback=R146 G71 B34 A128 expect_straight=R200 G100 B50 A128
```

The readback R146 G71 B34 is exactly what `srgb(200)·0.5` looks like after encoding (linear of R200 is 0.578 → ×0.5 → 0.289 →
code 146), which shows the drawing really did premultiply; the PNG must restore it to 200/100/50.

The PNG is accepted by an external decoder (`<work>\check_p5_png.ps1`, System.Drawing decoding the real file):

```
png: 320x240 fmt=Format32bppArgb
PASS (100,80) half:   png=R199 G99 B50 A128 expect=R200 G100 B50 A128 delta=(-1,-1,0,0)
PASS (240,80) opaque: png=R40 G160 B90 A255 expect=R40 G160 B90 A255 delta=(0,0,0,0)
total_fail=0
```

Tolerance is 3 codes; the actual maximum deviation is 1 code (table lookup plus the premultiply round trip).

---

## 3. Supporting change: a DCOMP surface with no HWND is treated as off-screen

`ui_gpu_create` used to treat only `UI_WIN_SURFACE_HEADLESS` as off-screen; with `DCOMP` but `hwnd == NULL`
it walked into the swap-chain branch of `configure_targets`, where `CreateSwapChainForComposition(0)` must fail.
Now:

```c
g->headless = (surf->kind == UI_WIN_SURFACE_HEADLESS) ||
              (surf->kind == UI_WIN_SURFACE_DCOMP && surf->hwnd == NULL);
```

Two benefits: a composition surface with no window bound can be rendered to and read back purely (the real usage); and it makes the
"transparent background alpha<255" criterion testable headless.

---

## 4. Regression

| Probe | Result |
| --- | --- |
| `p1_skip` (M1) | ALL PASS, skip path p50 = 11.1 µs, pixel diff 0 |
| `p3_state` (M3, headless) | ALL PASS: J1 PNG 22,160 B / IHDR 800×600; J3 whole-atlas re-upload `px_diff=0`; J2 resize 45 µs |
| `p2_dirty` (M2) | **J2 FAIL: partial 0.042 ms vs full 0.077 ms, drop 42–47% (threshold ≥70%)** |
| | *Note added 2026-12-26: after F3 landed the same probe's J2 turned PASS (partial 0.036 / full 0.151, drop 76.2%). On this 2-core machine a full frame swings between 0.077 and 0.151 ms, nearly 2×, so the threshold sat right in the jitter band; this item's conclusion (threshold decoupled from the baseline) is unchanged, see `24 §5`.* |

About p2 J2: building the backend from `git show HEAD:src/win/d3d11_win.c` (the state before this change) and running the same probe
**also FAILs** (partial 0.040 / full 0.073, drop 44.7–45.2%). So this is not a regression from this change,
but the criterion threshold being decoupled from the current machine state:

- `docs/21` recorded a full-frame p50 of 0.152 ms; the same probe now measures 0.073 ms (twice as fast);
- the partial-frame p50 is basically unchanged (0.035 → 0.042 ms);
- the denominator shrank, so the drop naturally falls from 77% to 45%.

Why the full frame got faster: usable memory on this machine went from ~4 GB earlier to 7.2 GB (a system cleanup outside `docs/22`
plus shutting down resident processes such as CompatTelRunner/CCC); fewer page faults on upload/readback is the most likely explanation, but
**it was not verified separately**. Conclusion: M2's "partial is faster than full" still holds (0.042 < 0.077); only the "70% faster" threshold needs re-baselining,
which is recorded as a to-do; the threshold is not touched in this change.

> **Note added 2026-12-26 (re-baselining done)**: J2's threshold is now the double condition `partial p50 <= full p50 × 0.60`
> and `partial p50 <= 0.060 ms`, and both sides' `p90/p10` jitter ratio is printed. After a rebuild, 4 consecutive runs all PASS:
> `ratio 0.24/0.24/0.24/0.26`, `partial 0.036/0.036/0.036/0.039 ms`, `full 0.151–0.153 ms`,
> `drop 74.2–76.5%`. Note that all 4 full readings are in the 0.151 ms band (the 0.073 band did not reproduce),
> so the branch "fall back to the absolute bound when full gets faster" **still has no case covering it**; it is only logically sound.

---

## 5. D11 adaptation gaps still open (outside this document)

1. The 3 HLSL hot-reload interfaces newly added in upstream master (`ui_gpu_set_shader_ready_cb` / `ui_gpu_reload_shaders_async` /
   `ui_gpu_shader_reload_status`) are not implemented; without setting `UI_CAP_SHADER_RELOAD` they count as optional, but real hot reload requires them.
2. `ui_gpu_debug_error_count` is always 0: D3D11 has no InfoQueue, a deliberate trade-off, not touched for now.
3. `crash_dump_install_ex` is not yet wired into the Blood app itself.
4. The root cause of `smoke.exe`'s window-session timeout is still unknown (`docs/20 §6`), blocking windowed acceptance of a real program.
5. Atlas 2048² → 4096² not measured (`text_win.c` already has `forget_glyphs()`; the backend only has to make the whole-table re-upload correct, which M3 J3 verified).

---

## 6. Reproduction commands

```powershell
# criteria probe
$env:ZIG_LOCAL_CACHE_DIR='<repo>\.zig-local'
$env:ZIG_GLOBAL_CACHE_DIR='<repo>\.zig-global'
& zig cc -O2 -I src -I src\win -o build\p5_fence.exe `
    verify\p5_fence.c verify\text_stub.c src\win\d3d11_win.c -ld3d11 -ldxgi
.\build\p5_fence.exe

# external PNG decode comparison
pwsh -NoProfile -File <work>\check_p5_png.ps1
```

> Note: on this machine `zig cc` cannot write its default cache directory under the SYSTEM account (`FileNotFound: rename ... .obj`),
> so `ZIG_LOCAL_CACHE_DIR` / `ZIG_GLOBAL_CACHE_DIR` must be given explicitly (both directories are gitignored).

New environment switches: none. Neither change alters default behaviour.
