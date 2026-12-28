# 20 · M1 landing report: frame-to-frame diff + static-frame skip

> 2026-12-25. This document covers only M1 (the first slot of `docs/19` §5): what was done, how the
> criteria were met, what traps were hit, and what is left. The previous slot's documents are `docs/18` (P1 windowed performance) and `docs/19` (zfly comparison + the M1/M2/M3 roadmap).

## 1. One-sentence conclusion

**M1 is landed and all green**: a static frame (inputs byte-identical to the previous frame) is skipped whole — **120/120 frames with zero submits and zero Present** —
and the skip path is p50 **8.6 µs** (the budget booked earlier was 50 µs). After skipping 120 frames the readback matches "skip off, really draw 120 frames"
**byte for byte, diff 0** (4,196,352 B identical). Not one line of upstream Blood code changed; everything lives inside the backend.

| Criterion (`docs/19` §5, verbatim) | Measured | Verdict |
|---|---|---|
| Static 120 frames: 0 GPU submits and 0 Present | 120/120 frames return 0 | PASS |
| Readback vs forced full frames: per-pixel diff = 0 | 4,196,352 B identical, diff=0 | PASS |
| Per-frame diff p50 < 50 µs | p50 **8.6 µs** / p95 9.5 µs | PASS |
| `UI_D3D11_SKIP_STATIC=0` turns it off | with it off, 120/120 frames really draw | PASS |
| (new) changing one quad must redraw | 0 before → the changed frame redraws → the next one is 0 again | PASS |
| (new) an upload must invalidate the snapshot | forced redraw after the upload, the next frame skips again | PASS |

## 2. Implementation: what is compared, how, and when skipping is forbidden

**What is compared**: every input of a frame is flattened into one snapshot — 7 arrays (`quads`/`tris`/`runs`/`text`/`strokes`/`images`/`clips`,
each 8-byte aligned) plus a fixed header (6 counts, `icon_prefix`, `text_len`, `flags`, `sidebar_w_pt`).
Anything that does not enter this snapshot cannot change the picture — that is M1's premise of correctness.

**How it is compared**: **no hashing**. The snapshot of a 1200-quad scene is 96 KB; an SSE2 byte compare beats FNV and has no collision problem
(a collision here would mean "the picture freezes", a failure mode that is simply unacceptable).

**When skipping is forbidden** (all three must hold):

1. `have_prev` — the previous frame really finished drawing (any mid-way `return`/failure revokes it);
2. `prev_epoch == content_epoch` — nothing in between changed content without changing inputs;
3. the inputs are byte-identical.

All four entries behind rule 2 carry `content_touch()`: `ui_gpu_upload_image`, `ui_gpu_release_image`,
`ui_gpu_upload_external_pixels`, `ui_gpu_clear_external_texture`, `ui_gpu_register_face`;
`ui_gpu_resize` and `ui_gpu_recover_device_removed` set `have_prev = false` directly and bump the epoch.
One criterion, J6, uses "upload a 4×4 red block" to prove this chain is wired.

**What a skipped frame does**: nothing at all, just `return 0uLL`. No clear, no draw, no CopyResource, no Present.
`target_tex` still holds the previous frame's correct content, so `ui_gpu_read_pixels` stays correct after a skip (that is exactly how J3 passes).
**`ui_text_begin_frame` is deliberately not called**: touching the text engine's LRU ledger from the skip path would make the next real frame re-bake every glyph.

**Switch**: `UI_D3D11_SKIP_STATIC`, on by default, set to `0` to disable. Self-evidence: on destroy stderr prints
`ui d3d11: static skip 1130/1133 frames (99.7%)`.

## 3. The real trap: zig's memcmp/memcpy is a scalar byte loop

The first version compared with `memcmp` and J2 fell over at once: **p50 101 µs**, twice the budget, which eats the whole benefit of static-frame skipping.

At first the snapshot serialisation was suspected of doing two extra passes over memory (memset + memcpy + memcmp). After switching to "compare the caller's arrays against the snapshot directly,
without an intermediate buffer", the numbers **did not move at all** (101 → 90 µs). So `verify/micro_mem.c` was written to measure this machine's memory floor:

| Implementation | 96 KB, one pass | Note |
|---|---|---|
| `memcmp` (zig/compiler-rt) | not measurable (optimised away) | still untrustworthy after a function pointer + volatile |
| `eq_u64` (8 bytes per step) | 8.2 µs | honest number |
| `eq_sse2` (16 bytes per step) | **5.8 µs** | honest number |
| `memcpy` of 96 KB | 7.5 µs | same |

Replacing `blob_bytes_equal` / `blob_bytes_copy` with SSE2 inline versions took the skip path from **101 µs to 8.6 µs (about 12×)**;
whole-block timing (average over 1000 frames) is 9.1 µs. The two readings agree, so this is real cost rather than timing noise.

> Lesson: on this zig cc toolchain the assumption "use the standard-library mem* — the compiler will optimise it anyway" does not hold;
> large compares/copies on the hot path must be measured before they are written. The same trap applies to M2 (dirty-rect compares happen even more often).

## 4. The cost paid by real frames

M1 only copies the snapshot once more on frames that must really draw. Measured with a scene that changes one quad every frame (so skipping never applies):

```
info J7 real-frame cost: skip-on p50=0.149 ms  skip-off p50=0.118 ms  (delta=31 µs)
```

31 µs is higher than "96 KB SSE2 copy ≈ 7.5 µs" because the two instances submit alternately and share one D3D11 device queue, so
back-pressure leaks into the measurement; **this number is only an order of magnitude**, not net cost. A real windowed frame is of order 8.3 ms (`docs/18`),
so 31 µs is 0.4% even if counted in full — the conclusion does not change.

## 5. Regression: M1 did not touch the picture

| Regression | Result |
|---|---|
| A6 matrix (TRI/STROKE/IMAGE/CLIP/VIBRANCY/GRAY, 256×256 headless, per pixel) | **PASS 5 / FAIL 0** |
| A7 glyph (shape/atlas/cache/dirty rows, 8 cases) | **PASS 8 / FAIL 0** |
| `bench_window.exe` (real window + real Present, skip forced off) | avg **16.491 ms/frame = 60.6 fps**, group B front-end p50 **0.848 ms** — matches `docs/18` |
| `p1_skip.exe` (this document's 6 criteria) | ALL PASS |

The two stress probes `bench_backend.exe` / `bench_window.exe` **now set `UI_D3D11_SKIP_STATIC=0` explicitly at startup**:
their scenes have identical inputs on every frame, so letting M1 run skips all 240 frames and what gets measured is no longer submit/present cost
(the first version did not disable it and `bench_backend` printed fake numbers such as `0.000 ms / 14212 fps`).

## 6. Known limits (still true after M1)

- **Whole-frame skipping only**: changing one pixel still redraws the whole screen. What really saves GPU is M2 (scissor dirty rectangles), which this slot does not include.
- **The snapshot only sees inputs**: if upstream later adds a picture source that does not go through inputs (a debug overlay or cursor drawn by the backend itself, say),
  `content_touch()` must be added on that source or the skip logic will eat it. This is the interface surface M2/M3 must watch most.
- **Skipped frames are not presented**: when the window is occluded or minimised and then restored, DWM repaints the existing content itself; this backend has no "external repaint
  request" input (such as a forced `WM_PAINT`), so if a window left idle for a long time shows residue it should be recorded as an input gap of M3 (the outer state machine),
  not as a comparison error of M1.
- **96 KB is the 1200-quad number**: the snapshot grows linearly with inputs; a full 4000-quad scene is about 320 KB/frame and the compare is of order 30 µs,
  still inside budget, but that is the natural ceiling of "whole-frame skipping" — fine granularity has to be bought back with M2.
- ~~**`smoke.exe` could not be re-verified this round**~~ → **closed (2026-12-28, criterion P16)**: the "timeout" was neither a defect nor
  "an old problem on this machine's window session", but **the way it was invoked** — see §7. The original judgement that M1 was not at fault was itself right.

## 7. `smoke.exe` timeout closed (2026-12-28, criterion P16)

The original record: after being rebuilt, `ui.smoke.main` exited with no output at either 25 s or 60 s on this machine, while `bench_window.exe` presented normally at the same time,
so it was attributed to "an old problem on this machine's window session". This round re-gathered evidence and overturns that attribution:

**Root cause**: the entry `main()` of upstream `pkg/ui/examples/smoke.blood` (line 226) is
`pub fn main() -> u8 { provide { ui.WindowHost } { ui.smoke.run() } }`, and it **does not parse argv**;
the two usages written in the file header comment, `--frames 20` / `--headless-render out.png`, **are not implemented in this tree**
(grepping the whole file, those two strings appear only in comment lines 7 and 9). The main loop of `run()` (lines 231–303) is exactly
`let open = true; while open { ... }`, which only goes false on `Msg.Quit` (Esc) or on window close.
So it is an **interactive sample** by nature: with nobody pressing a key and nobody closing the window in Session 0, it never exits however long it runs —
"25 s / 60 s with no output" is the inevitable outcome, not a hang.

**Measurement (this round, same tree rebuilt, blood 0.0.23, build 211.6 s)**:

```
window hwnd=0x60FD8  ownerPid=3728  open_after=0.5s
cpu over 3s = 0.125s  visible=True (settled)
exited after WM_CLOSE, ExitCode=0
[p16] PASS
```

Two consecutive re-runs both PASS. Four criteria must hold together for green:

| # | Criterion | Measured |
|---|---|---|
| 1 | The process is alive and a `Blood UI smoke` window appears (≤25 s) | appeared at 0.5 s / 0.7 s |
| 2 | Window owner pid == process pid, and `IsWindowVisible` is true after 3 s | consistent, `True` |
| 3 | CPU is consumed within 3 s (the main loop is running, not stuck in a synchronous call) | 0.094–0.125 s |
| 4 | Exits ≤20 s after `WM_CLOSE`, **exit code 0** | exited immediately, `0` |

Criterion 4 carries the most information: the early-exit codes 5/2/3/4/6/7 of `run()` mean post_event failure, window not opened,
font/measure failure, capability assertion mismatch, external texture/image upload failure, and **off-screen pixel check failure** respectively.
Returning 0 says this whole set (including `verify_offscreen_frame`'s pure-Blood pixel readback of text/stroke/image/external texture)
**already passed** — which fills exactly the windowed-side evidence that was missing.

**Implication and reproduction**: to run smoke in automation, the correct posture is "start the process → wait for the window → `WM_CLOSE` (or Esc) → assert exit code 0";
do not expect it to exit by itself. This is frozen as `verify/p16_smoke_win.ps1` (idempotent, `-Build` rebuilds along the way, about 7 s per round without compiling).

> Wording reminder: right after `WM_CREATE` `IsWindowVisible` may still be false, so visibility must be re-checked on the same hwnd
> after a settled 3 s. The first version of the script checked visibility the instant it found the hwnd, so it intermittently printed FAIL.
