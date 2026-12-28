# 19 · 与 zfly 对比，以及"给 Blood 补增量上屏"的路线

- 日期：2026-12-25
- 触发问题：Blood 的 D3D11 后端与自研 zfly（Zig）差在哪？照着 zfly 重写一套 D11 实现要多久？
- 结论：**不重写框架**。Blood 上游 `pkg/ui` 本身已经是完整 GUI 框架，缺的只有三块续建工作，全落在后端一侧，约 **5–9 人日**。

---

## 1. 先纠正一个前提

`pkg/ui` 不是"只有 GPU 层"。它已经是**保留帧 + 声明式 draw + Msg/update** 的完整框架：

| 能力 | 位置 |
| --- | --- |
| 应用循环 | `ui.app.run(title, w, h, state, draw, on)`，`draw: (S, mut ui.View<Msg>) -> ()` |
| 保留帧与 memo | `view.blood` 132 KB、`step.blood` 199 KB、`col_rev`/`row_rev`、`engine_memo_tests` 98 KB |
| 布局 | `ui.Box`（w/h/gap/align/justify/pad）、`col/row/stack/scroll/grid/list` |
| 样式与主题 | `ui.Style`（bg/hover/pressed/border/radius/opacity/transition）、`ui.tokens`、`theme_scope.blood` 48 KB |
| 控件 | `text/button/label/toggle/field/editor/image/canvas/rect` + `ui.kit`（switch/segments/field/rolling_number） |
| 动效 | `spring`/`animate`/`transition`/`fade_enter`/`slide_text` |
| IME / 无障碍 / 多窗口 | `ui_ime.h`、`a11y.blood` 58 KB、`ui.app.Runner` |
| 可测性 | `ui.FakeShell`、`ui.Window.headless`，几十个 `*_tests.blood` |

所以"照着 zfly 再写一套 GUI 框架"等价于重写 `view.blood` + `step.blood` + `canvas.blood` 和几十个测试文件，
**多月工作量且负收益**（会丢掉上游测试网）。本项目的定位从第一天起就是：
**只实现上游定义的 GPU ABI（23 个 `ui_gpu_*`），框架逻辑一行不碰。**

## 2. 实测对照

同一台机器（A4-5300 / HD 7480D / 1366×768）、同一个 D3D11 API。

| 维度 | Blood `pkg/ui` + 本后端 | zfly（Zig） |
| --- | --- | --- |
| 渲染模型 | 立即模式：每帧整屏重绘 | 保留模式 + 脏区账本：只重绘变化矩形 |
| 满场景成本 | GPU **8.28 ms/帧**（1200 quad @1366×768），CPU 提交 p50 **0.148 ms** | 首帧整树 6476 quad：view **13.2 ms**、draw 0.4 ms、blit 8 µs、present 2.4 ms |
| 窗口态 | vsync 锁 **60.5 fps**，240 帧 0 掉帧（`docs/18`） | 稳态单帧 render **0.6–1.0 ms**，只画 3.4 万–15 万 px（0.3%–14% 屏）；静置不出帧 |
| 启动到首帧 | 未埋点 | **474 ms**（CRT 135 / 建窗+设备+字体 146 / 首帧 193） |
| 峰值内存 | smoke 41.1 MB WS / 46.7 MB private；满屏压测 26.8 / 31.5 | 38.9 MB WS / 35.3 MB private |
| 二进制 | smoke.exe 2.20 MB、ui.exe 2.37 MB | zfly.exe 1.15 MB |
| 后端代码量 | **1,538 行 C**，23 接口，一文件 | **2,629 行 Zig**（backend 1,827 / dx 528 / atlas 274），24 pub fn、43 fn、84 个 D3D 调用点 |
| 框架代码量 | Blood 侧 `pkg/ui`（`view.blood` 132 KB + `step.blood` 199 KB 等，未计入后端） | **25,705 行 Zig** |
| 自证能力 | GPU 时间戳 + 逐像素判据 + DWARF/LLDB/crash/minidump（`docs/12`–`docs/17`） | `ZFLY_BENCH` 分段、脏区账本、`ZFLY_DIRTY_CHECK` A/B 自检、boot/textbench 分段 |

### 不可比项（先声明，避免误读）

- zfly 跑的是**它自己的 demo 界面**（1100×720，101 个节点、约 440 quad），本后端压的是**合成 1200 quad**。
  两边节点数、控件复杂度、文字量都不同，不能当成同场景跑分。
- zfly 没有"强制整屏重绘"的压测开关（只有 `ZFLY_DIRTY_CHECK` 的正确性 A/B），也**不打 GPU 时间戳**；
  "同一张 1200 quad 场景"只在 Blood 侧成立。
- 内存是采样最大值，非进程峰值计数器（见 `docs/18 §6`）。

## 3. 差异的根因：全量重绘 vs 脏区增量

zfly 的稳态优势不来自 D3D11 写得好，而来自**它一帧里只画变的那一块**：

```
[frame] #13 partial changed=1 dirty=1rects (388,567 216x16) px=3456 quads=26/439 ... render=683us
[frame] #4  partial changed=4 dirty=3rects (344,203 716x380) px=150871 quads=115/262 ... render=14666us
```

静止时它**一帧都不出**（实测 26 秒只出约 25 帧）。
本后端不管画面变没变，每帧都重画 1200 quad → 8.3 ms。

这是架构差别，不是实现优劣；也正好说明**要拿 zfly 的收益，需要补的是"增量"，不是"重写"**。

## 4. Blood 真正缺的三块

| # | 缺什么 | 现状 | 影响 |
| --- | --- | --- | --- |
| 1 | **像素级脏区增量上屏** | 上游只有帧级 dirty（`FrameKind.Idle`、`surfaces_differ` 判断要不要出帧），后端每帧全量重绘 | 静止/小改也吃满 8.3 ms |
| 2 | **设备丢失 / resize / 最小化重建** | 一条都没有（`recreate`/`needsFull`/`requestResync` 全缺） | 切分辨率、休眠唤醒会撞 `0x887A0005` |
| 3 | **图集淘汰 + `save_png`** | 图集 2048² `R8_UNORM` 只增不淘汰；`save_png` 空实现 | 多字号+中文会撑爆，表现是**字形静默消失** |

## 5. 路线：M1 → M3，全部在后端一侧

### M1 帧间 diff + 静态帧跳过（最安全的一格，先做）

- 做法：把每帧入参（`QuadInst` 数组 + 图像/文字/外部纹理列表 + 标量）与上一帧做字节比对
  （1200 quad = 96 KB，`memcmp` 量级），完全一致就**跳过 clear/draw/CopyResource/Present**，
  直接返回 0（`target_tex` 仍持有正确内容，回读不受影响）。
- 内容变化必须打戳：图集上载、`upload_image`、`register_face`、resize、设备重建都要让 diff 失效。
- 判据（**P1**，每条独立失败）：
  1. 静态 120 帧：GPU 提交计数 0、`Present` 计数 0；
  2. 静态 120 帧后回读，与"强制全量帧"逐像素 diff = 0；
  3. 单帧 diff 开销 p50 < 50 µs（不把省下的 8 ms 又花在比较上）；
  4. `UI_D3D11_SKIP_STATIC=0` 时行为与现在完全一致（可关）。
- 估时 **1–2 天**。

> **2026-12-25 补注：本节已落地，实测报告见 `docs/20-M1静态帧跳过.md`。**
> 四条判据全过（多补了两条：改动即重绘、上载即失效），跳过路径 p50 **8.6 µs**。
> 与本节原文有两处偏差，以实测为准：
> ①原文写"`memcmp` 量级"——错，这套 zig 工具链的 `memcmp` 是标量逐字节循环（96 KB ≈ 80 µs），
> 实际用 SSE2 内联比对才达标；②"内容变化打戳"的入口比原文列的多两处（`release_image`、
> `clear_external_texture`），且 `resize`/`recover` 直接作废快照而不是打戳。

### M2 scissor 脏矩形局部重绘

- 做法：diff 得出脏矩形（而非只是"变了/没变"），只把与脏矩形相交的 quad 交给 GPU，并 `RSSetScissorRects` 裁掉其余，
  再 `CopySubresourceRegion` 只拷脏矩形到后缓冲（换链格式只能是 `B8G8R8A8_UNORM`，见 `docs/04`/`docs/11`）。
- 判据（**P2**）：
  1. 脏区外像素零变化（A/B：增量帧 vs 强制全量帧逐像素比）；
  2. 只改 0.3% 屏（zfly 那种 3456 px）时，单帧 render 下降 ≥ 70%；
  3. 多脏矩形（≥3 块）不产生撕裂/漏画。
- 估时 **2–3 天**。**静默漏画是这个阶段的主要风险**，必须一开始就带 A/B 自检（zfly 的 `in_dirty/missed` 就是被坑出来的）。

> **2026-12-25 补注：本节已落地，实测报告见 `docs/21-M2脏矩形局部重绘.md`。**
>
> 与本方案的差异（都是一路做下来才看清的）：
> 1. **没有用 `CopySubresourceRegion` 只拷脏矩形**。判据 1 只要求"脏区外像素零变化"，而在
>    `FLIP_DISCARD` 单后缓冲（`GetBuffer(1)` 返 `0x887A0001`，见 `docs/04`）下整块拷贝本来就是
>    一次全屏 blit，省不下多少；先只做 scissor + 图元剔除，够达标就先不引入部分拷贝的坐标换算风险。
> 2. **`ClearRenderTargetView` 不受 scissor 影响**，清底改成在 `quads[0]` 注入一个恰好覆盖脏矩形的
>    底色 quad（预乘 alpha 覆盖写），否则脏区外的旧内容会被整屏 clear 抹掉。
> 3. **判据 2 的 70% 必须靠"图元剔除"才拿得到**：headless 量的是 CPU 提交，单靠 scissor 只省像素、
>    一分不降。实测只改 0.08% 屏：`0.152 → 0.035 ms（降 77%）`，其中大头是剔除掉的 quad 与字形搬运。
> 4. **判据 3 的做法是把多块并成一个大矩形**：3 块相邻改动 `diff=0`；但 3 块分散在屏幕各处并集超过
>    55% 时会直接退回整帧（正确、不省），真正的多矩形重绘留待有场景再上。
> 5. 顺带修掉一个交叉门控 bug：快照原本只在 `UI_D3D11_SKIP_STATIC` 打开时提交，导致
>    `SKIP_STATIC=0` 时 M2 永远拿不到上一帧（细节见 `docs/21 §5`）。

### M3 状态机与外圈

- `recreate` / `resize` / 最小化 / `needsFull` 兜底（对齐 zfly 的同名语义）—— 1–2 天；
- 图集 LRU 淘汰 + 搬上游 `d3d12_win.c` 的纯 CPU PNG 编码器实现 `save_png` —— 1–2 天。

合计 **5–9 人日**，**一行 Blood 代码都不改**，上游 API、测试、`allow_ffi` 清单全部保持有效。

## 6. 为什么"升级好对接"（契约管理，不是运气）

- 本项目是**实现上游 GPU ABI**，不是 fork：`package.blood` 只改两行（`c_sources` 换文件名、`libs` 的 `d3d12`→`d3d11`）。
- 已有可比对物：`ref/` 存上游快照；`docs/10` 记录 v0.0.23 的 `pkg/ui` 六个头文件与快照**逐字节相同（6/6）**。
- 已有语义守门：A1–A8 判据矩阵 + `smoke.exe` 全部判据 `exit 0`（`docs/17`）。接口语义漂移会当场红。
- 升级动作 = **换快照 → 跑 6/6 比对 → 跑判据矩阵**，不是解 merge 冲突。

三种需要重写而非适配的情况（提前划清）：

1. 上游改 `ui_win.h` 签名/语义 → 逐函数对齐，小时级；
2. 上游自带像素级 damage 接口 → 本后端的 diff 层退为兜底，用 `UI_D3D11_SKIP_STATIC=0` 关掉即可；
3. 上游换渲染路径（bindless / 多线程录制 / 绕开 `ui_gpu_*`）→ 才需要重写。

## 7. 风险清单（按踩坑概率）

1. **静默漏画**：脏区算错不崩，只少一块 → 一上来就带 A/B 自检，不接受"看着对"。
2. **设备丢失 `0x887A0005`**：现在完全没处理 → M3 必须补，否则切分辨率就露。
3. **sRGB 与部分 blit 的格式约束**：本机换链只接受 `B8G8R8A8_UNORM`（`docs/04` 64 组合实测），
   脏区只能用 `CopySubresourceRegion` 拷到 UNORM 后缓冲，不能指望 sRGB 视图。
4. **diff 自身开销**：1200 quad 时是 96 KB，控件多了之后要换成"脏标记 + 结构比较"，不能一直线性扫。
