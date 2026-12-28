# 09 · Verification report: text shaping and the glyph path

- Date: 2026-12-25
- Code involved: `verify/text_dw.c`, `verify/a7_glyph.c`
- Conclusion: **A7 criteria 8/8 PASS**
- Nature: **a real-glyph source used for verification, not the final implementation**. When upstream's `pkg/ui/win/text_win.c` is wired in, this file should be replaced wholesale.

---

## 1. Why text first

Every image verified by A1–A6 is essentially a **coloured block**: quads, triangles, rings, stretched images, vibrancy holes.

But in a real UI, 90% of the pixels are glyphs. And glyph is the densest stretch of risk in the whole render chain:

| Risk point | How it shows up |
| --- | --- |
| atlas packing | how to allocate inside a 2048×2048 `R8_UNORM` without overlap or fragmentation |
| dirty-row incremental upload | cannot upload 4 MB every frame; must upload only changed rows as `[y0, y1)` |
| UV normalisation | `uv_pos`/`uv_size` are 0–1 f16; divide by 2048 wrongly and everything shifts |
| sampler | `s0` is POINT + CLAMP; half a pixel off in UV gives either mush or bleeding edges |
| coverage boost | `glyph_fs`'s `txb_text_coverage` must blend correctly in the sRGB domain |
| baseline and bearing | `pos` is in pixels, `rect` is in pt; a scale and an ascender sit between them |

And this path **does not depend on the Blood compiler**: glyph rasterisation is a system API, callable straight from `zig cc`. So it can produce evidence while waiting for the new Blood.

## 2. Implementation path

It takes grey bitmaps from GDI's `GetGlyphOutlineW` + `GGO_GRAY8_BITMAP`, not from DirectWrite.

Reason: minimal dependency (only links `gdi32`), minimal code (about 420 lines), and real glyphs. `GGO_GRAY8_BITMAP` returns 0–64 grey with rows aligned to 4 bytes, which maps cleanly onto `R8_UNORM`.

### 2.1 Known differences from upstream `text_win.c` (must be recalibrated when upstream is wired)

| # | Difference | Effect |
| --- | --- | --- |
| 1 | single-byte codes only (ASCII), no shaping | no ligatures, no kerning, no complex scripts at all |
| 2 | one font only (Consolas), no face registration, no weight fallback | `ui_text_register_face` only accepts face 0 |
| 3 | `size_milli` interpreted as pt by `/1000` | **not checked** against the upstream unit convention |
| 4 | `ui_text_shape_band` only supports `want_band == 0` | banded path not implemented, see §5 |

**These four are hard boundaries. The numbers in this document must not be treated as a behaviour baseline for upstream `text_win.c`.**

### 2.2 Atlas allocation: translated from MyZig's `atlas.zig`

`Sheet` in `<upstream-checkout>\src\d3d11_backend\atlas.zig` is not an icon atlas — it is **written for glyphs** (the comment says: "glyphs have a lifetime: evicted regions are recorded here first"). Its allocation strategy is translated 1:1 into C:

- **main path**: shelf packing, `cursor_x` advances, wraps when full, `shelf_h` records the tallest item in the row
- **reclaim**: `free_list` holds holes, `take_free` does best-fit
- **fragmentation rule**: for equal area prefer the **upper** block (blocks on the same shelf merge with neighbours more easily)
- **threshold**: keep a leftover only when `>= 2px` (narrower fragments fit no glyph and only slow the scan)

There is exactly one difference: `pixels` in `atlas.zig` is 4 bytes per pixel, ours is single-byte `R8`, so only the stride changes.

## 3. Criteria and measurements

Scene: `"HELLO"` @ 23pt, `rect = (20, 24, 200, 40)`, white opaque, canvas 256×256, background `(24,22,22,255)`.
`run.align = 0` (neither `UI_RUN_BANDED | UI_RUN_CLIP_INDEX` set) → `ui_run_band()` returns 0 → `base_max_band = 0` → the non-banded path is taken.

| # | Criterion | Measured | Expected | Result |
| --- | --- | --- | --- | --- |
| 1 | SHAPE: glyph count + geometry + legal UV | `5` glyphs, all legal | 5 | PASS |
| 2 | ATLAS: the atlas holds real grey | non-zero `608` / 4,194,304 (0.0145%) | hundreds to thousands | PASS |
| 3 | DIRTY: first dirty row range narrow and in bounds | `y0=0 y1=22 span=22` | ≤200 | PASS |
| 4 | INK: canvas has ink but not excessive | `781` / 65,536 | 100–20000 | PASS |
| 5 | SEGMENTS: scan lines show letter gaps | `y=40`, `56` ink, `6` segments | ≥5 | PASS |
| 6 | ORIGIN: first ink column sits at `rect.x` | `21` (`rect.x=20`pt) | 20–26 | PASS |
| 7 | CACHE: repeated shaping all hits | `hits 6→11`, `misses 4→4` | +5, misses unchanged | PASS |
| 8 | DIRTY2: dirty rows consumed after upload | `got=0` | false | PASS |

### 3.1 Per-glyph geometry

```
#0 H  pos=( 21.0, 22.4)  size=(15,20)  uv=(0.0000,0.0000)+0.0073x0.0098
#1 E  pos=( 40.0, 22.4)  size=(12,20)  uv=(0.0073,0.0000)+0.0059x0.0098
#2 L  pos=( 57.0, 22.4)  size=(12,20)  uv=(0.0132,0.0000)+0.0059x0.0098
#3 L  pos=( 74.0, 22.4)  size=(12,20)  uv=(0.0132,0.0000)+0.0059x0.0098   ← same UV as #2
#4 O  pos=( 88.0, 21.4)  size=(17,22)  uv=(0.0190,0.0000)+0.0083x0.0107
```

## 4. Self-consistency check (stronger evidence than PASS alone)

Eight PASSes alone could be luck. These five numbers interlock, showing every link in the chain really works:

| Observation | Number | How it interlocks |
| --- | --- | --- |
| `misses` grows by 4, not 5 | 4 | the two `L`s in `"HELLO"` are the same glyph, rasterised once |
| first-round `hits = 6` | 1 + 5 | 1 from the second `L`, the other 5 from `ui_gpu_render` shaping once more internally |
| scan line `segments = 6` | 5 letters ≠ 6 segments | `H E L L` give 1 each, `O` is crossed by a horizontal line and gives 2 |
| `O`'s `pos.y = 21.4` sits 1px lower | 21.4 vs 22.4 | Consolas round letters overshoot; a box geometry cannot fake that |
| `uv_size × 2048` | 15.0 / 20.07 | consistent with `size=(15,20)`, so UV normalisation is right |
| `#2` and `#3` have identical UV | `(0.0132,0)` | the same glyph shares one atlas block, cache reuse works |

The last one matters most: if the atlas allocated a fresh block per shaping, the two `L`s would have different UVs, atlas use would double and `misses` would be 5. Measuring 4 and identical UVs together shows **the atlas cache is keyed by `(character, size)`**.

## 5. Not covered (hard boundaries)

| Item | Status | Note |
| --- | --- | --- |
| banded path `ui_text_shape_band` | **not implemented** | only `want_band == 0`; real banding needs upstream's "band to y" convention, which this machine does not have |
| mixed sizes in one run | not verified | the cache key includes size, but two sizes in one frame were not tested |
| non-ASCII / shaping | not done | single-byte codes only |
| atlas reclaim (`release`) | **not wired** | the allocator has `take_free`, but no eviction caller; opening new sizes forever will eventually exhaust 2048×2048 |
| windowed glyphs | not verified | everything runs headless offscreen |
| glyph brightness under sRGB | not verified separately | A6 item 5 proved the sRGB RTV works, but glyph colour encodings were not tested on their own |
| cross-checking against upstream `text_win.c` | impossible | the upstream implementation depends on Blood-built artefacts |

**"Atlas reclaim not wired" is the one most worth fixing**: `text_dw.c` has the `release`/`take_free` mechanism, but no caller that evicts cold glyphs after use. ASCII at one size takes only 608 bytes and is far from the cap; once a real UI arrives (many sizes + Chinese), 2048×2048 fills quickly, and the symptom is glyphs suddenly disappearing rather than a crash — the hardest kind of failure to trace.

## 6. Reproduction

```powershell
Set-Location '<repo>'
& "zig" cc -O2 -I src -I src\win -o build\a7_glyph.exe `
    verify\a7_glyph.c verify\text_dw.c src\win\d3d11_win.c `
    -ld3d11 -ldxgi -lgdi32 -luser32
& .\build\a7_glyph.exe
```

Compiles in about 19 s, runs in about 3.6 s. Exit code 0 = all passed.

## 7. Conclusion for this round

The glyph path (rasterise → atlas → dirty-row upload → UV → sample → blend) has **per-pixel evidence on headless offscreen, 8/8 passing**, and the data is self-consistent.

With that, apart from "windowed present" and "banded partitioning", **every drawing path** in `pkg/ui` (quad / tri / stroke / image / vibrancy / glyph) and the sRGB chain are verified.

The three most important items still unverified:

1. **Present**: `Present` + `CopyResource` + swap-chain lifetime, needs a real swap chain (Session 1)
2. **Banding**: `ui_text_shape_band` and the band split of each primitive, needs the upstream convention
3. **Atlas reclaim**: an eviction policy must be added before wiring a real UI
