# 29 - Upstream ecosystem intel and the BloodHeroUI acceptance fixture

Recorded 2026-12-27. This document is intel and an acceptance plan only; it contains no code changes.

## 0. Three conclusions

1. **Upstream has no D3D11**: `pkg/ui/win` has D3D12 only, and searching the whole repo's issues for `d3d11` hits 1 unrelated entry. D3D11 is a gap upstream, not "officially on the way".
2. **The compatibility standard is upstream 0.0.23 and nothing else**: the semantics of `encode.blood` / `slab.blood` / `view.blood` decide, and this repo (`blood-ui`) is the D3D11 implementation of that layer.
3. **BloodHeroUI is an acceptance fixture, not a compatibility target**: it is a consumer on top of the upstream ABI, and pushing its 74 widgets at us exposes whatever interfaces our backend lacks in one go.

## 1. The upstream D3D11 gap (evidence 2026-12-27)

Actual contents of `gh api repos/anomalyco/blood/contents/pkg/ui/win`:

```
build-dxil.sh  d3d12_win.c  dwrite_c.h  shaders.hlsl  shaders_dxil.inc
shell_win.c    smoke_shell_win.c  smoke_uia_win.c  smoke_win.c
text_win.c     ui_win.h  uia_win.c
```

- **There is no `d3d11_win.c`**; the only Windows GPU backend is `d3d12_win.c` (the DXIL route: `build-dxil.sh` + `shaders_dxil.inc`).
- `search/issues?q=repo:anomalyco/blood+d3d11` → `total_count = 1`, the single hit being `#4288` (PipeWire DMA-BUF / Windows Graphics Capture import, unrelated to D3D11).
- `search/issues?q=repo:anomalyco/blood+d3d12` → `total_count = 63`, with a dozen commits in a row between 2026-12-27 11:18–11:48Z: all the effort is on polishing D3D12.

Inference: for this machine (HD 7480D) to run Blood, the official path does not exist; this repo's D3D11 backend is the only path, and it has standalone value for others (the reason the public `blood-d3d11` repo exists).

## 2. Known upstream D3D12 pitfalls (only those relevant to this repo)

Among those 63, the ones below are the same class of problem our D11 backend must actively avoid; IDs are kept for later lookup:

| ID | Title in brief | What it teaches us |
|---|---|---|
| `#440` | On the first frame it **residency-loads** the upload buffer and the glyph atlas in full; patch attached | The same disease as the "16 MB laid down at once on the first frame" we discussed in myzig#30; its patch is worth reading when we do item 6 (chunked upload) |
| `#5176` | Building the PSO synchronously with the first window blocks ~0.4 s (6 driver compiles) | We already use "build all pipelines up front + degrade on failure"; do not regress to lazy per-frame building |
| `#5317` `#4125` | Image upload/release **waits on the GPU every time** | We use `UpdateSubresource` + dirty-row boxes; do not introduce synchronous waits |
| `#2078` | `d3d12_win.c` hard-caps at 256 images, TextMeasureCache at 1024/256 | Our external-image and measure-cache capacities must be configurable, not hard-coded |
| `#2752` | After the mouse crosses a widget the **idle window keeps burning a core** | We already have zero-repaint + dirty rectangles; idle must stop frames (re-test after changes) |
| `#2145` | Text edges are coarse at 1x DPI (17 greyscale levels + dark sRGB coverage being crushed) | Exactly what our ClearType 3×1 work solves; also the control case for our A/B data |
| `#4544` `#5253` | The clear colour of an opaque window is hard-coded dark, ignoring `Theme.Light` | We pass the base colour per surface; do not copy the hard-coding |
| `#4127` | Let an app show its own D3D12 texture, with an optional adapter | Corresponds to our missing "register an external `ID3D11Texture2D`" (see §5 blocker 1) |
| `#8427` | `Ctx` caps at 256 stroke / 128 tri and needs a CPU reference rasteriser | Our instance-buffer caps must match upstream semantics with an explicit error, never silent truncation |

## 3. What BloodHeroUI is (facts)

Repo: `https://github.com/Porabuild/BloodHeroUI`, Apache-2.0 + NOTICE, v0.1.4, 20 commits, 50 star / 5 fork, docs site `porabuild.com/bloodheroui`.

- **HeroUI v3 design system ported to Blood**: 74 typed widgets, 245 Lucide icons, 7 themes (light/dark × accent), macOS / Windows / Linux / web.
- **`toolchain: "0.0.23"` in `workspace.blood`** — exactly the same version as our `<toolchain>/b023`, which is the precondition for hooking it up.
  - **Corrected 2026-12-28**: that repo has been bumped to `toolchain: "0.0.25"` (HEAD `9ba142d`, the `v0.2.0` tag points at it too). **The last 0.0.23 commit is `23227ca`**, and hooking it to our compiler requires pinning that one, otherwise `check` fails outright. Details and the hook-up method are in `32`.
  - **Corrected 2026-12-28**: that repo has been bumped to `toolchain: "0.0.25"` (HEAD `9ba142d`, the `v0.2.0` tag points at it too). **The last 0.0.23 commit is `23227ca`**, and hooking it to our compiler requires pinning that one, otherwise `check` fails outright. Details and the hook-up method are in `32`.
- Package layout: `packages/core` (colour/Unicode/validation/date, no system permissions), `packages/theme` (tokens + sparse JSON/SVG), `packages/components` (emit `ui.View` directly), `packages/scene` (headless scene tests), `packages/headless` (`hero.capture`: window entry, offscreen PNG, animation traces), `adapters/terminal`, `gallery`, `benchmarks` (6 virtualised collection widgets), `checks` (a **text-free GPU check** of every icon at two backing scales).
- **It ships no renderer of its own**: in `package.blood` the `ui` / `ui.app` dependencies point at `.Blood` (shipped with the toolchain) and the GPU goes through the upstream backend. Windows = D3D12, Linux = Vulkan (wgpu-native 29), web = WebGPU (`ui.web`).
- Full agent support: `llms.txt` / `llms-full.txt` offline reference, `skills/blood-heroui` (`gh skill install Porabuild/BloodHeroUI blood-heroui --agent codex --scope user`), `AGENTS.md`, `CLAUDE.md`.

## 4. U1–U6: upstream 0.0.23 engine limits (**copy them in the backend, do not optimise**)

From its `docs/agents/components.md`, all with upstream `file:line`: these are "deliberate middle-layer behaviour", and changing them means disagreeing with upstream:

| ID | Behaviour | Upstream location |
|---|---|---|
| U1 | `cmds.focus` unconditionally sets `pointer_focus=false`, so a mouse click also produces a keyboard focus ring | `ui/routing/ephemera.blood:291-298`; call sites `ui/step.blood:551-569, 3583-3590` |
| U2 | For editable text fields `focus_is_visible` is always true: one click and the GPU focus ring appears | `ui/routing/projection.blood:924-932` |
| U3 | The focus ring is **hard-coded** at `FOCUS_OUTSET=3.5`, `border_w=1.5`, `theme.text@0.80` | `ui/gpu/encode.blood:487, 925-928` |
| U4 | Only a scalar `border_w: f32` (no per-edge), no `pressed_scale` / `text_decoration` | `ui/slab/slab.blood:372`, `404-415` |
| U5 | `directed_slot` mirrors RTL only when `text_align == .None` | `ui/view.blood:565-575` |
| U6 | In the light theme `ui.kit.switch` puts a black thumb on a red track (1.66:1) | `pkg/ui/kit/switch.blood:94-97` |

> **Corrected 2026-12-28**: the table above is U1–U6 from an earlier snapshot; `23227ca` (the last 0.0.23 commit)'s `docs/agents/components.md` already lists **U1–U8**, adding U7 (`ui.web` never draws triangles: `ui.web/js/render.js` does not bind `tri_vs`/`tri_fs`) and U8 (the spring settle tolerance is hard-coded to 0.01, so a thousand-unit displacement takes ~0.5 s to stop). In 0.0.25 the document title becomes "0.0.25 U1–U8". The U numbers do not decide whether something can present; they only decide "does it look official".

> **Corrected 2026-12-28**: the table above is U1–U6 from an earlier snapshot; `23227ca` (the last 0.0.23 commit)'s `docs/agents/components.md` already lists **U1–U8**, adding U7 (`ui.web` never draws triangles: `ui.web/js/render.js` does not bind `tri_vs`/`tri_fs`) and U8 (the spring settle tolerance is hard-coded to 0.01, so a thousand-unit displacement takes ~0.5 s to stop). In 0.0.25 the document title becomes "0.0.25 U1–U8". The U numbers do not decide whether something can present; they only decide "does it look official".

One more fact at the same layer: **node rotation is turned off** (`ui/slab/slab.blood:1290`, `rotation_supported = false`), which is why the component library rotates vectors itself with `hero_icon_rotated`.

The practical constraints on the backend: the focus ring's geometry and colour are decided by `encode.blood`, we do not invent our own; strokes are scalars only; mirroring rules apply only to a leaf's `Style.pad`.

## 5. Hook-up plan (swap the `ui` source, leave the component library alone)

In its `package.blood`, `ui` points at `.Blood`; point it at the `pkg/ui` tree this repo builds against (a copy of upstream `5c0f91d` with `c_sources` changed to `d3d11_win.c`), leaving every other dependency untouched:

- **Window/input/IME/accessibility stay in the upstream `shell_win.c` + `uia_win.c` layer**; we replace only the GPU layer (`d3d12_win.c → d3d11_win.c`), which is the cleanest hook-up.
- The wgpu-native 29 + Cargo/Rust + Clang 19 + AT-SPI + Wayland release builder in its repo **does not apply**; on Windows everything goes through `blood build`.

### Incremental verification (by ascending CPU cost)

| Step | Command | What it verifies | Cost |
|---|---|---|---|
| 1 | `blood pkg lock` → `blood check` → `blood lint` | pure interface/type surface: can its code compile against our `pkg/ui` | compiles, no GPU |
| 2 | `blood build gallery.main -o gallery.exe` → `--list-scenes` | scene enumeration (usually creates no device) | one compile |
| 3 | `--scene focused:button --theme dark --accent blood-red --snap button.png` | really creates a D3D11 device, really produces a picture; **this is the backend acceptance** | one compile + one render |

The first two steps render nothing and can be done at any time; the third follows repo discipline (`AGENTS.md §5`: only one build/probe at a time) as a separate round.

### Known blockers (by severity)

1. **External-texture registration gap**: this repo only has `ui_gpu_upload_external_pixels` / `ui_gpu_clear_external_texture` (pixel level), with **no entry to "register an external `ID3D11Texture2D`"**. Its gallery has `ui.web` embedding and image-type widgets, so this is very likely where it sticks (upstream `#4127`).
2. **A8 single-channel atlas**: the 245 icons go through vector slabs and theoretically never touch the atlas, but `checks`' two-scale validation may hit it if it uses the A8 mask.
3. **Number of blend-state variants**: the translucent overlays of buttons/cards rely on linear-light blend compensation (`hero.for_blend`), and whether our pipeline variants are enough only shows once it runs.
4. **Pure semantic differences** (the U1–U6 class): they do not affect whether it runs, only "does it look official".

## 6. Discipline boundaries

- **The compatibility target is always upstream 0.0.23**; when BloodHeroUI's requirements conflict with upstream, upstream wins and the difference is recorded as their problem.
- **Never add a specialised path in the backend to make some widget produce a picture** — that departs from upstream, breaks on the next upstream release, and makes attribution impossible later.
- **Do not modify its repo, do not file issues against it** (read-only reference); this repo depends on it without copying source, so the Apache-2.0 NOTICE obligation is not triggered.
- Only after it runs may our public story say "BloodHeroUI runs on blood-d3d11"; not before.

## 7. Intel sources

| Content | Source |
|---|---|
| Upstream `pkg/ui/win` file list, issue counts, commit activity | `gh api`, queried 2026-12-27 |
| U1–U6 and `slab.blood:1290` | `Porabuild/BloodHeroUI` `docs/agents/components.md` |
| 74 widgets / 245 icons / package layout / v0.1.4 / Apache-2.0 | that repo's README and `workspace.blood` |
| First-frame full residency, PSO blocking, 256-image cap etc. | upstream issues `#440` `#5176` `#2078` etc., see the §2 table |
