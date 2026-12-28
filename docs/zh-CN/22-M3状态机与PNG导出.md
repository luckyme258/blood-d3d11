# 22 · M3：状态机（minimize / resize / needsFull）+ PNG 导出（落地报告）

日期 2026-12-26。对应 `docs/19` §5 路线第三格。上承 `docs/21`（M2 脏矩形局部重绘）。

## 1. 结论

M3 三条判据 + 窗口两条，**5/5 PASS**：

| 判据 | 实测 | 结果 |
| --- | --- | --- |
| `save_png` 真能用 | 800×600 写出 22,160 B PNG；签名/IHDR 正确；**System.Drawing 解码后与回读像素 480,000 点全等（diff=0）** | PASS |
| resize 后必须整帧 | 同参帧先被跳过（0 µs），`ui_gpu_resize` 后同参帧真画（159 µs），再下一帧恢复跳过（0） | PASS |
| 图集整表重传 | `ui_text_mark_all_dirty` → 脏区 `[0,2048)` 全高，随后两帧都真画，像素 **diff=0** | PASS |
| 最小化不提交 | `IsIconic=1` 期间连提 4 帧，`submit_sum=0`、非零帧 0 | PASS |
| 恢复后必须整帧 | `SW_RESTORE` 后第一帧（入参与最小化前完全相同）真画 547 µs，回读非背景 275,184 像素 | PASS |

## 2. 三个实现的要点

**（一）`need_full` 是"必须整帧"的唯一权威**

M1（静态帧跳过）与 M2（脏矩形局部）都是"能省就省"的优化，它们的前提是**目标内容仍然可信**。
一旦目标被重建或内容过期，这个前提就不成立，两条优化都必须让路。所以 M3 只加一个布尔：

```
g->need_full  →  M1: if (skip_static && !need_full)
              →  M2: if (dirty_on && !need_full && …)
              →  帧末、真画成功之后才清位
```

置位点四处：`ui_gpu_resize`、`ui_gpu_recover_device_removed`、从最小化恢复、`Present` 返回
`DXGI_STATUS_OCCLUDED`。**不在判定处清位**是刻意的：中途 `configure_targets` 或上载失败会让
这一帧没画完，提前清位就等于放弃"整帧"要求。

为什么这条不是"过度设计"：换链是 `FLIP_DISCARD`（见 `docs/04`），后缓冲内容由系统决定，
最小化恢复、被遮挡恢复、`ResizeBuffers` 之后都可能拿到未定义内容。而 M1 的跳过是"什么都不提交"，
一旦误跳过，屏幕上就是脏的旧内容——这类 bug 只在真机上偶发，静态判据抓不到，只能靠状态机。

**（二）最小化期间一帧都不提交**

```c
if (window_minimized(g)) {          // HWND 模式 + IsIconic
    g->minimized_skip = true; g->need_full = true; g->minimized_frames++;
    return 0uLL;                    // 不 clear、不 draw、不 CopyResource、不 Present
}
if (g->minimized_skip) { g->minimized_skip = false; g->need_full = true; }
```

放在 `ui_gpu_render` 最前面（设备检查之前），这样最小化时连 `GetDeviceRemovedReason`
和 `configure_targets` 都不做。`minimized_skip` 只是冗余保险：即使恢复瞬间 `IsIconic` 已经翻假，
下一帧也会因为 `minimized_skip` 再置一次 `need_full`。

**（三）`save_png` 直接搬上游的纯 CPU 编码器**

从 `build/blood-0.0.23/pkg/ui/win/d3d12_win.c` 1906–2095 行整段移植，改名前缀 `png_*`：
`png_put_be32` / `png_crc32_of` / `png_write_chunk` / `PngBitW` + `png_bw_*` / `png_adler32_of` /
`png_zlib_deflate_fixed` / `write_png_rgba`。特点：

- 单块 RFC 1951 fixed-Huffman LZ77，14 位哈希表；压缩失败自动退回 STORED 块，保证一定写得出来；
- Sub 滤波（1）对 UI 平涂色块和水平渐变压得极好：800×600 / 480,000 px → **22,160 B**；
- 不加载 WIC（首次调用会长期持有 DLL/COM 句柄），不引入 zlib。

`ui_gpu_save_png` 本体：`ui_gpu_read_pixels` 拿 BGRA → 原地换 RGBA → `write_png_rgba`。
窗口态与 headless 都能用，因为 `target_tex` 在两种模式下都在。

## 3. 图集淘汰：不用我们写（结论修正）

`docs/19` 计划里写的"图集 LRU 淘汰"，实际是**上游已经做完的事**：`pkg/ui/win/text_win.c`
的 shelf 分配器在图集满时 `forget_glyphs()`——清空 CPU 图集、把 `dirty_y0/dirty_y1` 置成
`0/UI_ATLAS_DIM` 全高，下一帧后端 `upload_atlas_rows` 就整表重传 4 MB（`R8_UNORM 2048²`）。

所以本阶段改的是**判据而不是代码**：`p3_state` 的 J3 直接调 `ui_text_mark_all_dirty`
模拟这条路径，验证"脏区是全高 + 整表重传后像素零变化"。真实淘汰策略（按使用频率踢哪几块）
属于上游 text 层，后端没有位置插手，也不该插手。

## 4. 判据原文

```
p3_state: headless mode
PASS J1 save-png-file          drawn=86 skip_prev=0 save_png=1 bytes=22160 sig=1 ihdr=800x600 expect=800x600
PASS J3 atlas-full-reupload    mark_all_dirty -> dirty=1 y=[0,2048) mid_us=157 back_us=12 px_diff=0
PASS J2 resize-forces-full     resize=1 skip_before=0 after_resize_us=41 settle=0
result: ALL PASS (0 failures)

p3_state: window mode
PASS J4a window-static-skip      first=3724 second=0 (second should be 0: static skip)
PASS J4b minimized-makes-no-submit  IsIconic=1 submit_sum=0 nonzero_frames=0
PASS J4c restore-forces-full     restore_frame_us=547 readback=1100736 nonbg=275184
result: ALL PASS (0 failures)
```

PNG 的像素级验收走外部解码（`System.Drawing`），因为"自己写的编码器不能自己验"：

```
png = 800x600  fmt=Format32bppArgb
diff_px = 0 / 480000   first = none
PNG PIXELS MATCH READBACK
```

## 5. 一次真实事故：掉线把源码写成全 0

本轮中途机器掉线（约 21:02），恢复后发现 `src/win/d3d11_win.c` 变成 **107,828 个 `0x00`**——
写入过程中断，文件被按新长度分配但内容全空。`git diff` 当时显示 `Bin 94705 -> 107828 bytes`，
`Select-String` 连 `dirty_on` 都搜不到（整个文件没有非零字节），才定位到不是编码问题而是内容被清零。

处置：`git checkout -- src/win/d3d11_win.c` 回到 `20eba7a`（M2 已提交，无损失），M3 的编辑全部重做。

教训（比 M1 那次 `Set-Content` 事故更硬）：

1. **改完就编译、编译完就提交**。M3 的编辑跨了一次掉线，全靠"改动内容还在对话里"才没白干；
2. **改完一个可编译单元立刻验证**，不要"攒一批改动再编译"——掉线窗口越长，损失越大；
3. 掉线恢复后**先核对文件字节头**（`ReadAllBytes` + 首个非零字节位置），不要相信 `git status` 的
   `M`：它只说明"和 HEAD 不同"，不说明"内容还是我写的那份"。

## 6. 已知局限

1. **`DXGI_STATUS_OCCLUDED` 只做了保守处理**：不当错误、置 `need_full`，但没有用
   `Present(TEST)` 探活后再决定是否继续提交。真被遮挡时会白跑 GPU 工作，代价可接受。
2. **最小化只认 `IsIconic`**：窗口被完全移出屏幕、或被其它窗口完全遮挡但未最小化时不算，
   这类情况靠 `Present` 的 OCCLUDED 兜。
3. **`save_png` 是同步阻塞**：800×600 约 20 ms 量级（编码含一次 `CopyResource` + `Map`），
   1440p 会明显卡一下；按"仅调试/导出用"定位，不做异步。
4. **PNG 只有 8 位 RGBA 一种格式**，没有 16 位/灰度/调色板，也不写 `pHYs`（DPI 信息丢了）。
5. **`need_full` 不区分"为什么要整帧"**，只打总数（`full_forced_frames`），排查时靠 `UI_D3D11_TRACE`。

## 7. 回归

- `verify/p1_skip.c`（M1）：6/6 PASS，跳过 p50 10.6 µs。
- `verify/p2_dirty.c`（M2）：5/5 PASS，局部帧 render 降 72.7%。
- `verify/a6_matrix.c`：PASS 5 / FAIL 0。
- `verify/a7_glyph.c`：PASS 8 / FAIL 0。
- `verify/p3_state.c`：headless 3/3、window 3/3（本轮新增）。

## 8. 路线收口

`docs/19` §5 的三格到此全部落地：M1（静态帧跳过）→ M2（脏矩形局部重绘）→ M3（状态机 + PNG）。
剩下的是外圈而不是路线图上的格子：

- 把 `crash_dump_install_ex` 接进 Blood 程序本体（现在是探针侧接的）；
- `smoke.exe` 在本机窗口会话超时的老问题（`docs/20 §6` 记录，仍待查）；
- 图集尺寸从 2048² 提到 4096² 的可行性（4 MB → 16 MB，本机 UMA 768 MB 需实测）。

## 9. 上游 ABI 变更核对（0.0.23 → master，2026-12-26）

核对时间 2026-12-26。本地工具链 `blood 0.0.23`（`#5451f8f8`），上游最新 release **仍是 v0.0.23**（2026-12-25 16:48 CST 发布），但 master 已领先 **≥60 个提交**（仅 `pkg/ui` 就 ≥30 个）。

`ref/ui_win.h` 快照已从 0.0.23 版（15,090 字符 / 23 个函数声明）更新为 master 版（19,402 字符 / 30 个声明），旧快照留档为 `ref/ui_win-0.0.23.h`。

### 9.1 新增接口（本仓库尚未实现，均可选）

| 接口 | 层 | 说明 |
| --- | --- | --- |
| `ui_gpu_set_shader_ready_cb` | GPU | HLSL 热重载完成回调 |
| `ui_gpu_reload_shaders_async` | GPU | 异步编译 vs_5_1/ps_5_1 覆盖，首次调用懒加载 `d3dcompiler_47.dll`，请求合并取最新 |
| `ui_gpu_shader_reload_status` | GPU | 状态打包 `gen \| state<<32 \| elapsed_ms<<36 \| msg_len<<52`（0=IDLE 1=BUSY 2=OK 3=ERROR） |
| `UI_CAP_SHADER_RELOAD` | 能力位 | 不实现就不置位，上游不会因此判后端不合格 |
| `blood_win_set_titlebar` | 外壳 | 统一标题栏拖拽区高度（logical pt）、flags、HTCLIENT 排除矩形（≤256） |
| `blood_win_set_window_icon` | 外壳 | 用直通 alpha RGBA 设窗口大小图标，DPI 缩放 |
| `blood_win_set_window_opacity` / `blood_win_wake_ui` | 外壳 | 0.0.23 头里没有，master 新增 |

**关键结论**：`pkg/ui/win/d3d11_win.c` 自 v0.0.23 发布后**零改动**，23 个 `ui_gpu_*` 的职责未变，M1/M2/M3 的实现目标与判据全部不受影响。新增的 3 个 `ui_gpu_*` 属于 HLSL 热重载特性，需要时另开一格（p4）实现，届时判据同样要求真实数字自证。

### 9.2 语义澄清（影响 M3 的 PNG 口径）

- `ui_gpu_read_pixels`：master 明确 **live HWND 表面也保证可读**——内部把最后一帧重放到临时离屏目标再回读；输出为 sRGB 编码、**线性预乘** 的 BGRA8。
- `ui_gpu_save_png`：要求写出 **linear 空间反预乘后** 的直通 alpha RGBA8 sRGB PNG。

**当前差距（已知局限，待修）**：本仓库 `ui_gpu_save_png` 只做了 BGRA→RGBA 通道交换，**没有反预乘**。因为 M3 判据画面 alpha 全为 255（预乘是恒等变换），`diff_px = 0/480000` 抓不到这个偏差；一旦导出半透明区域，PNG 颜色会偏暗。修法：写 PNG 前按 `c = a ? c * 255 / a : 0` 做线性反预乘，并保证 sRGB 解码/编码顺序与上游一致。列为 M4 候选。

> 2026-12-26 已修，见 `docs/23 §2`：改在 sRGB 解码后的线性空间做 `c/(a/255)`，再用 16384 项查表编码回 sRGB；判据 `verify/p5_fence.c` B 段 + `check_p5_png.ps1` 外部解码，实测半透明点 PNG `R199 G99 B50 A128` 对期望 `R200 G100 B50 A128`（容差 3、实际偏差 1）。

### 9.3 参考实现侧改动（不改 ABI，跟进时参考）

- `d3d12_win.c`：#6545 截图回读 / DComp alpha / HLSL 热重载（+1417/−227）；#6597 1:1 图像与分数 DPI 细线（+146/−18）；#5612 图像实例缓冲过 1024。
- `text_win.c`：#6602 Segoe UI Variable 光学尺寸与可增长文本缓冲；#5399 去掉固定 64 行换行上限；#6541 Fluent 图标扩充与 UIA/剪贴板打磨。
- `shell_win.c`：#6616 统一标题栏 / Snap Layouts / DWM Mica（+1086/−24）。

### 9.4 跟进策略

上游是一天一个 release 的节奏（0.0.19→0.0.23 连续五天），**不为每个 master 提交同步快照**；等 v0.0.24 出包后一次性更新 `build\blood-0.0.23\` → 新版本目录，并在本文追加一节记录 delta。
