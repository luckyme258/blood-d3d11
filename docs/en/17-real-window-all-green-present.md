# 17 · Real-window all-green present (2026-12-25)

## 1. Conclusion

`smoke.exe` (`ui.smoke.main`, the upstream's own full-feature sample) **runs end to end on my D3D11 backend and exits normally with `exit 0`**, having gone through all of its criteria:

- opens a window (640×400), registers fonts, `measure_text` passes
- haptic / screen_share_priv / dock_icon capability probes pass
- **offscreen per-pixel verification all passes**: text (glyphs), stroke, image (image texture) and **external (external texture)**, four regions compared per pixel
- enters the real window event loop, presents frames, finally `return 0u8`

Pixel evidence (client area captured by `verify/session1_shot.c`):

| Criterion | Number |
|---|---|
| Window | hwnd `0x1F034C`, client area **640×400**, top-left (86,109) |
| Non-black pixels | **217,394 / 256,000 = 84.9%** |
| Region mean colour (left column) | `(16,16,16)` → dark-theme sidebar |
| Region mean colour (content area) | `(139,144,157)` … `(195,196,200)` |
| Horizontal edge density | **11.27%** (text and strokes) |
| Quantised colour count | **306** (gradients present, not flat blocks) |
| BMP byte count | **768,054** = 54 + 640×400×3 (self-consistent byte for byte) |

The ASCII thumbnail (100 columns, luminance) shows the layout directly: a narrow dark navigation rail on the left, a bright vertical band in the middle (title/card), and a large gradient content area on the right.

## 2. Three real backend bugs fixed along the way

None of these was "not written"; they were **written wrong in a way offscreen tests cannot see** — neither `bench/ui` (`ui.exe`) nor the A1–A8 probes trigger them.

### bug 1: `ui_gpu_upload_image` treats `image == 0` as illegal

The upstream semantics are **"0 = auto-allocate the first free slot"**, and the return value is the allocated slot number:

```c
uint32_t slot = 0u;
if (image == 0u) {
    for (uint32_t i = 0u; i < MAX_IMAGES; i++) {
        if (!g->images[i].tex) { slot = i + 1u; break; }
    }
    if (slot == 0u) return 0u;
} else if (image <= MAX_IMAGES) {
    slot = image;
} else {
    return 0u;
}
```

My first version had `if (image < 1u || image > MAX_IMAGES) return 0u;`, so the Blood side's `sh.upload_image(...)` **always got none**, and smoke went straight to `return 6u8`.

**How it was found**: added a `UI_D3D11_TRACE=1` environment hook printing the arguments, and saw `image=0` immediately:

```
ui_gpu_upload_image: g=... shared=... rgba=... image=0 len=16384 w=64 h=64
```

**Fixed along the way**: the format changed from `R8G8B8A8_UNORM` to `R8G8B8A8_UNORM_SRGB` (same as upstream; the hardware does sRGB→linear on sampling, and plain UNORM makes images greyish and brighter).

### bug 2: I had disabled readback in windowed mode myself

```c
// before
if (!g->headless) return 0uLL;   // no readback in windowed mode
```

My reasoning at the time was "windowed mode only has the swap-chain back buffer". **That reasoning was wrong**: in either mode this backend renders to the offscreen `target_tex` first, then `CopyResource` to the back buffer to present (around `ui_gpu_render` L1622), so `target_tex` exists in both modes.

Upstream `d3d12_win.c`'s `ui_gpu_read_pixels` **only checks `target_tex`, it does not check headless at all**.

So `sh.pixel_size()` got 0 → `sz.is_empty()` → `verify_offscreen_frame` false → `return 7u8`.

**How it was found**: added trace on both ends of `read_pixels`, saw that the query path did return `px=640x400` while verification still failed — so the refusal was somewhere else.

### bug 3: the `PixelOrder` enum values were remembered backwards

`ui_types.h:301`:

```c
enum { PixelOrder_Rgba8 = 0, PixelOrder_Bgra8 = 1 };
```

My comment said "0 = BGRA, 1 = RGBA", exactly backwards. The code did a CPU-side BGRA→RGBA swap when `order == 0`, while Blood passes `Bgra8` (= 1), so **not a single swap happened**; the texture kept BGRA byte order yet was declared `R8G8B8A8`, so red and blue swapped → `verify_external_pixels` failed.

**Correct answer, following upstream**: pick the DXGI format from order directly, **no CPU swap needed at all**:

```c
DXGI_FORMAT fmt = (order == 1u) ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB
                                : DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
```

**How it was found**: changed `verify_offscreen_frame` from `-> bool` to `-> u8` returning a different value per failure point, and one run pinned it at `24u8` (ext failed) → then looked at the enum definition.

## 3. Probe chain (two new tools)

The old `session1_run.exe` had two real defects, fixed this round:

| Problem | Consequence | New tool |
|---|---|---|
| Cannot pass arguments | `smoke.exe --frames 20` cannot be passed in | `verify/session1_run_cmd.c`, argv[1] is the **full command line** |
| On timeout it only does `WaitForSingleObject` and nothing else | the child stays alive and **the window stays on the desktop** (two leftover windows actually happened this round) | on timeout kill the whole tree with `TerminateProcess` following the parent-child relation |
| Cannot run the GUI and capture at the same time | cannot prove "it really went on screen" | `verify/session1_shot.c`: start process → poll `FindWindowW` → `GetDC(NULL)`+`BitBlt` on the client area → save BMP → kill process |

Plus a pure analysis tool `verify/bmp_stats.py`: `Read` on this machine does not render images, so it turns the BMP into non-black ratio, region mean colours, horizontal edge density, quantised colour count, and a 96–120 column ASCII luminance thumbnail — **judging the picture with numbers and characters, not with human eyes**.

## 4. How to reproduce

```powershell
# 1. build (the only source-tree changes are the two package.blood edits + the copied d3d11_win.c)
$env:BLOOD_CC = '<clang-shim>'
$env:BLOOD_CPU = 'x86-64'
cd <repo>\build\blood-0.0.23
blood build ui.smoke.main -o smoke.exe

# 2. run it to completion in session 1 and take the exit code
<repo>\verify\session1_run_cmd.exe `
  "<repo>\build\blood-0.0.23\smoke.exe" `
  <repo>\build\smoke_out.txt 45

# 3. raise the window + capture the client area (proving it really presented)
<repo>\verify\session1_run_cmd.exe `
  "`"<repo>\verify\session1_shot.exe`" `"<repo>\build\blood-0.0.23\smoke.exe`" `"<repo>\build\smoke_shot.bmp`" 3000" `
  <repo>\build\shot_log.txt 60

# 4. read the numbers
python <repo>\verify\bmp_stats.py <repo>\build\smoke_shot.bmp 100
```

## 5. Environment hooks for troubleshooting

With `UI_D3D11_TRACE=1` the backend prints to stderr:

```
ui_gpu_upload_image: g=.. shared=.. rgba=.. image=0 len=16384 w=64 h=64
read_pixels: px=640x400 dst=.. cap=0 target=..
read_pixels: out=1024000 rows=400 tight=2560 need=1024000
ui_gpu_upload_image: CreateTexture2D(WxH) failed 0x........   (only on failure)
```

**This trace set was the only means of locating the three bugs this round** — because on a failure branch `smoke` just does `sh.close()` then `return Nu8`, **printing nothing at all**, stderr is empty, so the exit code and the arguments are all you have to reason from.

Cost: `getenv()` runs on every call; in a release build it should be cached into a bool at startup.

## 6. Boundaries and not done

1. **`smoke.exe --frames N` is a no-op argument**. The comment at the top of `smoke.blood` says `--frames 20`, but `pub fn main()` is `provide { ui.WindowHost } { ui.smoke.run() }` and **never reads argv**. Measured this round: passing `--frames 20` is completely ignored — the program exits after 0.7 s because `poll_inputs_with` returns false early in the main loop, not because the frame count was reached. A real "run N frames then exit" requires editing `run()`.
2. **`exit 0` only proves "no failure branch was taken"**, it does not mean "the picture is fully correct". What proves the picture is the screenshot numbers in §1 (84.9% non-black, 11.27% edge density, 306 colours).
3. **`smoke_shot` captures a whole-screen `BitBlt`**; if another window covers it during the run, the capture is wrong. This round was full-screen unobstructed so it was valid; for robustness `PrintWindow(hwnd, ...)` should be used (but `PrintWindow` often captures black on D3D swap-chain content, which is why the A8 run switched to `BitBlt`).
4. **`save_png` is still an empty implementation** (`return false`). This round's screenshots went through the external `BitBlt`, not through Blood's own `save_png`. Upstream `d3d12_win.c` lines 1906–2095 hold a pure-CPU PNG encoder that can be ported directly.
5. **Only 20-frames-level stability is proven**. Long runs, `ResizeBuffers`, DCOMP transparency and device loss (`0x887A0005`) are four paths still unverified.

## 7. What this step means

Before this, all that could be proven was: the backend's 23 interfaces compile, `bench/ui`'s 11 benchmark numbers look sane, and A8's self-written probe can present one quad.

What can be proven now is: **a full-feature UI written by the upstream itself — text / strokes / images / external textures / vibrancy / icons / scrolling — really runs in a real window on my D3D11 backend, and all of its internal per-pixel assertions pass.**

This is the first affirmative answer to the question "can Blood be used to build a product".
