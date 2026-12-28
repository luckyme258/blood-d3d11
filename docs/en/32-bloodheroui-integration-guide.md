# 32 - BloodHeroUI integration manual (point its `ui` at our D3D11 tree)

In one sentence: **the integration is a "source swap", not a "code change"** — upstream `pkg/ui/package.blood`'s windows section differs in only two lines (`win/d3d12_win.c` → `win/d3d11_win.c`, and `d3d12` → `d3d11` in `libs`), while window/input/IME/UIA still go through upstream `shell_win.c` / `uia_win.c`, so pointing BloodHeroUI's `ui` dependency at our tree makes its 211 scenes run on the D3D11 backend.

Status: **steps 1–3 have actually been run and passed; all 211 scenes were swept once without a crash and all produced images; upstream's own `checks` 245 icons show zero empty cells at both scales**, and step 4's frame-data reading plus the light/dark full sweep are done; what remains is the "human visual read", which is the user looking at the images. Measured: `blood check hero/gallery` → `ok: check`; `blood build gallery.main -o gallery-app.exe` → success; `--list-scenes` → **211** entries; 8 scenes all render correctly, and **the four images' SHA256 are byte-identical before and after switching to the new backend**.

---

## 1. Version ledger (settle versions first, then look at steps)

| Object | Version / commit | Note |
| --- | --- | --- |
| Our compiler | Blood **0.0.23** (`<toolchain>/b023\bin\blood.exe`) | keys `BLOOD_CC` / `BLOOD_CPU=x86-64`, see `12` |
| **join root (the tree actually used)** | **`build\blood-0.0.23`**: the 0.0.23 release source tree (no `.git`) | windows section already D3D11; `pkg/{svg,color,image,motion,ui}` all present |
| Our backend source | `src\win\d3d11_win.c` (with the ClearType dual atlas, 161346 B) | already copied into that tree (the old 145446 B version is backed up in `build\backup_old_023\`) |
| BloodHeroUI HEAD | `9ba142d` (2026-12-28), toolchain **0.0.25** | **do not use HEAD** |
| BloodHeroUI `v0.2.0` tag | = `9ba142d` (same commit) | and don't use it directly either |
| **last 0.0.23 commit** | **`23227ca`** (2026-12-28, `v0.2.0: native Charts family (#13)`) | **pin this one when integrating 0.0.23** |

### 1.1 Second-order drift: the same 0.0.23 compiler, but `ui` has two APIs

This is the **most expensive** finding from this round's actual run, and it comes before "which commit to use":

| Tree | What is in `pkg/ui/motion/` | `ui.motion.SWIFT` |
| --- | --- | --- |
| `build\blood-0.0.23` (0.0.23 **release** source) | `motion.blood` `spring.blood` `tokens.blood` `track.blood` `book` `morph` `size` `style` | **present** (`tokens.blood:3 namespace ui.motion`) |
| `build\anomalyco-blood-5c0f91d` (master snapshot) | only `track.blood` left (`namespace ui.motion`); `book/morph/size/style` have moved to `namespace ui.engine` | **absent** |

The consequence: running `blood check hero/gallery` on the master snapshot stops at
`ui.motion.SWIFT is not bound (hero/gallery/demos/dates.blood:88:45)` and `ui.motion.SNAP.enter is not bound (hero/gallery/demos/icons.blood:65:154)` — because upstream moved motion out of `ui` in that 12-26 change, while BloodHeroUI was written against the 0.0.23 release `ui`.

**Conclusion: BloodHeroUI's join root must be the 0.0.23 release source tree, not the master snapshot we use for daily development.** Our D3D11 backend moves back to the 0.0.23 tree accordingly; `#if defined(BLOOD_WIN_TITLEBAR_NO_F11)` decides whether the ClearType set is compiled (see `src\win\d3d11_win.c:400`), and that tree's `ui_win.h` lacks this macro, so it automatically takes the old A8 single-atlas path.

Evidence commands (clone into `build\bloodhero-reading`, inside gitignore):

```powershell
git show 23227ca:workspace.blood        # toolchain: "0.0.23"
git show 9ba142d:workspace.blood        # toolchain: "0.0.25" (both HEAD and v0.2.0)
git rev-list -n1 v0.2.0                 # → 9ba142d
Select-String -Path build\blood-0.0.23\pkg\ui\motion\*.blood -Pattern '^namespace '
```

Also correcting an old entry in `29 §4`: that U1–U6 list came from an earlier snapshot; **`23227ca`'s `docs/agents/components.md` already lists U1–U8** (U7 = `ui.web` never draws a triangle, `ui.web/js/render.js` has no `tri` binding; U8 = the spring landing tolerance is hard-coded to 0.01, needing 0.5 s to stop on thousand-level displacement). The 0.0.25 version retitles it "0.0.25 U1–U8". The U numbering itself does not affect whether we can run, only how much we "look like the official build".

## 2. Only one place needs changing: swap the backend source

The upstream original (`https://raw.githubusercontent.com/anomalyco/blood/5c0f91d/pkg/ui/package.blood`, actually fetched):

```blood
windows: Link {
    c_sources: ["linux/wayland_stubs.c", "win/d3d12_win.c", "win/text_win.c", "win/shell_win.c", "win/uia_win.c"]
    libs: ["d3d12", "dxgi", "dwrite", "dcomp", "dwmapi", "imm32", "ole32", "oleaut32", "dxguid", "user32", "gdi32"]
}
```

Ours (`build\blood-0.0.23\pkg\ui\package.blood:50`, measured as these two lines):

```blood
c_sources: ["linux/wayland_stubs.c", "win/d3d11_win.c", "win/text_win.c", "win/shell_win.c", "win/uia_win.c"]
libs: ["d3d11", "dxgi", "dwrite", "dcomp", "dwmapi", "imm32", "ole32", "oleaut32", "dxguid", "user32", "gdi32"]
```

Two lines differ; everything else (`text_win.c` DirectWrite, `shell_win.c` Win32/DComp/IME, `uia_win.c` accessibility) is completely identical — that is the literal meaning of "swap only the GPU layer", and the reason no BloodHeroUI `.blood` code needs touching.

## 3. Swapping `ui` means moving the whole `ui.*` family (the easiest step to trip on)

`ui` is not a single package in this tree but 14 `package.blood` files:

| Subpackage | Path (relative to `pkg/ui`) | Used by gallery |
| --- | --- | --- |
| `ui` | `package.blood` | ✅ |
| `ui.tokens` | `tokens/package.blood` | ✅ |
| `ui.doc` | `doc/package.blood` | ✅ (components) |
| `ui.app` | `app/package.blood` | ✅ |
| `ui.web` | `web/package.blood` | ✅ |
| `ui.authority` / `ui.handoff` / `ui.render_plan` | same-named directories | indirect (`ui`'s deps) |
| `ui.desktop` / `ui.inbox` / `ui.inbox.darwin` / `ui.terminal` / `ui.android` / `ui.examples` | same-named directories | ❌ not needed |

The `ui`-related dependencies in BloodHeroUI's manifests (`23227ca` as written):

- `gallery/package.blood`: `ui`, `ui.tokens`, `ui.app`, `ui.web`, `color`, `image` (all `.Blood`)
- `packages/components/package.blood`: `ui`, `ui.doc`, `ui.tokens`, `motion`, `svg`, `color`
- `packages/headless/package.blood`: `ui`, `image`
- `packages/scene/package.blood`: `ui`

**So "just change the one `ui` line to local" immediately leaves `ui.tokens`/`ui.app`/`ui.web` missing** — you must either turn them into local members one by one, or keep them all as `.Blood` and swap only `ui` (not recommended: then `ui.tokens` comes from the 0.0.23 tag and `ui` from our tree, and the type surface easily mismatches). This manual takes the former: **anything taken from the `ui` family goes through local members**.

## 4. Integration A (recommended, steps 1–3 actually run)

### 4.1 Lay out the skeleton (scratch, not committed)

```powershell
$root = '<repo>\build\blood-0.0.23'   # 0.0.23 release tree, inside gitignore
# 1) copy of BloodHeroUI source pinned to 23227ca (read-only reference)
git -C <repo>\build\bloodhero-reading checkout 23227ca
# 2) copy over as hero\ (minus .git), then add the workspace members
robocopy <repo>\build\anomalyco-blood-5c0f91d\hero "$root\hero" /E /NFL /NDL /NJH /NJS
Remove-Item "$root\hero\workspace.blood" -Force
Remove-Item "$root\hero\package.lock" -Force
```

Key points (all learned by actually tripping over them):

- **delete** `hero/workspace.blood` (a nested workspace is meaningless, its grants are already merged into the root).
- **delete** `hero/package.lock` — otherwise you get `package.lock: external dependency needs blood pkg lock`.
- Don't wire `hero/examples/*` or `hero/adapters/terminal` as members yet — one fewer member is one less compile surface; add them when you really need to run the examples.

### 4.2 Edit workspace.blood (members + grants)

```blood
Workspace {
    members: ["std", "compiler", "pkg/**", "docs", "apps/*", "bench/compress",
              "bench/everyday/etl", "bench/everyday/todobackend", "bench/everyday/webhook-hub",
              "bench/ui", "bench/wasm/resolver-probe",
              "hero/packages/*", "hero/gallery", "hero/checks", "hero/benchmarks"]
}
```

0.0.23 release tree's root `workspace.blood` **has only `members`, no `grants` section** (measured), so you simply append the four hero members as-is.

### 4.3 Edit the manifests: drop `source: .Blood`, delete `allow_callbacks`, **`allow_ffi` must stay**

The rules:

1. The `ui` family and the `color`/`image`/`motion`/`svg` already in this tree all drop `source: .Blood` and become workspace member references;
2. `allow_callbacks: [...]` **is deleted wholesale**;
3. **`allow_ffi: true` must be kept** — it is the switch that pulls `ui`'s native C sources into the link.

| File | Shape after the change |
| --- | --- |
| `hero/gallery/package.blood` | `Dep { name: "ui", allow_ffi: true }`; `ui.tokens` / `ui.app` / `ui.web` / `color` / `image` keep only `Dep { name: ... }` |
| `hero/packages/components/package.blood` | `Dep { name: "ui", allow_ffi: true }`, the rest as above, `allow_callbacks` removed entirely |
| `hero/packages/headless/package.blood`, `hero/packages/scene/package.blood`, `hero/checks/package.blood`, `hero/benchmarks/package.blood` | `Dep { name: "ui", allow_ffi: true }` |
| `hero/packages/core/package.blood`, `hero/packages/theme/package.blood` | their `Dep { name: "color", source: .Blood }` must drop `source` too, or you get a lock error |

> **Two corrections (both measured this round, overturning the previous edition of this manual)**
> 1. `allow_ffi` / `allow_callbacks` are **not** "both to be kept". The original `allow_callbacks` must be deleted: keeping it on a local member reports
>    `packages/components/package.blood: 7:9: 'allow_callbacks' wants callbacks approved only on an external (.Blood or .Git) dependency that is also granted allow_ffi: true`.
> 2. But deleting `allow_ffi: true` as well **compiles and then blows up at link**: `blood build gallery.main` reports
>    `native link failed` + **21 `undefined symbol: blood_ui_*`** (`blood_ui_measure_text` / `blood_ui_present_frame` / `blood_ui_ime_commit` / `blood_ui_open` / `blood_ui_close` / `blood_ui_set_theme` …), and the DB contains **not a single `d3d11`/`text_win` C object** — meaning `ui`'s native sources were never compiled in at all. Adding `Dep { name: "ui", allow_ffi: true }` back gets `ok: built` immediately.
>    Criterion: **check whether the link error has `blood_ui_*` undefined symbols**; if so, `allow_ffi` was lost, it is not a backend code problem.

### 4.4 Criterion (this step builds no GPU work)

```powershell
$env:BLOOD_CC='<clang-shim>'; $env:BLOOD_CPU='x86-64'
$env:BLOOD_DB='<work>\.blooddb-hero023'   # MUST be outside the checkout!
Set-Location <repo>\build\blood-0.0.23
& '<toolchain>/b023\bin\blood.exe' check hero/gallery
```

- Putting `BLOOD_DB` inside the checkout reports `cache directory "...\.blood-db" is inside checkout "..."; choose a directory outside the checkout` and check does not even start.
- Pass: `ok: check` (exit 0). **Measured twice** (once original, once re-run after adding `allow_ffi` to every member manifest); on 2 cores a cold DB build takes ~4–5 min, an incremental one ~10–12 s.
- Negative control (proving it really parsed hero's files rather than no-opping): `check hero/gallery/demos/dates.blood` → `ok: check`, exit 0; `check hero/gallery/nosuch.blood` → exit 2.
- Failure points in priority order: ① motion unbound → wrong join root (back to §1.1, it must be the 0.0.23 release tree); ② missing `ui.*` members (§3's table not fully moved); ③ `allow_callbacks` not deleted; ④ `allow_ffi` deleted → `blood_ui_*` undefined at link time; ⑤ `package.lock` not deleted; ⑥ caps/grants not merged (`hero.capture` needs `.Fs/.Process`).

## 5. Integration B (`.Path` pointing at an external tree) — doable, but the member table has to follow

`blood guide packages` (0.0.23, measured output) as written:

> `.Path { path: "../shared" }` names a workspace folder relative to this package

That is, `.Path` can only point at **a folder inside the workspace**, not at an arbitrary path on another drive. So integration B in substance is: copy `hero` into our tree (or copy `pkg/ui` into `hero-src`), then write relative paths with `.Path`. Both routes cover the same members; A is less work.

## 6. Verification ladder (CPU cost ascending, one rung at a time)

`blood build`'s entry syntax is **`package.entry`** (`gallery/package.blood` contains `entry: "gallery.main"`), not path-style: `blood build hero/gallery/main` reports `expected exactly one build entry`.

| Step | Command | Pass criterion | Status / numbers |
| --- | --- | --- | --- |
| 1 | `blood check hero/gallery` | `ok: check` (exit 0) | **passed** (twice; logs `<work>\hero023_check.txt`, `check3.txt`) |
| 2 | `blood build gallery.main -o gallery-app.exe` → `.\gallery-app.exe --list-scenes` | prints **211** scene names | **passed**: `ok: built`, exe 5,224,448 B; `--list-scenes` **211 lines** (prefix distribution: 26 shell scene names + `tile` 82 + `state` 20 + `focused` 83) |
| 3 | `--scene tile:button --theme light --scale 2 --snap button.png` etc. | images non-blank, colours sane | **passed**: all 8 scenes rendered (see §6.1) |
| 4 | `--scene focused:tabs --fps 120 --frames 360 --trace tabs.json` etc. batch scenes | no garbage anywhere on the page, `--trace` has frame data | **passed**: `focused:tabs` 60 frames with a single digest = 1 (no jitter), `focused:spinner --motion full` 40 frames 40 digests (animation running), all 211 scenes render in both light and dark, details in §6.5 |

### 6.1 Step 3 measured numbers (new backend 161346 B, CT off)

| Scene | Image | Size | Sampled colours | Share of dark pixels | Reading |
| --- | --- | --- | --- | --- | --- |
| `tile:button` (light, scale 2) | 6395 B | 1248×722 | 68 | — | background `245,245,245`, primary `#0485F7` across ~2550 sample points → a real button |
| `overview` (light, 1200×800) | 79491 B | — | — | — | byte-identical to the old backend |
| `overview` (dark, 1200×800) | 86256 B | — | — | — | same as above |
| `focused:tabs` | 9068 B | — | — | — | same as above |
| `tile:linechart` (light) | 6602 B | 624×361 | 36 | 0.08% | the line chart has content |
| `forms` (light) | 71515 B | 1200×800 | 346 | 0.67% | the form has text ink |
| `modal-open` (dark) | 77703 B | 1200×800 | 463 | 96.38% | dark theme filled in correctly |
| `colors` (light) | 100910 B | 1200×800 | 6051 | 2.09% | the swatch grid |

### 6.2 Old vs new backend (the hardest criterion this round)

Same join tree, same command sequence, swapping only `pkg\ui\win\{d3d11_win.c,shaders_sm5.h}` (old 145446 B → new 161346 B):

```
button.png   old D0B7B3BCD6A54B15  new D0B7B3BCD6A54B15  same=True
ov_light.png old 08263B4CB6CAF334  new 08263B4CB6CAF334  same=True
ov_dark.png  old 8A5BB9C786F9227F  new 8A5BB9C786F9227F  same=True
tabs.png     old 8A044A5498298842  new 8A044A5498298842  same=True
```

SHA256 fully equal ⇒ **under the old 0.0.23 ABI, the new backend's behaviour on the A8 single-atlas path is completely identical to the old backend's, zero visual regression**. The ClearType dual-atlas set is covered separately by criteria P13/P17/P18/P19/P20 on the new-ABI tree (`docs/27`, `docs/31`).

> **Guard against misreading**: in that exit line ui d3d11: fence N arms, M pending probes the M is 
ence_pending_hits (src\win\d3d11_win.c:582/3584), whose meaning is the **poll counter** of "ui_gpu_pending_fence was asked once and answered once with 'still in flight'", not the number of unreclaimed query objects. Headless mode never presents, so the probe legitimately never retires; M going from 5955 to 14120 between old and new backends (both 360 frames) only means the poll count changed, and **you cannot judge a leak or regression from it**. The real criteria are the rendered images' SHA256 and the P-series criteria.

### 6.3 Full sweep: all 211 scenes run once (new backend, CT off)

Each of `--list-scenes`'s 211 names is run once with `--snap`, 20 s timeout per image, output to `build\sweep211\`:

```powershell
$scenes = Get-Content scenes.txt                     # output of --list-scenes
foreach($s in $scenes){
  $p = "build\sweep211\" + ($s -replace '[:/\\]','_') + '.png'
  Start-Process .\gallery-app2.exe -ArgumentList @('--scene',$s,'--theme','light','--snap',$p) -Wait
}
```

Results (`<work>\sweep211.csv` + decoding every image to verify):

| Criterion | Number |
| --- | --- |
| Scenes / images | 211 / **211** (none missing, none 0-byte, no timeouts) |
| Size distribution | 624×361 ×102 (82 tiles + 20 states), 726×420 ×83 (focused), 1200×800 ×26 (shell) |
| Decode failures | 0 |
| Sampled colours < 3 | 3 images (`tile:skeleton` grey placeholder, `tile:closebutton` a single cross, `tile:spinner` one arc) — thin strokes sampled at 13 px really are near-uniform, **not blank** |
| Size range | 1438 B (`tile:skeleton`) ～ 100910 B (`colors`) |

This sweep only establishes "does not crash, renders, sizes right"; it **does not judge** visual correctness (garbage or misplacement has to be looked at, or taken from step 4's `--trace` frame data).

### 6.4 Upstream's own acceptance fixture `checks` also passes (245 icons fully covered)

`hero/checks/main.blood` is BloodHeroUI's own icon-coverage check: 35×7=245 `hero.theme.IconName` laid out over a 1120×224 canvas through `hero.capture.command`, with `--scale 1|2` two levels.

```powershell
blood build checks.main -o hero-checks.exe        # ok: built（2,933,248 B）
.\hero-checks.exe --list-scenes                   # icons
.\hero-checks.exe --scene icons --theme light --scale 1 --snap icons_s1.png
.\hero-checks.exe --scene icons --theme light --scale 2 --snap icons_s2.png
```

Criterion (scan all 245 32×32 / 64×64 cells, count pixels deviating from pure white as ink):

| Level | Canvas | Empty cells | Ink per cell (pixels) |
| --- | --- | --- | --- |
| scale 1 | 1120×224 | **0 / 245** | mean 149.8, min 32, max 272 |
| scale 2 | 2240×448 (2×2 sampling) | **0 / 245** | mean 144.8, min 32, max 256 |

**All 245 icons land on our D3D11 backend at both scales, not one empty cell** — the most direct evidence that the "swap the source, change no code" route holds.

### 6.5 Step 4: frame-data reading + full light/dark sweep (numeric criteria)

`--trace FILE --trace-pixels` gives each frame an `rgba_digest` (64 hex), exactly what you need to see "animation running / image not jittering":

| Scene | Frames | Unique digests | Reading |
| --- | --- | --- | --- |
| `focused:tabs` (static state, `--motion` default) | 60 | **1** | the image is completely stable, no flicker, no per-frame drift |
| `focused:spinner` (`--motion full`) | 40 | **40** | the animation clock really runs, every frame produces new pixels; `wants_frame` true 40/40 |

Single-frame CPU (`cpu_ns`, headless with no present): `tabs` 8.8–19.4 µs, `spinner` 27.1–75.6 µs — that order of magnitude says frame scheduling itself is not the bottleneck.

**Full sweep in both themes**: all 211 scenes run once in light and once in dark, all render.

| Check | light | dark |
| --- | --- | --- |
| Images | 211/211 | 211/211 |
| 0-byte / decode failures | 0 / 0 | 0 / 0 |
| Pure black blocks (>5%)| 0 | — |
| Magenta clear colour | 0 | — |
| Near-uniform images (primary colour >99.9%) | 0 | 1 (`tile:progresscircle`, a small control on a dark card, normal at 9 px sampling) |
| Large pure-white areas (>20%, would expose the theme not taking effect under dark) | — | 0 |

The theme really takes effect (mean luminance, 12 px sampling): `overview` 247 → 25, `forms` 248.6 → 26.5, `colors` 239.3 → 31.5, `modal-open` 181.3 → 19.2, `buttons` 247.8 → 26.6 (**light/dark luminance ratio 7.6–9.9**).

> Visual correctness (any local misplacement, odd weight, fuzzy corners) **can only be judged by a human looking at the images**. So the 211 images are tiled into contact sheets in 12 columns: `<work>\contact_tiles.png` (82), `contact_focused.png` (83), `contact_states.png` (20), `contact_tiles_dark.png` (82, dark).

**Human read conclusion (2026-12-28)**: the user looked through both the light and dark sets image by image and concluded "all quite good" — no local misplacement, no abnormal weight, no fuzzy corners. **With that, all four rungs of the §6 ladder pass**, and each rung has its own independent criterion (check / scene count / images / frame data + human eyes); none of them was patched up by inference.

**Per-image explanation page (for the phone)**: the 211 scenes × light/dark are exported as a static page, each image with a paragraph on "what control this is, which details to look at", with four-group filtering, light/dark switching, and search by name/description, the copy centralised in `lanzone_meta.json` (211 entries, no fallback to a generic description). Serve it with the `lan-jumpbox` skill (`serve -Dir <page dir> -Port 8899` + `up -Route dnat`), then open `http://<jumpbox wlan IP>:8899/` from the WiFi side; **when the PC is on the USB-tethered subnet, `<pc-ip>` is not routable from the WiFi side**, so don't send the phone the PC's IP.

## 7. Known blockers (by severity)

1. **Second-order drift** (confirmed): BloodHeroUI@23227ca depends on the 0.0.23 **release** `ui` (the `ui.motion.*` set), not the master snapshot. Wrong tree → `ui.motion.SWIFT is not bound`. See §1.1.
2. **`allow_ffi` is the link switch** (confirmed): delete it → compiles, then 21 undefined `blood_ui_*` at link. See §4.3 correction 2.
3. **External texture registration gap** (upstream `#4127`): this repo has only `ui_gpu_upload_external_pixels` / `ui_gpu_clear_external_texture` (pixel level), and **no entry point to "register an external `ID3D11Texture2D`"**. Gallery's `ui.web` embedded pages and image-type controls most likely stall here. There are only two ways to get these working: follow up after upstream adds the API, or mark the scene unsupported — **no special-cased path added in the backend** (`29 §6`).
4. **CT cannot be turned on in this tree**: 0.0.23's `ui_win.h` has no `BLOOD_WIN_TITLEBAR_NO_F11`, so the ClearType branch is `#if`'d out; to see CT effects you must work on the new-ABI master snapshot (`27`/`31`), and must not mix judgments between the two sides.
5. **A8 single-channel atlas**: the 245 icons go through vector slabs and theoretically don't consume the atlas; if `checks`' two-scale verification goes through a mask atlas it needs a separate look.
6. **Number of mixed-state variants**: translucent button/card overlays rely on linear-light compensation (`hero.for_blend`); only a real run tells you whether the variants suffice.
7. **U1–U8 semantic differences**: do not affect whether it can go on screen, only how much it "looks like the official build". U7 (web draws no triangles) and U8 (spring tolerance) are documented in `23227ca`.

## 8. Discipline and current state

- The compatibility target is always **upstream 0.0.23**; when BloodHeroUI's requirements conflict with upstream, upstream wins.
- Do not modify its repo, do not file issues against its repo (read-only reference); the Apache-2.0 NOTICE obligation is not triggered because we "depend on it without copying its source".
- Current state: **steps 1–4 all pass** (check twice, `--list-scenes` 211, 8 images old/new backend SHA256 fully equal, 211×2 full sweep rendered, 245 icons zero empty cells, frame data not jittering / animation running, human read "all quite good"). Local compiles are run only after the user authorises them, and only one build/probe at a time (`28`).
- This gallery's role is **an integration acceptance fixture, not a compatibility target**: it proves "any Blood UI code written against `pkg/ui`'s public ABI (including third-party component libraries) can run on our backend", not "pixel-identical to upstream".
- Re-run tips: `check` ~10–12 s (incremental); a full `build gallery.main` ~90–210 s; each image < 2 s. All artefacts live in `build\blood-0.0.23\` and `<work>\` (outside gitignore-relevant trees, not committed).
## 9. Version tracking (checked 2026-12-28): upstream v0.0.25 vs v0.0.23 ABI delta

Upstream now: latest stable **v0.0.25** (2026-12-27 06:47Z), and `dev` was still being pushed at 2026-12-28 09:31Z. We pin **v0.0.23**, and the range `v0.0.23...v0.0.25` = **1055 commits** (compare returns only 250 commits / 300 files, already truncated).

**Conclusion: the adaptation layer needs no change; the delta is a pure superset plus pure comment/macro additions.**

| Header | v0.0.23 | v0.0.25 | Delta |
| --- | --- | --- | --- |
| `ui/ui_host_abi_gen.h` (59 `blood_ui_*`) | SHA256 `6B7EFB146394` | same | **zero change** |
| `ui/ui_clips.h` | SHA256 `F8CC053F783A` | same | **zero change** |
| `ui/win/ui_win.h` prototypes | 23 | 27 | **0 removed, 0 modified, +4** |
| `ui/ui_host_abi.h` | 247 lines | 261 lines | all additive (macros/comments), structs untouched |

The 4 new entry points:

```
void     ui_gpu_refresh_cleartype(void);                    // re-read SPI_GETFONTSMOOTHING* and env overrides, callable on WM_SETTINGCHANGE
bool     ui_gpu_reload_shaders_async(UiGpu*, const uint8_t*, uint64_t);
void     ui_gpu_set_shader_ready_cb(UiGpu*, void (*cb)(void*), void *ctx);
uint64_t ui_gpu_shader_reload_status(UiGpu*, uint8_t*, uint64_t);
```

The last three are **character-for-character identical** to `docs/24`'s F3 hot-reload trio (`reload_shaders_async` / `set_shader_ready_cb` / `shader_reload_status`, including the `state<<32 | elapsed_ms<<36 | msg_len<<52` status packing) — i.e. upstream has formally adopted our interface into the ABI. `refresh_cleartype` is already implemented in our `d3d11_win.c` (2 references), but `src/win/ui_win.h` **lacks the declaration** (26/27).

`ui_host_abi.h` gains three things: `UI_A11Y_ROLE_RADIO_BUTTON 12` / `UI_A11Y_ROLE_IMAGE 13`; pointer key bits `UI_BUTTON_LEFT/RIGHT/MIDDLE` + `UI_BUTTON_SHIFT 16` + `UI_BUTTON_MASK 0x00030000` (`HostEvent.mods` bits 16..17, distinguished from `UI_MOD_*` bits 0..4 and `UI_WHEEL_PHASE_MASK` bits 16..18 by `kind`); and `EV_RESIZE`'s payload semantics written explicitly as **1/16 pt** (`width = a/16.0`). All three are consumed at the shell layer; the backend does not touch them.

**Does it still integrate**: checking symbol by symbol against upstream 0.0.25's `win/shell_win.c` (254039 B), it references **23 `ui_gpu_*`**, our backend defines **27** (4 extra for device-removed/recover debugging), `missing = 0`. The `ui_gpu_render` and `ui_gpu_text` signatures are unchanged character for character.

**Whether to migrate** (both confirmed):

1. Upstream `pkg/ui/win/` still has **only `d3d12_win.c`** (plus new `dwrite_c.h` / `shaders.hlsl` / `shaders_dxil.inc`), no D3D11 — so we stay on the "swap the source" route: in `package.blood`'s `windows` section replace `win/d3d12_win.c` with `win/d3d11_win.c`, and drop `d3d12` / `dcomp` from `libs`.
2. `ui_gpu_read_pixels`'s comment was expanded in 0.0.25 to "**sRGB-encoded linear-premultiplied**" (the old version only said tight BGRA8), which matches our `save_png` un-premultiply fix (PNG wants straight alpha); no code change needed.

Migration cost (based on the measured 0.0.23 run): source swap + `package.blood` edits + one missing declaration ≈ within an hour; re-running the §6 four-rung ladder ≈ half an hour (211×2 images ~2 min); the CT criteria C1–C6 must wait for an idle CPU slot. **The gain**: we can consume BloodHeroUI `v0.2.0` (`9ba142d`, 2026-12-28 03:13Z, requires toolchain 0.0.25, includes the native Charts family), and shed 0.0.23's motion second-order drift.
