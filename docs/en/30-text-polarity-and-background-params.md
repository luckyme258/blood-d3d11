# 30 · Text polarity and background colour parameterisation (draw_pad)

> Conclusion first: the bug we owned in `myzig#30` — "`pol` is always 0, `bg` is always 0.94/0.06, `TextRun.align` is never read" —
> **is fixed**. Polarity goes through `draw_pad` bits 25..26, the background through bits 17..24, all four P13 checks PASS,
> and the A/B baseline (`27` §11) six sets of numbers are **character-for-character identical to before the fix**, with no regression.

## 1. What the state was before the fix

| Fact | Where |
| --- | --- |
| The shader takes polarity from `pol = clip_ix >> 30`: `pol==1` → bg 0.94, `pol==2` → bg 0.06, everything else falls into the else branch that "infers from ink luminance" | `ref/shaders.hlsl` `txb_ct_coverage` |
| The C side **never wrote** the top 2 bits of `clip_ix` (`ct_pad` used only the low 16 bits of contrast + bit16 for BGR) | `src/win/d3d11_win.c`, `ct_pad` assembly at frame start |
| So `pol` was always 0 and everything took the else branch: `smoothstep(0.35,0.65,ink_srgb)` infers the background polarity | same as above |
| The design intent was for `TextRun.align`'s `UI_RUN_ON_LIGHT/DARK` to feed `pol`; **the wiring was missing** | `src/win/ui_win.h:27` |

The consequence: dark text on a light background happened to be right (the inference worked), while light text on a dark background,
on a mid-grey background, or on a coloured button mixed the wrong background colour, and the gamma-space blending at the subpixel edges drifted with it.

## 2. The data path (DrawCB.draw_pad bit layout)

`DrawCB` is the 16 B constant block `UpdateSubresource`'d before every draw, and `pad` is its 4th uint.
Both the ClearType pass and the non-CT pass bind it, so widening the bits needs no new buffer.

| Bits | Meaning | Values |
| --- | --- | --- |
| 0..15 | ClearType contrast | 1000..2200; 0 → 1400 (upstream semantics) |
| 16 | BGR subpixel order | decided by `SPI_GETFONTSMOOTHINGORIENTATION` |
| 17..24 | **background sRGB** | `v/255`; 0 = unspecified, falls back to the polarity's 0.94 / 0.06 |
| 25..26 | **polarity** | 0 = auto (infer from ink luminance), 1 = on light (0.94), 2 = on dark (0.06) |

On the shader side, `glyph_ct_fs`:

```hlsl
uint  pol  = (draw_pad >> 25u) & 3u;      // when 0, fall back to clip_ix >> 30 (legacy path)
if (pol == 0u) pol = inp.clip_ix >> 30u;
uint  bg_q = (draw_pad >> 17u) & 0xFFu;   // when 0, fall back to the pol constant
float bg_srgb = (bg_q > 0u) ? ((float)bg_q / 255.0) : 0.0;
```

`txb_ct_coverage()` gained a `bg_srgb` parameter: when `bg_srgb > 0` it is used directly as the background colour of the gamma-space blend,
and `pol` is no longer consulted. The greyscale `glyph_fs` **was not touched** (it still uses `clip_ix >> 30` + constants); why is in §6.

## 3. How the C side decides these two values

1. **Polarity (once per frame, O(runs))**: scan every `TextRun.align`, counting only `UI_RUN_ON_LIGHT` and `UI_RUN_ON_DARK`;
   one kind only in the frame → write 1 / 2; both present (light-on-dark and dark-on-light on the same screen) or neither declared → keep 0 and let the shader auto.
2. **Background colour**: 0 (auto) by default. The true value should come from the layer above; there is no such path yet, so an environment variable serves as the tuning hook for now.
3. **Debug hooks (verification only, not on the product path)**:
   - `UI_D3D11_CT_POL=1|2` forces the polarity;
   - `UI_D3D11_CT_BG=1..255` supplies the background luminance directly;
   - `UI_D3D11_CT_TRACE=1` prints `ct-pad=0x… contrast=… bgr=… bg=… pol=…` every frame.

Measured print (p11's light-background pass): `ct-pad=0x20004b0` → `0x4b0` = contrast 1200,
`0x2000000` = pol 1, bg 0 — the bits really are moving, it is not "changed it and nothing looks different".

## 4. Criterion P13 (`verify/p13_polbg.c`)

Same page (560×72, 14 px, 45 mixed Chinese/English glyphs), CT forced on, 6 scenarios that change only `align` / environment variables:

| Scenario | align | env | Expectation |
| --- | --- | --- | --- |
| `light_onlight` | ON_LIGHT | — | baseline (pol=1) |
| `light_pol2` | ON_LIGHT | `CT_POL=2` | forced the other way, pixels must change |
| `light_bg240` | ON_LIGHT | `CT_BG=240` | equivalent to pol=1 (0.94) |
| `light_auto` | 0 | — | per-pixel identical to `light_onlight` (no regression) |
| `dark_ondark` | ON_DARK | — | baseline (pol=2) |
| `dark_onlight` | ON_LIGHT | — | polarity flipped, pixels must change |

Measured (this machine, A4-5300 / HD 7480D, headless):

| Comparison | mean | pixels >4 | max |
| --- | --- | --- | --- |
| pol2 vs onlight | **1.206** | 2168 | 46 |
| bg240 vs onlight | **0.001** | 0 | 1 |
| auto vs onlight | **0.000** | 0 | 0 |
| dark polarity flipped | **0.947** | 2242 | 45 |

All four checks PASS (`P13=OK`): polarity really reaches the shader; giving the background directly differs from the constant polarity only by quantisation error (≤1/255);
the old auto behaviour is per-pixel unchanged; and in the dark scenario a flipped polarity is immediately visible.

## 5. Regression: the six A/B baseline sets unchanged

Re-running `verify/p11_ab.c` on the new backend (criteria as in `27` §11), the six sets of numbers are **character-for-character identical** to before the fix:

| Size | Scenario | ink off→on | sub (share) | d_inksum | d_edge |
| --- | --- | --- | --- | --- | --- |
| 13 | light | 1991 → 2013 | 1668 (82.9%) | −4.2% | −7.7% |
| 13 | dark | 1835 → 1906 | 1530 (80.3%) | +6.7% | −1.5% |
| 14 | light | 2161 → 2165 | 1779 (82.2%) | −4.2% | −6.2% |
| 14 | dark | 1976 → 2047 | 1641 (80.2%) | +5.7% | −0.5% |
| 16 | light | 2889 → 2877 | 2199 (76.4%) | −7.3% | −4.8% |
| 16 | dark | 2671 → 2511 | 1982 (78.9%) | +0.9% | −1.2% |

Which is reasonable: those two sets already sit near 0.94 / 0.06 backgrounds, so wiring up polarity only replaced "guessing" with "being told".

## 6. Boundaries and leftovers

1. ~~**Mixed runs on one screen still go auto**~~ → **done (§8, criteria P17/P18)**: at draw time the CT pass is split again by each run's `align`,
   each segment using its own `pad`'s pol bits; `UI_D3D11_CT_POL` forcing still overrides run level.
   The old "only adopt when the whole frame agrees, mixed runs fall back to 0" logic is kept as a fallback (used when there is no run-level information, e.g. a build without the CT ABI).
2. ~~**The greyscale path is not wired**~~ → **done (§10, criterion P19)**: `glyph_fs` now reads `draw_pad`'s pol / bg first,
   and the backend splits by run polarity on the greyscale pass too (`draw_glyphs_plain`). Measured before the change, `UI_D3D11_CT_BG` had
   no effect at all on the greyscale path (difference always 0); after it, bg=32 differs from the pol=1 constant by 1.55 levels and bg=128 by 0.58 levels.
3. **The background colour has no upstream source**: `TextRun` carries no background colour, `pol` is only "two constants, light/dark". The true value must either be passed down through the ABI or
   sampled by the backend from the underlying quad at the same position (both need a new ABI), so for now only the environment variable exists and `pol` remains an approximation.
4. ~~**Upstream `text_win.c` does not write the top 2 bits of `clip_ix`**~~ → **corrected this round**: the current dev tree's `text_win.c:2029-2030`
   is `pol = (tr->align & UI_RUN_ON_LIGHT) ? 1 : ((ON_DARK) ? 2 : 0); em.clip_ix = clip_ix | (pol << 30);`,
   so polarity **is** already written. What the greyscale path always lacked was not polarity but the **background colour** (`clip_ix` has no room for background luminance).

## 7. Reproduce

```powershell
# 1. Generate the SM5 header (rebuild the tool first: k_specs has the two new CT entries, the old exe emits only 11)
zig cc -target x86_64-windows-gnu -O2 -o tools\gen_shaders.exe tools\gen_shaders.c
.\tools\gen_shaders.exe ref\shaders.hlsl src\shaders_sm5.h     # 13 entries, glyph_ct_fs 11,048 B

# 2. Sync into the dev tree, then build (one build at a time)
copy src\win\d3d11_win.c  <tree>\pkg\ui\win\d3d11_win.c
copy src\shaders_sm5.h    <tree>\pkg\ui\win\shaders_sm5.h
blood build bench/ui

# 3. Probe (headless, no interactive session needed)
zig cc -target x86_64-windows-gnu -O2 -I <tree>\pkg\ui -I <tree>\pkg\ui\win -I src ^
  -o build\p13_polbg.exe verify\p13_polbg.c build\p9_backend.c build\text_win_ct.o ^
  -ld3d11 -ldxgi -ldwrite -lgdi32 -luser32 -lole32 -luuid
.\build\p13_polbg.exe build\p13

# 3b. Background colour on the greyscale path (§10): two builds of the same probe, new = current code, old = pre-HEAD code + old SM5 header
#     — note the -I order: a quoted include finds shaders_sm5.h in the first -I directory, so build\old must come before the dev tree
zig cc -target x86_64-windows-gnu -O2 -I build\old -I <tree>\pkg\ui -I <tree>\pkg\ui\win -I src ^
  -o build\p19_old.exe verify\p19_graybg.c build\p9_backend_old.c build\text_win_ct.o ^
  -ld3d11 -ldxgi -ldwrite -lgdi32 -luser32 -lole32 -luuid
git show HEAD:src/win/d3d11_win.c > build\p9_backend_old.c    # pre-change copy (run this line first)

# 4. run-level polarity (§8) and shaping cost (§9)
.\build\p17_mixedpol.exe build\p17
.\build\p18_shaping.exe 12
```

## 8. Run-level polarity splitting (criterion P17)

P13 only opened up "one polarity per frame": `pad_pol` is decided by **every run's declaration**, so as soon as one screen has both on-light and on-dark,
the whole frame falls back to 0 (auto) and both halves share one background assumption — mid-tone ink on one of the halves is then necessarily wrong.

### 8.1 Implementation (three places, all in this repo's `src/win/d3d11_win.c`)

1. **Get run→glyph intervals**: `shape_layer_glyphs` no longer feeds the whole run table to the engine in one call, but does
   **bands outer, runs inner**, calling `ui_text_shape_band(run_count == 1)` each time. Glyph order is exactly as before
   (still ascending by run within a band, still ascending across bands), but each call returning `n` tells us directly "this run's glyphs are in
   `[cur, cur+n)`", and we write its polarity into `g->run_pol[]` on the way (1 byte per GlyphInst: 0 undeclared / 1 on-light / 2 on-dark).
   The engine internals (`text_shape_impl`) already loop per run, so hoisting it out only adds one function call per run,
   with no need for any spatial guessing (looking up by rect would become O(glyphs×runs)).
2. **Draw splits twice by (CT flag, polarity)**: the segment key of `draw_glyphs` was "CT flag", now "CT flag + run polarity";
   the CT segment's `pad` becomes `pad_nopol | pol << 25` (`pad_nopol = ct_pad & ~(3u<<25)`), and greyscale segments keep pad 0 as before.
3. **Forcing wins**: with `UI_D3D11_CT_POL=1|2` set, `g->pol_forced` is set and drawing uses the frame-wide `ct_pad` directly,
   so the tuning hooks still override everything; `UI_D3D11_CT_BG` is a global background and is unaffected by the splitting.

Builds with no CT ABI (probes like A6/A7 compiled against the `src\win\ui_win.h` stub header) have no `run_pol` memory at all,
and `run_pol_buf()` returns NULL, falling back to the old frame-wide logic.

### 8.2 Criterion P17 (`verify/p17_mixedpol.c`)

Ink is **neutral grey 128**: near-black or near-white ink is almost always judged right under auto, and only mid-tones force the difference out.
A 640×120 canvas, left half light background (0.96) + right half dark background (0.07), two runs declaring on-light / on-dark; the truth scenes are
"a whole canvas of one colour + a single run at the same position + explicit polarity", plus a separate align=0 image at the same position as the auto control.

```
DIFF mixed_vs_truth_left   mean=0.0000 over4=0    max=0
DIFF mixed_vs_truth_right  mean=0.0000 over4=0    max=0
DIFF mixed_vs_auto_left    mean=0.9233 over4=2387 max=16
DIFF mixed_vs_auto_right   mean=0.4146 over4=2185 max=8
CHECK 1 mixed left half == explicit on-light truth (byte for byte)     =PASS
CHECK 2 mixed right half == explicit on-dark truth (byte for byte)    =PASS
CHECK 3 left half falling back to auto really differs (criterion is not a no-op)        =PASS
CHECK 4 right half falling back to auto really differs (criterion is not a no-op)        =PASS
P17=OK
```

C1/C2 are "the splitting really takes effect": both halves of the mixed frame are **byte-identical to their own single-polarity truth (max=0)**.
C3/C4 are "this criterion is not a no-op": with the same ink at the same position, falling back to frame-wide auto leaves the two halves differing by means of 0.92 / 0.41 and
2387 / 2185 pixels over 4 levels — **the old behaviour really was wrong in this scenario**, it is not a theoretical risk.

### 8.3 Regression (re-run the same day after the change, numbers match pre-change)

| Regression item | Result |
|---|---|
| A6 matrix (5 items: TRI/STROKE/IMAGE/VIBRANCY/GRAY) | **PASS 5 / FAIL 0** (GRAY still readback=188) |
| A7 glyphs (8 items: shaping/atlas/dirty rows/ink/segments/origin/cache/dirty-row consumption) | **PASS 8 / FAIL 0** |
| P13 four polarity checks | `pol2 1.206 / bg240 0.001 / auto 0.000 / dark 0.947` all PASS |
| p9_ctsample (CT sampling end to end) | `CTPROBE=OK`, trace still a single segment `n=38 pol=0 pad=0x4b0` |
| p11_ab A/B six sets | `P11=OK`, the six sets' d_edge / d_inksum identical to pre-change item by item (px14 light −6.2/−4.2%, px14 dark −0.5/+5.7%…) |

## 9. Shaping cost (criterion P18)

`UI_D3D11_SHAPE_BULK=1` is the escape/measurement switch for "shape the whole table band by band"; P18 alternates the two paths on the same scene
(`ui_gpu_render` reports its own µs, 12 runs each, median taken). Scene = a 4-column grid tiling K runs of the same text, uniform on-light polarity, CT on.

```
K=1    per-run med=  130.0 us   bulk med=  310.0 us   delta= -180.0 us   pixels_same=yes (max=0)
K=8    per-run med=  129.0 us   bulk med=  172.0 us   delta=  -43.0 us   pixels_same=yes (max=0)
K=32   per-run med=  263.0 us   bulk med=  269.0 us   delta=   -6.0 us   pixels_same=yes (max=0)
K=64   per-run med=  677.0 us   bulk med=  447.0 us   delta= +230.0 us   pixels_same=yes (max=0)
CHECK J1 both paths produce byte-identical pixels                 =PASS
CHECK J2 at K=64 the per-run median overhead over bulk is <1ms  =PASS (delta=230.0 us)
P18=OK
```

How to read it:
- **Pixels byte-identical** (all four levels `max=0`) shows the split changed no layout, UV or draw order, it only split the outer call.
- The overhead only appears at large scale: K=64 (≈2600 glyphs, far more than a real screen holds) is **+230 µs** at the median; a real UI usually has K ≤ 10,
  which falls inside the noise (K=1/8 even measured negative — this machine has background load, so absolute values are orders of magnitude only).
- In other words: **this feature's cost is negligible, and its benefit is that half the text on a mixed screen no longer gets the wrong background colour**.
- The escape switch `UI_D3D11_SHAPE_BULK=1` stays: should an engine-side regression appear, flip it to return to the old behaviour (at the cost of mixed runs falling back to auto).

## 10. Background colour on the greyscale path (criterion P19)

### 10.1 First correcting an old conclusion

`§6 item 4` used to say "upstream `text_win.c` does not write the top 2 bits of `clip_ix`". The current dev tree is not like that:
`text_win.c:2029-2030`

```c
uint32_t pol = (tr->align & UI_RUN_ON_LIGHT) ? 1u : ((tr->align & UI_RUN_ON_DARK) ? 2u : 0u);
em.clip_ix = clip_ix | (pol << 30);
```

Which means the greyscale path's **polarity** is already wired (`glyph_fs` reads `clip_ix >> 30`, and is right whenever the run declares `align`).
What is really missing is the **background colour**: `clip_ix`'s 32 bits are already full (clip slot / feather / pol), there is no room for background luminance,
and `glyph_fs` can only hard-code 0.94 / 0.06. This section's change solves that one thing and nothing else.

### 10.2 What changed

The shader (`ref/shaders.hlsl`):
1. Added `txb_text_coverage_bg(cov, luminance, pol, bg_srgb)`: when `bg_srgb > 0` it computes linear-light coverage against the given background,
   otherwise it falls back to `txb_text_coverage` (the original 0.94 / 0.06 / auto three-state).
2. `glyph_fs` gains three lines at the top: `pol_pad = (draw_pad >> 25) & 3`, `pol = pol_pad != 0 ? pol_pad : (clip_ix >> 30)`,
   `bg_q = (draw_pad >> 17) & 0xFF`, `bg_srgb = bg_q > 0 ? bg_q / 255.0 : 0`; at the end it calls `txb_text_coverage_bg`.
   Preferring `draw_pad` and falling back to `clip_ix` keeps the same priority order as `glyph_ct_fs`.

The backend (`src/win/d3d11_win.c`):
1. The segment key goes from `(CT flag, polarity only for CT segments)` to `(CT flag, polarity)` — greyscale segments are split by run polarity too.
2. Greyscale segments' `set_draw_cb` no longer writes `pad = 0`, but the same expression as CT segments, `pad_nopol | pol << 25`.
3. Added `draw_glyphs_plain(g, first, count, clip_cnt, ct_pad)`: non-CT frames (`BLOOD_UI_CLEARTYPE=0`, or no CT PSO) used to draw the whole range
   in one `draw_simple(..., 0)`; now they too split by polarity, each segment carrying its pad.
4. Added two accessors `run_pol_at(g, i)` and `UI_POL_FORCED(g)`: builds with no CT ABI (a6/a7 use the `verify/ui_win.h` stub)
   have no `run_pol` / `pol_forced` fields, and the accessors degrade in place (polarity always 0, forced always false).

### 10.3 Criterion P19 (`verify/p19_graybg.c`)

The probe does its own `_putenv("BLOOD_UI_CLEARTYPE=0")` so the whole frame goes through the greyscale path (verified with `UI_D3D11_CT_TRACE`: 0 `ct-enter` lines).
Ink is neutral grey 128, 9 scenarios: mixed / truth_left / truth_right / auto_left / auto_right / swap_left /
bg32 / bg128 / bg240 (the last three all get on-light polarity, the only variable being `UI_D3D11_CT_BG`).

The same probe is built twice: **new** = current code + new SM5 header, **old** = `git show HEAD:src/win/d3d11_win.c` + old SM5 header.

```
                       after (new)                          before (old)
swap_vs_light   mean=1.7836 over4=1442 max=36          mean=1.7836 over4=1442 max=36
bg32_vs_light   mean=1.5486 over4=1442 max=31          mean=0.0000 over4=0 max=0
bg128_vs_light  mean=0.5845 over4=1196 max=12          mean=0.0000 over4=0 max=0
bg240_vs_light  mean=0.0000 over4=0    max=0           mean=0.0000 over4=0 max=0
mixed_vs_truthL mean=0.0000 over4=0    max=0           mean=0.0000 over4=0 max=0
mixed_vs_truthR mean=0.0000 over4=0    max=0           mean=0.0000 over4=0 max=0
mixed_vs_autoL  mean=0.9453 over4=1342 max=20          mean=0.9453 over4=1342 max=20
mixed_vs_autoR  mean=0.4206 over4=1052 max=9           mean=0.4206 over4=1052 max=9
G1 polarity takes effect (regression)   PASS            PASS
G2 direct background takes effect       PASS            FAIL
G3 mixed halves == truth                PASS            PASS
G4 criterion is not a no-op             PASS            PASS
G5 background monotonic                 PASS            FAIL
P19                                     OK              FAIL(2)
```

How to read it:
- **G2/G5 are the only discriminative criteria this round**. Before the change the three `UI_D3D11_CT_BG` levels (32 / 128 / 240) produced output **byte-identical** to the pol=1 constant
  (`over4=0 max=0`), proving that environment variable was a dead parameter on the greyscale path; after it, bg32 differs by 1.55 levels, bg128 by 0.58 levels and
  bg240 by 0 (240/255 = 0.941 ≈ the constant 0.94, inside 8-bit quantisation), so the monotonic ladder holds.
- **G1/G3 also PASSed before the change**, because this upstream version already writes polarity into `clip_ix >> 30` (§10.1). They stay as regressions and do not serve as evidence for this item.
- **G3 is byte-identical** (`max=0`), showing that splitting by polarity changed no layout / UV / draw order, it just added one more `set_draw_cb`.

### 10.4 A build trap that lies silently

`src/win/d3d11_win.c` contains `#include "shaders_sm5.h"`. The probe compiles `build\p9_backend.c` (a neutral copy of the backend), and a
quoted include **looks in the includer's own directory first** (`build\`, which has no such header), then follows the `-I` order — so it resolves to
`<tree>\pkg\ui\win\shaders_sm5.h`, i.e. the **old header** in the dev tree. That is why the first P19 run this round produced identical numbers for old and new:
new backend + old shader = the greyscale path gets no bg.

The rule: **after changing the shader you must update both `src\shaders_sm5.h` and `<tree>\pkg\ui\win\shaders_sm5.h` before building the probe**;
and when building the before/after comparison, put the directory holding the old header **ahead of** the dev tree directory in `-I`. How to check:

```powershell
Select-String -Path <tree>\pkg\ui\win\shaders_sm5.h -Pattern "SH_GLYPH_FS_LEN"
# this round: old 7280u -> new 8520u
```

### 10.5 Regression (re-run the same day after the change, one at a time)

| Criterion | Result |
| --- | --- |
| A6 matrix (5 items) | **PASS 5 / FAIL 0** (GRAY still `readback=188`) |
| A7 glyphs (8 items) | **PASS 8 / FAIL 0** |
| P13 four polarity checks | `pol2 1.206 / bg240 0.001 / auto 0.000 / dark 0.947` all PASS |
| P17 mixed-run CT | `P17=OK`, `0.9233 / 0.4146` identical to the §8 record item by item |
| P18 shaping cost | `P18=OK`, all four levels `pixels_same=yes (max=0)` (absolute values depend on background load; this machine's noise is ±200 µs) |
| p9_ctsample | `CTPROBE=OK`, trace still a single segment `n=38 pol=0 pad=0x4b0` |
| p11_ab A/B six sets | `P11=OK`, the six sets' d_edge / d_inksum identical to the §8 record item by item |

Conclusion: the greyscale path can now consume both the polarity and the background fields of `draw_pad`, and the CT and greyscale paths share the same priority order;
every existing criterion shows no regression. **Note that `UI_D3D11_CT_BG` is still a verification/tuning hook, not a formal ABI** —
the true value waits for the layer above to pass the background down through the ABI (`§6 item 3`).
