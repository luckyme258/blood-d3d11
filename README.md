**English** | [简体中文](README.zh-CN.md)

# blood-d3d11

A **D3D11 rendering backend** for [Blood](https://github.com/anomalyco/blood)'s `pkg/ui`, so the toolkit can run on machines that have no D3D12 driver.

This is the public mirror of a private development repo. It is generated, not hand-edited — see [Keeping this mirror honest](#keeping-this-mirror-honest).

## Why

Upstream's Windows backend (`pkg/ui/win/d3d12_win.c`) targets D3D12 + DXIL only. On older integrated GPUs there is no D3D12 driver at all, so Windows falls back to WARP — software rasterisation that cannot hold a UI frame budget on a low-end CPU. The contract, however, is already defined: `ui_win.h` declares the `ui_gpu_*` functions, and the host shell does not care which API implements them.

So this repo does not re-implement a GUI. It implements one interface: the `ui_gpu_*` contract (27 prototypes as of Blood v0.0.25). Window management, input, IME, text shaping and accessibility stay in upstream's code.

## What is in here

| Path | Contents |
| --- | --- |
| `src/win/d3d11_win.c` | the backend: every `ui_gpu_*` entry point, HLSL SM5 pipelines, ClearType companion atlas, fence queries, PNG readback |
| `src/shaders_sm5.h` | HLSL compiled to SM5 byte arrays (checked in, so a build needs no DXC) |
| `src/win/ui_win.h` | the contract this backend compiles against |
| `tools/` | shader generation, the clang→`zig cc` shim, the backend port script, the CPU budget wrapper, this mirror's publisher |
| `verify/` | ~48 probe programs — every number below was produced by one of them |
| `docs/` | engineering notes and per-milestone verification reports, split by language: `docs/zh-CN/` (authoritative, Chinese) and `docs/en/` (English translation). Language policy and naming live in `docs/README.md`; start with `docs/en/00-`* (requirements and acceptance), then `01-`* / `02-`* / `08-`* (the first three verification reports), or the one-page `docs/en/35-project-overview.md` |

Upstream source snapshots are **not** redistributed here; fetch them from upstream at the commit recorded in `docs/zh-CN/34-`*.

## Status (Blood v0.0.25)

- `blood check` / `blood build` pass against v0.0.25 headers; the migration swapped two files (`d3d11_win.c`, `shaders_sm5.h`) plus two anchors in `pkg/ui/package.blood`.
- [BloodHeroUI](https://github.com/Porabuild/BloodHeroUI) gallery: **211 scenes × light/dark = 422/422 snapshots**, no size mismatches, **zero structural difference** against the v0.0.23 baseline (`p64 > 10 %`: 0 frames).
- 245-icon grid: **245/245 cells inked, 0 blanks**, and byte-identical to the v0.0.23 baseline — the icon path never goes through the text layer.
- Text scenes are *not* byte-identical to v0.0.23, and that is expected: upstream moved text rasterisation to DirectWrite. Using the old hashes as a regression line produces false failures; the criteria used instead are size equality + pixel-difference distribution + zero structural diff.
- Window-mode ClearType (real `HWND` swapchain → `Present` → DWM): **86.1 %** of inked pixels satisfy R≠B — subpixel colouring survives composition. The same probe with ClearType disabled reports **0.0 %**, so the criterion can actually fail.

Exact numbers and the judgement ladder: `docs/zh-CN/33-`* (v0.0.25 migration), `docs/zh-CN/27-`* (ClearType dual atlas), `docs/zh-CN/32-`* (gallery integration), `docs/zh-CN/34-`* (how this mirror is produced). Thirty-six documents currently have full English translations: `00-`*, `01-`*, `02-`*, `08-`* (requirements and the first criteria), `26-`*, `27-`*, `28-`*, `31-`* (atlas capacity, ClearType, build cost, VRAM ledger), `33-`* (migration) and `35-`* (overview), plus `03-`*, `10-`*, `12-`*, `34-`* (interface map, version tracking, the zero-install build chain, how this mirror is produced) and `05-`*, `09-`*, `11-`*, `18-`* (the smoke and performance reports, the glyph path, windowed present and its frame budget) `13-`*, `14-`*, `15-`*, `16-`* (the debugging chain: DWARF, crash capture, all-thread dumps, LLDB) `20-`*, `21-`*, `22-`* (incremental present: static-frame skip, scissor dirty rectangles, the resize/minimise state machine and PNG export) `23-`*, `24-`*, `25-`* (the D11 frame fence with straight-alpha PNG export, HLSL hot reload, and the crash dump wired into the program body itself) and `19-`*, `17-`*, `04-`* (the zfly comparison and incremental-present roadmap, the real-window all-green run, and the swap-chain format measurements), plus `06-`*, `29-`*, `30-`*, `32-`* (community and performance intel, the upstream ecosystem and acceptance fixtures, text polarity and background colour, and the BloodHeroUI integration manual), and `36-`* — the consumer entry point for another repo that wants to build a desktop app on this backend, with an execution checklist for agents in Appendix A. Every note now has a full English translation except `07-`*, which is private-only and does not appear in this mirror; the per-file status is tracked in `docs/en/README.md`.

## Building

You need a Blood toolchain (v0.0.25 or newer) and a C compiler it can invoke. On Windows without MSVC or the Windows SDK, `tools/bloodclang-setup.ps1` installs a small `.exe` shim that forwards the toolchain's `clang.exe` calls to `zig cc`, which carries its own LLVM front end and mingw runtime.

**No MSVC build tools and no Windows SDK are installed on the machine that produced these numbers.** Every C compile goes through that shim to `zig cc`; the Blood toolchain itself is the official v0.0.25 binary, used as shipped. If you need one line for a thread: *built with `zig cc`; no MSVC, no Windows SDK.*

Two things bite on old CPUs:

- set `BLOOD_CPU=x86-64` — the default `-march=x86-64-v3` assumes AVX2 and dies with `0xc000001d` on pre-Haswell parts;
- build one target at a time. On a 2-thread machine a single `blood build` already occupies half the CPU; starting a second build or a probe next to it is how you get a hard freeze.

`tools/blood-lowcpu.ps1` wraps a build to stay inside that budget (pins to half the logical CPUs, drops priority to `BelowNormal`).

## Keeping this mirror honest

`tools/publish_public.py` produces this tree from the private repo:

- an **allowlist** decides what may leave (`src/`, `tools/`, `verify/` sources, `docs/**/*.md`, `docs/img/**/*.png`, `LICENSE`) — reference snapshots, build output and binaries are excluded by construction;
- local absolute paths, toolchain locations, SSH key paths, private addresses and the machine name are replaced by stable placeholders;
- the run **fails** (exit 3) if anything still looks like a local path, a private IP or a token, so a leak cannot be committed by accident.

The mirror is refreshed by running that script and committing the result. Content never flows the other way; changes belong in the private repo, and this one must not be edited in place.

## License

MIT — see `LICENSE`. Upstream Blood is MIT as well; files that originate there keep their original terms and are attributed in `THIRD-PARTY-NOTICES.md`, which pins the reference revision and the exact files involved.

---

[简体中文版](README.zh-CN.md)
