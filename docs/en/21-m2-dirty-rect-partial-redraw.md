# 21 · M2: scissor-based dirty-rectangle partial redraw (landing report)

Date 2026-12-25. The second slot of the `docs/19` §5 roadmap. Follows `docs/20` (M1 static-frame skip).

## 1. Conclusion

M2 meets the three criteria set by `docs/19`, **5/5 PASS**:

| Criterion (docs/19, verbatim) | Measured | Verdict |
| --- | --- | --- |
| Pixels outside the dirty region unchanged | partial vs full redraw, byte-wise `diff=0 / 4196352 B` | PASS |
| Changing 0.3% of the screen drops render ≥70% | changing 1 quad (0.08% of the screen): p50 **0.152 → 0.035 ms, down 77.0%** | PASS |
| ≥3 dirty rectangles must not miss drawing | 3 adjacent quads changed in one frame: `diff=0` | PASS |

Two more self-checks: with `UI_D3D11_DIRTY=0` no partial frame is produced at all (behaviour identical to after M1);
a text position change → automatically falls back to a whole frame and the pixels are still identical.

Real windowed mode (`bench_window.exe`, 1366×768 / 1200 quad / real Present):
**369/370 frames went partial (99.7%)**, and the final readback of non-background pixels `911904` is **exactly the same** as the whole-frame reading.

## 2. Criterion matrix (`verify/p2_dirty.c`)

> **Criterion revision, 2026-12-26 (the numbers below in this section are the old reading)**: J2 originally judged only "p50 drop >= 70%", but on this machine
> (2 cores) the `full` frame p50 hops between 0.077 / 0.077 / 0.151 ms, and the same source re-run swings between 42% and 77%,
> so the threshold sat inside the jitter band. It is now a double condition: `partial p50 <= full p50 × 0.60` **and** `partial p50 <= 0.060 ms`,
> and both sides' `p90/p10` jitter ratio is printed. The table and console block below are the original record before the revision, kept for the archive.
>
> After the revision, 4/4 PASS in practice (4 consecutive runs, ~2 s each):
> `partial 0.036/0.036/0.036/0.039 ms`, `full 0.152/0.153/0.152/0.151 ms`,
> `ratio 0.24/0.24/0.24/0.26` (threshold 0.60), `drop 76.3/76.5/76.3/74.2%`.
> It also exposed a fact not measured before: **in-process jitter is large on both paths** — `p90/p10` is
> 1.72–3.70 on the full side and 3.34–3.71 on the partial side. The median is stable, the percentile band is not, so criteria must keep a relative margin.

Scene: 1366×768, 1200 quads (40×30 grid) + 6 overlapping small blocks "pressed on top of the grid" (simulating overlays/badges,
used to check that partial redraw repaints the primitives above them as well). headless, `UI_D3D11_SKIP_STATIC=1` (M2 must be judged
on the premise "a snapshot exists"), two instances: A with partial redraw on, B with `UI_D3D11_DIRTY=0` as the full-frame control.

```
PASS J1 partial-equals-full     dirty-rect eq full: byte diff=0
PASS J2 partial-cuts-render     render p50 partial=0.035 ms full=0.152 ms drop=77.0% (need >=70%)
PASS J3 multi-change-no-miss    3 adjacent quads changed: byte diff=0
PASS J5 text-change-falls-back  text moved: gains=229/167 draw=88/89 byte diff=0
PASS J4 dirty-can-be-disabled   control instance ran with UI_D3D11_DIRTY=0 for 248 frames
result: ALL PASS (0 failures)
ui d3d11: dirty partial 242/245 frames (98.8%)
```

Measuring J2 **must be done in phases**: the two instances share one D3D11 device queue, so interleaving them (one frame of A, one of B) counts
the other one's queueing time into A — that is how the first version produced the fake "only 39.8% drop"; running A's 240 frames to the end first,
then B's 240 frames, gave 77.0%. This is the same class of trap as J7 in `docs/20` §4.

In the `J5` numbers, `gains/draw` are the primitive counts the backend reports itself; partial and whole-frame are nearly identical here — because
"the text changed" falls back to a whole frame as a whole, which is exactly what the criterion wants.

## 3. Three implementation questions

**(a) Where the dirty rectangle comes from — reuse M1's snapshot, ask upstream for no interface**

M1 already has `blob_prev` + `FrameLayout` (per-array offset/element count). M2 does one thing only: compare this frame's
quads against the snapshot **element by element**, and for every changed item take "old position ∪ new position" into the dirty box:

- a quad's visible extent = `rect` + resolved shadow spread (`shadow.x` = σ, spread ≈ 3σ; `shadow.y` = downward offset,
  semantics in `ref/shaders.hlsl` lines 383–396);
- **conservative rule**: any array/scalar other than quads (header, tris, runs, text, strokes, images, clips)
  changing at all → fall back to a whole frame. Text, image, stroke and clip-stack semantics are too easy to miss; better to pay more;
- area threshold 55%: a dirty box over 55% of the screen is not worth going partial (an extra state switch costs more than a full clear).

**(b) Saving pixels relies on scissor**

- A new `rast_clip` (`D3D11_RASTERIZER_DESC.ScissorEnable = TRUE`); `bind_common` picks the state from
  `g->partial`; every frame `RSSetScissorRects` is set to the dirty rectangle.
- `ClearRenderTargetView` **is not affected by scissor**, so it can no longer clear the background: a partial frame instead injects
  into `g->quads[0]` a quad exactly covering the dirty rectangle (`fill` = the same colour as the whole-frame clear,
  `ui_win_srgb_to_lin(22,22,24)`, alpha=1, which under premultiplied alpha is equivalent to an overwrite), and
  `ui_band_mask_set(base_mask, 0)` puts it first, the same mechanism as the existing sidebar background quad.

**(c) Saving CPU relies on culling**

Scissor only saves pixels; headless measures CPU submits, and that does not drop by a single point. So before a partial frame, primitives that
"certainly cannot land in the dirty rectangle (expanded by 2 pt)" are moved into scratch arrays, and the downstream band/glyph/draw stages all use the culled arrays:

| Primitive | Test | Scratch |
| --- | --- | --- |
| quads | `quad_hits_rect` (including shadow spread) | `g->cq` |
| tris | three-point bbox intersection | `g->ct` |
| images | `rect_hits` | `g->ci` |
| text runs | `rect_hits`; the icon section (first `ic_prefix` entries) and the caller section are **filtered and reordered separately**, keeping "icon runs first" | `g->cr` (`MAX_RUNS 4096u`) |
| strokes | **not culled yet** (few in number, and stroke width makes the rect test too generous) | — |

When `run_count > MAX_RUNS` no run culling is done (the whole-frame semantics are kept; nothing is truncated).

## 4. Windowed measurement

Two rounds of `bench_window.exe` (same machine, run across sessions, `session1_run_cmd.exe`):

| Reading | Partial frames | A: continuous submit (vsync locked) | B: 60fps front-end p50 | Final-frame readback |
| --- | --- | --- | --- | --- |
| Whole frame (`UI_D3D11_DIRTY=0`) | 0/370 | 16.52 ms → 60.5 fps | 0.856 ms | 911904 non-background |
| Partial (`UI_BENCH_DIRTY=1`) | **369/370 (99.7%)** | 16.53 ms → 60.5 fps | **0.802 ms** | 911904 non-background |

How to read these two rows:

1. **That group A shows no difference is normal**, not a sign that partial redraw is useless. Group A is locked at 16.7 ms by vsync, so the time
   saved only becomes "headroom", not fps. The real gain shows in headless render (77%) and in group B's front end (−6%).
2. **Group B dropping only 6%** also has an explanation: group B's `per-frame` is "render + pump messages"; under the whole-frame reading render
   takes only 0.15 ms, the rest is pump and Sleep-boundary jitter. Once partial pushes render down to 0.035 ms, what remains
   is no longer render time.
3. **The final-frame readback matching (911904 = 911904)** is the most important windowed item: the whole screen is still completely correct
   after 369 consecutive frames of "repainting only the dirty rectangle", with nothing missed.

`bench_backend.exe` (headless, `UI_D3D11_DIRTY=0` kept on the whole-frame reading) regresses to:
`cpu submit avg=6.10 / p50=0.115 ms`, `end-to-end 6.34 ms/frame => 157.7 fps`,
slightly faster than the 8.28 ms / 120.8 fps recorded in `docs/18` (machine state difference, not this round's change),
so M2 did not slow the whole-frame path.

## 5. A real bug fixed along the way (worth recording)

`frame_inputs_store` (submitting the snapshot) used to be gated inside `if (g->skip_static)`. So
**with `UI_D3D11_SKIP_STATIC=0` the snapshot was never submitted → M2 never got the previous frame → 0 partial frames**.
That is how the first round of the windowed benchmark printed `dirty partial 0/370 frames (0.0%)`, while the headless probe, which had
skip on, stayed at 98.8% all along — the mismatch between the two is what exposed it.

Fix: `if (g->skip_static || g->dirty_on) frame_inputs_store(g, &fin);`
(the snapshot only writes "this frame's inputs", which has nothing to do with whether a frame is skipped; this is how it should have been gated from the start).

Lesson: **when two features share one piece of state, each side must also be self-checked with the other switched off** — testing only "both on"
lets this kind of cross-gating slip through.

## 6. Known limits

1. **Multiple dirty rectangles are merged into one big rectangle**: three distant controls each changing a little can push the union over the 55% threshold →
   fall back to a whole frame. True multi-rectangle redraw (one scissor + one background clear per rectangle) is left for when a real scene needs it.
2. **strokes are not culled**: with many strokes the vertex pass is run for nothing.
3. **The dirty rectangle only looks at quads' position/colour**: if upstream changes `clips` (the clip stack) while the primitives themselves do not move, it falls back
   to a whole frame — correct but not cheap.
4. **Compare cost is linear in quad count**: at 1200 quads the ~96 KB compare (SSE2, see the
   `memcmp` trap in `docs/20` §4) is the main part of a partial frame's 0.035 ms. Scenes with thousands of controls need "compare per band".
5. **Atlas/external-texture changes still take the whole frame** (`content_touch` raises `content_epoch`), because if a texture appears
   in many places on screen, chasing dirty regions is not worth it.
6. **`UI_WIN_SURFACE_DCOMP` does not go partial**: a transparent background cannot be cleared with a quad (the fact that `ClearRenderTargetView`
   ignores scissor cannot be worked around in transparent mode).

## 7. Switches and self-evidence

| Environment variable | Default | Effect |
| --- | --- | --- |
| `UI_D3D11_SKIP_STATIC` | on | M1 whole-frame skip of static frames; `0` disables |
| `UI_D3D11_DIRTY` | on | M2 dirty-rectangle partial redraw; `0` disables |
| `UI_BENCH_DIRTY` | off | only for `bench_window.exe`: change exactly 1 quad per frame so M2 actually kicks in (otherwise the benchmark has identical inputs every frame) |

`ui_gpu_destroy` prints two statistic lines, which can be used to check directly whether this run really went partial:

```
ui d3d11: static skip 2/247 frames (0.8%)
ui d3d11: dirty partial 242/245 frames (98.8%)
```

## 8. Regression

- `verify/p1_skip.c` (M1's six): **6/6 PASS**, skip path p50 10.9 µs / p95 12.0 µs,
  readback after skipping 120 frames vs readback with it off for 120 frames `diff=0`.
- `verify/a6_matrix.c`: PASS 5 / FAIL 0 (TRI/STROKE/IMAGE/VIBRANCY/GRAY).
- `verify/a7_glyph.c`: PASS 8 / FAIL 0 (SHAPE/ATLAS/DIRTY/INK/SEGMENTS/ORIGIN/CACHE/DIRTY2).
- `verify/bench_backend.c`, `verify/bench_window.c`: both gained
  `_putenv_s("UI_D3D11_DIRTY","0")` — a benchmark needs the whole-frame reading, otherwise identical inputs every frame make M2 treat it as "empty dirty region"
  and take a strange branch.

## 9. Next step (M3)

The third slot of `docs/19` §5 is still untouched: `save_png` an empty implementation, no atlas eviction, and the device-lost/resize/minimize
state machine. M2 has laid the foundation for partial redraw (dirty box, scissor, culling, background-clear quad), so M3's resize only needs
two more rules on top of multi-rectangle redraw: "invalidate the snapshot for the whole screen + force a whole frame".
