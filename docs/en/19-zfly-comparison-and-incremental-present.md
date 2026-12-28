# 19 · Comparison with zfly, and the route to "give Blood incremental present"

- Date: 2026-12-25
- Question that triggered this: how far is Blood's D3D11 backend from our own zfly (Zig)? How long would it take to rewrite a D11 implementation the way zfly does it?
- Conclusion: **do not rewrite the framework**. The upstream `pkg/ui` in Blood is already a complete GUI framework; only three follow-on pieces are missing, all on the backend side, about **5–9 person-days**.

---

## 1. Correcting one premise first

`pkg/ui` is not "just a GPU layer". It is already a complete framework with **retained frames + declarative draw + Msg/update**:

| Capability | Where |
| --- | --- |
| App loop | `ui.app.run(title, w, h, state, draw, on)`, `draw: (S, mut ui.View<Msg>) -> ()` |
| Retained frames and memo | `view.blood` 132 KB, `step.blood` 199 KB, `col_rev`/`row_rev`, `engine_memo_tests` 98 KB |
| Layout | `ui.Box` (w/h/gap/align/justify/pad), `col/row/stack/scroll/grid/list` |
| Style and theme | `ui.Style` (bg/hover/pressed/border/radius/opacity/transition), `ui.tokens`, `theme_scope.blood` 48 KB |
| Widgets | `text/button/label/toggle/field/editor/image/canvas/rect` + `ui.kit` (switch/segments/field/rolling_number) |
| Animation | `spring`/`animate`/`transition`/`fade_enter`/`slide_text` |
| IME / accessibility / multi-window | `ui_ime.h`, `a11y.blood` 58 KB, `ui.app.Runner` |
| Testability | `ui.FakeShell`, `ui.Window.headless`, dozens of `*_tests.blood` |

So "write another GUI framework the way zfly does it" is equivalent to rewriting `view.blood` + `step.blood` + `canvas.blood` and dozens of test files —
**months of work and negative return** (you would lose the upstream test net). The positioning of this project has been, from day one:
**implement only the GPU ABI the upstream defines (23 `ui_gpu_*` functions), and touch not one line of framework logic.**

## 2. Measured comparison

Same machine (A4-5300 / HD 7480D / 1366×768), same D3D11 API.

| Dimension | Blood `pkg/ui` + this backend | zfly (Zig) |
| --- | --- | --- |
| Render model | immediate mode: full-screen repaint every frame | retained mode + dirty ledger: only changed rectangles are repainted |
| Full-scene cost | GPU **8.28 ms/frame** (1200 quad @1366×768), CPU submit p50 **0.148 ms** | first frame whole tree 6476 quad: view **13.2 ms**, draw 0.4 ms, blit 8 µs, present 2.4 ms |
| Windowed | vsync-locked at **60.5 fps**, 240 frames with 0 drops (`docs/18`) | steady state single frame render **0.6–1.0 ms**, drawing only 34k–150k px (0.3%–14% of screen); idle emits no frame at all |
| Startup to first frame | not instrumented | **474 ms** (CRT 135 / window+device+font 146 / first frame 193) |
| Peak memory | smoke 41.1 MB WS / 46.7 MB private; full-screen stress 26.8 / 31.5 | 38.9 MB WS / 35.3 MB private |
| Binary | smoke.exe 2.20 MB, ui.exe 2.37 MB | zfly.exe 1.15 MB |
| Backend code size | **1,538 lines of C**, 23 interfaces, one file | **2,629 lines of Zig** (backend 1,827 / dx 528 / atlas 274), 24 pub fn, 43 fn, 84 D3D call sites |
| Framework code size | Blood side `pkg/ui` (`view.blood` 132 KB + `step.blood` 199 KB etc., not counted in the backend) | **25,705 lines of Zig** |
| Self-evidence | GPU timestamps + per-pixel criteria + DWARF/LLDB/crash/minidump (`docs/12`–`docs/17`) | `ZFLY_BENCH` segments, dirty ledger, `ZFLY_DIRTY_CHECK` A/B self-check, boot/textbench segments |

### Not comparable (stated up front, to avoid misreading)

- zfly runs **its own demo UI** (1100×720, 101 nodes, about 440 quad); this backend stresses a **synthetic 1200 quad**.
  Node counts, widget complexity and text volume all differ, so it is not a same-scene benchmark.
- zfly has no stress switch to "force a full-screen repaint" (only the correctness A/B of `ZFLY_DIRTY_CHECK`), and **does not emit GPU timestamps**;
  "the same 1200 quad scene" only holds on the Blood side.
- Memory is a sampled maximum, not a process peak counter (see `docs/18 §6`).

## 3. Root cause of the gap: full repaint vs dirty-region increment

zfly's steady-state advantage does not come from writing D3D11 better, it comes from **drawing only the part that changed in a frame**:

```
[frame] #13 partial changed=1 dirty=1rects (388,567 216x16) px=3456 quads=26/439 ... render=683us
[frame] #4  partial changed=4 dirty=3rects (344,203 716x380) px=150871 quads=115/262 ... render=14666us
```

When idle it **emits no frame at all** (measured: about 25 frames in 26 seconds).
This backend redraws 1200 quad every frame whether the picture changed or not → 8.3 ms.

This is an architectural difference, not a difference in implementation quality; it also proves exactly that **to get zfly's benefit you need to add "increment", not rewrite**.

## 4. The three pieces Blood really lacks

| # | Missing | Current state | Impact |
| --- | --- | --- | --- |
| 1 | **pixel-level dirty-region incremental present** | upstream only has frame-level dirty (`FrameKind.Idle`, `surfaces_differ` decides whether to emit a frame); the backend repaints everything every frame | idle or tiny changes still cost the full 8.3 ms |
| 2 | **device loss / resize / minimise rebuild** | none of it exists (`recreate`/`needsFull`/`requestResync` all missing) | switching resolution or waking from sleep hits `0x887A0005` |
| 3 | **atlas eviction + `save_png`** | the 2048² `R8_UNORM` atlas only grows, never evicts; `save_png` is an empty implementation | many sizes plus Chinese text blow it up, and the symptom is **glyphs silently disappearing** |

## 5. Route: M1 → M3, all on the backend side

### M1 inter-frame diff + static-frame skip (the safest cell, do it first)

- How: byte-compare each frame's inputs (`QuadInst` array + image/text/external texture lists + scalars) against the previous frame
  (1200 quad = 96 KB, `memcmp` scale); if identical, **skip clear/draw/CopyResource/Present**
  and return 0 directly (`target_tex` still holds the correct content, so readback is unaffected).
- Content changes must stamp: atlas upload, `upload_image`, `register_face`, resize and device rebuild all have to invalidate the diff.
- Criteria (**P1**, each fails independently):
  1. 120 static frames: GPU submit count 0, `Present` count 0;
  2. read back after 120 static frames, per-pixel diff against a "forced full frame" = 0;
  3. single-frame diff cost p50 < 50 µs (do not spend the saved 8 ms on the comparison);
  4. with `UI_D3D11_SKIP_STATIC=0` behaviour is exactly as it is now (switchable off).
- Estimate **1–2 days**.

> **Added 2026-12-25: this section has landed, measured report in `docs/20-M1静态帧跳过.md`.**
> All four criteria passed (two more were added: change means repaint, upload means invalidation), skip path p50 **8.6 µs**.
> Two deviations from this section's original text; the measurements win:
> ① the original said "`memcmp` scale" — wrong, `memcmp` in this zig toolchain is a scalar byte loop (96 KB ≈ 80 µs),
> only an SSE2 inline comparison meets the bar; ② "content change stamps" has two more entry points than originally listed (`release_image`,
> `clear_external_texture`), and `resize`/`recover` invalidate the snapshot outright rather than stamping.

### M2 scissor dirty-rectangle partial redraw

- How: the diff yields dirty rectangles (not just "changed / unchanged"), only quads intersecting a dirty rectangle go to the GPU with `RSSetScissorRects` cutting the rest out,
  then `CopySubresourceRegion` copies just the dirty rectangle to the back buffer (the swap-chain format can only be `B8G8R8A8_UNORM`, see `docs/04`/`docs/11`).
- Criteria (**P2**):
  1. zero pixel change outside the dirty region (A/B: incremental frame vs forced full frame, per pixel);
  2. when only 0.3% of the screen changes (zfly's 3456 px), single-frame render drops ≥ 70%;
  3. multiple dirty rectangles (≥3) produce no tearing and nothing missed.
- Estimate **2–3 days**. **Silent under-drawing is the main risk of this stage**, so A/B self-check must be built in from the start (zfly's `in_dirty/missed` was extracted the hard way).

> **Added 2026-12-25: this section has landed, measured report in `docs/21-M2脏矩形局部重绘.md`.**
>
> Differences from this plan (all of them only became clear while doing it):
> 1. **No `CopySubresourceRegion` for just the dirty rectangle.** Criterion 1 only requires "zero pixel change outside the dirty region", and under
>    `FLIP_DISCARD` single back buffer (`GetBuffer(1)` returns `0x887A0001`, see `docs/04`) a full-block copy is
>    a full-screen blit anyway, so almost nothing is saved; so scissor + primitive culling first, and skip the coordinate-conversion risk of partial copy until needed.
> 2. **`ClearRenderTargetView` is not affected by scissor**, so the clear became a background quad injected into `quads[0]` that exactly covers the dirty rectangle
>    (premultiplied-alpha overwrite), otherwise the old content outside the dirty region would be wiped by the full-screen clear.
> 3. **Criterion 2's 70% is only reachable via "primitive culling"**: headless measures CPU submit, so scissor alone saves pixels and nothing else.
>    Measured with only 0.08% of the screen changing: `0.152 → 0.035 ms (down 77%)`, most of it the culled quads and glyph traffic.
> 4. **Criterion 3's approach is to merge multiple rectangles into one big rectangle**: 3 adjacent changes give `diff=0`; but 3 changes scattered across the screen whose union exceeds
>    55% fall back to a full frame outright (correct, no saving), and true multi-rectangle redraw waits for a scene that needs it.
> 5. Also fixed a cross-gating bug in passing: the snapshot was only committed when `UI_D3D11_SKIP_STATIC` was on, so
>    with `SKIP_STATIC=0` M2 never got the previous frame (details in `docs/21 §5`).

### M3 state machine and the outer ring

- `recreate` / `resize` / minimise / `needsFull` fallback (matching zfly's same-named semantics) — 1–2 days;
- atlas LRU eviction + porting the pure-CPU PNG encoder from upstream `d3d12_win.c` to implement `save_png` — 1–2 days.

**5–9 person-days** in total, **not one line of Blood code changed**, and the upstream API, tests and `allow_ffi` list all stay valid.

## 6. Why "upgrades are easy to take" (contract management, not luck)

- This project **implements the upstream GPU ABI**, it is not a fork: `package.blood` changes only two lines (`c_sources` file name, `libs` `d3d12`→`d3d11`).
- There is something to compare against: `ref/` holds the upstream snapshot; `docs/10` records that v0.0.23's six `pkg/ui` headers are **byte-identical to the snapshot (6/6)**.
- There is a semantic gate: the A1–A8 criteria matrix + `smoke.exe` all criteria `exit 0` (`docs/17`). Interface semantic drift turns red on the spot.
- The upgrade action = **swap the snapshot → run the 6/6 comparison → run the criteria matrix**, not resolve merge conflicts.

Three cases that need a rewrite rather than an adaptation (drawn up front):

1. upstream changes `ui_win.h` signatures/semantics → align function by function, hours;
2. upstream ships a pixel-level damage interface → this backend's diff layer degrades to a fallback, switched off with `UI_D3D11_SKIP_STATIC=0`;
3. upstream switches render path (bindless / multi-threaded recording / bypassing `ui_gpu_*`) → only then is a rewrite needed.

## 7. Risk list (by probability of biting)

1. **Silent under-drawing**: a wrong dirty region does not crash, it just drops a block → A/B self-check from the start, "looks right" is not accepted.
2. **Device loss `0x887A0005`**: nothing handles it today → M3 must add it, otherwise switching resolution exposes it.
3. **sRGB and the format constraint of partial blit**: the swap chain on this machine only accepts `B8G8R8A8_UNORM` (`docs/04`, 64 combinations measured),
   so a dirty region can only be copied into a UNORM back buffer with `CopySubresourceRegion`, sRGB views are not an option.
4. **The diff's own cost**: 96 KB at 1200 quad; as widgets grow it has to become "dirty flag + structural compare", not an always-linear scan.
