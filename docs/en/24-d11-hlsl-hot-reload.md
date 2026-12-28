# 24 · D11 adaptation: the three HLSL hot-reload interfaces (F3)

> Upstream `ref/ui_win.h:197-203` (master) added 3 hot-reload ABIs, and this backend **did not have these three symbols at all**
> — a Blood program calling `ui_gpu_reload_shaders_async` on the D11 target would simply fail to link.
> This document records how they were filled in, the differences from upstream's D3D12 implementation, the criterion numbers, and the two real traps hit on the way
> (a warning mistaken for an error, and a use-after-free race between destroy and the worker).

## 1. Contract (verbatim from upstream, semantics unchanged)

| Interface | Semantics |
| --- | --- |
| `void ui_gpu_set_shader_ready_cb(UiGpu*, void (*cb)(void*), void *ctx)` | register "this reload has a result" callback; it is invoked on the worker thread after the state lands |
| `bool ui_gpu_reload_shaders_async(UiGpu*, const uint8_t *hlsl_src, uint64_t len)` | copy the source onto the heap, start/wake the worker, set `BUSY` and return true; bad arguments / no device / shutting down return false |
| `uint64_t ui_gpu_shader_reload_status(UiGpu*, uint8_t *msg_out, uint64_t msg_cap)` | packed `gen_u32 | state<<32 | elapsed_ms_u16<<36 | msg_len_u12<<52`, state `0=IDLE 1=BUSY 2=OK 3=ERROR` |

`MAX_SHADER_SRC_BYTES = 8 MiB`, `D3DCOMPILE_OPTIMIZATION_LEVEL3`, `pInclude=NULL` (pure in-memory compile,
no filesystem access), `pSourceName="shaders.hlsl"`, FXC's `error X3501` (entry point missing) treated as
`MISSING` rather than an error, `gen` incremented **only when a result lands** (not on the `BUSY` pass) — all identical to upstream.

## 2. The one structural difference from upstream's D3D12 version

Upstream's candidates are **7 per-window PSOs** (`override_psos[]`), and a submission takes effect immediately.
This backend **has no PSO and no InputLayout** (`IASetInputLayout(c, NULL)`; the 5 VSs only consume
`SV_VertexID`/`SV_InstanceID`), so shaders hang on 11 slots of the **process-level** `UiWinShared`:

| Slot | Entry points (fixed order) |
| --- | --- |
| `vs_quad/vs_tri/vs_glyph/vs_stroke/vs_image` | `quad_vs tri_vs glyph_vs stroke_vs image_vs` |
| `ps_quad/ps_vibrancy/ps_tri/ps_glyph/ps_stroke/ps_image` | `quad_fs vibrancy_fs tri_fs glyph_fs stroke_fs image_fs` |

Therefore:

1. Candidates live in `UiGpu` (per window) and **the generation switch happens at the start of the next frame** on the UI thread
   (`shader_commit(g, g->shared)` inside `ui_gpu_render`, after the `ic_prefix` cull and before any draw binding).
   Reason: the D3D11 immediate context is shared with in-flight commands, so a worker swapping slots directly can collide with "the frame has an object
   bound that is about to be Released"; deferring to frame start means only the UI thread swaps, a clean boundary.
2. Only entry points **really defined in this source** are swapped; the remaining slots keep their baseline (a `NULL` candidate is skipped outright),
   so "minimal source defining only `quad_vs`/`quad_fs`" does not blank out tri/glyph/stroke/image.
3. Pairing rules mirror upstream's `k_ui_pso_specs`: `quad_fs|vibrancy_fs` requires `quad_vs`;
   `vs_quad` requires `quad_fs` or `vibrancy_fs`; `tri/glyph/stroke/image` must come as a vs+ps pair;
   no entry point at all → `no supported shader entry points found`.
4. **The compile target is `vs_5_0`/`ps_5_0`, not the 5.1 upstream writes**: this machine's `d3dcompiler_47.dll` can only compile SM5,
   and a D3D11 FL11_0 device does not accept 5.1 DXBC anyway (the SM5/SM6 entry in the `docs/README` glossary).

## 3. Criteria and measured numbers (`verify/p6_shader_reload.c`)

headless 320×240, 8 opaque quads, `UI_D3D11_SKIP_STATIC=0` (really draw every frame). One run:

| Criterion | Content | Measured |
| --- | --- | --- |
| C1 | reload `ref/shaders.hlsl` as-is (33,984 B) → `OK`, `gen` +1, non-empty msg, **whole screen `px_diff=0` after it takes effect** | `state=OK gen=1 ms=1420 msg="Shaders reloaded (1420 ms)" px_diff=0` |
| C2 | syntactically broken source → `ERROR`, non-empty msg, **picture unchanged (the old shaders keep being used)** | `state=ERROR msg="error X3000: unrecognized identifier 'this_is_not_hlsl'" px_diff=0` |
| C3 | define only `quad_vs`+`quad_fs` (full-screen solid red) → `OK`, **the whole screen turns red** | `center=BGRA(0,0,255,255) red_px=76800/76800` |
| C5 | callback accounting: three state landings = three callbacks | `cb_count=3` |
| C4 | `ui_gpu_destroy` right after `reload` is issued → neither crashes nor hangs | `destroy_ms=39.1` (bound 5000) |

5 consecutive runs: `5/5 RESULT PASS total_fail=0` (C4 is a race criterion; a single run does not count).

C1's 1420 ms is the real cost of recompiling all 11 entry points under `-O3 + SM5` (another run: 2280 ms;
swings widely on a 2-core machine). It happens on the worker thread; the UI thread only pays a few pointer swaps in `shader_commit`.

### 3.1 Re-run 2026-12-26 (after the shader table grew to 13 entry points, plus a new C6)

The ClearType sampling side added `glyph_ct_vs` / `glyph_ct_fs` to the table, so the hot-reload table went from 5 VS / 6 PS to 6 VS / 7 PS. That raises a question worth confirming with your own eyes: **feeding an old HLSL that lacks these two entry points into hot reload — would the whole batch be refused**.

Mechanism (`src/win/d3d11_win.c`): `compile_hlsl_entry` recognises FXC's `X3501` (entry point missing) separately as `UI_COMPILE_MISSING`; only a real syntax error counts as `UI_COMPILE_ERR`; a `MISSING` entry leaves an empty slot, is skipped when creating objects, and **keeps the baseline**. The pairing check only errors when "one of a pair is given alone" (upstream's strategy).

Measured (new criterion C6: delete both CT entry functions from `ref/shaders.hlsl` entirely and feed that, `removed=2`):

| Criterion | Measured |
| --- | --- |
| C1 rebuild from the same source | `state=OK gen=1 ms=2407 src_bytes=39988 px_diff=0` |
| C2 broken source | `state=ERROR msg="error X3000: unrecognized identifier 'this_is_not_hlsl'" px_diff=0` |
| C3 minimal override | `center=BGRA(0,0,255,255) red_px=76800/76800` |
| **C6 old HLSL missing the CT entry points** | `state=OK gen=4 ms=2024 removed=2 px_diff_vs_C1=0` — reload succeeds, every other entry point swaps to the new one, the picture returns to the original baseline |
| C5 callback accounting | `cb_count=4` (C1+C2+C3+C6) |
| C4 destroy while in flight | `destroy_ms=161.4` (bound 5000) |

Conclusion: **hot-reloading old HLSL does not hit a trap, and no policy needs relaxing**. The only boundary left is "write one CT entry point and not the other" — that case refuses the whole batch with `glyph_ct_fs requires matching glyph_ct_vs`, which is deliberate protection being kept.

At the same time C1's cost rose from 1,420 ms to 2,407 ms because the entry points went from 11 to 13 (two more full SM5 compiles); it is still all on the worker thread, with the UI thread paying only pointer swaps.

## 4. The two real traps hit

### 4.1 A warning treated as an error (reloading verbatim reported ERROR)

The first version of `compile_hlsl_entry` was written as "an err blob means failure", so reloading `shaders.hlsl` verbatim produced:

```
state=ERROR msg="shaders.hlsl(169,5): warning X4000: use of potentially uninitialized variable (shadow_rounded_box)"
```

FXC can return an err blob even on **success** (warning only). Upstream's criterion is
`if (SUCCEEDED(hr) && code) return OK;` — look at `hr` first, then at the blob. After adopting the same order,
warnings no longer block success and C1 turned PASS.

### 4.2 use-after-free between destroy and the worker (0xC0000005, intermittent)

Symptom: add one `printf` and it stops crashing; remove it and it crashes — a classic timing race.

Root cause: `ui_gpu_destroy` used to call `release_gpu_objects(g,true)` (which calls `shared_release`,
and when refcount hits 0 does `shared_destroy` + `free(s)`) **first**, and joined the worker **afterwards**. The first thing a woken worker does is
`s = g->shared; shared_retain(s);`; if the UI thread has already freed `UiWinShared` in between, it does
`AcquireSRWLockExclusive` on released memory → AV.

Fix: `shader_shutdown_join(g)` moved to the **very front** of `ui_gpu_destroy` (right after `if (!g) return;`),
stopping the worker before releasing any GPU object; plus a safety net in the worker
(`if (s && !s->device)` → land as ERROR without touching any D3D object).
After the fix, 5 consecutive runs were all green and `destroy_ms` fell from 557–681 ms to 39 ms (the worker is woken promptly by shutdown,
so it does not have to compile all 11 entry points).

## 5. Regression (all probes rebuilt from the same source)

| Probe | Result | Key numbers |
| --- | --- | --- |
| `p1_skip` (M1) | ALL PASS | skip path still green |
| `p2_dirty` (M2) | ALL PASS (including J2) | `partial=0.036 ms full=0.151 ms drop=76.2%` (threshold 70%) |
| `p3_state` (M3) | ALL PASS | PNG / whole-atlas re-upload / resize all green |
| `p5_fence` (F1+F2) | PASS | `total_fail=0`, external PNG decode `delta=(-1,-1,0,0)` / `(0,0,0,0)` |

Note that `p2_dirty`'s J2 is PASS this time, while `docs/23 §4` records FAIL: the two `full` readings are
0.077 ms and 0.151 ms respectively, and `partial` stays at 0.035–0.042 ms. **This 2-core machine's full-frame jitter is close to 2×**,
and the 70% threshold sits right in the jitter band — `docs/23 §4`'s conclusion (threshold decoupled from the baseline) is unchanged,
this run just happened to pass. To be truly stable the threshold must become "absolute bound relative to the baseline", which is out of scope this round.

> **Note added 2026-12-26**: J2's criterion has been rewritten as a "relative + absolute" double condition (`verify/p2_dirty.c`: `partial p50`
> must be both <= `full p50 × 0.60` and <= `0.060 ms`, plus both sides' `p90/p10` jitter ratio printed).
> The "threshold 70%" in the table above is the old reading before the change. After the revision, 4 rebuild-and-rerun rounds all PASS:
> `ratio 0.24–0.26`, `partial 0.036–0.039 ms`, `full 0.151–0.153 ms`, `drop 74.2–76.5%`.

## 6. Reproduction

```powershell
# build (the cache dirs must be given explicitly; the default cache is not writable under the SYSTEM account)
$env:ZIG_LOCAL_CACHE_DIR='<repo>\.zig-local'
$env:ZIG_GLOBAL_CACHE_DIR='<repo>\.zig-global'
zig cc -O2 -I <repo>\src -I <repo>\src\win `
  -o <repo>\build\p6_reload.exe `
  <repo>\verify\p6_shader_reload.c <repo>\verify\text_stub.c `
  <repo>\src\win\d3d11_win.c -ld3d11 -ldxgi

# run (C4 is a race criterion: run at least 5 times to look for 0xC0000005)
1..5 | ForEach-Object {
  $p = Start-Process <repo>\build\p6_reload.exe -NoNewWindow -Wait -PassThru `
       -RedirectStandardOutput "<repo>\build\p6_$_.txt" `
       -RedirectStandardError "<repo>\build\p6_err_$_.txt"
  "run $_ exit=$($p.ExitCode)"
}
```

## 7. Still missing (outside this document)

- `ui_gpu_debug_error_count` is always 0 (D3D11 has no InfoQueue, a design trade-off).
- `crash_dump_install_ex` is not wired into the Blood app itself.
- `smoke.exe`'s window-session timeout (`docs/20 §6`) is still unexplained, and it blocks windowed acceptance of a real program.
- Atlas 2048²→4096² not measured.
- `src/win/ui_win.h` only **gained these 3 declarations** from the 0.0.23 snapshot (the other new master shell interfaces
  such as `blood_win_set_window_opacity`, `ui_win_debug_error_count` etc. do not belong to the backend and were not brought over).
