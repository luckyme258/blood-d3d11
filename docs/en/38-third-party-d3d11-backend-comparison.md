# 38 · A third-party D3D11 backend: `aikhe/blood`'s `fast-windows` branch

Date 2026-12-31. Nature: **a comparison record; not one line of this repository's code changes.** The subject is a second D3D11 backend written by someone else. This repository stays the only development source.

## 0. Conclusion

1. A **second, independent D3D11 backend already exists** in the Blood ecosystem: proposed by `artile` in `anomalyco/blood#12206`, implemented in `aikhe/blood`'s `fast-windows` branch.
2. It changes **the same seam** as this repository (two anchor lines in `pkg/ui/package.blood`), but in the opposite form: it **replaces** D3D12 outright instead of making it a build-time option. So it is neither a substitute for this repository nor an answer to upstream's "let Windows pick a backend" request.
3. Compared item by item, **this repository is not behind on features**: static-frame skip (`20`), dirty rectangles (`21`), the `need_full` state machine (`22`), the ClearType dual atlas (`27`), the VRAM ledger (`31`) and HLSL hot reload (`24`) all carry criteria numbers; its proposal mentions none of them.
4. What it is genuinely ahead on is three **techniques**, not features: a commit-on-demand atlas arena, tile-hash dirty-region derivation, and injectable failure. All three can be attached as one extra column on this repository's existing criteria — see §5.
5. Its most valuable lesson is a counter-example: to get those effects it **extended the internal header by 19 declarations** (`ui_win.h` 24,603 → 27,516 B). This repository extended none.

## 1. Source

| Item | Value |
| --- | --- |
| Proposed by | `artile` (GitHub user; `author_association: NONE` on `anomalyco/blood`, i.e. not a member) |
| Proposal issue | `anomalyco/blood#12206`: [ui] Windows D3D11 dirty-rect renderer, VirtualAlloc commit-on-demand glyph atlas, and opt-in ClearType 3x1 (6.5x less RAM; ref: aikhe/blood#1) |
| Issue state | `open`, 0 comments, 0 reactions; opened 2026-12-29T21:06:52Z, last updated 21:07:12Z; labels `enhancement` + `area/ui` |
| Issue link | https://github.com/anomalyco/blood/issues/12206 |
| Code lives in | `aikhe/blood` — `artile`'s **personal fork** (`fork: true`, parent `anomalyco/blood`, 1 star), branch `fast-windows`, HEAD `84912ddc`, pushed 2026-12-30T14:22:41Z |
| Code entry points | `pkg/ui/package.blood` (the two seam lines), `pkg/ui/win/d3d11_win.c`, `damage.h`, `text_win.c`, `ui_win.h`, `shaders_dxbc.inc`, `shaders_dxil.inc` |
| How it landed | PR `aikhe/blood#1`, merged into his own fork — **not a PR to upstream** |
| Upstream stance | `anomalyco/blood`'s README states plainly: *"We're not taking outside pull requests."* |

> Everything in this note follows from the table above: **numbers** come from `artile`'s own write-up in `#12206`; **implementation details** come from reading the `fast-windows` branch source. Read 2026-12-31; **not built, not re-measured**.

## 2. The seam: same origin, opposite form

| Item | Its branch | This repository |
| --- | --- | --- |
| Seam location | `pkg/ui/package.blood` line 52: `c_sources` swaps `win/d3d12_win.c` for `win/d3d11_win.c`; line 55: `libs` swaps `d3d12` for `d3d11` | Same place, same two lines (verified repeatedly in `10` and `33` §10) |
| Form | **Replacement**: D3D12 is not compiled (`d3d12_win.c` is still in the tree, 213,304 B, but not in `c_sources`) | **Addition**: D3D12 stays untouched; this repo only adds an optional D3D11 backend |
| Internal header | Modifies `pkg/ui/win/ui_win.h`, +19 declarations | Untouched: all 23 `ui_gpu_*` in `03` are implemented against the existing declarations |
| Delivery shape | Whole-branch rebase inside a fork (`aikhe/blood#1`: 2,754 commits / 4,809 files / +793,412 −432,446) | Standalone repo + public mirror + criteria probes (`34`) |

## 3. What it implements

File delta against upstream v0.0.26's `pkg/ui/win`:

| File | Upstream | Its branch |
| --- | --- | --- |
| `d3d11_win.c` | absent | **103,097 B / 2,501 lines** |
| `damage.h` | absent | 9,712 B / 235 lines |
| `shaders_dxbc.inc` | absent | 560,248 B (plus `shaders_dxil.inc` 545,901 B) |
| `text_win.c` | 100,586 B | 134,975 B |
| `ui_win.h` | 24,603 B | 27,516 B (single-line anchoring: 68 → 87, +19 / −0) |

Nine points from reading the source:

1. **One shared device.** A single `ID3D11Device` per process, shared by all windows, on the minimum-power adapter, with a WARP fallback for headless CI. The file header gives the reason in its own words: *"A D3D11 device costs a few MB of driver memory where a D3D12 one costs about 20"*.
2. **Six fixed instanced pipelines** (quad / vibrancy / tri / glyph / stroke / image) fed **offline-compiled SM 5.0 bytecode** (`shaders_dxbc.inc`, fxc producing DXBC, built by `build-dxbc.sh`). D3D11 needs no DXIL, so the whole shader chain degrades to "offline fxc + inlined bytecode".
3. **Fixed capacities, grown on demand**: `SWAPCHAIN_BUFFERS 3`, `SWAPCHAIN_MAX_LATENCY 1`, `FRAME_LATENCY_WAIT_MS 100`, `MAX_QUADS 4096`, `MAX_TRIS 4096`, `MAX_GLYPHS 32768`, `MAX_CLIPS 16384` (static assertion against `UI_CLIP_CAP` in `ui_clips.h`), `MAX_STROKES 4096`.
4. **Dirty regions derived by tile hashing**: the window is a grid of 64×16 px tiles; each tile keeps a rolling hash of every primitive that touches it in draw order, and differs from the previous frame → dirty. A primitive covering more than 512 tiles hashes the whole window once; a `stale` bit records "swapchain buffer *i* still shows an old version". Only dirty regions are redrawn, and `Present1` carries the dirty rect.
5. **The atlas arena uses `VirtualAlloc` reserve + commit-on-demand.** Most of `text_win.c`'s +34 KB lives here. Idle footprint drops from 82.4 MB to 12.7 MB; the cause is the commit policy, not the rendering layer.
6. **Two present paths**: `CreateSwapChainForComposition` (DirectComposition) and `CreateSwapChainForHwnd`, plus a tight BGRA readback and PNG export.
7. **Device loss is both recoverable and injectable.** `ui_gpu_needs_recovery` / `ui_gpu_recover_device_removed` are the production path; four test hooks exist alongside them: `ui_gpu_test_signal_device_removed`, `ui_gpu_test_inject_present_hr`, `ui_gpu_test_force_recover_fail`, `ui_gpu_test_set_can_clear_view`.
8. **Three atlases**: plain glyphs, ClearType 3×1, and colour emoji, all uploaded row-wise.
9. **A set of terminal hooks**: `PromptMarks.erase_prompts`, `PaneLook`, `format_link_preview` — built for hosts like `bterm`, not for generic UI needs.

Numbers it reports for itself (Win10, `--opt s --lto full`):

| Scenario | Upstream | Its branch |
| --- | --- | --- |
| Idle GUI `PrivWS` | 82.4 MB | 12.7 MB (13.1 MB with ClearType on) |
| Start-up to HWND | — | 92 ms (77 ms with ClearType) |
| 200k lines of coloured flood | 0.82 s / 91.6 MB | 0.24 s / 21.8 MB (0.13 s / 22.2 MB with ClearType) |

## 4. Line-by-line comparison

| Dimension | Its branch | This repository (note + number) | Verdict |
| --- | --- | --- | --- |
| Where dirty regions come from | 64×16 tile hashing against the previous frame | `21`: derived from the draw-op stream, applied as `scissor`; outside the region `diff=0 / 4,196,352 B`, render p50 **0.152 → 0.035 ms (−77 %)**, **369/370** real-window frames partial | Level, different paths |
| Static frames | not mentioned | `20`: 120/120 frames with zero submits and zero Presents, skip p50 **8.6 µs**, readback 0 difference | This repo has it |
| State machine | not mentioned | `22`: `need_full` set in four places (resize / device rebuild / restore from minimise / Present return), zero submits while minimised, PNG equals the readback across **480,000 points** | This repo has it |
| Device loss | production path + **4 injection hooks** | Implemented (`05`: exponential backoff plus a healthy-frame counter), but `0x887A0005` has **never once fired** (`08`, `11`, `17` all say so) | **Its lead: not the implementation, the injectable failure** |
| Atlas memory | `VirtualAlloc` reserve + commit-on-demand | `31` (P20): 2048² R8 **4.00 MB** + ClearType companion **16.00 MB** + target 0.29 MB = **20.29 / 4.29 MB**; whole process 26.8 / 31.5 (`18 §6`) | **Its lead: commit on demand** (this repo's companion atlas is lazily *created*, not commit-on-demand) |
| Shaders | offline fxc → inlined DXBC | `d3dcompiler_47` compiles SM 5.0 at run time (`01` A1); plus three hot-reload interfaces (`24`, 5/5, five consecutive runs) | This repo has more (hot reload) |
| Swapchain | 3 buffers + frame latency 1 + waitable object | This machine has **exactly one back buffer** (`11` A8: `BufferCount=3` succeeds but `GetBuffer(1)` returns `0x887A0001`) | **Do not copy**: 3 buffers is not viable here |
| Internal header | +19 declarations | `ui_win.h` untouched (`03`: 23 interfaces implemented, the only gap sits under `#ifdef UI_WIN_TEST`) | This repo extends no ABI |
| Text | ClearType 3×1 atlas, colour emoji atlas, font features | `27`: ClearType dual atlas C1–C6 all PASS, **86.1 %** of text-edge pixels R≠B in window mode (0.0 % with ClearType off) | Level; colour emoji and features are missing here |
| Memory / throughput | idle 82.4 → 12.7 MB; flood 0.82 → 0.24 s | This repo's figures are GPU **8.28 ms/frame** and CPU submit **0.148 ms** (`18`) | Different units, not directly comparable |

One thing about "hashing" needs stating: the "no hashing" in `20` refers to the **whole-frame skip** comparison (a 96 KB snapshot, byte-compared with SSE2, faster than FNV and collision-free). It is not about deriving dirty regions. Its hashing answers "which regions of the primitive stream changed", a different layer — the two conclusions do not conflict.

## 5. Three things worth copying (each attached to an existing criterion)

1. **Commit-on-demand atlas.** Add `reserve` / `commit` columns to the P20 output in `31`: in the same scene `commit` grows monotonically with the number of shaped glyphs, and when idle `commit` approaches the used amount rather than `reserve`. The four existing numbers must not move.
2. **Tile hashing as a fallback dirty-region path.** In the same scene as `21`'s `p2_dirty`, the union of the rectangles from both paths must cover every pixel whose byte diff is non-zero (no missed draw), and the hashing path's p50 must stay within 2× the draw-op path. Enable it only where draw ops cannot be mapped (full re-layout and similar).
3. **Injectable failure.** Inject one `DEVICE_REMOVED`: `device_removed_count` +1, `need_full` set, the post-rebuild readback **byte-identical** to the pre-injection frame, process `exit 0`. This closes the "never once fired" gap recorded in `08` / `11` / `17` — harder evidence than another hundred window runs.

## 6. Three things not to copy

1. **Outright replacement**: pushing D3D12 off Windows entirely contradicts the "optional backend" direction and makes the two repositories compete for the same slot.
2. **The nineteen extra declarations in `ui_win.h`**: that is a private ABI extension which must be re-carried on every upstream bump; this repository's value is precisely "two anchor lines plus two files" (`33` §10).
3. **3 buffers + frame latency 1 + waitable teardown**: this machine's driver hands out a single back buffer; copying it hits `0x887A0001` (`11` A8).

## 7. Not verified

1. Its fork was **not built** and **none of the numbers in §3** were re-measured; they all come from the proposal text and source reading.
2. The `ui_win.h` 68 → 87 and the +19 declarations use the **single-line anchoring** count; the looser cross-line method was not run (the same counting ambiguity recorded in `37`).
3. The hit rate of its dirty-region scheme under scrolling/animation was not measured, which is why §5 item 2 is offered only as a fallback path, not a replacement.

## 8. Sources

- `anomalyco/blood#12206` (`artile`, 2026-12-29T21:06:52Z): title, body, labels, state (read via `gh api`, 2026-12-31)
- `aikhe/blood` → `pkg/ui/package.blood`, `pkg/ui/win/d3d11_win.c` (header comment, function list, render constants, every occurrence of `D3D11CreateDevice` / `CreateSwapChainFor*` / `DXGI_ERROR_DEVICE_REMOVED`), `pkg/ui/win/damage.h` (in full), `pkg/ui/win/text_win.c`, `pkg/ui/win/ui_win.h` (read 2026-12-31, branch `fast-windows`, HEAD `84912ddc`)
- Figures used for this repository's side: `20` (M1), `21` (M2), `22` (M3), `23`, `24`, `27`, `31`, `18 §6`, `11` (A8), `03`, `33` §10
