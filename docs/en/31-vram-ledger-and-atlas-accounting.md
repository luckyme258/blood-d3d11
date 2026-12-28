# 31 — VRAM ledger and atlas accounting (`UI_D3D11_ATLAS_STAT`)

One-line conclusion: the VRAM the backend always holds can be reported exactly — **2048² grayscale atlas 4.00 MB + lazily created RGBA companion atlas 16.00 MB when CT is on + off-screen target 0.29 MB (640×120)**, total 20.29 / 4.29 MB; these numbers answer the cost side of "should the atlas go to 4096" directly.

This is item ② of the "not done" list in the `docs/README` one-pager. Criterion **P20** (4 cases, each able to fail independently).

---

## 1. Why this item

Earlier documents all concluded "is feature X correct"; only scattered numbers spoke to "how much VRAM the backend itself holds":

- `26` (atlas capacity) measured **how many glyphs fit in the atlas**, not what filling it costs in VRAM;
- `27 §12` (P15) measured **upload time** only, not steady-state occupancy;
- `18 §6`'s 26.8 / 41.1 MB is a **whole-process WS / private** measure, including the Blood runtime, the D3D driver and DWM interaction, so it cannot be attributed to the atlas.

So decisions like "raise `UI_ATLAS_DIM` from 2048 to 4096" lacked a backend-scoped number. With it, the answer is immediate:

| Atlas dimension | R8 grayscale | RGBA companion (CT on) | Total | Feasible here |
| --- | --- | --- | --- | --- |
| 2048² (current) | 4.00 MB | 16.00 MB | **20.00 MB** | safe (measured) |
| 4096² | 16.00 MB | 64.00 MB | **80.00 MB** | **not advisable**: this machine's iGPU UMA is only 768 MB shared, and a 64 MB upload at median 31 ms (`27 §12`) stalls once on the first frame |

Conclusion: **consider 4096 only when the RGBA companion atlas itself becomes the bottleneck, and at that point accept 64 MB plus a 31 ms first frame** (exactly the trigger condition of item ① in `README`'s not-done list).

## 2. Scope (what is counted, what is not)

`atlas_stat_print()` prints one line at the end of each frame; the fields fall into exactly three classes (total = sum of the three):

| Field | Meaning | Value at 2048² |
| --- | --- | --- |
| `r8` | grayscale atlas `UI_ATLAS_DIM²` (R8_UNORM, `atlas_tex`) | 4,194,304 B |
| `rgba` | lazy RGBA companion atlas (`atlas_tex_rgba`, created only by `ensure_atlas_rgba()`); always 0 when `rgba_tex=0` | 16,777,216 B |
| `target` | off-screen render target `px_w*px_h*4` (`target_tex`, created by `configure_targets()`) | 307,200 B (640×120) |
| `total` | sum of the three | 21,278,720 / 4,501,504 B |

Plus three diagnostic fields: `dim` (atlas edge length), `rgba_uploads`/`rgba_rows` (full-table upload count and rows so far, meaningful only in CT builds), `overlay` (`is_overlay`, i.e. the DCOMP no-HWND path, where no companion atlas is created).

**Not counted** (deliberately, otherwise the numbers drift per use case and lose the "backend fixed allocation" scope):

- `image_tex[256]` and `externals[]` (vary with the number of user-submitted images);
- swapchain back buffers (the `Present` side, window mode only — the scope of `11`/`18`);
- CPU-side arrays such as the glyph table and `ct_bits` / `run_pol` (that is RAM, not VRAM, see `18 §6`);
- driver-internal compression or lazy allocation of resources — this is **allocation size**, not residency; the two can only be read together in the whole-process WS of `18 §6`.

## 3. Implementation (three places, none on the hot path)

| Location | Content |
| --- | --- |
| `UiGpu` (after `frame_ix`) | `uint32_t stat_every; uint64_t stat_frames;` (outside the CT `#if`, present in both builds) |
| `atlas_stat_print(UiGpu *g)` | defined before `draw_images`; computes the line per the table above and `fprintf(stderr, ...)`; CT-only fields sit inside `#if UI_HAVE_CLEARTYPE_ABI` and are 0 in non-CT builds |
| `ui_gpu_render` | after `configure_targets()` succeeds, parse `UI_D3D11_ATLAS_STAT` **every frame** (first char `1`..`9` → `atoi`, else 0; empty or invalid means off) |
| End of frame (before `cb_end_frame(g)`) | `if (g->stat_every && (++g->stat_frames % g->stat_every) == 0u) atlas_stat_print(g);` |

`stat_every` defaults to 0, so **with the environment variable unset this item makes zero calls** (A3 asserts exactly that). `stat_frames` counts only frames that actually finished `render`, not client frame numbers, so `STAT=2` prints the "2nd and 4th render".

An old warning was fixed along the way: `UiWinShared *s = g->shared;` at the top of `draw_glyphs()` is now used only by the CT branch, so non-CT-ABI builds reported `-Wunused-variable` → the declaration moved inside `#if UI_HAVE_CLEARTYPE_ABI`, and a6/a7 recompile with **zero warnings**.

## 4. Criterion P20 (`verify/p20_atlasstat.c` + `verify/p20_atlasstat.ps1`)

The probe only renders N frames stably (`UI_D3D11_SKIP_STATIC=0`, `UI_D3D11_DIRTY=0`, really drawing and reading back every frame); the numbers are captured from stderr by the script and compared field by field. The `CHECK` labels below are Chinese strings printed by `p20_atlasstat.ps1` and are left verbatim; what matters is the verdict and the counts after each label.

```
$ powershell -NoProfile -ExecutionPolicy Bypass -File verify\p20_atlasstat.ps1
CHECK A1 CT 开：R8+RGBA 伴随图集+target 都入账          =PASS  lines=2 exit=0
CHECK A2 CT 关：RGBA 图集不建、total 少 16 MB            =PASS  lines=2 exit=0
CHECK A3 未设 STAT：一行都不打（默认零开销）             =PASS  lines=0 exit=0
CHECK A4 STAT=2：只打 frame=2/4（第 1/3 帧静默）          =PASS  lines=2 exit=0
P20=OK
```

Meaning of the four checks: A1 CT on — R8, RGBA companion atlas and target are all accounted; A2 CT off — no RGBA atlas, total 16 MB lower; A3 no STAT — not a single line (zero cost by default); A4 STAT=2 — only frames 2 and 4 print (frames 1 and 3 silent).

Raw stderr lines (usable directly as a baseline):

```
# A1: BLOOD_UI_CLEARTYPE=1 + UI_D3D11_ATLAS_STAT=1, 2 frames
atlas-stat frame=1 dim=2048 r8=4194304 rgba_tex=1 rgba=16777216 target=307200 total=21278720 rgba_uploads=1 rgba_rows=2048 overlay=0
atlas-stat frame=2 dim=2048 r8=4194304 rgba_tex=1 rgba=16777216 target=307200 total=21278720 rgba_uploads=1 rgba_rows=2048 overlay=0

# A2: BLOOD_UI_CLEARTYPE=0 + STAT=1, 2 frames
atlas-stat frame=1 dim=2048 r8=4194304 rgba_tex=0 rgba=0 target=307200 total=4501504 rgba_uploads=0 rgba_rows=0 overlay=0
atlas-stat frame=2 dim=2048 r8=4194304 rgba_tex=0 rgba=0 target=307200 total=4501504 rgba_uploads=0 rgba_rows=0 overlay=0
```

How to read it:

- **A1 vs A2 is the only contrast with discriminating power**: with CT off, `rgba_tex=0 rgba=0 total=4501504`; with CT on, exactly 16,777,216 B more — this turns "CT costs a 4× atlas" from a sentence in a document into a re-checkable number.
- **A3 is the "no idle work" criterion**: a new debug observation must produce no output on the default path.
- **A4 is the real "once per N frames" semantic criterion**: having lines is not enough; the frame numbers must be 2 and 4, not 1 and 2 (the latter means the modulo was written before the counter increments).
- `rgba_uploads=1 rgba_rows=2048` shows the companion atlas is **one full-table 16 MB upload**, the same source as the median 31 ms measured in `27 §12` (P15); `overlay=0` shows the headless path is not the DCOMP branch.

## 5. Regression (re-run the same day, one at a time)

| Criterion | Result |
| --- | --- |
| A6 `a6_matrix.exe` | `PASS 5 / FAIL 0` (GRAY still `readback=188`) |
| A7 `a7_glyph.exe` | `PASS 8 / FAIL 0` |
| P13 `p13_polbg.exe` | `pol2 1.206 / bg240 0.001 / auto 0.000 / dark 0.947` all PASS |
| P17 `p17_mixedpol.exe` | `PASS` (both halves of the mixed run byte-identical = ground truth) |
| P18 `p18_shaping.exe 12` | `pixels_same=yes (max=0)`, K=64 delta +17 µs (absolute value affected by background load) |
| P19 `p19_graybg.exe` | `P19=OK`, all five checks PASS (bg32 1.5486 / bg128 0.5845 / bg240 0) |
| P9 `p9_ctsample.exe` | `CTPROBE=OK` |
| P11 `p11_ab.exe` | `P11=OK`, px16 dark `d_ink=-160 d_inksum=+0.9% d_edge=-1.2%` |

`stat_every` is read once at the end of `render` and enters no per-glyph or per-quad loop, so every pixel criterion above matches the baseline exactly — which is why this item can stay in the default build safely.

## 6. Reproduction

```powershell
# 1) after changing the backend, refresh the neutral copy the probe uses
Copy-Item src\win\d3d11_win.c build\p9_backend.c -Force
# 2) build the probe (needs the dev test tree's ui header + the CT text_win object)
zig cc -target x86_64-windows-gnu -O2 -I <tree>\pkg\ui -I <tree>\pkg\ui\win -I src `
  -o build\p20_atlasstat.exe verify\p20_atlasstat.c build\p9_backend.c build\text_win_ct.o `
  -ld3d11 -ldxgi -ldwrite -lgdi32 -luser32 -lole32 -luuid
# 3) run the criteria (the script sets its own env and captures stderr itself)
powershell -NoProfile -ExecutionPolicy Bypass -File verify\p20_atlasstat.ps1
# 4) run one case by hand (to look at the numbers)
$env:BLOOD_UI_CLEARTYPE='1'; $env:UI_D3D11_ATLAS_STAT='1'
.\build\p20_atlasstat.exe build\p20a 2 2> build\p20a.err
```

## 7. Known limitations

1. **Allocation size ≠ residency**: the D3D11 driver may compress or defer submission of regions that are never sampled; this item only guarantees "how much we asked for". For residency, read the whole-process WS in `18 §6`.
2. **`target` scales with resolution**: at 1366×768 it is 4,198,656 B (≈4 MB), larger than the 2048² atlas — always report `px_w*px_h` with it, never compare against the 0.29 MB of 640×120.
3. **`rgba_uploads`/`rgba_rows` are cumulative** and never reset; for a "how many rows uploaded in one frame" criterion use the C4 counter in `27`, not this line.
4. This item **does not change rendering**, so there is no before/after pixel comparison — its "before" is "no such line of output", and A3 pins that direction.
