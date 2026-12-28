# 18 · Verification report: windowed GUI performance (P1)

- Date: 2026-12-25
- Code involved: `verify/bench_window.c` (new this round), `verify/bench_backend.c`, `src/win/d3d11_win.c`
- Conclusion: **full scene at 1366×768 / 1200 quads, windowed mode is locked to 60.5 fps by vsync with zero dropped frames over 240 frames; the GPU takes 8.3 ms per frame, 50% of the 60 Hz budget; CPU submit p50 0.148 ms, not a bottleneck**
- Nature: **measured on this machine** (A4-5300 / HD 7480D / 1366×768), run in the interactive session through `session1_run_cmd.exe`

---

## 1. Why windowed mode has to be measured separately

A3 (bare D3D11 path 5.2 ms/frame) and A5 (backend 7.90 ms/frame) both ran **headless**: with no `Present`
there is no back-pressure, submission can queue indefinitely, and `p95` shows a 100 ms+ artefact (recorded in `docs/02`).

Headless can answer "how long does the GPU take to finish this frame"; it cannot answer "what rhythm does the user's eye see".
Windowed mode measures the latter: `CreateSwapChainForHwnd` + `Present` + DWM composition.

## 2. Scene and method

| Item | Value |
| --- | --- |
| Window | `WS_POPUP` borderless pinned to the top, client area exactly 1366×768 (fills the panel, so no title-bar conversion error creeps in) |
| Scene | 40×30 = **1200 quads**, alternating two colours, covering the screen (pure fill-rate pressure, no blending, no text) |
| Path | the full backend `ui_gpu_render` (1200 quads go through `draw_quads` in batches), not bare D3D11 |
| Group A | submit 240 frames back to back, **no Sleep** → throughput, and whether Present creates back-pressure |
| Group B | `Sleep(16)` after each frame, 120 frames → per-frame front-end cost |
| Group C | `ui_gpu_read_pixels` on the final frame → so that "drew nothing" cannot measure as fast |

How it is run (the agent is in session 0 with no compositor, so this must cross sessions):

```powershell
.\verify\session1_run_cmd.exe "<repo>\build\bench_window.exe" "<repo>\build\bench_window_out.txt" 180
```

## 3. Measured numbers

### 3.1 Group A: consecutive submission (no artificial throttle)

```
per-frame : avg=16.521  p50=16.853  p95=26.014  min=1.616  max=28.942 ms
wall      : 3966.30 ms / 240 frames => 16.53 ms/frame => 60.5 fps
jank      : 0 frames over 33.4 ms (0.0%)
```

p50 at 16.85 ms and wall clock at 16.53 ms/frame is the 16.67 ms of 60 Hz — **Present is waiting for vsync**.

### 3.2 Group B: 60 fps cadence

```
per-frame : avg=1.099  p50=0.875  p95=1.314  min=0.758  max=19.031 ms
wall      : 3824.44 ms / 120 frames => 31.87 ms/frame
```

The `per-frame` column is **the true per-frame front-end cost**: p50 **0.875 ms**, p95 1.31 ms.

The 31.87 ms/frame in `wall` **is not a performance problem**: `Sleep(16)` actually sleeps about 31 ms at the default 15.6 ms system timer granularity.
So group B's fps (31.4) means nothing; only `per-frame` does. Running a true 60 fps cadence needs `timeBeginPeriod(1)`.

### 3.3 Group C: pixel check

```
911904 non-background pixels of 1049088 (86.9%)
```

Not an empty draw; the 8.3 ms is the cost of real drawing.

### 3.4 Headless comparison (same scene, `bench_backend.exe`)

```
cpu submit: avg=8.014  p50=0.148  p95=119.892  best=0.082  worst=166.401 ms
end-to-end GPU: 8.279 ms/frame => 120.8 fps
```

- `p50 0.148 ms`: CPU submission (including buffer Map/write/state switching) is only **0.9%** of the 60 Hz budget.
- `p95 119.9 ms`: the headless queueing artefact from lack of back-pressure, see `docs/02`; not performance.
- `end-to-end 8.279 ms`: submit 240 frames consecutively then force a sync; **this is the real per-frame GPU cost**.

## 4. Three conclusions

1. **Fill rate is the only bottleneck**: GPU 8.3 ms/frame (1366×768 × 1200 quads) against a 16.67 ms 60 Hz budget, roughly 50% used,
   leaving 8.4 ms for text, images and blending. Same direction as A3's "5.2 ms all spent in `quad_fs`".
2. **The CPU is not part of the bottleneck**: submit p50 0.148 ms, two orders of magnitude below the GPU; no matter how many more widget nodes are added, as long as the quad count does not explode,
   the GPU still tops out first.
3. **Present really is throttled by vsync** — see the revision below.

## 5. Revising a known limitation in `docs/11 §5`

`docs/11 §5` recorded at the time: "Present was not throttled by vsync (0.76–0.85 ms/frame)".

This round refutes it: in A8 the window did call `SetForegroundWindow`, but it was then interrupted by the screenshot process and did not use `WS_EX_TOPMOST`,
so it was in a **non-foreground / occluded** state and DWM gave no back-pressure; this round uses `WS_EX_TOPMOST` + `SetForegroundWindow` + borderless pinned to the top,
and group A lands steadily at 16.5 ms/frame = **60.5 fps, genuinely throttled**.

Therefore: **windowed frame time is usable as present performance**, provided the window really is in the foreground and visible.
That limitation in `docs/11 §5` is voided by this section (the original text is kept, with a note pointing here).

## 6. Memory (sampled in passing)

| Process | Peak working set | Peak private commit | Sampling |
| --- | --- | --- | --- |
| `bench_window.exe` (1200 quads, full-screen redraw) | **26.8 MB** | **31.5 MB** | 29 samples / 300 ms |
| `smoke.exe` (upstream full-feature sample 640×400, 600 frames) | **41.1 MB** | **46.7 MB** | 90 samples / 100 ms |

Two caveats:

- These are **sampled maxima**, not the process's `PeakWorkingSet64` counter; an instantaneous peak can fall between samples, so the order of magnitude is trustworthy and the absolute values are conservative.
- A good part of the working set is **shared file pages** of `d3d11.dll`/`dxgi.dll`/`dwmapi.dll`; private commit is what the process itself allocated.
  Of that, the atlas is a resident 2048×2048 `R8_UNORM` = **4 MB** (`UI_ATLAS_DIM`, `src/win/d3d11_win.c:48`).

## 7. Two tools added this round

1. **`verify/bench_window.c`** — the only difference from `verify/bench_backend.c` is the surface: `HEADLESS` becomes `HWND`,
   with the scene, frame count and statistics identical, so the numbers from the two sides can be read side by side.
2. **`UI_D3D11_DUMP_BMP=<absolute path>`** (`src/win/d3d11_win.c`) — writes `target_tex` back to disk as a 24-bit BMP when the first frame ends.
   Why it exists: a desktop screenshot (`GetDC(NULL)` + `BitBlt`) captures whatever window is on top when our window is occluded or the session has no DWM,
   whereas this path goes `target_tex → staging → CPU` and depends only on the pixels actually rendered on the GPU. Off by default; writes once when the environment variable is set.

## 8. Known limitations

- **Only 60 Hz was measured**: this machine's panel is 60 Hz; whether anything above 60 fps has a higher ceiling can only be inferred backwards from the headless 120.8 fps.
- **Group B's `Sleep(16)` granularity**: measuring a strict 60 fps cadence needs `timeBeginPeriod(1)`, not added this round.
- **One measurement-definition error in the probe itself (recorded honestly)**: the "B budget 99.1%" line printed by `bench_window.c` divides group A's wall clock by frame count,
  counting vsync waiting as render time, so that line's conclusion is wrong; the correct reading is group B's `per-frame p50 = 0.875 ms`.
  The line is kept as a record and will be fixed next time the probe is touched.
- **Blended paths not measured**: everything here is Opaque; premultiplied alpha (`ONE/INV_SRC_ALPHA`) and vibrancy (`ZERO/INV_SRC_ALPHA`)
  cost more fill rate, so a real UI's 8.3 ms will rise slightly.
