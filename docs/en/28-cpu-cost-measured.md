# 28 — Compile-time CPU cost measured (2-core machine)

Status: method + three scenarios measured (2026-12-26). Conclusion first: **the daily edit loop costs almost entirely `blood.exe` — 7.7 s of CPU even with zero changes**; `zig cc` only shows up when a C source really compiles. That is what produced the hard rule in §5: never run two builds in parallel on this machine.

## 1. Why measure this

The user observed "blood pegs the CPU above 90 % while compiling, looks heavier than zig". Task Manager only shows whole-machine numbers, and this machine has 2 cores, so the question had to be split per process.

## 2. Method

- Sampling: record `TotalProcessorTime` deltas **keyed by PID**, every 200 ms; process-name filter `blood|clang|zig|lld|cc1`.
- Script: `verify/cpu_probe.ps1` (`$PSScriptRoot` locates the repo; paths are portable).
- Build tree: `build/anomalyco-blood-5c0f91d` (upstream dev `5c0f91d`, with this repo's backend dropped in and `package.blood` edited).
- Command: `blood build bench/ui` (`<toolchain>/b023\bin\blood.exe`, 0.0.23), environment `BLOOD_CC=clang shim`, `BLOOD_CPU=x86-64`, zig caches pointed inside the repo.
- Machine: 2-core A4-5300 / HD 7480D (UMA 768 MB) / about 7.2 GB usable RAM.

> Measurement pitfall: **do not aggregate by process name**. Multiple processes with the same name (blood spawns zig/clang children) overwrite each other's previous baseline, and an early version read `83.4 s / 449 %`, which is physically impossible on 2 cores. Only PID-keyed numbers are self-consistent.

## 3. Three scenarios measured

`%1core` = relative to one core; `%machine` = relative to the whole machine (2 cores).

| Scenario | Wall clock | blood.exe | zig | clang |
| --- | --- | --- | --- | --- |
| **A** zero changes (all cache hits) | 11.0 s | **7.7 s** (70 % / 35 %) | 0.3 s (3 %) | 0.0 s |
| **B** edit this repo's 136 KB `d3d11_win.c` (content changed) | 20.7 s | 7.7 s (37 % / 18 %) | **8.1 s** (39 % / 20 %) | 0.0 s |
| **C** edit one `pkg/ui/*.blood` (add a comment line) | 15.4 s | **9.6 s** (63 % / 31 %) | 2.8 s (18 % / 9 %) | 0.0 s |

Further observations:

- **Touching without changing content** (mtime changes, content does not) → identical to A (11.0 s / zig 0.3 s). It decides dirtiness by **content hash**; mtime does not trigger a rebuild.
- `blood.exe` showed transient peaks above 100 % of one core, so there are parallel-check bursts; but the main flow is single-threaded and does not scale linearly on 2 cores.
- `clang` is 0 s throughout: `BLOOD_CC` is a shim that forwards to `zig cc`, so C-side and link costs are all billed to `zig`.

## 4. Attribution

1. **Different division of labour.** Blood does ingest → syntax → resolve → check → own → IR → **LLVM IR emission** itself; `clang` (shim → `zig cc`) only does IR → `.o` and linking. With a cache hit the latter step is skipped entirely, so the daily loop is almost all `blood.exe` time. In a pure zig project, zig is front end + back end + linker at once, which is why "zig looks heavier".
2. **"Above 90 %" is a whole-machine number.** On a 2-core machine one process saturating one core = 50 % of the machine; add compile children and system processes and you reach 90 %+.
3. **A constant 7.7 s.** Even with zero changes, `blood build` costs 7.7 s of CPU (load store + decide "nothing changed" + decide not to emit). This is the most expensive fixed cost in this repo, and only upstream can change it (`blood check` / `--dev` / store optimisation).
4. **C-side cost scales linearly with file size.** A 136 KB rebuild costs 8.1 s, 39 % of the wall clock — slightly more than the Blood side — so do not touch `d3d11_win.c` for no reason.
5. **Parallelism is deliberate upstream**: upstream `AGENTS.md` states `BLOOD_JOBS` is RAM-aware with no artificial cap; on 2 cores and 7 GB it does not pile up threads.

## 5. Hard rule: never run two builds in parallel

The data supports it directly: scenario B's `blood 7.7 + zig 8.1 = 15.8 s of CPU` sits inside a `20.7 s` wall clock, already consuming 76 % of the machine; a second concurrent build must fight for cores, both wall clocks double, and it has already caused a machine freeze and reboot (the 2026-12-23 incident).

Therefore (now written into `AGENTS.md §5`): only **one** `blood build` / `blood check` may run at a time; during a build, do not start a second build, a `zig cc`, a criteria probe or a video playback in parallel; wait for the previous process to exit before starting the next one, and do not judge by "it seems smooth now".

## 6. Known limitations

- Only one target (`bench/ui`) was measured, one run per scenario; `blood check` / `blood test` costs are unmeasured.
- `--dev` builds and the cold-start path (empty store) were not measured; scenario A is a warm cache.
- 200 ms sampling granularity, so peaks are trends, not exact values.
- The number of `zig` children varies with the C file count; this repo has a single C backend, so a multi-C-file project will split these ratios differently.
