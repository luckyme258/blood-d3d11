# docs/en — English translations

English translations of the engineering notes in `docs/zh-CN/`.

## 1. Language policy

`docs/zh-CN/` is the **single source of truth**: measured numbers, criteria and conclusions are only ever updated there. English files here are translations. **If the two disagree, the Chinese one wins** — a stale translation is a defect of the translation, not of the source.

So: change technical content in `zh-CN/` first, then bring the matching `en/` file up to date. Pure wording edits may touch one side only, but say so in the commit message.

## 2. File pairing

The numeric prefix is the cross-language primary key: document `33` is `33-*` in both languages. Chinese files keep the Chinese title (easier to search locally); English files use an ASCII kebab-case slug (stable URLs, no encoding games on any platform).

| ID | 中文（权威） | English | Status |
| --- | --- | --- | --- |
| — | `zh-CN/README.md` | `en/README.md` (this file) | index only |
| 00 | `00-核心需求.md` | `00-core-requirements.md` | **translated** |
| 01 | `01-验证报告.md` | `01-verification-report.md` | **translated** |
| 02 | `02-验证报告-headless.md` | `02-verification-report-headless.md` | **translated** |
| 03 | `03-后端接口清单.md` | `03-backend-interface-list.md` | **translated** |
| 04 | `04-验证报告-swapchain.md` | `04-verification-report-swapchain.md` | **translated** |
| 05 | `05-验证报告-后端冒烟与性能.md` | `05-verification-report-backend-smoke-and-performance.md` | **translated** |
| 06 | `06-社区与性能情报.md` | `06-community-and-performance-intel.md` | **translated** |
| 07 | — | — | slot free: the original is private-only, 07 is kept for a later public chapter |
| 08 | `08-验证报告-判据矩阵.md` | `08-verification-report-criteria-matrix.md` | **translated** |
| 09 | `09-验证报告-文字整形.md` | `09-verification-report-text-shaping.md` | **translated** |
| 10 | `10-版本追踪与编译链.md` | `10-version-tracking-and-build-chain.md` | **translated** |
| 11 | `11-验证报告-窗口态上屏.md` | `11-verification-report-window-present.md` | **translated** |
| 12 | `12-零安装编译链.md` | `12-zero-install-build-chain.md` | **translated** |
| 13 | `13-DWARF调试与VM边界.md` | `13-dwarf-debugging-and-vm-boundary.md` | **translated** |
| 14 | `14-崩溃现场采集与符号化.md` | `14-crash-site-capture-and-symbolication.md` | **translated** |
| 15 | `15-全线程现场与minidump.md` | `15-all-thread-dump-and-minidump.md` | **translated** |
| 16 | `16-LLDB交互式调试.md` | `16-lldb-interactive-debugging.md` | **translated** |
| 17 | `17-真实窗口全绿上屏.md` | `17-real-window-all-green-present.md` | **translated** |
| 18 | `18-验证报告-窗口态性能.md` | `18-verification-report-window-performance.md` | **translated** |
| 19 | `19-与zfly对比与增量上屏路线.md` | `19-zfly-comparison-and-incremental-present.md` | **translated** |
| 20 | `20-M1静态帧跳过.md` | `20-m1-static-frame-skip.md` | **translated** |
| 21 | `21-M2脏矩形局部重绘.md` | `21-m2-dirty-rect-partial-redraw.md` | **translated** |
| 22 | `22-M3状态机与PNG导出.md` | `22-m3-state-machine-and-png-export.md` | **translated** |
| 23 | `23-D11适配-fence与PNG直通alpha.md` | `23-d11-fence-and-png-straight-alpha.md` | **translated** |
| 24 | `24-D11适配-HLSL热重载.md` | `24-d11-hlsl-hot-reload.md` | **translated** |
| 25 | `25-崩溃转储接进程序本体.md` | `25-crash-dump-into-app-body.md` | **translated** |
| 26 | `26-图集容量实测.md` | `26-atlas-capacity-measured.md` | **translated** |
| 27 | `27-ClearType双图集适配.md` | `27-cleartype-dual-atlas.md` | **translated** |
| 28 | `28-CPU开销实测.md` | `28-cpu-cost-measured.md` | **translated** |
| 29 | `29-上游生态与验收夹具.md` | `29-upstream-ecosystem-and-acceptance-fixtures.md` | **translated** |
| 30 | `30-文字极性与底色参数化.md` | `30-text-polarity-and-background-params.md` | **translated** |
| 31 | `31-显存账与图集口径.md` | `31-vram-ledger-and-atlas-accounting.md` | **translated** |
| 32 | `32-BloodHeroUI实接手册.md` | `32-bloodheroui-integration-guide.md` | **translated** |
| 33 | `33-0.0.25迁移实录.md` | `33-v0.0.25-migration-record.md` | **translated** |
| 34 | `34-公开镜像发布与脱敏.md` | `34-public-mirror-publish-and-scrubbing.md` | **translated** |
| 35 | `35-项目总说明.md` | `35-project-overview.md` | **translated** |
| 36 | `36-外部仓接入与阅读指南.md` | `36-external-consumer-guide.md` | **translated** |
| 37 | — | — | slot free: the original is private-only, 37 is kept for a later public chapter |
| 38 | `38-第三方D3D11后端对照-aikhe-blood.md` | `38-third-party-d3d11-backend-comparison.md` | **translated** |
| 39 | `39-上游版本口径与升级触发器.md` | `39-upstream-version-ledger-and-upgrade-triggers.md` | **translated** |

Status values: `translated` (kept in sync), `pending` (not translated yet), `partial` (translated but missing the newest sections), `private-only` (deliberately never translated and never shipped: the Chinese original is internal communication and stays in the private repo; see `34` §7).

## 3. Where to start

Read `35-project-overview.md` — it states what the backend is, why it exists, what has been verified, and how to build it. Then `zh-CN/README.md` for the one-page status, or the newer of `27` / `33` if you care about ClearType and the v0.0.25 migration.

Three of them form one evidence chain and are best read as a set: `26` (how many glyphs fit in the atlas), `27` (the ClearType dual-atlas port), `31` (how much VRAM that actually costs) — the capacity, pixel and memory numbers are used to justify each other. `28` is separate: it explains why a build on a 2-core box must never be run in parallel with anything else.

The reader's entry point is a different set: `00` (what the project is for and how it is judged), `01` (A1: the shaders compile to SM 5.0), `02` (A2/A3: headless end-to-end plus 5.2 ms per frame at 1366×768), `08` (A6: the five-path criteria matrix 5/5, including the two criteria that were initially wrong and the sRGB conclusion). Read those four before any of the measurement notes above.

A fourth set is for people who want to port or rebuild the thing rather than read about it: `03` (the 23 `ui_gpu_*` → D3D11 mapping, the three traps that are known to blow up, and the corrected A3 conclusion), `10` (which upstream version this targets and what the ABI did not change), `12` (how the build chain runs with no LLVM and no Windows SDK installed), and `34` (how this public mirror is generated and scrubbed). They are mechanics, not measurements — read them when you are about to build, port or publish.

The performance evidence reads as one thread too: `05` (headless end-to-end 7.90 ms/frame and the five D3D11 traps), `18` (the same scene windowed, vsync-locked at 60.5 fps, GPU 8.3 ms of a 16.67 ms budget), `09` (the glyph path, 8/8 with self-consistent numbers) and `11` (windowed present, 7/7, including the single-back-buffer finding). Read `11` and `18` together: §5 of `11` was later voided by §5 of `18`.

The debugging chain is a fifth set and reads in order: `13` (DWARF is really produced, and the VM engine is only a test validator), `14` (crash JSON plus offline symbolisation: 208 KB + 229 KB, no PDB), `15` (a minidump gives every thread, shallow stacks and why a full unwind cannot run offline), `16` (LLDB 150 MB as the consumer of that DWARF: breakpoints, stepping, variables, full unwind). `14` and `15` deploy anywhere; `16` is a dev-box tool.

The incremental-present line is the sixth set and also reads in order: `20` (whole static frames skipped: 8.6 µs per skip, zero submits, and the trap that zig's `memcmp` is a scalar byte loop), `21` (scissor dirty rectangles: 77.0% less render for a 0.08%-of-screen change, 369/370 windowed frames partial with a byte-identical final readback), `22` (the `need_full` state machine for resize/minimise/occlusion plus a pure-CPU PNG encoder that decodes back to 480,000 identical pixels). `19` is the roadmap these three close out (the zfly comparison, the three missing pieces and the M1→M3 plan, now translated); `23` (frame-boundary fence plus straight-alpha PNG export), `24` (HLSL hot reload over the three interfaces) and `25` (the crash dump wired into the program body itself) continue the line and are already translated. The text pipeline closes with `30` (text polarity and background colour: bit layout, P13/P17/P18/P19) and `31`; `06` (community and performance intel) and `29` (upstream ecosystem and acceptance fixtures) are the background for why the port is judged against upstream at all, and `32` is the manual for pointing BloodHeroUI's `ui` at this tree. With those four, every note except `07` and `37` now has an English translation. `36` is the consumer entry point for another repo adopting this backend: it carries the three routes, the two files and two manifest lines you touch, the build constraints, the five-rung ladder, the failure attribution table, and Appendix A — the checklist an agent executes. `39` closes the version line: the release ledger, the per-version `ui_win.h` counters (81 → 84 → 85 → 85 strict, `ui_gpu_*` 27 → 28, and 0.0.27 to 0.0.28 byte-identical), the four added prototypes with their real semantics, and the two-stage trigger that decides whether an upgrade is a no-op.

## 4. Shared assets

`docs/img/` holds the ClearType A/B crops referenced by `27`; both languages point at the same files. Images are copied byte-for-byte into the public mirror, so any new screenshot must be cropped of personal information before it is committed.
