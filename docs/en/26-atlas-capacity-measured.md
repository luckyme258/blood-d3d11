# 26 — Atlas capacity measured: is 2048² actually enough

- When: 2026-12-26
- Trigger: the user asked "the atlas is 2048 now — do we need to make it the maximum?"
- Conclusion first: **do not jump to 4096 blindly.** 2048² (4 MB of R8) uses 67.6 % for "1500 CJK glyphs × 6 sizes" and overflows into re-rasterisation thrash for "3000 glyphs × 4 sizes". If it really must grow, 4096² is the only sensible step, but it has to be changed upstream (`UI_ATLAS_DIM` is an upstream header constant; this repo cannot change it unilaterally).

## 1. Why this is not a "pick a number" question

Reading upstream `pkg/ui/win/text_win.c` gives three hard facts that decide the payoff and the cost of growing the atlas:

1. **At most one upload per frame, not one per glyph.** `text_win.c:939-940` merges newly written rows into a single `[dirty_y0, dirty_y1)`, and `ui_gpu_render` (`src/win/d3d11_win.c:2925-2926`) calls `upload_atlas_rows` once per frame; `UpdateSubresource` copies straight from the atlas memory with no intermediate buffer. Uploaded bytes = rows × `UI_ATLAS_DIM`.
   → So when `DIM` doubles, the rows taken by the same glyph count roughly halve, and **steady-state uploaded bytes stay about the same**; only the first-frame full-image upload goes from 4 MB to 16 MB (one-off).
2. **Overflow is not a crash, it is a thrash loop.** `text_win.c:929-932` sets `atlas_full = true; return NULL` when the shelf does not fit, so that glyph stays out of the atlas; on the next frame `ui_text_begin_frame` (783) sees `atlas_full` and calls `forget_glyphs()`, clearing everything so visible glyphs get rasterised again.
   → The cost is **CPU (DirectWrite rasterisation)**, not VRAM. This machine has 2 cores; thrash hurts more than "12 MB more VRAM".
3. **The same high-water line also has `GLYPH_CAP = 16384`** (`GLYPH_BITS 14`). Glyph entries = glyphs × sizes: 3000 × 6 = 18000 > 16384, so the hash fills first (`text_win.c:867-868` sets `atlas_full` the same way).
   → Quadrupling the atlas without relaxing `GLYPH_CAP` in step cuts the payoff in half.

## 2. Measurements (probe `verify/atlas_cap.c`, upstream `text_win.c` compiled as-is, face 0 regular, scale 1.0)

Definition: `high_water` = scanning the 2048×2048 atlas for the last non-empty row, i.e. the real occupied rows (not the dirty span, not an estimate).

| Scenario | cumulative high_water | of 2048 rows | overflow |
| --- | --- | --- | --- |
| Latin 48 chars @16px | 15 | 0.7 % | none |
| CJK 1500 glyphs @12/13/14/16/20/24 (6 sizes) | 1385 | 67.6 % | none |
| CJK 3000 glyphs @13/16/20/32 (4 sizes) | 2046 | 99.9 % | **32px only fits 1390/3000, 1610 glyphs lost** |
| CJK 3000 glyphs @32px single size | 1590 | 77.6 % | none |
| CJK 3000 glyphs @16px single size | 419 | 20.5 % | none |
| CJK 7000 glyphs @16px single size | 982 | 47.9 % | none |
| CJK 7000 glyphs @13/16/20 (3 sizes) | 2040 | 99.6 % | **20px only fits 1851/7000 (also hits GLYPH_CAP)** |
| mixed CJK/Latin 3000 glyphs @14/16/20 | 780 | 38.1 % | none |

Reading the table:

- **A single size is cheap**: 3000 CJK glyphs @16px take only 20.5 %; even 7000 CJK glyphs (the GB2312 full-set order) @16px take only 47.9 %. A single 32px size for headlines takes 77.6 %.
- **The real killer is the number of sizes, not the glyph count.** Each size is an independent glyph cache and the rows add up linearly: 1500 glyphs × 6 sizes = 67.6 %, while 3000 glyphs × 4 sizes hits 99.9 % and starts dropping glyphs.
- Upload for one new size (the frame where it first fills), examples: `13px→156 rows / 0.32 MB`, `20px→325 rows / 0.67 MB`, `24px→458 rows / 0.94 MB`. That is a **one-off** cost (valid until the glyphs are cleared by `forget_glyphs`).

## 3. Is 4096² worth it

- Capacity: rows ×2 and glyphs per row ×2, so theoretically ≈ ×8 glyph capacity (allowing for end-of-row waste, the measured order is ×2 rows and ×4 area). Extrapolating the table, at 4096² "3000 glyphs × 4 sizes" takes about 25 % and "7000 glyphs × 3 sizes" about 25 % — comfortable headroom.
- VRAM: R8 single channel, 2048² = 4 MB → 4096² = 16 MB (+12 MB). This machine's HD 7480D has 768 MB UMA and FL11_0 caps at 16384, so it is **legal on the hardware and affordable**.
- Bandwidth: steady-state upload bytes stay about the same (see §1.1); only the first-frame full upload goes 4 MB → 16 MB. **Correction (measured 2026-12-28)**: the earlier "one-off, 1–2 ms" here was wrong — the measured landing of a 2048² RGBA 16 MB in one frame on this machine is min 8.7 / median 31 ms, see `27` §12.
- Risk: `UI_ATLAS_DIM` is used by `text_win.c` to allocate the atlas buffer, to decide shelf wrapping, and to compute uv (uv = row/column ÷ DIM). All three must share one source; **if this repo changed the constant alone, every uv would be wrong and glyphs would misalign** — so this is not something this repo can decide by itself.

## 4. Recommendations (cheapest first)

1. **Control the number of sizes first**: keep the UI's font sizes at ≤4 steps (body 14/16 + heading 20 + display 24 already covers 90 % of the 6-step demand). Zero cost, and it pulls the watermark from 99.9 % back to the 40 % level.
2. **Treat large sizes separately**: text above 20px (headings) naturally has few glyphs but a large area per glyph, which is what eats rows; if the large-size copy in the UI is not fixed (dynamic titles), pin it to a few steps so it does not create new steps as content changes.
3. **If an issue is filed, file 4096 together with a relaxed GLYPH_CAP**, with this table as evidence. An atlas-only request leaves half the payoff on the table even if upstream changes it.
4. "Maximum" (8192²+) is not recommended: 64 MB of VRAM per atlas and a 64 MB first-frame upload are pure loss on this UMA machine, and 4096 already gives ×8 glyph capacity, beyond what a real UI needs.

## 5. Reproduction

```powershell
cd <repo>
$env:ZIG_LOCAL_CACHE_DIR='<repo>\.zig-local'; $env:ZIG_GLOBAL_CACHE_DIR='<repo>\.zig-global'
$zig='zig'
& $zig cc -target x86_64-windows-gnu -O2 -c -I build\blood-0.0.23\pkg -I build\blood-0.0.23\pkg\ui -I build\blood-0.0.23\pkg\ui\win -o build\text_win_up.o build\blood-0.0.23\pkg\ui\win\text_win.c
& $zig cc -target x86_64-windows-gnu -O2 -I build\blood-0.0.23\pkg -I build\blood-0.0.23\pkg\ui -I build\blood-0.0.23\pkg\ui\win -o build\atlas_cap.exe verify\atlas_cap.c build\text_win_up.o -ldwrite -lgdi32 -luser32 -lole32 -luuid
$env:AC_CORPUS='cjk'; $env:AC_COUNT='3000'; $env:AC_SIZES='13,16,20,32'
.\build\atlas_cap.exe
```

Probe parameters: `AC_CORPUS=latin|cjk|mixed`, `AC_COUNT=unique glyph count`, `AC_SIZES=list of pixel sizes`, `AC_CHUNK=glyphs per shape call` (default 1000), `AC_SCALE`.
Upstream `text_win.c` compiles to a standalone .o with `zig cc -c`, outside the Blood toolchain — that is what makes this probe possible (`docs/09` once wrongly concluded that a Blood build product was required).

## 6. Two pitfalls the probe itself hit (recorded so they are not repeated)

1. **`clip_cap = 0` drops every run**: `text_shape_impl` has `if (!clips || !clip_count || *clip_count >= clip_cap) continue;` (line 1440) — every run must occupy a clip slot. The first probe version passed `clips=NULL, clip_cap=0`, measured `glyphs=0` everywhere, and nearly concluded "upstream cannot shape headless".
2. **`TextRun.size_milli` is milli-points, not milli-pixels**: `text_win.c:1485` computes `size_pt = size_milli / 16`. Passing `px*1000` turns 16px into 1000pt, glyphs exceed `GLYPH_MAX_PX 256` and are dropped, which looks like "only 4 glyphs come out".

## 7. Addendum 2026-12-26 13:0x: upstream answered this question with a "dual atlas"

The second `ref/` sync (master `cef26b69`) showed upstream adding **ClearType dual atlases** to `pkg/ui` that midday: the A8 atlas stays 2048²,
plus a lazily allocated **2048×2048 RGBA8 companion atlas** (16 MB), where one bit per glyph set by `ui_text_set_ct_mask` decides which sampling path to take;
overlay surfaces switch it off entirely (zero bytes).

Effect on this document's conclusions:

- The "grow to 4096" route has been **routed around upstream via dual atlases**, so this repo has even less reason to touch `UI_ATLAS_DIM`.
- But the capacity arithmetic is unchanged: the companion atlas has the same dimensions and semantics as the A8 atlas measured here, so this document's "sizes × glyph count" watermark conclusions hold for both atlases at once.
- Total VRAM goes from 4 MB to 4 + 16 = 20 MB (acceptable under 768 MB UMA); this machine still does not need 4096.

The adaptation plan and criteria are in `docs/27`.

## 8. Addendum 2026-12-28 02:0x: 4096 actually measured (probe `verify/p14_atlas4096.ps1`)

Everything in §3 about 4096 was paper extrapolation. This section turns it into real numbers: the probe copies upstream `pkg/ui/win/{text_win.c,ui_win.h}`
into a mirror directory `build\p14*`, **changes only two constants** (`UI_ATLAS_DIM 2048u→4096u`, `GLYPH_BITS 14u→15u`), and compiles `verify/atlas_cap.c` as-is (`high_water` still scans the whole atlas for the last non-empty row). Not one line of upstream source or of this repo's backend was changed.

Three binaries measured the same day with the same definition (`-Lite` skips groups 4 and 5):

| Scenario (cjk starting at 4E00) | 2048 (upstream as-is, `GLYPH_CAP 16384`) | 4096 + 15bit (`GLYPH_CAP 32768`) | 4096 + 14bit (for attribution) |
| --- | --- | --- | --- |
| 1500 glyphs × 6 sizes 12/13/14/16/20/24 | 1385 rows 67.6 %, 0 lost | **702 rows 17.1 %, 0 lost** | same as 15bit (cap not hit) |
| 3000 glyphs × 4 sizes 13/16/20/32 | 2046 rows 99.9 %, **32px fits only 1390/3000, 1610 lost** | **1485 rows 36.3 %, 0 lost** | 1485 rows 36.3 %, **0 lost** |
| 7000 glyphs × 3 sizes 13/16/20 | 2040 rows 99.6 %, **20px fits only 1851/7000, 5149 lost** | **1580 rows 38.6 %, 0 lost** | **20px fits only 2384/7000, 4616 lost** |
| 3000 glyphs × 32px single size | (12-26 table: 1590 rows 77.6 %, 0 lost) | 1485 rows 36.3 %, 0 lost | same |
| 3000 glyphs × 16px single size | 419 rows 20.5 % | 220 rows 5.4 % | same |
| mixed CJK/Latin 3000 glyphs × 3 sizes | 762 rows 37.2 % | 395 rows 9.6 % | same |

**Attribution (the most valuable column of this round)**:

- "3000 glyphs × 4 sizes" already loses 0 at 4096 **and** 14bit → that class is **pure atlas capacity**, solved by growing the atlas.
- "7000 glyphs × 3 sizes" = 21000 glyph entries: at 4096+14bit it still loses 4616 → that class hits **`GLYPH_CAP 16384` first**, which growing the atlas cannot fix; `GLYPH_BITS` must go to 15 (`GLYPH_CAP 32768`) at the same time.
- Conclusion: **"atlas 4096" alone is an incomplete proposal; atlas and glyph table must be relaxed together** (consistent with §4.3, now backed by numbers).

**Cost side (measured in the same round)**:

- First-frame full upload: `dirty span=[0,DIM)` → 4,194,304 B at 2048, 16,777,216 B at 4096 (4×, one-off).
- Steady-state upload bytes barely move: in the losing frame the 13px size uploads 156 rows × 2048 = 319,488 B at 2048 versus 85 rows × 4096 = 348,160 B at 4096 (+9 %), matching the §1.1 derivation.
- VRAM: A8 atlas 4 MB → 16 MB; if upstream's CT dual atlases follow to 4096, the RGBA companion atlas goes 16 MB → **64 MB**, total 20 MB → **80 MB** (still feasible under 768 MB UMA, but that is paper: the first-frame upload of a large RGBA atlas was not measured on this machine).
- Upstream not adopting 4096 does not affect this repo: all this repo does is remember "how much water is used" — **with the UI's font sizes pinned to ≤4 steps, 2048 is enough**; only beyond 4 steps or above ten thousand glyphs is 4096 needed.

Reproduction: `pwsh -File verify\p14_atlas4096.ps1` (full matrix, about 90 s including 3 compilations; `-Lite` runs only the first three groups).
