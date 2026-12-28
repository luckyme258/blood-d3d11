# 27 — ClearType dual-atlas ABI: gap list and adaptation plan (work order)

- When: 2026-12-26 13:0x (local)
- Trigger: the second `ref/` sync showed upstream master landing ClearType dual-atlas support between 12:0x and 12:34 that day; this backend had not followed.
- Status: step 1 (`ref/` sync), the step-2 precondition probe (dual-source, §3.1) and step 2 proper (symbol / overlay / lazy companion atlas / upload path, §7) are all done, C1–C4 PASS; **the sampling path (step 4) was not done**, so output stayed byte-identical to the old version.

## 1. What upstream actually added

`ref/NOTICE.md` carries the full hash table; only the backend-relevant parts are listed here.

| Contract surface | Shape | State in this repo |
| --- | --- | --- |
| `void ui_gpu_refresh_cleartype(void)` | **global function, no `UiGpu*` argument**; re-reads the SPI font-smoothing settings and the `BLOOD_UI_CLEARTYPE` environment variable | **not exported** (the only missing `ui_gpu_*`) |
| `UiWinSurface.is_overlay` | new struct field; overlay surfaces disable ClearType and get a zero-byte companion atlas | not read |
| `ui_text_set_cleartype(t, bool)` | switch; toggling invalidates cached glyphs | not called |
| `ui_text_atlas_rgba(t)` | RGBA8 companion atlas (2048², lazy) | not uploaded |
| `ui_text_take_dirty_rgba` / `ui_text_mark_dirty_rgba_range` | dirty row ranges of the companion atlas (same shape as the A8 atlas) | not wired |
| `ui_text_set_ct_mask(t, bits, cap)` | one bit per `GlyphInst`, marks the glyph as ClearType-eligible | not passed |
| `ui_text_has_icon_glyph` | icon-glyph test | not used |
| dual-source glyph pipeline in `shaders.hlsl` | 3x1 ClearType + analytic inverse gamma + `draw_pad` packing contrast/BGR | not ported (the SM5 header needs regeneration) |

Reference implementation: upstream `pkg/ui/win/d3d12_win.c` (+2430/−281 lines); the key wiring points — `ui_gpu_refresh_cleartype` at line 234, the `is_overlay` test at 3328, `set_ct_mask` at 3343/3352, `atlas_rgba` + `take_dirty_rgba` at 3506–3510.

## 2. Design draft (D11 side)

**2.1 Texture and view**
- Add `atlas_tex_rgba` (`DXGI_FORMAT_R8G8B8A8_UNORM`, 2048², 16 MB) + `atlas_srv_rgba`.
- **Lazy creation**: build only when `ui_text_atlas_rgba()` first returns non-NULL; never create when `is_overlay` is true.
- `upload_atlas_rgba_rows(y0, rows)` mirrors the existing `upload_atlas_rows` (box upload, `SrcRowPitch = UI_ATLAS_DIM * 4`).

**2.2 Per frame**
- After `ui_text_begin_frame()`, call `ui_text_set_cleartype` according to `ct_allowed`.
- Before shaping, `ui_text_set_ct_mask(g->text, g->ct_bits, MAX_GLYPHS)`; clear after shaping (same as d3d12).
- In `render`: when `any_ct_glyph`, fetch `ui_text_atlas_rgba` and upload once if `take_dirty_rgba` reports dirt.

**2.3 Sampling branch**
- The low bits of `GlyphInst.clip_ix` are already used for clip slots, so the ClearType bit cannot be squeezed in — use `ct_bits` indexed by `GlyphInst` ordinal, and decide at vertex fill time whether `t3.uv / t4.uv` reads which atlas.
- Shader: two atlases + `draw_pad` packed parameters (contrast 1000..2200, BGR at bit16). The SM5 target is unchanged (`vs_5_0`/`ps_5_0`); regenerate the byte header with `tools/gen_shaders.c`.

**2.4 Global state**
- `ui_gpu_refresh_cleartype()` takes no `UiGpu*`, so the ClearType parameters live in file-level statics (same as upstream d3d12) and take effect on the next `render`.

## 3. Criteria (defined before coding, to avoid "looks right")

| ID | Criterion | Means |
| --- | --- | --- |
| C1 | `ui_gpu_refresh_cleartype` exists and is callable | a link probe references the symbol and runs it once, exit 0 |
| C2 | overlay surface gets a zero-byte companion atlas | build the GPU with `is_overlay=true`, shape some text, then `ui_text_atlas_rgba()` must return NULL |
| C3 | non-overlay + ClearType on: companion atlas non-empty and its high-water mark in the same league as the A8 atlas | reuse the scan approach of `verify/atlas_cap.c`, count the RGBA atlas high-water |
| C4 | at most one companion-atlas upload per frame, bytes = rows × 2048 × 4 | count via a backend env switch |
| C5 | ClearType on/off differences land on glyph edges (not the whole screen) | render the same frame twice and diff; every differing pixel must fall inside a glyph bounding box |
| C6 | with ClearType off (or overlay) output is byte-identical to the current version | regression of the existing A6/A7 criteria |

**C1 is a hard gate**: if this machine cannot compile the minimal shader dual-source blending needs, everything after it is wasted.

### 3.1 Precondition probe, measured (2026-12-26 15:0x local, **passing**)

Probe `verify/p7_dualsrc.c`: 8×8 `R8G8B8A8_UNORM` off-screen RT, PS hard-wired to `t0=(0,0,0,0)` (premultiplied black ink), `t1=(0.5,0.5,0.5,1)` (50 % coverage), four modes read back (device FL `0xB000` = 11_0, `ps_5_0` 520 B):

| Mode | Blend setup | Measured | Verdict |
| --- | --- | --- | --- |
| A clear to green only | — | `R=0 G=255 B=0 A=255` | clear/readback path OK |
| B draw without blending | `OMSetBlendState(NULL)` | `R=0 G=0 B=0 A=0` | `t0` reaches the RT |
| C **upstream ClearType setup verbatim** | `Src=ONE / Dest=INV_SRC1_COLOR / SrcA=ZERO / DestA=ONE` | `R=0 G=128 B=0 A=255` | **`t1` is read by the blender** ← the gate |
| D `SRC1_COLOR` as source factor | `Src=SRC1_COLOR / Dest=ZERO` | `R=0 G=0 B=0 A=0` | see below; expected |

**Conclusion: `DUALSRC=OK`** — HD 7480D / FL 11_0 supports dual-source blending, `SV_Target1` can take part as a blend factor, so **upstream's ClearType pipeline ports as-is**; no need to fall back to a "three passes / alpha approximation" substitute.

**Also correcting a misjudgement from the previous version** (important, do not repeat it): an earlier draft wrote the probe as `Src=SRC1_COLOR / Dest=ZERO` and asserted "should get `t1`'s colour"; reading black, it concluded `DUALSRC=NO`. That was **a probe semantics error**: `SRC1_COLOR` is a **blend factor** multiplied by the **source colour** (`t0` = black), so the result must be black; `t1` is never emitted as a colour. The only correct D11 dual-source use is upstream's: **source colour from `t0`, `t1` only as an `INV_SRC1_*`-style factor attenuating the destination**. Criteria must follow the real upstream setup; do not invent combinations.

Two more environment facts for later criteria: `D3DCompile(ps_5_0)` accepts `struct { float4 t0 : SV_Target0; float4 t1 : SV_Target1; }` and emits two outputs `dcl_output o0/o1` (verified with `D3DDisassemble`); `CreateBlendState` does not fail on `INV_SRC1_COLOR`.

> Probe pitfalls: `near()` cannot be used as a function name (in Windows headers `near`/`far` are legacy keyword macros) — renamed to `close_to()`; the readback buffer is `R8G8B8A8_UNORM` with memory order **R,G,B,A** (not BGRA), so print channel names explicitly or you will read "red" as "blue".

## 4. Known risks / unknowns

1. ~~**Whether dual-source blending is available on FL 11_0 / HD 7480D**~~ → **verified, available** (§3.1, `DUALSRC=OK`). The original worry is void; one caveat remains: this machine supports **only upstream's form** (`t0` for source colour + `t1` as destination attenuation); self-invented `SRC1_*` combinations will not produce colour.
2. **SM5 vs upstream's default DXIL**: we are on `vs_5_0/ps_5_0` (`d3dcompiler_47`), upstream defaults to SM6. If the ClearType inverse gamma uses SM6-only instructions, it needs a manual downgrade.
3. **VRAM**: the companion atlas is 16 MB, acceptable on this machine's 768 MB UMA; stacked with A8's 4 MB the capacity conclusion of `docs/26` still holds (the companion atlas has the same dimensions and semantics as A8, so the row counts agree).
4. **`ui_text_set_scale` invalidates both atlases at once** (`atlas_full` is text-object state), so scale thrash doubles the re-rasterisation cost — upstream design, not changed here.

## 5. Order (no skipped steps)

1. ~~Precondition probe: minimal viable check of dual-source blending (the C1 gate)~~ → **passed, `DUALSRC=OK`** (§3.1, `verify/p7_dualsrc.c`).
2. Symbol and struct alignment: export `ui_gpu_refresh_cleartype`, read `is_overlay`, lazily create the RGBA atlas (no sampling yet). **Landed, see §7** (test-tree setup and four pitfalls in §8).
3. Upload path: `take_dirty_rgba` → `upload_atlas_rgba_rows`, plus the C4 counter. **Landed with step 2 (§7, C4 PASS).**
4. Sampling path: `ct_bits` + shader dual-atlas branch + regenerated SM5 header.
5. Run C2–C6, regress A1–A8.
6. Update docs and README status; public-repo sync still deferred per the user's instruction.

## 6. Explicitly not doing

- Not changing the A8 atlas to 4096 (upstream solves capacity with dual atlases, see `docs/26`).
- Not porting the new `shell_win.c`-side additions (`blood_win_system_appearance` / `ui_win_wheel_delta_pt` / `BLOOD_WIN_TITLEBAR_NO_F11` / `UI_BUTTON_*`) — that is shell, not the GPU backend.
- Not editing upstream `text_win.c` in this repo (read-only; problems go to an upstream issue).
- **Not implementing split-frame upload for item 6** (decided 2026-12-28): the cost has been measured (§12) and steady-state occupancy too (`31`). It stays "not done" in name, but **the trigger is hard**: implement it only when the RGBA companion atlas itself becomes the bottleneck (e.g. upstream moves the dual atlases to 4096 → 64 MB); at 2048² the 31 ms first frame lands before the window appears, which is startup latency rather than dropped frames, so a single full upload is fine. On that day it must come together with "upload first, then draw + mask rows", otherwise glyphs on not-yet-uploaded rows vanish whole (§12 item 4).

## 7. Step-2 landing record: symbol + overlay + lazy companion atlas (2026-12-26 15:1x local)

Only `src/win/d3d11_win.c` changed; all new code sits inside `#if UI_HAVE_CLEARTYPE_ABI`, whose sentinel is `BLOOD_WIN_TITLEBAR_NO_F11` in the header (absent from 0.0.23's `ui_win.h`), so **on the old toolchain the whole block compiles away** and the backend is still the A8 single-atlas one.

Landed:

1. `void ui_gpu_refresh_cleartype(void)` — same semantics as upstream d3d12: `SPI_GETFONTSMOOTHING` / `SPI_GETFONTSMOOTHINGTYPE` / `SPI_GETFONTSMOOTHINGCONTRAST` (clamped 1000..2200, 0 → 1400) / `SPI_GETFONTSMOOTHINGORIENTATION` (record BGR) + `BLOOD_UI_CLEARTYPE` (0 force-off / 1 force-on including headless). Config lives in file-level statics behind an `SRWLOCK`; takes effect on the next `render`.
2. `is_overlay` read from `UiWinSurface` into `g->is_overlay`; overlay surfaces never get a companion atlas.
3. `ensure_atlas_rgba()` — lazily creates the 2048² `R8G8B8A8_UNORM` + SRV, condition: not overlay **and** `ui_text_atlas_rgba()` already non-NULL.
4. `upload_atlas_rgba_rows()` — same shape as the A8 version, `SrcRowPitch = UI_ATLAS_DIM * 4`, accumulating `atlas_rgba_uploads` / `atlas_rgba_rows`.
5. Per frame: `render` decides `ct_frame` via `!is_overlay && env!=0 && kind!=DCOMP && (env==1 || (!headless && os_en))`, calls `ui_text_set_cleartype` first, then `ui_text_set_ct_mask(ct_bits, MAX_GLYPHS)` before shaping and `set_ct_mask(NULL,0)` after; uploads once after `take_dirty_rgba`.
6. Self-evidence outlets: `UI_D3D11_CT_TRACE=1` prints the on/off decision and the companion-atlas pointer after shaping; `UI_D3D11_ATLAS_STAT=1` prints `overlay/tex/uploads/rows` in `ui_gpu_destroy` **before release**.

Criteria results (`verify/p8_ctatlas.c`, 600 CJK glyphs @14px, headless, `BLOOD_UI_CLEARTYPE=1`):

| Criterion | Measured | Verdict |
| --- | --- | --- |
| C1 symbol exists and callable | dev `bench/ui` links (the only undefined symbol before was `ui_gpu_refresh_cleartype`) | PASS |
| C2 overlay gets a zero-byte companion atlas | overlay surface: `rgba_ptr=NULL`, `uploads=0 rows=0`, while A8 on the same surface shows `a8_high=73` normally | PASS |
| C3 non-overlay companion atlas non-empty | `rgba_high=74` (A8 = 73, same league), `rgba_ink=114,716` pixels | PASS |
| C4 at most one upload per frame | first frame `uploads=1 rows=2048` (= 16 MB; upstream's fresh allocation is fully dirty), later frames upload dirty rows only | PASS |

Timing (this machine, A4-5300 / HD 7480D, indicative only): the first `render` with CT on takes about 38–77 ms (600 glyphs CT rasterisation + 16 MB upload); the same scene in grayscale is about 7–10 ms. Steady-state frames do not pay this again.

**Still not done**: the sampling path (`ct_bits` selecting uv + shader dual atlas + regenerated SM5 byte header) is not wired, so **output is byte-identical to the old version** (C6 holds trivially, C5 waits for the sampling path). In other words: the data side already has both atlases, the pixel side is still A8 — that is steps 3/4.

## 8. dev test tree: how to build it, and the four pitfalls you will hit (2026-12-26)

The new ABI exists only on the dev branch; the released 0.0.23 `pkg/ui/win/ui_win.h` has none of it, so end-to-end verification needs a dev source tree. Setup (everything under `build/`, not committed):

```
gh api repos/anomalyco/blood/tarball/dev > build\blood-dev.tgz     # 53 MB, ~10 s
tar -xzf build\blood-dev.tgz -C build                              # → build/anomalyco-blood-5c0f91d
copy src\win\d3d11_win.c  <tree>\pkg\ui\win\d3d11_win.c
copy src\shaders_sm5.h    <tree>\pkg\ui\win\shaders_sm5.h
# package.blood: win/d3d12_win.c → win/d3d11_win.c; in libs "d3d12" → "d3d11"
blood build bench/ui
```

Four pitfalls, all of the "looks like someone else's fault, actually mine" kind:

1. **The default branch is `dev`, not `master`.** `gh api repos/anomalyco/blood/tarball/master` 404s; check `default_branch` first. dev HEAD `5c0f91d`'s `ui_win.h`/`text_win.c`/`d3d12_win.c`/`shaders.hlsl` are byte-identical to the `ref/` snapshot (that 12:34 copy is exactly it).
2. **`blood check pkg/ui` does not pass the 0.0.23 compiler on the dev tree**: `pkg/abi/export_tests/live_export_tests.blood:26` reports `Option parameter requires a handle...` (a new language feature used only by that test package). But **`blood build bench/ui` passes** — it does not pull `abi.export_tests`. So verify with build, not check, and do not rush to declare "dev is incompatible with 0.0.23".
3. **`src/win/ui_win.h` shadows the dev header given by `-I`.** `d3d11_win.c` does `#include "ui_win.h"`; the quoted form searches the same directory first, so it picks up this repo's old copy (15,786 B) → `UI_HAVE_CLEARTYPE_ABI=0` → the CT code compiles away, and the probe reports "companion atlas not allocated" with no clue why — a wasted round. **Compile the backend from the dev tree copy** (`<tree>\pkg\ui\win\d3d11_win.c`), or move the old copy aside.
4. **`SetEnvironmentVariableA` is invisible to the CRT's `getenv`.** The backend reads `getenv`, so the probe must use `_putenv("BLOOD_UI_CLEARTYPE=1")` (or set it from an outer PowerShell), otherwise CT stays off forever.

One more statistics discipline: **take measurements before `release_gpu_objects`**. Release sets `atlas_tex_rgba` to NULL and the counters look like 0 — that is how the previous version read `tex=0000 uploads=0` and nearly concluded "the atlas was never created".

## 9. Step-4 landing record: the sampling side (dual-atlas shader + per-glyph routing) (2026-12-26 local)

After the data side (step 2) each glyph bitmap exists twice (A8 grayscale / RGBA subpixel), but drawing still used the grayscale channel only. Step 4 wires the pixel side, still concentrated in `src/win/d3d11_win.c`, plus two new entries in `tools/gen_shaders.c`.

1. **Shaders**: append `glyph_ct_vs` (vs_5_0, 2,772 B) / `glyph_ct_fs` (ps_5_0, 9,552 B) to `k_specs` in `tools/gen_shaders.c` and regenerate `src/shaders_sm5.h` (13 entries; the other 11 keep their byte counts; old header backed up as `build/shaders_sm5.bak.h`).
2. **Binding**: `t8` binds the companion atlas (`atlas_srv_rgba`, `dummy_srv` when absent); `DrawCB`'s fourth field `draw_pad` carries contrast — `set_draw_cb(g, base, clip, img_flags, pad)`.
3. **Per-glyph routing**: `glyph_ct_get()` reads `ct_bits`; `draw_glyphs()` splits the instance range into runs of equal value — CT runs switch to `glyph_ct_vs/fs` + `blend_ct` (`ONE / INV_SRC1_COLOR / ZERO / ONE`) + `draw_pad`, grayscale runs keep the original PSO, and `blend_opaque` is restored right after drawing (mirroring upstream `d3d12_win.c:2449-2474`). `draw_layer` gains `use_ct / ct_pad`, and the four glyph-drawing sites call `draw_glyphs`.
4. **draw_pad**: `ct_read_cfg` yields `bgr` and `contrast`, combined into `g->ct_pad = clamp(contrast,1000..2200，0→1400) | (bgr ? 0x10000 : 0)` (low 16 bits contrast, bit16 BGR inversion — upstream semantics).
5. **Hot reload**: `SHADER_VS_COUNT 5→6`, `SHADER_PS_COUNT 6→7`, append `glyph_ct_vs` / `glyph_ct_fs` to `k_vs_entries` / `k_ps_entries`, add `vs[5] / ps[6]` to the adoption path, candidate slots `cand_vs[6] / cand_ps[7]`.

Criteria (new `verify/p9_ctsample.c`: same `UiGpu`, same geometry drawn twice, pass0 force CT off, pass1 force CT on, each read back to RGBA on disk, comparison done by an external script):

| Criterion | Measured | Verdict |
| --- | --- | --- |
| C5 differences only on glyph edges | 2,299 differing px, bounding box `(12,44)-(401,60)` — exactly that 16 pt text line; **every differing pixel has ink within its 8-neighbourhood, 0 outside**; 2,216 of them satisfy `R≠B` (true subpixel colouring), ink pixels 2,071 → 2,204 (+6.4 %), mean gradient 164.1 → 146.5 (smoother edges) | PASS |
| C6 CT off byte-identical to before | rebuilt a baseline executable from `build/d3d11_win.pre_ct_sample.c` + `build/shaders_sm5.bak.h`; the same probe's `_ctoff.rgba` is **identical (0 bytes differ / 460,800 B)** | PASS |
| Full build | dev tree `blood build bench/ui` passes (`ok: built bench.ui.main -> ui.exe`), zero-install toolchain | PASS |

One real bug: **the VS creation loop still had an upper bound of `5u`**, so `vs_glyph_ct` stayed NULL → `ct_use=0` → the grayscale path as before, and the image was identical to the old version (C6 "falsely PASSes"). The `ct-usebits` line from `UI_D3D11_CT_TRACE=1` (`srv/vs/ps/blend/use`) exposed it; after changing to `6u`, `ct-enter first=0 count=38` and `ct-draw seg pad=0x4b0` (contrast 1200, RGB panel). **Conclusion: CT self-evidence must reach the "was the run actually drawn" level; looking only at `ct_frame=1` and a non-empty atlas misses it.**

`0x4b0` also shows `draw_pad` works: this machine's SPI contrast is 1200 with RGB orientation, matching the system setting.

## 10. Step 5: full criteria run + window-mode presentation (2026-12-26 local)

After step 4, both the C and A criteria groups were run per §5 item 5, plus the window-mode cell.

**Regression (one run per toolchain, proving "the old header compiles the block away" did not regress)**

| Probe | Header linked | Result |
| --- | --- | --- |
| `a6_matrix` | old `src/win/ui_win.h` (CT compiled out) | TRI / STROKE / IMAGE / VIBRANCY / GRAY all PASS, `GRAY readback=188` (sRGB RTV in place) |
| `a7_glyph` | old header + `text_dw.c` | all 8 PASS (5 glyphs, atlas has real coverage, dirty rows narrow and inside the atlas, ink lands on screen, spacing segmentation, pen alignment, cache hits 6→11, dirty rows consumed) |
| `p3_state` | old header + `text_dw.c` | J1 save_png / J2 resize whole frame / J3 full atlas re-upload all PASS |
| `p8_ctatlas` | dev header + CT `text_win` | C2 overlay 0 bytes / C3 `rgba_high=74 ink=114,716` / C4 first frame `uploads=1 rows=2048` all PASS |
| `p9_ctsample` | dev header | C5 / C6 PASS (see §9) |
| `a8_present` | old header + `text_dw.c`, interactive session | all 7 PASS: 640×480 client area, swapchain created, 60 frames avg 0.064 ms, screen capture shows red quad `0,0,255`, grey `188`, not blank |

This step also caught a **fake guard** left by step 4: the t8 binding (`atlas_srv_rgba`) in `bind_common` had been written outside `#if UI_HAVE_CLEARTYPE_ABI`, so compiling with the old 0.0.23 header fails with `no member named 'atlas_srv_rgba'` — the §7 promise "the old toolchain compiles it all away" was already broken, just never compiled against the old header. Split into `#if`/`#else` (old header binds dummy only), then re-verified the build.

**Window-mode ClearType (new `verify/p10_ctwindow.c`, run by `session1_run.exe` in an interactive session)**

Off-screen evidence cannot answer "are the subpixels still there after swapchain + DWM", so a separate cell: create a 640×480 visible window → `UI_WIN_SURFACE_HWND` → `BLOOD_UI_CLEARTYPE=1` + `ui_gpu_refresh_cleartype()` → draw 18 pt text for 12 frames → `GetDC(NULL)`+`BitBlt` the client area → the criterion only accepts screen pixels.

Measured (`build/p10_win.bgra`):

| Criterion | Measured | Verdict |
| --- | --- | --- |
| text reaches the screen | text band (y=46..62) ink 1,504 px | PASS |
| **true subpixel** | **1,295 px (86.1 %) satisfy `R≠B`** — the grayscale path cannot produce this | PASS |
| overall | probe self-judges `PASS 3 FAIL 0`, process exit 0 | PASS |

The 86.1 % ratio is itself the evidence: if CT were not in effect, R/B at glyph edges would be strictly equal (grayscale coverage) and the ratio would approach 0.

That completes §5 items 1–5; only item 6 remains (README status and public-repo sync), and the public repo stays deferred per the user's instruction.

## 11. Baseline data for upstream myzig#30 (2026-12-27 local, probe verify/p11_ab.c)

Upstream asked for six items; 1/2/3 are hard prerequisites. All three now have measurements, and one of them overturns what we ourselves wrote in the issue.

### 11.1 First, a correction: the code does not "split coverage into three 1/3 px samples"

Section 8 of the issue said "coverage split into three 1/3 px parts → RGBA8 companion atlas". That was a **conceptual description**, not the implementation. The real chain is:

- `pkg/ui/win/text_win.c` (upstream code) calls `IDWriteGlyphRunAnalysis::CreateAlphaTexture(DWRITE_TEXTURE_CLEARTYPE_3x1, …)` and gets **the system-computed** 3×-wide RGB bitmap in one shot; DWrite itself produces the three channels;
- our backend simply copies those three channels 1:1 into the RGBA8 companion atlas (`R,G,B, alpha=255`); **there is no split formula**;
- therefore neither of upstream's candidate answers — "move the integration window from 1px to 1/3px" or "take three fixed subsamples" — is what we do. zfly uses an analytic integral with no ready-made three-channel equivalent, so that part is theirs to design, not to copy.

### 11.2 Four raw SPI values on this machine (must be read in an interactive session)

```
SPI smoothing=1(ok=1) type=2(ok=1) orient=1(ok=1) contrast=1200(ok=1)
os_cleartype_enabled=1 bgr=0
```

- Constants: `FE_FONTSMOOTHINGSTANDARD=1`, `FE_FONTSMOOTHINGCLEARTYPE=2`; `ORIENTATIONBGR=0`, `ORIENTATIONRGB=1`.
- So: ClearType on, **RGB polarity**, contrast **1200** (not the 1400 fallback in code → gamma is really 1.2, not 1.4).
- **In session 0 you cannot read the real values**: the same probe run in the agent's session (session 0) gets FALSE from `SPI_GETFONTSMOOTHINGTYPE` and a garbage 1200-ish value for `ORIENTATION`. If upstream has an automated probe running as a service, `os_enabled` will read 0 — an environment issue, not a code issue.

### 11.3 Six A/B groups (13/14/16 px × light background dark text / dark background light text)

Same string (45 mixed CJK/Latin glyphs), same geometry, only `BLOOD_UI_CLEARTYPE` toggled. ink = pixels with |lum−bg|>20; sub = of those, pixels with R≠B (≥8); edge = mean horizontal |Δlum| (within ink neighbourhoods only); inksum = Σ|lum−bg|.

| px | bg | ink off→on | sub on (share of ink) | inksum change | edge change |
| --- | --- | --- | --- | --- | --- |
| 13 | light | 1991 → 2013 | 1668 (82.9 %) | **−4.2 %** | −7.7 % |
| 13 | dark | 1835 → 1906 | 1530 (80.3 %) | **+6.7 %** | −1.5 % |
| 14 | light | 2161 → 2165 | 1779 (82.2 %) | **−4.2 %** | −6.2 % |
| 14 | dark | 1976 → 2047 | 1641 (80.2 %) | **+5.7 %** | −0.5 % |
| 16 | light | 2889 → 2877 | 2199 (76.4 %) | **−7.3 %** | −4.8 % |
| 16 | dark | 2671 → 2511 | 1982 (78.9 %) | **+0.9 %** | −1.2 % |

How to read it:

- **Subpixel really lands**: 76–83 % of ink pixels carry R≠B; the window-mode run was 86.1 %, same league.
- **Ink moves "lighter on light backgrounds, heavier on dark ones"** — asymmetric, within ±7 %. That is DWrite's CLEARTYPE 3x1 coverage combined with our gamma 1.2, not an isotropic "sharper".
- **Edge energy always drops** (5–8 % on light, 0.5–1.5 % on dark): subpixel spreads hard horizontal edges, so "higher gradient" cannot be used as a sharpness criterion; upstream should choose ink / subpixel share or a human A/B.
- Render timing includes **the frame with the first atlas upload** (6.9 → 16–26 ms), not steady state; steady state needs a separate measurement.

Artifacts: 12 PNGs `build/p11_<px>_<light|dark>_ct<off|on>.png` (unscaled).

### 11.4 Real hit rates of the four horizontal subpixel phases (2026-12-27, myzig#30 item 4)

**Method**: `build/anomalyco-blood-5c0f91d/pkg/ui/win/text_win_stat.c` is an instrumented copy of `text_win.c` (counters only, **upstream untouched, `ref/` untouched**); probe `verify/p12_phase.c` renders one page of 8 lines of CJK body text (13/14/16 px mixed) starting at x = 10.0 and 10.5, one run each.

| Scenario | glyphs placed | phase0 | phase1 | phase2 | phase3 |
|---|---|---|---|---|---|
| x=10.0 (integer start) | 255 | 177 (69.4 %) | 21 (8.2 %) | 40 (15.7 %) | 17 (6.7 %) |
| x=10.5 (half-pixel start) | 510 | 217 (42.5 %) | 38 (7.5 %) | 217 (42.5 %) | 38 (7.5 %) |

- **Phases are not always 0**: with an integer start, 30.6 % of glyphs still land on a non-zero phase, 15.7 % of them exactly half-pixel (phase2); with a 0.5 start, phase0/phase2 take 42.5 % each. The cause is that `emit_glyph` **accumulates the pen position in floating point** (`subbin = floor((gx-floor(gx))*4)&3`); proportional fonts advance by .25/.5/.75 fractions, and only the vertical `snap_y=round(base_px-dy)` is snapped, never the horizontal.
- **A single phase is not lossless**: keeping only phase0 shifts non-zero-phase glyphs horizontally by "fraction − 0"; weighted by the distribution that is **0.15 px** average misalignment at integer starts and **0.29 px** at half-pixel starts (visible as uneven spacing inside a line at 13 px). So zfly's premise "always 0 → permanently single phase" does not hold; the only option is to accept 0.15–0.29 px of misalignment in exchange for capacity.
- **Capacity cost**: the four phases enter the atlas independently (subbin in the key); 255 glyph placements produced 219 entries (≈0.86 entries per placement), with no cross-phase reuse.
- **Per-glyph subpixel share (item 1's metric)**: 78.7 % aggregate (integer start) / 78.8 % (half-pixel start), `sub/ink`; the per-glyph distribution peaks at 60–79 % (73 % of entries), with 9/18 entries in the 10–19 % tail — the very flat glyphs like "一、二、十" and punctuation, exactly the samples where DWrite's bounding box degenerates.

> Metric definitions: ink = `max(R,G,B) ≥ 16` inside the CT bitmap; subpixel = ink with `max−min ≥ 8`; only `has_ct` entries counted.

## 12. Item 6: the real cost of the first-frame 16 MB upload (2026-12-28, probe `verify/p15_uploadcost.c`)

§11 previously only left one line: "whether the first-frame 16 MB can be split across frames by dirty rows, and whether glyphs are complete before the atlas is filled — no data". This section measures it: real D3D11 device (HD 7480D here), `D3D11_USAGE_DEFAULT` texture, `UpdateSubresource` + `End(EVENT)` + `Flush` + poll to completion, wall-clock, 15 runs per item, median with min/max.

| Item | Bytes | Median | Min | Max |
|---|---|---|---|---|
| empty flush baseline (no data) | 0 | 0.12 ms | 0.12 | 4.25 |
| RGBA8 companion atlas, full table (first-frame behaviour) | 16 MB | **31.1 ms** | 8.7 | 41.6 |
| same frame split into 4 × 4 MB | 16 MB | **27.8 ms** | 8.6 | 34.8 |
| same frame split into 16 × 1 MB | 16 MB | **29.9 ms** | 8.6 | 36.6 |
| one band of 512 rows (one band per frame) | 4 MB | **3.7 ms** | 2.4 | 25.7 |
| one band of 128 rows (one band per frame) | 1 MB | **0.9 ms** | 0.8 | 22.7 |
| A8 atlas, full table (control) | 4 MB | 4.7 ms | 2.9 | 38.6 |
| A8, one band of 128 rows | 1 MB | 0.43 ms | 0.39 | 21.1 |

Reading and conclusions:

1. **The 16 MB one-shot cost is real**: min 8.7 ms, median 31 ms, max 41.6 ms. Against §11's "first render with CT on 38–77 ms", the upload accounts for roughly 30 ms of it (≈39–79 %); the rest is CT rasterisation. So the first-frame bill is mostly copy, not DWrite.
2. **Splitting into smaller calls within the frame does not help**: 4×4 MB and 16×1 MB cost about the same as one 16 MB (27.8 / 29.9 / 31.1 ms). The root cause is not "one call is too large" but **how many bytes must land in the same frame**; the CPU copy from system memory to the driver's staging buffer is the main cost (a single 16 MB call spends 33 ms in the `cpu` segment).
3. **Only spreading bands across frames really lowers the peak**: one band of 512 rows per frame → 3.7 ms, 128 rows → 0.9 ms, both fitting a 16.7 ms budget; the price is spreading those bytes over 4–16 frames.
4. **Correctness constraint for split frames**: CT samples uv in the RGBA atlas, and an unuploaded row reads 0 → **any glyph depending on that row disappears whole this frame (not missing strokes, the entire glyph)**. So a cross-frame scheme must "upload first, then draw", i.e. mask drawing by uploaded rows (only draw glyphs covered by uploaded rows), or simply not draw text in those frames. The first frame is the easy case: those 30 ms land before the window appears, so it is **startup latency**, not dropped frames — a single full upload is fine.
5. **Knock-on effect of 4096**: if upstream moves the dual atlases to 4096, the RGBA companion atlas becomes 64 MB, and linear extrapolation puts a one-frame landing at ≈120 ms (unacceptable here); at that point split frames + row masking become mandatory, or ClearType's companion atlas is dropped.

> Caveat: this machine was running background work, so min and median differ by 3–4×; treat absolute numbers as orders of magnitude. The load-bearing conclusion is **"bytes per frame determine the peak"**, and each item reproduces independently (`build\p15_uploadcost.exe 15`).

> Steady-state occupancy (not upload time) is in `docs/31`: at 2048², R8 atlas 4.00 MB + RGBA companion atlas 16.00 MB = 20 MB; at 4096² it is 80 MB. Criterion P20 uses `UI_D3D11_ATLAS_STAT=N` to have the backend report those three numbers every N frames.

## 13. 0.0.25 re-run: window-mode CT becomes "off-screen window + redirection-surface capture" (2026-12-28 20:0x)

The §10 cell used to be a centred popup for 3 s plus a screen `BitBlt`. The requirement now is never to put anything on screen, so `verify/p10_ctwindow.c` gained two switches:

- `P10_OFFSCREEN=1`: window becomes `WS_POPUP` + `WS_EX_TOOLWINDOW|WS_EX_NOACTIVATE`, position `-32000,-32000`, `SW_SHOWNOACTIVATE`; capture switches to `PrintWindow(hwnd, memDC, PW_RENDERFULLCONTENT)` (reads the DWM redirection surface).
- `P10_CT=0`: `BLOOD_UI_CLEARTYPE=0`, negative control.
- Neither set = the original centred on-screen + `BitBlt` path.

**Measured on 0.0.25** (`session1_run_cmd.exe` into session 1, nothing ever on screen):

| Group | Criterion | Result |
| --- | --- | --- |
| CT on | `ink=1504 subpixel=1295 (86.1%)` | PASS 3 / FAIL 0 |
| CT off (control) | `ink=1356 subpixel=0 (0.0%)` | SUBPIXEL FAIL (expected) |

The program self-reports `window rect: -32000,-32000 640x480 | virtual screen: 0,0 1366x768 | intersects=0`; the log says `ct env=1 os=1 opaque=1 allowed=1 frame=1 overlay=0 headless=0 kind=2`.

The numbers are exactly those of the 0.0.23 run in §10 (1,504 / 1,295 / 86.1 %), so the two can be read as one criterion: **window-mode CT still holds on 0.0.25**.

Caveat: `PrintWindow` returns the DWM redirection surface, not screen pixels; it proves "subpixels survive swapchain + DWM", but **cannot** stand in for "a human saw it on the screen" — however 0.0.23 already proved the same numbers once with a real screen `BitBlt`, so together they close the loop.
