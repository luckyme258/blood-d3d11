# 22 · M3: state machine (minimize / resize / needsFull) + PNG export (landing report)

Date 2026-12-26. The third slot of the `docs/19` §5 roadmap. Follows `docs/21` (M2 dirty-rectangle partial redraw).

## 1. Conclusion

M3's three criteria plus two windowed ones, **5/5 PASS**:

| Criterion | Measured | Verdict |
| --- | --- | --- |
| `save_png` really works | 800×600 written as a 22,160 B PNG; signature/IHDR correct; **System.Drawing decodes it and all 480,000 pixels match the readback (diff=0)** | PASS |
| A resize must force a whole frame | an identical-input frame is skipped first (0 µs), after `ui_gpu_resize` an identical-input frame really draws (159 µs), the next frame skips again (0) | PASS |
| Whole-atlas re-upload | `ui_text_mark_all_dirty` → the dirty region is `[0,2048)` full height, the next two frames both really draw, pixels **diff=0** | PASS |
| Minimised submits nothing | 4 frames submitted while `IsIconic=1`: `submit_sum=0`, zero non-zero frames | PASS |
| Restore must force a whole frame | the first frame after `SW_RESTORE` (inputs identical to before minimising) really draws, 547 µs, readback 275,184 non-background pixels | PASS |

## 2. The key points of the three implementations

**(1) `need_full` is the single authority for "must be a whole frame"**

M1 (static-frame skip) and M2 (dirty-rectangle partial) are both "save where you can" optimisations whose premise is that **the target content is still trustworthy**.
Once the target has been rebuilt or its content has gone stale, that premise fails and both optimisations must give way. So M3 only adds one boolean:

```
g->need_full  →  M1: if (skip_static && !need_full)
              →  M2: if (dirty_on && !need_full && …)
              →  cleared only at frame end, after a real frame drew successfully
```

Four places set it: `ui_gpu_resize`, `ui_gpu_recover_device_removed`, restoring from minimised, and `Present` returning
`DXGI_STATUS_OCCLUDED`. **Not clearing it at the decision point** is deliberate: a mid-way `configure_targets` or upload failure leaves
this frame unfinished, and clearing early would abandon the "whole frame" requirement.

Why this is not "over-engineering": the swap chain is `FLIP_DISCARD` (see `docs/04`), so back-buffer content is decided by the system —
restoring from minimised, restoring from occluded, and after `ResizeBuffers` you may all get undefined content. And M1's skip submits nothing,
so a wrong skip leaves stale content on screen — this class of bug only shows up sporadically on real machines, static criteria miss it, and only the state machine catches it.

**(2) Not a single frame is submitted while minimised**

```c
if (window_minimized(g)) {          // HWND mode + IsIconic
    g->minimized_skip = true; g->need_full = true; g->minimized_frames++;
    return 0uLL;                    // no clear, no draw, no CopyResource, no Present
}
if (g->minimized_skip) { g->minimized_skip = false; g->need_full = true; }
```

It sits at the very front of `ui_gpu_render` (before the device check), so while minimised not even `GetDeviceRemovedReason`
or `configure_targets` is done. `minimized_skip` is only a redundant safety net: even if `IsIconic` has already flipped false at the moment of restore,
the next frame sets `need_full` once more because of `minimized_skip`.

**(3) `save_png` lifts upstream's pure-CPU encoder directly**

Ported as a whole from `build/blood-0.0.23/pkg/ui/win/d3d12_win.c` lines 1906–2095, renamed with the `png_*` prefix:
`png_put_be32` / `png_crc32_of` / `png_write_chunk` / `PngBitW` + `png_bw_*` / `png_adler32_of` /
`png_zlib_deflate_fixed` / `write_png_rgba`. Characteristics:

- a single RFC 1951 fixed-Huffman LZ77 block with a 14-bit hash table; if compression fails it falls back to STORED blocks, so a file can always be written;
- Sub filtering (1) compresses UI flat colour blocks and horizontal gradients extremely well: 800×600 / 480,000 px → **22,160 B**;
- no WIC is loaded (the first call would hold DLL/COM handles for a long time) and no zlib is pulled in.

The body of `ui_gpu_save_png`: `ui_gpu_read_pixels` fetches BGRA → swapped to RGBA in place → `write_png_rgba`.
It works in both windowed and headless mode, because `target_tex` exists in both.

## 3. Atlas eviction: we do not have to write it (a corrected conclusion)

The "atlas LRU eviction" written in the `docs/19` plan is in fact **something upstream already does**: the shelf allocator in `pkg/ui/win/text_win.c`
calls `forget_glyphs()` when the atlas fills up — it clears the CPU atlas and sets `dirty_y0/dirty_y1` to
`0/UI_ATLAS_DIM` (full height), so the next frame's backend `upload_atlas_rows` re-uploads the whole 4 MB table (`R8_UNORM 2048²`).

So what this stage changed is **the criterion rather than the code**: J3 of `p3_state` calls `ui_text_mark_all_dirty` directly
to simulate this path and verify "the dirty region is full height + pixels unchanged after a whole-table re-upload". The real eviction policy (which blocks to kick, by usage frequency)
belongs to the upstream text layer; the backend has no place to intervene and should not.

## 4. Criteria, verbatim

```
p3_state: headless mode
PASS J1 save-png-file          drawn=86 skip_prev=0 save_png=1 bytes=22160 sig=1 ihdr=800x600 expect=800x600
PASS J3 atlas-full-reupload    mark_all_dirty -> dirty=1 y=[0,2048) mid_us=157 back_us=12 px_diff=0
PASS J2 resize-forces-full     resize=1 skip_before=0 after_resize_us=41 settle=0
result: ALL PASS (0 failures)

p3_state: window mode
PASS J4a window-static-skip      first=3724 second=0 (second should be 0: static skip)
PASS J4b minimized-makes-no-submit  IsIconic=1 submit_sum=0 nonzero_frames=0
PASS J4c restore-forces-full     restore_frame_us=547 readback=1100736 nonbg=275184
result: ALL PASS (0 failures)
```

Pixel-level acceptance of the PNG goes through an external decoder (`System.Drawing`), because "an encoder you wrote yourself cannot verify itself":

```
png = 800x600  fmt=Format32bppArgb
diff_px = 0 / 480000   first = none
PNG PIXELS MATCH READBACK
```

## 5. One real accident: a dropped connection wrote the source as all zeros

The machine dropped mid-round (about 21:02), and on recovery `src/win/d3d11_win.c` had become **107,828 `0x00` bytes** —
the write was interrupted, the file was allocated at the new length but its contents were empty. `git diff` showed `Bin 94705 -> 107828 bytes`, and
`Select-String` could not even find `dirty_on` (the whole file had no non-zero byte), which is how it was pinned down that this was not an encoding problem but content zeroed out.

Handling: `git checkout -- src/win/d3d11_win.c` back to `20eba7a` (M2 was already committed, nothing lost), and all of M3's edits were redone.

Lesson (harder than the earlier `Set-Content` accident on M1):

1. **compile as soon as the edit is done, commit as soon as the compile is done**. M3's edits spanned one dropped connection and survived only because "the change is still in the conversation";
2. **validate a compilable unit as soon as it is changed**, do not "collect a batch of changes and compile then" — the longer the drop window, the bigger the loss;
3. after recovering from a drop, **check the file's byte head first** (`ReadAllBytes` + position of the first non-zero byte); do not trust `git status`'s
   `M`: it only says "differs from HEAD", not "the content is still the one I wrote".

## 6. Known limits

1. **`DXGI_STATUS_OCCLUDED` is only handled conservatively**: not treated as an error, `need_full` is set, but `Present(TEST)` is not used to
   probe liveness before deciding whether to keep submitting. When really occluded this burns GPU work for nothing; the cost is acceptable.
2. **Minimised only recognises `IsIconic`**: a window moved fully off-screen, or fully covered by other windows but not minimised, does not count —
   those cases are caught by `Present`'s OCCLUDED.
3. **`save_png` is synchronous and blocking**: about 20 ms for 800×600 (encoding includes one `CopyResource` + `Map`);
   1440p will visibly stall. It is positioned as "debug/export only", not made asynchronous.
4. **PNG is 8-bit RGBA only**, no 16-bit/greyscale/palette, and `pHYs` is not written (DPI information is lost).
5. **`need_full` does not distinguish "why a whole frame"**, it only counts the total (`full_forced_frames`); diagnosing relies on `UI_D3D11_TRACE`.

## 7. Regression

- `verify/p1_skip.c` (M1): 6/6 PASS, skip p50 10.6 µs.
- `verify/p2_dirty.c` (M2): 5/5 PASS, partial-frame render down 72.7%.
- `verify/a6_matrix.c`: PASS 5 / FAIL 0.
- `verify/a7_glyph.c`: PASS 8 / FAIL 0.
- `verify/p3_state.c`: headless 3/3, window 3/3 (new this round).

## 8. Roadmap closed out

All three slots of `docs/19` §5 are landed: M1 (static-frame skip) → M2 (dirty-rectangle partial redraw) → M3 (state machine + PNG).
What remains is the outer ring rather than cells on the roadmap:

- wiring `crash_dump_install_ex` into the Blood app itself (today it is wired on the probe side);
- the old problem of `smoke.exe` timing out in this machine's window session (recorded in `docs/20 §6`, still to be investigated);
- feasibility of raising the atlas from 2048² to 4096² (4 MB → 16 MB; needs measuring on this machine's 768 MB UMA).

## 9. Upstream ABI change check (0.0.23 → master, 2026-12-26)

Checked 2026-12-26. Local toolchain is `blood 0.0.23` (`#5451f8f8`); the latest upstream release **is still v0.0.23** (published 2026-12-25 16:48 CST), but master is already ahead by **≥60 commits** (≥30 in `pkg/ui` alone).

The `ref/ui_win.h` snapshot has been updated from the 0.0.23 version (15,090 chars / 23 function declarations) to the master version (19,402 chars / 30 declarations); the old snapshot is archived as `ref/ui_win-0.0.23.h`.

### 9.1 New interfaces (not implemented in this repo, all optional)

| Interface | Layer | Note |
| --- | --- | --- |
| `ui_gpu_set_shader_ready_cb` | GPU | HLSL hot-reload completion callback |
| `ui_gpu_reload_shaders_async` | GPU | asynchronously compile vs_5_1/ps_5_1 overrides; lazily loads `d3dcompiler_47.dll` on first call; coalesces requests to the newest |
| `ui_gpu_shader_reload_status` | GPU | packed status `gen \| state<<32 \| elapsed_ms<<36 \| msg_len<<52` (0=IDLE 1=BUSY 2=OK 3=ERROR) |
| `UI_CAP_SHADER_RELOAD` | capability bit | not set unless implemented; upstream will not fail a backend for that |
| `blood_win_set_titlebar` | shell | unified title-bar drag-region height (logical pt), flags, HTCLIENT exclusion rectangles (≤256) |
| `blood_win_set_window_icon` | shell | set window large/small icons from straight-alpha RGBA, DPI-scaled |
| `blood_win_set_window_opacity` / `blood_win_wake_ui` | shell | absent from the 0.0.23 header, new in master |

**Key conclusion**: `pkg/ui/win/d3d11_win.c` has seen **zero changes** since v0.0.23 shipped, the responsibilities of the 23 `ui_gpu_*` are unchanged, and M1/M2/M3's implementation targets and criteria are all unaffected. The 3 new `ui_gpu_*` belong to the HLSL hot-reload feature and can be implemented in a separate slot (p4) when needed, with criteria that likewise demand real numbers as self-evidence.

### 9.2 Semantic clarification (affects M3's PNG reading)

- `ui_gpu_read_pixels`: master states explicitly that **a live HWND surface is also guaranteed readable** — internally it replays the last frame into a temporary off-screen target and reads that back; the output is sRGB-encoded, **linearly premultiplied** BGRA8.
- `ui_gpu_save_png`: requires writing a straight-alpha RGBA8 sRGB PNG **after undoing premultiplication in linear space**.

**Current gap (known limit, to be fixed)**: this repo's `ui_gpu_save_png` only does the BGRA→RGBA channel swap and **does not undo premultiplication**. Because M3's criterion scene has alpha 255 everywhere (premultiplication is the identity there), `diff_px = 0/480000` cannot catch this deviation; once a semi-transparent region is exported, PNG colours will come out dark. Fix: before writing the PNG, undo premultiplication linearly with `c = a ? c * 255 / a : 0`, and keep the sRGB decode/encode order identical to upstream. Listed as an M4 candidate.

> Fixed on 2026-12-26, see `docs/23 §2`: the work is done in the linear space after sRGB decoding as `c/(a/255)`, then a 16384-entry table encodes back to sRGB; criterion `verify/p5_fence.c` section B + external decoding by `check_p5_png.ps1` measured a semi-transparent point at PNG `R199 G99 B50 A128` against the expected `R200 G100 B50 A128` (tolerance 3, actual deviation 1).

### 9.3 Changes on the reference-implementation side (no ABI change; for reference when following up)

- `d3d12_win.c`: #6545 screenshot readback / DComp alpha / HLSL hot reload (+1417/−227); #6597 1:1 images and fractional-DPI hairlines (+146/−18); #5612 image instance buffer past 1024.
- `text_win.c`: #6602 Segoe UI Variable optical sizes and a growable text buffer; #5399 removing the fixed 64-line wrap limit; #6541 Fluent icon expansion and UIA/clipboard polish.
- `shell_win.c`: #6616 unified title bar / Snap Layouts / DWM Mica (+1086/−24).

### 9.4 Follow-up strategy

Upstream runs on a one-release-per-day rhythm (0.0.19→0.0.23 on five consecutive days), so **the snapshot is not synced for every master commit**; once v0.0.24 ships, update `build\blood-0.0.23\` to the new version directory in one go and append a section here recording the delta.
