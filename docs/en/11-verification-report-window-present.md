# 11 · Verification report: windowed present (A8)

- Date: 2026-12-25
- Code involved: `verify/a8_present.c`, `src/win/d3d11_win.c` (three changes)
- Conclusion: **A8 criteria 7/7 PASS, present is wired through**
- Nature: **measured on this machine**, by launching from another session and popping a window on the interactive desktop for 3 seconds

---

## 1. Why this step cannot use `ui_gpu_read_pixels`

A1–A7 all ran headless offscreen. `ui_gpu_read_pixels` reads the **offscreen sRGB canvas** (`target_tex`),
so it can only prove "the canvas content is correct" — which A6/A7 already proved thoroughly.

It cannot prove three things:

1. whether the canvas was copied into the back buffer by `CopyResource`
2. whether `Present` succeeded
3. whether DWM put the result on screen

So this program's criteria all come from **desktop screenshots**: `GetDC(NULL)` + `BitBlt` over the client area.
What is captured is exactly what DWM actually composites out; a break anywhere in that chain shows up.

## 2. How it is run

The agent process runs in `session 0` (`nt authority\system`), the desktop is in `session 1`.
Session 0 has no desktop compositor, and any swap chain returns `0x887A0022` (proved in A4).

So `verify/session1_run.exe` is used: `WTSQueryUserToken` + `DuplicateTokenEx` + `CreateProcessAsUserW`,
with `lpDesktop = winsta0\default`, sending the target program into the interactive session.

```powershell
.\build\session1_run.exe build\a8_present.exe build\a8_report.txt
```

The window shows centred at 640×480 for about 3 seconds (60 frames × 16 ms + 350 ms waiting for DWM to composite), then destroys itself.

## 3. Criteria and measurements

| # | Criterion | Measured | Result |
| --- | --- | --- | --- |
| 1 | WINDOW | client exactly 640×480, outer frame 656×519 @ (355,124) | PASS |
| 2 | SWAPCHAIN | `CreateSwapChainForHwnd` succeeds | PASS |
| 3 | PRESENT | 60 frames, avg 0.848 / 0.759 ms (two runs) | PASS |
| 4 | RED | screenshot (160,120) BGRA = **0,0,255,255** | PASS |
| 5 | GRAY | screenshot (480,360) BGRA = **188,188,188,255** | PASS |
| 6 | NOTBLANK | black pixels **0 / 307200 (0.00%)** | PASS |
| 7 | BMP | 921,654 bytes on disk = 54 + 640×3×480, byte for byte | PASS |

Items 4 and 5 are the key ones: **a red quad and an sRGB-encoded grey of 188 appear in the same screen capture**, proving that
"render → offscreen sRGB canvas → CopyResource → Present → DWM composite" came through in one piece.
Item 6 rules out the false pass of "the window exists but its content is black".

## 4. Two key findings

### 4.1 `0x887A0022` is exclusive to session 0

In session 1 `CreateSwapChainForHwnd` succeeds on the first try, with no further `DXGI_ERROR_NOT_CURRENTLY_AVAILABLE`.
This confirms A4's conclusion: it was not a driver refusal, it was the absence of a desktop compositor.

### 4.2 This machine only hands out 1 back buffer (driver limitation)

The first run failed at:

```
GetBuffer(1) of 3 failed 0x887a0001
```

`0x887A0001` = `DXGI_ERROR_INVALID_CALL`. `GetBuffer(0)` succeeds and `GetBuffer(1)` fails, so the
swap chain really has only 1 back buffer. Item-by-item checks ruled out a caller error:

| Check | Result |
| --- | --- |
| `sizeof(DXGI_SWAP_CHAIN_DESC1)` | **48** (correct) |
| field offsets | Width@0 Height@4 Format@8 Stereo@12 SampleCount@16 SampleQuality@20 Usage@24 **BufferCount@28** Scaling@32 Effect@36 Alpha@40 Flags@44 — all correct |
| arguments passed | Width=640 Height=480 Format=**87**(B8G8R8A8_UNORM) BufferCount=**3** Effect=**4**(FLIP_DISCARD) Scaling=**0**(STRETCH) Flags=**0x40**(WAITABLE_OBJECT) |
| `CreateSwapChainForHwnd` return | SUCCEEDED |

Arguments and struct are all correct and creation reports success, yet only 1 buffer is given.
**This is how the driver/system handles that flip configuration here, not a bug of ours.**

### 4.3 Which corrected a design issue

The original implementation followed the flip-model textbook and **pre-fetched all 3 back buffers** (`sc_tex[i]` / `sc_rtv[i]`),
a step that must fail on this machine and was never necessary — this backend only writes the current back buffer.

Three changes:

| Location | Before | Now |
| --- | --- | --- |
| `create_swapchain` | loop `GetBuffer(i)` + create 3 RTVs | `GetBuffer(0)` once to probe, then Release immediately |
| `ui_gpu_resize` | rebuild 3 RTVs after `ResizeBuffers` | do not rebuild, do not pre-fetch |
| present section of `ui_gpu_render` | `CopyResource(target → sc_tex[bb])` | per frame `GetCurrentBackBufferIndex` → `GetBuffer(bb)` → `CopyResource` → `Release` |

The flip model should never hold back-buffer references long-term, so the change is actually closer to the standard form.

## 5. Limitations that must be recorded honestly

**Present was not throttled by vsync.** Measured avg 0.759–0.848 ms/frame (about 1179–1317 fps),
while the 60 fps budget is only 16.7 ms.

That is not "good performance", it is **Present returning immediately at that moment**. Possible reasons:

- the window was visible, but DWM did not treat it as a composition target that needs throttling
- with a single back buffer and FLIP_DISCARD, Present simply overwrites without queueing

**So all three timing numbers in this report may be used only for "correctness", never for "performance".**
Real present performance needs different conditions (for example continuously visible and confirmed composited, or using a `frame_latency_waitable`-style signal),
which this round did not achieve; recorded honestly as unverified.

> **Note added 2026-12-25 (this conclusion is voided by `docs/18 §5`)**: after the window was changed to `WS_EX_TOPMOST` + borderless pinned to the top +
> `SetForegroundWindow`, the same scene lands steadily at 16.5 ms/frame = **60.5 fps**, with 0 dropped frames over 240 frames — so Present *was* being throttled by vsync.
> The cause of A8's 0.76–0.85 ms/frame is therefore the first item above: **the window was not a foreground composition target at that time**.
> The limitation "windowed frame time cannot be treated as performance" no longer holds; windowed performance data is in `docs/18`.

## 6. Effect of the code changes on the offscreen path

The changes are confined to the windowed branch; headless never enters those paths. Regression confirmed:

| Regression item | Result |
| --- | --- |
| A6 five criteria (tri/stroke/image/vibrancy/sRGB) | 5/5 PASS |
| A7 eight criteria (glyph/atlas/dirty rows/cache) | 8/8 PASS |

## 7. Still unverified

| Item | Status |
| --- | --- |
| a real `ResizeBuffers` call | code changed, but never triggered in windowed mode |
| DCOMP transparent present | `CreateSwapChainForComposition` was only probed for format, never composited successfully |
| device-loss recovery (`0x887A0005`) | not hit once |
| windowed glyphs | this window scene only drew a quad; glyphs were verified headless only |
| real present frame rate | see §5, Present not throttled |

## 8. Reproduction

```powershell
Set-Location '<repo>'
& "zig" cc -O2 -I src -I src\win -o build\a8_present.exe `
    verify\a8_present.c verify\text_stub.c src\win\d3d11_win.c `
    -ld3d11 -ldxgi -lgdi32 -luser32
& "zig" cc -O2 -o build\session1_run.exe verify\session1_run.c
.\build\session1_run.exe build\a8_present.exe build\a8_report.txt
```

Note: it must run in session 1; running directly in session 0 stops at `ui_gpu_create` returning NULL.
