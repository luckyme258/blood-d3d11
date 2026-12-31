# 39 · Upstream version ledger and upgrade triggers (v0.0.21 → v0.0.28)

Date 2027-01-01. Nature: **version ledger plus upgrade criteria**, no code change in this repo. It answers two questions: which version upstream is on, and whether we follow it — and at what cost.

## 0. Conclusions

1. The latest upstream release is **`v0.0.28`** (2026-12-30T09:29:24Z); tag and release share the name. From `v0.0.21` (12-23) there are **8 releases in 8 days**, roughly daily. The default branch is **`dev`**; `main` is used for releases only.
2. `pkg/ui/win/ui_win.h` in `v0.0.28` and `v0.0.27` is **byte-identical** (25,517 B, 457 lines, SHA-256 `3CF00224…3986`; the probe prints `identical bytes: yes`). So **going from 0.0.27 to 0.0.28 costs nothing on the window side**.
3. Against **`v0.0.25`**, the version this repo actually measured, `v0.0.28` adds only **4 prototypes** (strict 81 → 85) and takes `ui_gpu_*` from **27 → 28** (only `ui_gpu_set_theme`), with **no deletions and no renames**.
4. Two of the four land on criteria we already have: `ui_gpu_set_theme` changes **how theme ties into the offscreen target** (it affects both the ClearType work in `27` and the light/dark double run in `32`), and `ui_text_query_cleartype_params` turns ClearType gamma, contrast and pixel geometry from "we guess from SPI" into "upstream tells us". **So the upgrade is not about filling in empty functions; it changes what two criteria must check** (§4).
5. But **an unchanged header does not mean unchanged behaviour**: `0.0.26` ships a batch of silent semantic changes (§5). The upgrade must therefore be two-staged: **first read the header diff to decide whether to touch anything, then run windowed regression to see whether the silent changes hit us.**

## 1. The ledger

| Version | Published (Z) | Gap from previous | tag = release |
| --- | --- | --- | --- |
| **v0.0.28** | 2026-12-30T09:29:24Z | 6 hours | yes |
| v0.0.27 | 2026-12-30T03:19:07Z | 1 d 8 h | yes |
| v0.0.26 | 2026-12-28T19:13:20Z | 1 d 12 h | yes |
| v0.0.25 | 2026-12-27T06:47:00Z | 11 hours | yes |
| v0.0.24 | 2026-12-26T19:17:25Z | 1 d 10 h | yes |
| v0.0.23 | 2026-12-25T08:48:55Z | 1 d 3 h | yes |
| v0.0.22 | 2026-12-24T05:33:25Z | 7 hours | yes |
| v0.0.21 | 2026-12-23T22:05:32Z | — | yes |

Repo side: `default_branch = dev`, last push **2026-12-31T19:07:34Z**, 31,871 stars. Commits keep landing on `dev` after `v0.0.28` (the newest batch read reaches PR **#13974**), so another release is queued; but `compare/v0.0.28...dev` returns HTML through this machine's network (§7 item 2), so **there is no file-level diff for the unreleased part**.

## 2. Window-ABI numbers, version by version

Method: `pkg/ui/win/ui_win.h`, probe `verify/p39_header_diff.py`; the fetch command is in that script's header. `strict` counts declarations that start a line (the only figure quoted externally), while `loose` also swallows CRT calls such as `memcpy` and `powf`, which is always exactly 2 more — the same counting ambiguity recorded in `37`.

| Version | Bytes | Lines | Prototypes (strict) | Prototypes (loose) | Distinct `ui_gpu_*` |
| --- | --- | --- | --- | --- | --- |
| v0.0.25 | 23,540 | 430 | 81 | 83 | 27 |
| v0.0.26 | 24,603 | 444 | 84 | 86 | 28 |
| v0.0.27 | 25,517 | 457 | 85 | 87 | 28 |
| v0.0.28 | 25,517 | 457 | 85 | 87 | 28 |

Diffs between adjacent versions:

| Range | Prototypes added | Removed | `ui_gpu_*` added | Same bytes |
| --- | --- | --- | --- | --- |
| 0.0.25 → 0.0.26 | `blood_win_hwnd_for_host`, `ui_gpu_set_theme`, `ui_win_title_to_wide` | none | `ui_gpu_set_theme` | no |
| 0.0.26 → 0.0.27 | `ui_text_query_cleartype_params` | none | none | no |
| 0.0.27 → 0.0.28 | none | none | none | **yes** |

## 3. The four prototypes: text, location, semantics

Signatures are verbatim from the upstream header (`v0.0.26` line numbers; the parenthesised number is the position in 0.0.27 and later):

```
L203 (L216)  void     ui_gpu_set_theme(UiGpu *g, bool light);
L300 (L313)  void    *blood_win_hwnd_for_host(uint64_t host);
L412 (L425)  void       ui_win_title_to_wide(const char *title_utf8, wchar_t dst[UI_WIN_TITLE_CAP], const wchar_t *fallback);
L170         bool       ui_text_query_cleartype_params(const UiText *t, void *hmonitor, UiClearTypeParams *out);
```

The structure returned by the last one (`v0.0.27` L161–168, comments copied verbatim):

```
typedef struct UiClearTypeParams {
    float gamma;                       // DirectWrite blend gamma (default 1.8)
    float enhanced_contrast;           // DirectWrite ClearType enhanced contrast (default 0.5)
    float grayscale_enhanced_contrast; // DirectWrite grayscale enhanced contrast (default 1.0)
    float cleartype_level;             // 0.0 (grayscale) .. 1.0 (full ClearType)
    bool  bgr;               // true when pixel geometry is DWRITE_PIXEL_GEOMETRY_BGR
    bool  flat;              // true when pixel geometry is DWRITE_PIXEL_GEOMETRY_FLAT
} UiClearTypeParams;
```

**None of this is guessed; it is read off the upstream D3D12 code paths:**

- `ui_gpu_set_theme` (`d3d12_win.c` v0.0.26 L2284 / v0.0.27 L2312) stores `g->theme_light` and `g->surf.theme_light` — and has three real consequences downstream:
  1. `fill_target_clear_rgba` (v0.0.27 L1235) derives the offscreen clear colour from the theme in linear space: light = `sRGB 236`, dark = `(22,22,24)`, DCOMP surfaces = `(0,0,0,0)`.
  2. `ensure_offscreen_target` (v0.0.27 L1260) computes `want_light = (not DCOMP) && theme_light`; a theme change **drops and recreates the offscreen target** (after `wait_gpu_idle`).
  3. The frame carries `theme_light` through to `last_frame.theme_light` (v0.0.27 L3827/L3834), so it takes effect per frame.
- `ui_text_query_cleartype_params` (`d3d12_win.c` v0.0.27 L3971): when ClearType is on, it queries once per `MonitorFromWindow` result and caches into `ct_params_cached`; `bgr` / `flat` come straight from `DWRITE_PIXEL_GEOMETRY_*` and `cleartype_level` is continuous 0..1. Upstream also does this: when `BLOOD_UI_CLEARTYPE=1` forces ClearType on and the query returns `cleartype_level <= 0`, it is bumped to 1.0 (v0.0.27 L3976–3978).

`blood_win_hwnd_for_host` and `ui_win_title_to_wide` are host wiring and title conversion; this backend is not responsible for them. They appear here only so the diff is complete.

## 4. What the two criteria must now check

### 4.1 `C-CT` (originally `27` §10, windowed 86.1% of text edge pixels with R≠B)

1. **The parameter source changed**: instead of reading SPI `FontSmoothingGamma` plus a fixed contrast, call `ui_text_query_cleartype_params` and use its `gamma` / `enhanced_contrast`. The 86.1% figure must therefore be **printed together with the returned struct**, otherwise a correct number still tells you nothing about which parameters produced it.
2. **A new `bgr` branch**: under BGR geometry the channel order flips, so "edge pixels have R≠B" no longer proves correctness on its own. The criterion becomes "edges are not grey, and the R/B order matches the `bgr` flag". This is where the old criterion **would misjudge**.
3. **`flat` must be honoured**: upstream treats `flat` as "ClearType unavailable" (the `!ct_p.flat` term at v0.0.27 L3980). A backend that still enables ClearType creates an "upstream off, backend on" split, so the criterion needs a third check: with `flat=1` the backend must not enter the 3×1 path.

### 4.2 `C-THEME` (originally the 422/422 light/dark run in `32` and the windowed work in `27`)

1. **Switching must go through the interface**: call `ui_gpu_set_theme(g, light)`; repainting colours in the app alone will not rebuild upstream's per-theme offscreen target variant.
2. **The first frame must not show the previous theme's background**: that is the only failure shape the offscreen target rebuild (§3 item 2) can expose, so the check reads the four corner pixels of the first frame after the switch against the new theme's true background.
3. **Use upstream's background values**: light `#ECECEC` (sRGB 236), dark `#161618` (22/22/24), DCOMP fully transparent — not our own white/black. One more re-check is needed: `11` recorded that `0x80070057` appears only on **UNORM** targets, while upstream uses `TYPELESS` + an `_SRGB` RTV; whether this machine can create that must be measured separately. The "sRGB formats rejected 0/32" result in `04` (A4) applies to the **swapchain** only and says nothing about offscreen targets.

## 5. An unchanged header does not mean unchanged behaviour

Silent changes in the `0.0.26` notes that matter to this repo — errors, notices and numbers that shift without telling you. Only the points are excerpted below; **they were not re-tested one by one on 0.0.28**, so treat them as an upgrade checklist:

1. `{ CONST }` inside struct or variant patterns (`match`, `is`, `let`, `catch`, `quote`) always binds a local now, never matches a constant or unit variant; matching requires `{ CONST: CONST }`. This affects every constant branch in `verify/*.blood`.
2. `wyhash` / `WyHash` digests change on non-zero input; `kv` SST v4 rejects v3 with `Error.Corrupt`.
3. On the VM side, `Vec.cap` / `BinaryHeap` follow `Vec`'s cap semantics.
4. `RawWalk`'s `next()` is renamed `next_raw()`.
5. Build cache identity moves: `CACHE_FORMAT 43`, `WIRE_VERSION 32`, `FORM_VERSION 5`, `hot_state_abi v13`, minimum pin `0.0.26`. **Old caches under `build/` are not interchangeable with the new compiler**, so an upgrade clears the cache rather than swapping binaries only.
6. `blood daemon` and the `BLOOD_DAEMON*` variables are removed; scripts still calling `daemon` break outright.

## 6. The two-stage upgrade

### Stage one — trigger (decide whether to touch anything)

```
# 1) fetch (Windows, gh logged in)
$env:GH_PAGER=''
$b64 = & gh api "repos/anomalyco/blood/contents/pkg/ui/win/ui_win.h?ref=v0.0.29" --jq '.content'
[IO.File]::WriteAllBytes("<work>\tmp\ui39\ui_v0.0.29.h", [Convert]::FromBase64String(($b64 -replace '\s','')))

# 2) counters and diffs
& python -X utf8 <repo>\verify\p39_header_diff.py <work>\tmp\ui39
```

Read it this way: **when `proto added` and `proto removed` are both empty, nothing on the window side needs work** — exactly the `0.0.27 → 0.0.28` case, where the probe prints `identical bytes: yes`. With additions, implement each one along the shapes in §3 and update the matching criterion in §4.

### Stage two — regression (decide whether the silent changes hit us)

Run all three together; skipping one can hide a §5-style change:

| Criterion | Probe | Pass condition |
| --- | --- | --- |
| Light/dark double run | `verify/p16_smoke_win.ps1` plus upstream `gallery` over 211 scenes × light/dark | 422/422 images, every `exit` 0, light/dark luminance ratio inside the established band (`32` §6.5) |
| Windowed ClearType | `verify/p10_ctwindow.c` (offscreen window, nothing on screen) | share of R≠B edge pixels with ClearType on, and 0.0% as the negative control with it off (`27` §10 / `33` §10.6) |
| Readback and PNG | `verify/p3_state.c` | PNG decodes back to **480,000** identical pixels (`22`) |

Two hard constraints: **no second concurrent build during regression** (`28`: one change costs `blood.exe` 7.7 s plus `zig cc` 8.1 s, and a 2-core box is saturated by running both); and **windowed criteria run offscreen** so no window is actually put on screen (`27` §13).

## 7. Not verified

1. `0.0.28` **was not built on this machine**; the repo is still pinned to `0.0.25` (`12` / `33`). The four prototypes in §3 are **unimplemented and untested**, and both criteria in §4 describe how they *should* be checked, not results already obtained.
2. There is **no file-level diff** for `dev` after `v0.0.28`: `compare/v0.0.28...dev` returns HTML through this machine's network (`github.com:443` being unreachable is a known limit), so only commit titles are known.
3. Window-side files other than `ui_win.h` (`text_win.c`, `d3d12_win.c`) were **not diffed version by version**; only four points in `d3d12_win.c` were read — `set_theme`, `ensure_offscreen_target`, `fill_target_clear_rgba` and the ClearType parameter query. The rest of their deltas is unknown.
4. The `0.0.26` silent changes (§5) are **excerpted from the release notes only**; no failure case was produced by running this repo's `verify/*.blood` against each item.

## 8. Sources

- `gh api repos/anomalyco/blood/releases?per_page=8`, `/tags?per_page=6`, `/repos/anomalyco/blood`, `/commits?sha=dev&since=2026-12-30T09:29:24Z` (read from this machine on 2027-01-01): the eight tags and timestamps, `default_branch=dev`, `pushed_at`, star count, commit titles on `dev`.
- `pkg/ui/win/ui_win.h` at `v0.0.25` / `v0.0.26` / `v0.0.27` / `v0.0.28`, fetched byte-exactly via `gh api .../contents?ref=`. The 0.0.27 and 0.0.28 files share one SHA-256.
- `pkg/ui/win/d3d12_win.c` at `v0.0.26` / `v0.0.27` (function and constant line numbers in §3).
- This repo: `03` (the 23 interfaces), `04` (A4 swapchain), `11` (A8 single back buffer and `0x80070057`), `22` (PNG 480,000 pixels), `27` (ClearType and §13 offscreen window), `28` (concurrent builds), `31` (VRAM ledger), `32` (light/dark double run), `33` (the 0.0.25 migration), `37` (the counting ambiguity).
