# 36 · External consumer guide (for humans and for agents)

This is the **consumer entry point**: if another repo wants to build a desktop application on this tree, it starts reading here. The note adds no new conclusions — it rearranges the criteria already recorded in `03` / `12` / `32` / `33` / `35` into one adoptable path, and keeps the trade-offs for humans separate from the checklist an agent must execute.

## 0. What this repo is, in one sentence

It is **not** a GUI framework and **not** an SDK you can `#include`. It is a **drop-in D3D11 render backend** for upstream Blood's `pkg/ui`. So "build a desktop app on this tree" really means:

- the UI is written in the **Blood language** against the public `pkg/ui` API; windowing, input, IME, accessibility and text layout all come from upstream `shell_win.c` / `text_win.c` / `uia_win.c`;
- only the **GPU layer** is replaced, by `d3d11_win.c` + `shaders_sm5.h` from this repo;
- the same `.blood` UI code then runs on machines with no D3D12 driver.

The converse does not hold: programming the C interface in `ui_win.h` directly means you own windowing, text and accessibility yourself. That path is untested here and not recommended (see §7).

## 1. Pick a route (one of three)

| Route | What you do | When it fits | Evidence |
| --- | --- | --- | --- |
| **R1 swap the source** (recommended) | Copy two files into your own Blood source tree at `pkg/ui/win/`, change two lines of `package.blood`'s windows section | You have your own Blood app and depend on upstream `pkg/ui` | **Fully verified**: `bench/ui` smoke + BloodHeroUI 211 scenes + 245 icons (`33` §10) |
| **R2 local members** | Move `pkg/ui` and the 14 packages of the `ui.*` family into the workspace as local members, declare `Dep { name: "ui", allow_ffi: true }` | You need to modify `ui.*` too, or want to avoid remote `.Blood` dependencies | **Verified**: this is how `hero/gallery` runs (`32` §4) |
| **R3 read-only reference** | Do not adopt the backend; use this repo as a reference implementation and an acceptance fixture (read `verify/` probes and the docs) | You are writing your own backend, or only want the criteria | — |

R1 and R2 differ only in how dependencies resolve; **the backend side is identical** (§2).

## 2. The integration surface: two files, two lines

### 2.1 Take, keep, never touch

| File | Action | Why |
| --- | --- | --- |
| `src/win/d3d11_win.c` (161,346 B) | **Take it**, over `pkg/ui/win/d3d11_win.c` | The whole implementation |
| `src/shaders_sm5.h` (604,194 B) | **Take it**, over `pkg/ui/win/shaders_sm5.h` | SM5 pre-compiled byte arrays; the local `d3dcompiler_47.dll` can only emit SM5 |
| `win/ui_win.h` | **Keep upstream's**, do not use this repo's copy | 0.0.25 already has 27 prototypes and the `BLOOD_WIN_TITLEBAR_*` macros; the old header lacks 13 macros, 15 prototypes and the `is_overlay` field, and overwriting it breaks `shell_win.c` (`33` §3.3) |
| `ui/ui_host_abi.h` | **Keep upstream's** | Ours belongs to the old line; upstream's is the real increment (`33` §3.4) |
| `win/ui_clips.h`, `win/text_win.c`, `win/shell_win.c`, `win/uia_win.c`, `linux/wayland_stubs.c` | **Reuse verbatim, not one character changed** | They are independent of the graphics API; changing them forks the tree (`03` §7) |
| `src/win/ui_win.h`, `src/ui_host_abi_gen.h`, `src/ui_clips.h` | In-repo consistency maintenance only, never shipped | See the row above |
| `src/win/crash_auto.c` | Optional crash-site injector, not part of `c_sources` | Linked in via `BLOOD_CC_EXTRA_OBJ` (`25`) |

### 2.2 Two anchors in `package.blood`

```blood
// before
c_sources: ["linux/wayland_stubs.c", "win/d3d12_win.c", "win/text_win.c", "win/shell_win.c", "win/uia_win.c"]
libs: ["d3d12", "dxgi", "dwrite", "dcomp", "dwmapi", "imm32", "ole32", "oleaut32", "dxguid", "user32", "gdi32"]

// after
c_sources: ["linux/wayland_stubs.c", "win/d3d11_win.c", "win/text_win.c", "win/shell_win.c", "win/uia_win.c"]
libs: ["d3d11", "dxgi", "dwrite", "dcomp", "dwmapi", "imm32", "ole32", "oleaut32", "dxguid", "user32", "gdi32"]
```

Leaving `d3d12_win.c` in the directory uncompiled is fine. **`dcomp` / `dwmapi` must stay** — `shell_win.c` calls `DCompositionCreateDevice` / `DwmSetWindowAttribute` directly, so dropping them is not a diet, it breaks the link.

## 3. Version ledger (agree on versions before reading code)

| Object | Fact | Consequence |
| --- | --- | --- |
| Interface surface | 0.0.23 has **23** `ui_gpu_*`, 0.0.25 has **27** (0 removed, 0 changed, +4: `refresh_cleartype` plus the three hot-reload entries) | Both are implemented here, `missing = 0` (`33` §3.4) |
| The 0.0.23 line | Its `ui_win.h` has no `BLOOD_WIN_TITLEBAR_NO_F11` | The ClearType dual atlas is `#if`-ed out and the A8 single atlas is used (`33` §4) |
| The 0.0.25 line | The macro exists, so ClearType compiles in; but `--snap` is headless and runtime defaults to off | To see ClearType, set `BLOOD_UI_CLEARTYPE=1` or go windowed |
| Text layer | 0.0.25 replaced `text_win.c` with a DirectWrite layer | **Byte-identical hashes are no longer a regression line across versions**; use size, pixel-difference distribution and zero structural difference (`33` §10.3) |
| Component library | BloodHeroUI on the 0.0.23 line pins `23227ca`; on 0.0.25 it **must** be `9ba142d` | The wrong tree stops at `ui.motion.SWIFT is not bound` (`32` §1.1, `33` §5) |

When pinning a version for your own repo, ask one question: **which line is your `pkg/ui` on?** The backend follows it, and criteria are never mixed across lines.

## 4. Build environment (three hard constraints)

1. **Toolchain**: Blood v0.0.23, or v0.0.25 and newer, matching the line this `src/win/d3d11_win.c` was written for.
2. **No MSVC or Windows SDK needed**: `tools/bloodclang-setup.ps1` installs a few-hundred-KB `.exe` shim that forwards the toolchain's `clang.exe` calls to `zig cc`; it handles nine argument-translation traps, and `build` / `run` / `test`(native) / `lint` all pass (`12` §4, §5).
   ```powershell
   .\tools\bloodclang-setup.ps1      # sets BLOOD_CC / BLOOD_CPU, current shell only
   ```
3. **Old CPUs and 2-core boxes** (this machine is an A4-5300 dual core):
   - `BLOOD_CPU=x86-64` is **mandatory**. The default tier is `-march=x86-64-v3` (= AVX2), and pre-Haswell dies with `0xc000001d` on the first run;
   - builds **must** be serial. One `blood build` already takes half the machine; a second build or probe on top freezes it;
   - route builds through `tools/blood-lowcpu.ps1`, which caps them at 50% of total CPU (`28`).
4. **`BLOOD_DB` must live outside the checkout.** Inside it fails with `cache directory ... is inside checkout` before `check` even starts (`32` §4.4).

## 5. Verification ladder (five steps, one criterion each)

Ordered by CPU cost, **one rung at a time**. Package arguments are `package.entry`, not paths.

| Step | Command | Pass criterion | Observed |
| --- | --- | --- | --- |
| 1 | `blood check bench/ui` | `ok: check` (exit 0) | 0.0.25 line, 18:14 → 18:17 |
| 2 | `blood build bench.ui.main -o ui-bench.exe` | `ok: built` | 2,450,944 B |
| 3 | `blood check hero/gallery` | `ok: check` | 233 s |
| 4 | `blood build gallery.main -o gallery.exe` → `.\gallery.exe --list-scenes` | prints **211** lines | 5,286,400 B |
| 5 | `--scene <name> --theme light\|dark --snap x.png` over the whole set | non-empty image, right size, exit 0 | 422/422, 298 ms each |

To check "the animation advances / the frame does not jitter", use `--trace FILE --trace-pixels`: `focused:tabs` over 60 frames should yield exactly 1 distinct `rgba_digest`, whereas `focused:spinner --motion full` over 40 frames should yield 40 (`32` §6.5).

**Windowed present is the sixth rung and the only one that must cross sessions.** An agent lives in session 0, where every swapchain returns `0x887A0022` regardless of format. Verify windowed behaviour by starting the process in session 1 through `verify/session1_run_cmd.c`; an off-screen window is enough, nothing has to be shown on the desktop (`33` §10.6).

## 6. Failure attribution (match the error text)

| Error / symptom | Real cause | Fix |
| --- | --- | --- |
| `ui.motion.SWIFT is not bound` | Join root is the master snapshot | Go back to the 0.0.23 release tree, or move the whole tree to the 0.0.25 line plus `9ba142d` |
| 21 × `undefined symbol: blood_ui_*` at link time | `allow_ffi: true` was deleted from the manifest | Add `Dep { name: "ui", allow_ffi: true }` back; it is a **link switch**, not a permission decoration |
| `'allow_callbacks' wants callbacks approved only on ...` | A local member kept `allow_callbacks` | Delete the whole clause |
| `package.lock: external dependency ... needs blood pkg lock` | The subtree's `package.lock` was not removed | Delete `package.lock` and the nested `workspace.blood` |
| `cache directory ... is inside checkout` | `BLOOD_DB` points inside the tree | Move it outside the checkout |
| The binary dies with `0xc000001d` | `BLOOD_CPU=x86-64` was not set | Set it and rebuild |
| Swapchain creation returns `0x887A0001` | An sRGB swapchain format or `SCALING_NONE` was used | Switch to `*_UNORM` + `SCALING_STRETCH` + `FLIP_DISCARD` (`04`, `03` §8 trap A) |
| Creating an sRGB RTV view returns `0x80070057` | The view sits on a `*_UNORM` resource | Make the resource `B8G8R8A8_TYPELESS`; only the view is `_SRGB` |
| Every swapchain returns `0x887A0022` | You are in session 0 | Cross to session 1 to verify |
| `undefined symbol: WaitOnAddress` / `WakeByAddressAll` | zig's kernel32 table does not have them | Add `synch_shim.obj` in the shim (`12` §4, item 7) |
| `blood check` exits 2 with no compiler error | A wrong path (package does not exist) | Pass the package name, not a file path; compare against the negative case `check hero/gallery/nosuch.blood` → exit 2 |

## 7. Known limits (do not count on these)

- **No way to register an external `ID3D11Texture2D`**: only pixel-level `ui_gpu_upload_external_pixels` / `ui_gpu_clear_external_texture` exist. Embedded pages and external decoder textures are blocked on upstream `#4127`; **no special-case path is added in the backend** (`29` §6, `32` §7).
- **Startup-to-first-frame instrumentation does not exist yet**: every windowed number here is a steady-state frame, so do not read them as startup latency (`35` §7).
- **Split-upload is deliberately not done**: a 2048² atlas costs 16 MB and 31 ms median on the first frame, which lands before the window appears — startup latency, not a dropped frame. It only becomes worth doing at 4096 (`31`, `27` §12).
- **Do not casually raise the atlas to 4096**: 4096² totals about 80 MB (R8 32 MB plus RGBA 64 MB), unaffordable on 768 MB UMA; and the atlas and the glyph table must be widened together (`26` §8, `31`).
- **ClearType cannot be enabled on the 0.0.23 tree**: there `UI_HAVE_CLEARTYPE_ABI=0`. To see it you must be on the new ABI line, and criteria from the two lines are never mixed (`33` §9).
- **Cross-version byte comparison is invalid**: after upstream moved to DirectWrite, text edges necessarily differ; the criteria are size, pixel-difference distribution and zero structural difference (`33` §10.3).
- **Two graphics-side ledgers must exist up front**: a flip chain needs a per-buffer cumulative-dirty ledger, or partial redraw ghosts after scrolling; glyph uploads must be batched per shelf (300 `UpdateSubresource` calls become 7, at +50% bytes) (`03` §8 traps B/C).
- **Blending is premultiplied**: `ONE / INV_SRC_ALPHA`, with `SrcBlend = ZERO` for the vibrancy group; switching to `SRC_ALPHA` produces wrong colours. The glyph sampler `s0` must be `POINT`, and `t7` must hold a dummy texture.
- **Non-zero `StartInstanceLocation` in `DrawInstanced` requires FL 11_0**: dropping to 10_1 invalidates the instance-offset scheme (`03` §5).

## 8. Three red lines

1. **Do not modify the four upstream files that must be reused verbatim** (`ui_clips.h` / `text_win.c` / `shell_win.c` / `uia_win.c`). If you must, first prove it is a backend defect rather than upstream semantics.
2. **Do not overwrite the upstream headers** (`ui_win.h` / `ui_host_abi.h`). Add missing declarations in your own repo instead of swapping an old header over a new one.
3. **Do not add a special-case path in the backend to rescue one scene.** A capability gap is recorded as "unverified" in the docs until upstream supplies the API (`29` §6).

## 9. Following updates of this repo

Only two files ever change, so the upgrade procedure is fixed: **swap the two files → rerun the §5 ladder → record the new numbers.** Criteria are never borrowed across versions; when you claim "zero visual regression", state the line (0.0.23 / 0.0.25), the mode (headless / windowed) and whether ClearType was on (`33` §9).

---

## Appendix A · Execution checklist for an agent

> Humans may skip this section; its audience is an executing agent. Every step has an **acceptance output**. If you cannot produce it, do not move on, and do not treat "it looked like nothing failed" as a pass.

**A0 Preconditions**

1. Confirm the platform is Windows and that this session can reach drive letters such as `<local-path> otherwise switch environment, do not try it on Linux.
2. Confirm three things: `BLOOD_CC` points at the shim (or a real clang), `BLOOD_CPU=x86-64`, and `BLOOD_DB` is outside the checkout.
3. Confirm no second build or probe is running: on a 2-core box this is a hard constraint.

**A1 Place the files**

1. Copy `src/win/d3d11_win.c` → `<tree>/pkg/ui/win/d3d11_win.c` and `src/shaders_sm5.h` → `<tree>/pkg/ui/win/shaders_sm5.h`.
2. Change only the `c_sources` and `libs` lines of `<tree>/pkg/ui/package.blood` (verbatim in §2.2).
3. **Do not** overwrite `<tree>/pkg/ui/win/ui_win.h` or `<tree>/pkg/ui/ui_host_abi.h`.
4. Acceptance: `git -C <tree> status --porcelain` lists exactly three entries (two added or modified files plus one manifest).

**A2 Manifest layer**

1. For R2: delete the subtree's `workspace.blood` and `package.lock`; delete every `allow_callbacks`; keep `allow_ffi: true`.
2. Acceptance: `blood check <your package>` no longer reports the `package.lock` / `allow_callbacks` classes of error within one second (both are manifest-layer errors and need no compilation).

**A3 Ladder**

Run §5 rung by rung and record for each: command, exit code, key output (size / line count / image count). For rung 5, spot-check at least 8 of the images for size and colour count; "a file exists" is not a pass.

**A4 Attribution**

On failure, consult the table in §6 and **match the error before changing anything**. If nothing matches, stop and gather evidence (error text, command, environment variables) instead of guessing with three consecutive edits.

**A5 Reporting**

Report four lines only: which route, how far up the ladder, the key number per rung, and where it stopped with the error text. Do not paste whole logs, and do not offer conclusions such as "it should work now".

**Forbidden**

- two concurrent builds or probes;
- any windowed judgement made in session 0;
- using a 0.0.23 SHA256 as the gate for a 0.0.25 image;
- modifying the four upstream files that must be reused verbatim;
- adding a special-case branch in the backend for a single scene;
- compiling without authorisation (when the user says "code only", run static checks only).

---

## Appendix B · Reading routes for humans

| Time you have | Read |
| --- | --- |
| 5 minutes | §0–§2 here, plus `35` (project overview) |
| 30 minutes | Add §3–§5, then `03` (the 23 interfaces, their mapping, and the three traps that always explode) |
| Ready to integrate | Add §6–§8, then `33` (the 0.0.25 landing commands) or `32` (how to rewrite the component library's manifests) |
| Verifying numbers | Follow the criteria table in `zh-CN/README.md` §2; every note carries the command and output it was measured with |
| Changing the backend | `03` (mapping) → `23` / `24` (fence and hot reload on D11) → `27` / `30` (text and ClearType) → `31` (VRAM ledger) |
| Publishing | `34` (allow-list, scrubbing table, residue gate) |
