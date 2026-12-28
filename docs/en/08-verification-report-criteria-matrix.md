# 08 · Verification report · A6 criteria matrix (five paths in one run)

> Recorded: 2026-12-25
> Purpose: A5 only verified the quad path (`kind=0`). The tri / stroke / image / vibrancy code paths were wired up but had no pixel evidence. This round fills that in with "one compile, one run, several independently failable criteria", and settles the back-buffer sRGB question along the way.

---

## 1. Method

`verify/a6_matrix.c`: 256×256 off-screen (`B8G8R8A8_TYPELESS` + `UNORM_SRGB` RTV), reusing a single `UiGpu`, **each scenario feeds only its own primitive and is read back and judged immediately after render**, so nothing bleeds between cases.

Build and run:

```
zig cc -O2 -I src -I src\win -o build\a6_matrix.exe ^
    verify\a6_matrix.c verify\text_stub.c src\win\d3d11_win.c -ld3d11 -ldxgi -luser32

build\a6_matrix.exe
```

Timing: 8.62 s to compile, 2.84 s to run (including device creation and first-time PSO compilation).

---

## 2. Result: 5/5 PASS

| # | Criterion | Expected | Measured | Verdict |
| --- | --- | --- | --- | --- |
| 1 | TRI | solid red inside + area ≈ analytic value | red=**6016** (analytic 6144, 97.9 %), AA edge 256 px, unexpected 0 | PASS |
| 2 | STROKE | hollow ring + band area | green=**2732** (analytic 2733, **100.0 %**), unexpected 568 (AA) | PASS |
| 3 | IMAGE | uploaded blue block fills 128×128 | blue=**16384**, bg=49152, other=**0** | PASS |
| 4 | VIBRANCY | hole punched out to all zeros | hole=**16384**, bg=49152, other=**0** | PASS |
| 5 | GRAY | determine the RT's encoding behaviour | readback=**188** → sRGB RTV is in effect | PASS |

### 2.1 Individual readings

```
[1] TRI       inside (128,120) BGRA =   0,  0,255,255
              outside-corner ( 20, 20) BGRA =  24, 22, 22,255
              red=6016  bg=59264  other=256

[2] STROKE    ring-top (128, 68) BGRA =   0,255,  0,255
              center   (128,128) BGRA =  24, 22, 22,255
              far-corner( 20, 20) BGRA =  24, 22, 22,255
              green=2732  bg=62236  other=568

[3] IMAGE     center (128,128) BGRA = 255,  0,  0,255
              blue=16384  bg=49152  other=0

[4] VIBRANCY  hole-center (128,128) BGRA = 0,0,0,0
              hole(0,0,0,0)=16384  bg=49152  other=0

[5] GRAY      center (128,128) BGRA = 188,188,188,255
```

---

## 3. Both initial FAILs were wrong criteria, not wrong code

The first run was `PASS 3 / FAIL 2` (TRI and STROKE). Attribution follows; **the backend code needed zero changes**.

### 3.1 TRI: `other=256`

The failure said "256 unexpected pixels". Those 256 pixels are the AA intermediate colours along the triangle edges — **they are supposed to exist**. The triangle perimeter is `128 + 2×√(64²+96²) ≈ 358.8`, so a 1 px AA band has an upper bound near 359; the measured 256 is lower (pixels overlap at the acute corners).

Fix: `other` no longer has to be 0; it must be "≤ 560 (AA edge budget)", and the actual value is printed on pass.

### 3.2 STROKE: `green=2732`, only 82.8 % of the analytic 3299

The first analytic baseline was wrong: it used the **outer boundary** `2πr × 2×(hw + 0.5·aa) = 2π×60×8.75 ≈ 3299`.

The real formula (`stroke_fs`):

```hlsl
float cov = saturate((hw + 0.5 * aa - d) / max(aa, 1e-4));
```

`aa = 0.75 / max(scale,1)`, `scale=1` → `aa = 0.75`. Requiring `cov = 1`:

\[
\frac{hw + 0.5\,aa - d}{aa} \ge 1 \;\Rightarrow\; d \le hw - 0.5\,aa = 4 - 0.375 = 3.625
\]

So the "fully green" region is `|len − r| ≤ 3.625`, i.e. a band width of **7.25**, not 8.75:

\[
S = 2\pi r \times 2(hw - 0.5\,aa) = 2\pi \times 60 \times 7.25 \approx 2733.2
\]

**Measured 2732, off by 1 pixel (0.04 %).**

That 1-pixel agreement is the strongest evidence of the whole round: it shows arc-mode geometry, the semantics of `hw`, the `aa` width and the `cov` formula are all correct at once. After the fix the criterion band tightened to `[97 %, 103 %]`.

---

## 4. Key finding 1: the sRGB chain is settled (off-screen side)

Item 5 reads back **188**. 0.5 linear → 188 can only mean the hardware applied sRGB encoding, matching these code facts:

```c
// create_target_offscreen
td.Format = DXGI_FORMAT_B8G8R8A8_TYPELESS;
...
rd.Format = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;   // RTV view format
```

and the clear colour going through CPU-side inverse encoding:

```c
bg.fill = ui_f16x4(ui_win_srgb_to_lin(24u), ..., 1.0f);
```

**Conclusion: the whole colour pipeline is "compute in linear + hardware sRGB encoding on the RTV", and the loop is correct.**
A2 reading back `(24,22,22)` is no coincidence either — `srgb_to_lin(24)` written into an sRGB RTV comes back as 24 after hardware encoding.

This moves the "back-buffer sRGB, pick one of two" question left open in `04-verification-report-swapchain.md` a long way forward; see the next section.

---

## 5. Key finding 2: the guaranteed window-mode failure point (located, fixed, not yet verified on screen)

`create_swapchain()` lines 636–651:

```c
rd.Format = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
for (uint32_t i = 0u; i < SWAPCHAIN_BUFFERS; i++) {
    if (FAILED(IDXGISwapChain3_GetBuffer(...))) return false;
    if (FAILED(ID3D11Device_CreateRenderTargetView(s->device, ..., &rd, &g->sc_rtv[i]))) {
        fprintf(stderr, "ui d3d11: swapchain sRGB RTV cast failed on buffer %u\n", i);
        return false;
    }
}
```

Two measured facts together make this path **necessarily fail**:

1. A4 measured: the back buffer format can only be `B8G8R8A8_UNORM` (every sRGB format rejected 0/32; `SCALING_NONE` rejected too)
2. A5 measured: creating a `_UNORM_SRGB` view on a `UNORM` resource returns `0x80070057` (**same-family view casts only work on TYPELESS**)

The back buffer is not TYPELESS, so the RTV creation on line 644 must return `0x80070057`, `create_swapchain` returns `false`, `ui_gpu_create` fails. Window mode never runs a single line.

### 5.1 Fix (done, 2026-12-25)

Six changes, all in `src/win/d3d11_win.c`:

| # | Location | Change |
| --- | --- | --- |
| 1 | `create_swapchain` | back-buffer RTV format `UNORM_SRGB` → `UNORM` |
| 2 | `ui_gpu_resize` | same; and rebuild the off-screen canvas **unconditionally** (it used to rebuild only in the non-swapchain branch) |
| 3 | `configure_targets` | build the off-screen canvas in window mode too (it used to be headless-only) |
| 4 | `ui_gpu_render` target selection | drop the `sc_rtv[bb]` branch, **always render into `target_rtv`** |
| 5 | `ui_gpu_render` clear | drop `!use_offscreen` from the DCOMP transparent-background condition |
| 6 | `ui_gpu_render` present | add `CopyResource(target_tex → sc_tex[bb])` inside `if (g->swapchain)` and outside `Present` |

Why change 6 cannot live inside `if (!use_offscreen)`: in DCOMP mode `use_offscreen` is true (the shell does the presenting); if the copy were disabled too, the compositor would see an empty back buffer.

Correctness argument: the 8-bit values written by the off-screen sRGB RTV **are already sRGB-encoded**, and `CopyResource` is a same-family bit copy `B8G8R8A8_TYPELESS` ↔ `B8G8R8A8_UNORM`, so the values do not change.

### 5.2 Verification progress

- ✅ `zig cc -c` compiles (backend obj, 6.6 s)
- ✅ A6 five criteria regress **5/5 PASS** (headless unaffected)
- ✅ full-text search confirms: only `create_target_offscreen` line 556 creates a `UNORM_SRGB` view on a **TYPELESS** resource, which is legal
- ❌ **`CopyResource` behaviour on a real swapchain is still unmeasured** — only window mode can verify it, next round
- ❌ device-lost recovery, frame-latency waitable and DCOMP transparent presentation have not been exercised at all

The conclusion stands: **there is no "back-buffer sRGB, pick one of two"**; the only correct answer is "intermediate sRGB canvas + bit copy". Rendering straight into a UNORM back buffer would store linear values raw and make the whole image darker (0.5 would be stored as 128 instead of 188).

---

## 6. Stage summary

| Path | Status | Evidence |
| --- | --- | --- |
| quad (`kind=0`) | ✅ A2/A5 | 16384 / 49152 / 0 |
| tri | ✅ A6 | 6016 (97.9 %) + 256 AA |
| stroke (arc ring) | ✅ A6 | 2732 vs 2733 (100.0 %) |
| image | ✅ A6 | 16384 / other=0 |
| vibrancy (`kind=1` hole) | ✅ A6 | 16384 all zero / other=0 |
| grayscale sRGB encoding | ✅ A6 | 188 |
| window-mode swapchain RTV | ✅ fixed | see §5.1 (compiles + headless regression) |
| **window-mode Present / CopyResource** | ❌ | only verifiable by showing a window in session 1 |
| **real glyph shaping** | ❌ | `text_stub.c` is still an all-transparent stand-in |
| **real Blood link** | ❌ | waiting for v0.0.23 |

**Next steps (order must not be reversed)**:

1. window-mode on-screen verification: real behaviour of `Present` + `CopyResource` (needs the user's permission, via session 1)
2. wire up the real glyphs from `text_win.c`
3. wait for v0.0.23 and do the real link
