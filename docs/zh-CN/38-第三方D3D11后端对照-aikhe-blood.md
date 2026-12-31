# 38 · 第三方 D3D11 后端对照：`aikhe/blood` 的 `fast-windows` 分支

日期 2026-12-31。性质：**对照记录，不动本仓一行代码**。对标对象是别人写的第二份 D3D11 后端，本仓仍是唯一开发源。

## 0. 结论

1. Blood 生态里**已经存在第二份独立的 D3D11 后端**：`artile` 在 `anomalyco/blood#12206` 里提出，代码在 `aikhe/blood` 的 `fast-windows` 分支。
2. 它和本仓**改的是同一处接缝**（`pkg/ui/package.blood` 两行锚点），但形态相反：它把 D3D12 **整个替换掉**，不是"构建期可选"。所以它既不是我们的替代品，也不解决上游那类"Windows 选后端"的诉求。
3. 逐项比对后，**功能面本仓不吃亏**：静态帧跳过（`20`）、脏矩形（`21`）、状态机（`22`）、ClearType 双图集（`27`）、显存账（`31`）、热重载（`24`）都有判据数字，它一条都没提。
4. 它真正领先的是三处**做法**，不是功能：图集 arena **按需提交**、脏区**用瓦片哈希推导**、**失败可注入**。三条都能在本仓既有判据上接成新的一列，见 §5。
5. 它给的最大提醒是反面教材：为了这些效果它**扩了 19 个内部声明**（`ui_win.h` 24,603 → 27,516 B），我们一个都没扩。

## 1. 来源

| 项 | 值 |
| --- | --- |
| 提出人 | `artile`（GitHub 用户；在 `anomalyco/blood` 里 `author_association: NONE`，非仓库成员） |
| 提案 issue | `anomalyco/blood#12206`：[ui] Windows D3D11 dirty-rect renderer, VirtualAlloc commit-on-demand glyph atlas, and opt-in ClearType 3x1 (6.5x less RAM; ref: aikhe/blood#1) |
| issue 状态 | `open`，0 回复，0 表情；开于 2026-12-29T21:06:52Z，最后更新 21:07:12Z；标签 `enhancement` + `area/ui` |
| issue 链接 | https://github.com/anomalyco/blood/issues/12206 |
| 代码所在 | `aikhe/blood` —— `artile` 的**个人 fork**（`fork: true`，父仓 `anomalyco/blood`，1 star），分支 `fast-windows`，HEAD `84912ddc`，pushed 2026-12-30T14:22:41Z |
| 代码入口 | `pkg/ui/package.blood`（接缝两行）、`pkg/ui/win/d3d11_win.c`、`damage.h`、`text_win.c`、`ui_win.h`、`shaders_dxbc.inc`、`shaders_dxil.inc` |
| 并入方式 | PR `aikhe/blood#1`，merge 进自己的 fork，**不是给上游的 PR** |
| 上游态度 | `anomalyco/blood` README 明写 *"We're not taking outside pull requests."* |

> 本篇全部依据即上表：**数字**取自 `artile` 在 `#12206` 正文的自述，**实现细节**取自 `aikhe/blood` 的 `fast-windows` 分支源码。2026-12-31 读取，**未构建、未复测**。

## 2. 接缝：同源，形态相反

| 项 | 它 | 本仓 |
| --- | --- | --- |
| 接缝位置 | `pkg/ui/package.blood` 第 52 行 `c_sources` 把 `win/d3d12_win.c` 换成 `win/d3d11_win.c`；第 55 行 `libs` 把 `d3d12` 换成 `d3d11` | 同一处、同两行（`10`、`33` §10 反复验证过） |
| 形态 | **替换**：D3D12 不参与编译（`d3d12_win.c` 仍在仓里，213,304 B，但不在 `c_sources`） | **加装**：D3D12 原样保留，本仓只是多一份可选的 D3D11 |
| 内部头 | 改 `pkg/ui/win/ui_win.h`，新增 19 个声明 | 不改：`03` 的 23 个 `ui_gpu_*` 全部按既有声明实现 |
| 交付形态 | fork 内整分支重基（`aikhe/blood#1`：2,754 commits / 4,809 文件 / +793,412 −432,446） | 独立仓 + 公开镜像 + 判据探针（`34`） |

## 3. 它的实现要点

文件增量（对比上游 v0.0.26 的 `pkg/ui/win`）：

| 文件 | 上游 | 它的分支 |
| --- | --- | --- |
| `d3d11_win.c` | 不存在 | **103,097 B / 2,501 行** |
| `damage.h` | 不存在 | 9,712 B / 235 行 |
| `shaders_dxbc.inc` | 不存在 | 560,248 B（另有 `shaders_dxil.inc` 545,901 B） |
| `text_win.c` | 100,586 B | 134,975 B |
| `ui_win.h` | 24,603 B | 27,516 B（单行锚定法 68 → 87，+19 / −0） |

读源码得到九条：

1. **共享单设备**：全进程一个 `ID3D11Device`，多窗口共用，选最低功耗适配器，无头 CI 走 WARP 兜底。文件头自述理由：*"A D3D11 device costs a few MB of driver memory where a D3D12 one costs about 20"*。
2. **6 条固定实例化管线**（quad / vibrancy / tri / glyph / stroke / image），喂**离线编译的 SM5.0 字节码**（`shaders_dxbc.inc`，fxc 出 DXBC，配套 `build-dxbc.sh`）。D3D11 不需要 DXIL，所以着色器链整体降级成"离线 fxc + 内联字节码"。
3. **容量写死 + 按需增长**：`SWAPCHAIN_BUFFERS 3`、`SWAPCHAIN_MAX_LATENCY 1`、`FRAME_LATENCY_WAIT_MS 100`、`MAX_QUADS 4096`、`MAX_TRIS 4096`、`MAX_GLYPHS 32768`、`MAX_CLIPS 16384`（静态断言对齐 `ui_clips.h` 的 `UI_CLIP_CAP`）、`MAX_STROKES 4096`。
4. **脏区用瓦片哈希推导**：窗口切 64×16 像素块，每块对"按绘制顺序经过它的每个图元"跑滚动哈希，与上一帧不同即脏；单图元跨块 > 512 时整窗哈希一次；`stale` 位记录"交换链第 i 个 buffer 仍显示旧内容"。只重绘脏区，`Present1` 带 dirty rect。
5. **图集 arena 用 `VirtualAlloc` reserve + commit-on-demand**：`text_win.c` 的 +34 KB 主要在这一层。空闲占用从 82.4 MB 降到 12.7 MB，主因在内存提交策略，不在渲染层。
6. **两条呈现通路**：`CreateSwapChainForComposition`（DirectComposition）与 `CreateSwapChainForHwnd`，加紧凑 BGRA 回读与 PNG 导出。
7. **设备丢失可恢复且可注入**：`ui_gpu_needs_recovery` / `ui_gpu_recover_device_removed` 是生产路径，另有四个测试钩子 `ui_gpu_test_signal_device_removed`、`ui_gpu_test_inject_present_hr`、`ui_gpu_test_force_recover_fail`、`ui_gpu_test_set_can_clear_view`。
8. **三个图集**：普通字形、ClearType 3×1、彩色 emoji，都按行增量上传。
9. **一组终端钩子**：`PromptMarks.erase_prompts`、`PaneLook`、`format_link_preview`——为 `bterm` 那类宿主服务，不是通用 UI 需求。

对方自报的数字（Win10，`--opt s --lto full`）：

| 场景 | 上游 | 它的分支 |
| --- | --- | --- |
| 空闲 GUI `PrivWS` | 82.4 MB | 12.7 MB（ClearType 开 13.1 MB） |
| 启动到 HWND | — | 92 ms（ClearType 77 ms） |
| 20 万行彩色洪水 | 0.82 s / 91.6 MB | 0.24 s / 21.8 MB（ClearType 0.13 s / 22.2 MB） |

## 4. 与本仓逐项对照

| 维度 | 它 | 本仓（篇号 + 数字） | 判定 |
| --- | --- | --- | --- |
| 脏区来源 | 64×16 瓦片哈希，与上帧比 | `21`：由绘制 op 推脏区 + `scissor`；脏区外 `diff=0 / 4,196,352 B`，render p50 **0.152 → 0.035 ms（−77%）**，真窗口 **369/370** 帧走局部 | 平手，路径不同 |
| 静态帧 | 未提 | `20`：120/120 帧零提交零 Present，跳过 p50 **8.6 µs**，回读 0 差异 | 本仓有 |
| 状态机 | 未提 | `22`：`need_full` 四处置位（resize / 设备重建 / 最小化恢复 / Present 返回），最小化零提交，PNG 与回读 **480,000 点**全等 | 本仓有 |
| 设备丢失 | 生产路径 + **4 个注入钩子** | 实现有（`05`：带指数退避与健康帧计数），但 `0x887A0005` **一次没触发**（`08`、`11`、`17` 三处明写未验） | **它领先：不是实现，是可注入失败** |
| 图集内存 | `VirtualAlloc` reserve + commit-on-demand | `31`（P20）：2048² R8 **4.00 MB** + CT 伴随 **16.00 MB** + target 0.29 MB = **20.29 / 4.29 MB**；整进程 26.8 / 31.5（`18 §6`） | **它领先：按需提交**（本仓伴随图集只是惰性创建，不是按需提交） |
| 着色器 | 离线 fxc → DXBC 内联 | `d3dcompiler_47` 现场编 SM5（`01` A1）；另有热重载三接口（`24`，5/5，连跑 5 次） | 本仓多热重载 |
| swapchain | 3 buffer + 帧延迟 1 + waitable | 本机**只有 1 个 back buffer**（`11` A8：`BufferCount=3` 通过但 `GetBuffer(1)=0x887A0001`） | **别照抄**：3 buffer 在本机不成立 |
| 内部头 | +19 声明 | 未改 `ui_win.h`（`03`：23 接口全实现，唯一缺的在 `#ifdef UI_WIN_TEST`） | 本仓不扩 ABI |
| 文本 | CT 3×1 图集、彩色 emoji 图集、字体 features | `27`：CT 双图集 C1–C6 全 PASS，窗口态 **86.1%** 文字边缘 R≠B（CT 关 0.0%） | 平手；彩色 emoji 与 features 本仓没有 |
| 内存/吞吐数字 | 空闲 82.4 → 12.7 MB；洪水 0.82 → 0.24 s | 本仓口径是 GPU **8.28 ms/帧**、CPU 提交 **0.148 ms**（`18`） | 口径不同，不可直接比 |

关于"哈希"要说清一句：`20` §"不哈希"指的是**整帧是否可跳过**那次比对（96 KB 快照，SSE2 逐字节比，比 FNV 还快且无碰撞），不是脏区推导。它用哈希是为了**从图元序列反推脏区**，两件事不在一个层面，不构成结论冲突。

## 5. 可以抄的三项（每项接在本仓既有判据上）

1. **图集按需提交**。给 `31` 的 P20 输出增列 `reserve` / `commit` 两项：同场景下 `commit` 随"已整形字形数"单调增长，空闲时 `commit` 接近已用量而不等于 `reserve`；不得改变现有四项的数值。
2. **瓦片哈希作为脏区兜底路径**。在 `21` 的 `p2_dirty` 同一场景下，两条路算出的矩形并集必须覆盖"逐字节 diff 非零"的全部像素（不漏画），且哈希路径 p50 不超过 op 路径的 2 倍；只对 op 无法映射的区域（整帧重排等）启用。
3. **失败可注入**。注入一次 `DEVICE_REMOVED`：`device_removed_count` +1、`need_full` 置位、重建后回读与注入前**逐字节相同**、进程 `exit 0`。这条直接补上 `08` / `11` / `17` 里"一次没遇到"的空白——比再跑一百次窗口都硬。

## 6. 不抄三项

1. **硬替换**：把 D3D12 从 Windows 上整个挤掉，与"后端可选"的方向相反，也让两个仓定位撞车。
2. **扩 `ui_win.h` 十九个声明**：那是私有 ABI 扩展，升级上游时要跟着改；本仓的价值恰恰是"只动两行锚点 + 换两个文件"（`33` §10）。
3. **3 buffer + 帧延迟 1 + waitable 收尾**：本机驱动只给 1 个 back buffer，照抄会撞 `0x887A0001`（`11` A8）。

## 7. 未验证

1. **未构建**其 fork，**未复测** §3 表格里任何数字；那些数字全部来自对方正文与源码阅读。
2. `ui_win.h` 的 68 → 87 与 +19 声明是**单行锚定法**口径，跨行宽松法未跑（同 `37` 里记的那次计数歧义）。
3. 它的脏区方案在滚动 / 动画场景下的实际命中率未测，所以 §5 第 2 条只敢当"兜底路径"而不是替代。

## 8. 取证来源

- `anomalyco/blood#12206`（`artile`，2026-12-29T21:06:52Z）：标题、正文、标签、状态（`gh api` 读取，2026-12-31）
- `aikhe/blood` → `pkg/ui/package.blood`、`pkg/ui/win/d3d11_win.c`（文件头注释、函数清单、渲染常量、`D3D11CreateDevice` / `CreateSwapChainFor*` / `DXGI_ERROR_DEVICE_REMOVED` 出现点）、`pkg/ui/win/damage.h`（全文）、`pkg/ui/win/text_win.c`、`pkg/ui/win/ui_win.h`（2026-12-31 读取，分支 `fast-windows`，HEAD `84912ddc`）
- 本仓对照数字：`20`（M1）、`21`（M2）、`22`（M3）、`23`、`24`、`27`、`31`、`18 §6`、`11`（A8）、`03`、`33` §10
