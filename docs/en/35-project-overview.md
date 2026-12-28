# 35 · Project overview

Start here. This document tells a first-time reader what this repository is, why it exists, how far it got, and what backs that claim.
Every number below is traceable to a numbered document in `zh-CN/` (the authoritative source); this page adds no new conclusions, it only gathers them.

## 1. What this is

A **D3D11 rendering backend** for upstream Blood's `pkg/ui`.

- Upstream's Windows backend (`pkg/ui/win/d3d12_win.c`) speaks **D3D12 + DXIL** only.
- On a machine without a D3D12 driver Windows falls back to **WARP** (software rasterisation), which cannot hold a frame budget on a low-end CPU.
- The contract, however, already exists: `ui_win.h` declares a set of `ui_gpu_*` functions, and the host shell does not care which graphics API implements them.

So this is **not a GUI rewrite**; it implements an already-defined interface (**27 prototypes** as of v0.0.25). Window management, input, IME, text shaping and accessibility stay in upstream code.

## 2. Why a flag flip is not enough

Constraints measured on the target machine (`01`–`06`):

- `d3dcompiler_47.dll` only compiles to **SM5**, while upstream asks for SM6/DXIL — shaders must be precompiled to byte arrays that travel with the source (`src/shaders_sm5.h`).
- Swapchain format and scaling, measured across 32 combinations each: **sRGB formats rejected 32/32, `SCALING_NONE` rejected 32/32**. Exactly one usable form remains, and it matches upstream's configuration (`04`).
- The agent lives in **session 0** (no desktop compositor), where creating a swapchain **always** fails with `0x887A0022`; window-mode verification has to cross into session 1 (`11`, `17`).

## 3. How far it got (v0.0.25)

The migration swaps two files: `pkg/ui/win/d3d11_win.c` (here `src/win/d3d11_win.c`) and `shaders_sm5.h` beside it, plus two anchors in the windows section of `pkg/ui/package.blood`. It does **not** overwrite upstream's `ui_win.h` — the v0.0.25 header already carries all 27 prototypes including `ui_gpu_refresh_cleartype` (`33`).

- `blood check bench/ui` → `ok: check` (~3.5 min)
- `blood build bench.ui.main` → `ok: built`, `ui-bench-p025.exe` **2,450,944 B** (~4 min)
- `blood check hero/gallery` → `ok: check` (233 s); `blood build gallery.main` → **5,286,400 B** (357 s)
- `--list-scenes` = **211** (shell 26 / tile 82 / state 20 / focused 83)

## 4. The verification ladder (eight steps, all green)

| Step | Criterion | Result |
| --- | --- | --- |
| 1 | backend compiles against 0.0.25 headers | `check bench/ui` ok |
| 2 | performance bench runs | `bench.ui.main` ok |
| 3 | the real component library compiles | `check hero/gallery` ok |
| 4 | it produces an executable | `gallery.main` ok |
| 5 | scene enumeration is stable | 211 |
| 6 | every scene renders in light and dark | **422/422**, all exit 0, 298 ms average |
| 7 | diff against 0.0.23 | mean<1 → 359, 1–3 → 61, 3–8 → 2, >8 → **0**; byte-identical **0 frames** (upstream switched text to DirectWrite, not the backend) |
| 8 | icon grid has no regression | **245/245** inked, 0 blanks; both images **SHA256 byte-identical** to the 0.0.23 baseline |

One more criterion in window mode: after a real `HWND` swapchain → `Present` → DWM composition, **86.1 %** of inked pixels satisfy R≠B (ClearType subpixel colouring survives); with ClearType disabled the same probe reports **0.0 %**, proving the criterion can fail (`27` §13, `33` §10.6).

## 5. One judgement worth stating

**The 0.0.23 byte-for-byte SHA256 hashes cannot serve as a regression line for 0.0.25.** Upstream replaced text rasterisation with DirectWrite, so text scenes necessarily differ from the old images; using old hashes as a gate manufactures false regressions.
The replacement criterion is read three ways at once: identical dimensions + pixel-difference distribution (p64 max 4.14 %, zero frames above 10 %) + zero structural difference.

## 6. Building it

- Toolchain: Blood **v0.0.25** or newer.
- Without MSVC or the Windows SDK: `tools/bloodclang-setup.ps1` installs a few-hundred-KB `.exe` shim that forwards the toolchain's `clang.exe` calls to `zig cc` (its own LLVM front end plus mingw runtime). Measured: `build` produced hello in 14.2 s, `run` worked, `test`(native) passed=1, `lint` 0 findings (`12`).
- Two rules on old CPUs: **set `BLOOD_CPU=x86-64`** (the default `-march=x86-64-v3` assumes AVX2 and dies with `0xc000001d` on pre-Haswell parts), and **build serially** — on a 2-thread machine one `blood build` already takes half the CPU, and a second build or probe beside it freezes the box (`28`).
- `tools/blood-lowcpu.ps1` keeps a build within 50 % of total CPU (affinity mask = half the logical cores, priority `BelowNormal`).

## 7. Not yet verified / known limits

- Start-to-first-frame instrumentation (per-phase timings) is not done; current window-mode numbers are steady-state frames.
- Split-frame upload (spreading one frame's uploads across frames) is deferred; `#4127` is still open.
- Not creating a window in session 0 is by design, not a defect; anything needing a window must run across sessions via `verify/session1_run_cmd.c`.
- The one-way private→public mirror relationship, scrubbing and publish flow are in `34`; the public mirror always defers to this repo.

## 8. How to read this documentation set

- Just want the conclusion: this page plus the one-page status in `zh-CN/README.md`.
- Want to re-check a number: follow the number in parentheses; each document records the command and its output at the time.
- Want to change code: `03` (interface list) → `10` (versions and build chain) → `33` (v0.0.25 migration) → `32` (component-library integration).
- Another repo adopting this backend for a desktop app: `36` (routes, build constraints, verification ladder, failure attribution, agent checklist).
- Reading Chinese: `../zh-CN/35-项目总说明.md` is the authoritative original; translation status is tracked in `README.md`.
