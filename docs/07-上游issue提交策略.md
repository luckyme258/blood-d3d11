# 07 · 上游 issue 提交策略（要不要提 D3D11、怎么提、什么时候提）

> 记录时间：2026-12-25（UTC+8）
> 触发：用户判断「上游是 AI 在写、人类定方向，所以我们提一个 D3D11 他可能会收吧」，要求把这个判断连同证据存档，**等验证完再提**。
> 本文档就是那个「别忘了」的落点。真到要提的时候，照 §6 的 gate 逐条打勾，照 §7 的骨架写，不要凭记忆重写。

---

## 1. 结论先行

| 问题 | 结论 |
| --- | --- |
| 上游是 AI 写的吗 | 是。**方向是人、代码和提交正文是 agent、审和合并是人** |
| 那我们的（AI 写的）代码会被收吗 | **不会，而且恰恰因为 AI 写代码变便宜了，更不会** |
| 提「D3D11 渲染后端」会接受吗 | **当代码：极低。当情报：可能** |
| 现在提吗 | **不提**。等 v0.0.23 发版 + 真 Blood 编译跑通 |
| 提成什么形态 | **纯信息型 issue，不带 PR、不带 patch**，标题 `[ui] Windows:` 开头 |

一句话：**卖情报，不卖代码。**

---

## 2. 证据一：上游是谁在写

### 2.1 提交作者全是真人账号，但这不能证明人写

dev 分支最近 20 条提交的作者分布：

| 账号 | 条数 |
| --- | --- |
| kitlangton（项目作者） | 9 |
| hearnadam | 8 |
| gsimone | 3 |

**陷阱**：agent 提交时挂的也是人的账号，作者名不能区分人和 agent。

### 2.2 但提交正文暴露了

对同 20 条提交正文做检查：

- **AI 署名 0 条**：`Co-Authored-By` / `Generated with` / `Claude` / `Assisted-by` 全部 0 命中
- 但格式高度统一，典型样本：

```
fix(abi): emit 32-bit blood_cnfds_t on Android (#5215)

**Read:** five lines in `pkg/abi/type_spell.blood`; the rest updates
the target-integer test in `pkg/abi/abi_bridge_tests.blood`.

## Before
Generated C headers guarded the 64-bit `blood_cnfds_t` typedef with
`#ifdef __linux__`. Android toolchains define both Linux and Android
macros, so C callers on Android saw an 8-byte type ...

## After
The 64-bit typedef now excludes Android with
`#if defined(__linux__) && !defined(__ANDROID__)` ...

**Prevention:** The target-integer test now compiles the emitted header
with freestanding Clang and asserts `sizeof(blo...
```

三个判据：

1. **`**Read:**` 开头** —— 先自述「我读了哪几个文件的几行」。人写 commit 不这么开场，这是 agent 的工作日志格式。
2. **Before / After / Prevention 三段式** —— 尤其 `Prevention`（防复发），是 agent 特有的思维模板，人类极少写。
3. **精确到行数和 `sizeof` 表达式** —— 问题/根因/修法/验证四件套齐全，一条不漏。

再叠加**频率**：曾出现半小时 20+ 条、平均 1.5 分钟一条。人类连敲这种长度的正文都来不及。

### 2.3 硬旁证

- Anomaly 的产品就是 **OpenCode**（AI 编程工具）。用自家 agent 开发自家语言，是必然的 dogfooding。
- 仓库带 `AGENTS.md`、218 行 `SKILL.md`、`llms.txt` —— 全是给 agent 的入口，不是给人写的文档。
- **刻意不留 AI 署名**：说明团队清楚这个标签在当下是减分项（呼应 HN 最高赞质疑「有多少是人写的」）。

### 2.4 三层归属

| 层 | 谁做 | 证据 |
| --- | --- | --- |
| 定方向 | **人** | Kit Langton 是主设计者；PR #3519 由 kitlangton 亲手 merge |
| 写代码 + 写提交正文 | **agent** | 模板、频率、`**Read:**` 自述 |
| 审 + 合并 | **人**（大概率） | 279 个 open PR 仍要有人按按钮 |

---

## 3. 证据二：他们的 issue 长什么样（提之前必须对齐的格式）

### 3.1 标题模板

```
[ui] Windows: <现象>（<量化数字>）
```

真实样本：

```
[ui] Windows: first window blocks ~0.4 s on synchronous PSO creation
      (6 driver compiles); lazy/async PSO init?
[ui] Windows: upload buffers and glyph atlas are resident at full size
      from the first frame (patch included)
[ui] Windows: 1x DPI text edges look rough/pixelated (17-level DirectWrite
      grayscale + dark-mode sRGB coverage crush)
```

前缀 `[ui]` 是分区标签，Windows 相关问题还要写 `Windows:`。后面必须带数字。

### 3.2 正文四段结构（#5176 是最好范例）

**① Problem / Use case** —— 现象 + 影响，给出真实场景

> On Windows, opening the first ui window blocks for ~0.4–0.55 s. Almost all of that time is spent synchronously compiling the six D3D12 graphics PSOs in `shared_create_pipelines()` (`pkg/ui/win/d3d12_win.c`), called from `ui_gpu_create()` while `init_windowed_surface()` is still creating the window.

**② 源码定位 + dev commit hash** —— 没有这一项，说服力直接归零

> This is the case in 0.0.19 and on **dev at b834134**.
> From source review of **dev at 2381615**, `Window.bind_external` requires `MacUnsafeHost`.

**③ 分段数据表** —— 不能只说「很慢」，要拆开

| Step | Time |
| --- | --- |
| D3D12 device + DXGI factory + command queue | ~44 ms |
| 6 PSOs (`shared_create_pipelines`) | ~346 ms |
| ├ stroke | 131–140 ms |
| ├ quad | 97–107 ms |
| ├ tri | 34 ms |
| ├ glyph | 30 ms |
| ├ vibrancy | 25 ms |
| └ image | 20 ms |
| DirectWrite font collection + 6 faces | ~8 ms |
| DComp swapchain | ~9 ms |
| DComposition device / heaps / fence / allocators | <1 ms |
| **Total measured init calls** | **~406–411 ms** |

**④ Proposed behavior / Alternatives / 验收示例**

> Create PSOs lazily on first use of each primitive type instead of all six in `shared_create_new()`. Skipping the four unused ones alone saves ~106 ms here.

外加明确的验收动作：

> open two windows on the same device, present an empty frame in each, then draw the same first stroke in both? Timing those strokes and counting PSO creations would show how much delay moved to first input

### 3.3 硬件要报全

样本里给到：`Intel UHD Graphics (0x8086:0x9bc4)` + `NVIDIA GTX 1660 Ti also present` + `1920×1200 @ 125%` + `Windows 11`。

**adapter vendor/device ID 必须给** —— 这是他们判断「能不能复现」的唯一依据，也正是我们手上最独家的东西。

### 3.4 有个机器人在门口把关

每条新 issue 下自动出现 `[gian-issue-police]` 回复，追问更严的复现步骤：

> Hey! #4125 found that replacements piled up when no frames were presented. Could you try a three-buffer capture pool, pause presentation, and keep replacing one slot? Superseded frames the GPU never used should go straight back to the producer, while any frame still in flight waits for its fence. That catches a preview that stalls recording after just three frames.

**含义**：issue 不是提交完就完了，会被自动追着要求加严实验。拿不出数据就卡在那。**提之前先想清楚能不能付这个成本。**

### 3.5 官方打的标签

`enhancement` / `bug` / `area/ui` / `perf` / `has-pr`

注意 `has-pr` —— 说明「社区提 issue + 有人挂 PR」是他们承认的通道，但**是否合并是另一回事**（见 §4.2）。

---

## 4. 证据三：D3D11 这条路为什么难被接受

### 4.1 从来没人在提这条路

全库搜索（2026-12-25 实测）：

| 搜索词 | 命中 | 性质 |
| --- | --- | --- |
| `d3d11` | **1 条**（#4288） | 要的是「导入 D3D11 纹理做视频帧」，**互操作，不是替代渲染后端** |
| `d3d12` | **37 条** | 全部是**修现有实现**的小问题 |
| `"d3d11 backend"` / `"direct3d 11"` | 2 条（其中 1 条无关：bgrep） | 无 |

37 条 d3d12 issue 的实际主题：PSO 创建阻塞、上传缓冲常驻内存、DPI 毛边、256 图上限、透明 clear 硬编码暗色、descriptor vtable 直调。

**社区共识很清楚：D3D12 是对的路，只需要修快。** 没有一条是「换后端」。

### 4.2 外部带 patch 的先例：至今未合

issue **#440**，作者 `mahope`（外部人），标题末尾直接写 `(patch included)`。

正文质量高于多数 PR：给了内存测算（每窗口多常驻约 14 MB）、给了改法（ring 从 2048 glyphs 起按需翻倍）、连假设都标出来了：

> One thing the patch relies on: rows of the atlas texture that have never held a glyph are no longer uploaded, so they are zero only because `CreateCommittedResource` zeroes new resources. That holds with the current heap flags. It would stop holding if the texture were ever created with `D3D12_HEAP_FLAG_CREATE_NOT_ZEROED`.

**结果：至今 open，2 条评论，没合并。**

这就是「外国外部人写得好也进不去」的直接反例。

### 4.3 三条结构性理由（对上游而言是净负担）

**① 技术面**：他们的 PSO 是 **DXIL（`vs_6_0`/`ps_6_0`）**，D3D11 跑不了 DXIL，必须另出一套 SM5（就是我们做的 `shaders_sm5.h`）。代价是上游要：

- 维护两套 shader 构建产物（`build-dxil.sh` + SM5 生成器）
- 维护两套 23 个 `ui_gpu_*` 实现
- 每个 UI 新特性写两遍（例：12-25 刚进的 `feat(ui/terminal): style in-pane overlays as frosted glass`，两套都得跟）

**② 组织面**：3 个人、0.x、Windows 明确标 experimental。多一个后端就是多一条永不收敛的维护线。

**③ 价值面**：我们的场景是 Radeon HD 7480D / FL 11_0 / A4-5300。**「让 2013 年的集显能跑」不扩大他们的市场，只拉宽维护面。**

---

## 5. 关键推理：AI 让外部 PR 更值钱还是更不值钱

用户的推理是「他们用 AI 写，那我用 AI 写的东西他们应该也接受」。**方向反了。**

AI 把写代码成本压到近零 → **「我写好了代码」这个贡献的稀缺性也归零**。

维护者现在不缺代码，缺的是：

1. 能复现的**真机数据**
2. 他们机器上不存在的**硬件组合**
3. 愿意承担**长期维护**的人

而外部 PR 的成本**不因它是 AI 写的而下降**：审查要人读、风格要对齐、shader 要跟着改、`pkg/ui` 每次重构都冲突。这些成本 100% 落在 3 个人身上。

**结论：AI 时代，外部代码的边际价值下降，外部情报的边际价值上升。** 我们的策略必须跟着这个变化走。

---

## 6. 提交 gate（全部打勾才动）

- [ ] **G1 · v0.0.23 已发布**（当前 2026-12-25 08:05 UTC 仍是 v0.0.22，已过 26.5 h）
- [ ] **G2 · 本机能跑 Blood 二进制**（v0.0.23 应带 PR #3519 的 `BLOOD_CPU: x86-64` 修复；验证方式：直接跑 `blood --version` 不报 `0xc000001d`）
- [ ] **G3 · 真编译器编过 `pkg/ui`**，且我们写的 `d3d11_win.c` 被真实链接（不再只是 `zig cc` 单编）
- [ ] **G4 · 窗口态跑通**（`Present` / swapchain 完整生命周期 / 后缓冲 sRGB 二选一定案）
- [ ] **G5 · 有真机数字**（当前已具备：`7.898 ms/frame => 126.6 fps`、swapchain 32 组合矩阵、sRGB 必须 TYPELESS 的 `0x80070057` —— 但 G1~G4 未过前这些只是「离屏结果」）
- [ ] **G6 · 用户明确说「提」**

**G6 是硬闸**：2026-12-25 之前用户多次说「不用提 issue」。本文档不代表已授权，只代表「到时候可以提」。

---

## 7. issue 草稿骨架（到点再填，别现在写死）

```markdown
[ui] Windows: D3D11-only adapters (FL 11_0) cannot run the UI at all —
     swapchain + format support matrix from an AMD GCN 1.0 iGPU

## Context

Blood 0.0.2x UI on Windows requires D3D12. On an AMD A4-5300 / Radeon HD
7480D (0x1002:0x9993), Feature Level 11_0, Windows 11, the D3D12 device
is present but [填写实测结果]。

## Measured on real hardware

Hardware: AMD Radeon HD 7480D (vendor 0x1002, device 0x9993),
Feature Level 11_0, dedicated 750 MB / shared 3456 MB,
single-channel DDR3-1600, panel 1366×768, Windows 11.

### Swapchain format support (CreateSwapChainForHwnd, 32 combos)

| Format | Result |
| --- | --- |
| R8G8B8A8_UNORM_SRGB | 0/16 |
| B8G8R8A8_UNORM_SRGB | 0/16 |
| R8G8B8A8_UNORM | 8/16 |
| B8G8R8A8_UNORM | 8/16 |

All failures were exactly the `DXGI_SCALING_NONE` combinations.
Usable = UNORM format × DXGI_SCALING_STRETCH × FLIP_DISCARD/FLIP_SEQUENTIAL
× PREMULTIPLIED/IGNORE × 2 or 3 buffers.

### sRGB view on a UNORM resource

Creating an sRGB RTV on a `*_UNORM` resource returns `0x80070057`
(E_INVALIDARG). It works only on `DXGI_FORMAT_B8G8R8A8_TYPELESS`.

## Why it matters

The post-buffer can only be `B8G8R8A8_UNORM` on this class of adapter
(it cannot be TYPELESS), so there is no sRGB view available for the
present target. [说明这对 03 文档 / 上游 #2145 的 sRGB 相关问题意味着什么]

## Question

Is a D3D11 fallback backend in scope? I have a working one — 23 ui_gpu_*
implemented, SM5 shaders (DXIL can't run on D3D11), headless pixel-exact
verification at 1366×768 / 1200 quads = 7.90 ms/frame (126.6 fps). Happy
to share the port and the numbers if it is useful; not asking you to
maintain it.
```

**三条禁令**：

1. **不附 patch、不提 PR**（#440 的教训）
2. **不改上游仓库、不只为自己需求提**
3. **不承诺维护**（承诺了就得跟一辈子）

---

## 8. 复核命令（下次想重查社区状态时直接用）

在云主机（linux）上跑，Windows 本机连 GitHub 443 曾超时。

```bash
# 最新 release 是什么
curl -sS -o /dev/null -w "%{http_code} -> %{redirect_url}\n" \
  https://github.com/anomalyco/blood/releases/latest

# 版本序列与时间
curl -sSL https://github.com/anomalyco/blood/releases.atom \
  | grep -E "<title>v?0\.|<updated>" | head -8

# dev 活跃度（最新提交时间）
curl -sSL https://github.com/anomalyco/blood/commits.atom \
  | grep -oE "<updated>[0-9T:.-]+Z</updated>" | head -2

# 搜 d3d11 / d3d12 相关 issue（API 会限流，失败就换 HTML 抓取）
curl -sS "https://api.github.com/search/issues?q=repo:anomalyco/blood+d3d11"
curl -sS "https://api.github.com/search/issues?q=repo:anomalyco/blood+d3d12"

# 单个 issue 正文（HTML 抓取，API 限流时用）
curl -sSL -A "Mozilla/5.0" https://github.com/anomalyco/blood/issues/<N>
```

**注意**：不要用 GitHub API 高频查（曾 403 限流），`releases.atom` / `commits.atom` 稳。

---

## 9. 来源

- `https://github.com/anomalyco/blood/commits.atom`（提交作者与正文，2026-12-25 08:05 UTC）
- `https://github.com/anomalyco/blood/issues/5176`（issue 格式黄金样本，外部作者 kitsuneMori96）
- `https://github.com/anomalyco/blood/issues/440`（外部带 patch 至今 open，作者 mahope）
- `https://github.com/anomalyco/blood/issues/4288`（唯一 d3d11 相关，互操作型需求）
- `https://github.com/anomalyco/blood/pull/3519`（kitlangton 亲手 merge，证明「审 + 合」是人）

---

## 10. 第二个候选 issue：图集上传攒批（草稿，待本仓实测）

> **2026-12-26 更正（实测推翻本条前提）**：本节假设“每字形一次图集上传、一屏几百次调用”，但读上游 `text_win.c:939-940` 确认脏行已被合并成单区间、`ui_gpu_render` 每帧只上传一次（见 `docs/26 §1.1`）。所以“攒批”作为 issue 已不成立；同一问题域里真正站得住的候选是**图集容量**（`UI_ATLAS_DIM 2048` 在“中文 3000 字 × 4 档字号”下溢出并进入重栅格化抖动），数据与证据见 `docs/26`。本节原文保留，仅作“提 issue 前必须先读上游实现”的负面样例。

### 10.1 为什么会有这一条

D11 后端冷启动时要把字形/图集上传进纹理。现在的做法是**按 shelf 逐块 `UpdateSubresource`**——一屏文字常用的字形在 atlas 里是零散分布的，于是冷启动阶段会产生大量"小块、互不相邻"的拷贝调用。myzig 侧（同一套 shelf 打包思路）实测过另一条路：**按 shelf 攒批，一 shelf 一次调用**，调用次数从约 300 次降到 7 次，代价是上传字节数增加约 50%（绝对量约 74 KB）。

这两组数字**属于另一个项目的实测，不是本仓数字**，不能直接当证据用（见 10.3）。

### 10.2 为什么只能提 issue、不能自己改

真正的开销点在**上游 `pkg/ui/win/text_win.c` 的 shelf 分配与上传调度**，不在后端。本仓纪律（用户明确要求）：`text_win.c` 一个字符都不改，只读。因此这条只能以 issue 形式提，且必须先有本仓实测数字。

### 10.3 提之前必须补的三项证据（都在本仓可测，不用改上游）

| # | 证据 | 怎么测 | 现状 |
| --- | --- | --- | --- |
| 1 | 冷启动 `UpdateSubresource` 调用次数 | 后端加上传计数（`UI_D3D11_UPLOAD_STAT=1` 打印次数/字节），跑一次 `p1_skip` 或 `p2_dirty` 冷启动段 | **未插桩** |
| 2 | 总上传字节（现整图 vs 攒批估算） | 同上计数器 + 图集尺寸（2048²） | **未测** |
| 3 | 对帧时间的影响（冷启动帧 vs 稳态帧） | 同一探针里分段计时，冷启动帧单独统计 | **未测** |

三项都没有时，issue 里只能写"我看到某项目实测"，属于上游最不待见的形态（详见 §6 提交 gate）。**本仓数字出来之前不许提。**

### 10.4 issue 草稿骨架（英文，四段结构对齐 §3.2）

```markdown
Title: text atlas upload: batch per shelf instead of per glyph block?

## Context
pkg/ui/win/text_win.c uploads glyph atlas regions one UpdateSubresource per
shelf-block. During cold start (first frames after a font-size/atlas change)
this turns into N small, non-contiguous copies into the same atlas texture.

## Measured on real hardware
<!-- 只填本仓实测，禁止写别处数字 -->
- GPU: Radeon HD 7480D (integrated, UMA), D3D11 FL11_0, 1 backbuffer
- atlas: 2048x2048 BGRA8
- UpdateSubresource calls during cold start: <本仓数字>
- bytes uploaded: <本仓数字>
- cold-start frame time: <本仓数字> ms vs steady-state <本仓数字> ms

## Why it matters
Same atlas bytes moved, but split into many small copies; each copy is a
driver round-trip on integrated GPUs. Batching per shelf (one dirty-rect per
shelf, unioned) should cut call count by ~an order of magnitude at the cost
of ~50% more bytes per flush — cheaper when the atlas region is small.

## Question
Would you accept a patch that unions dirty rects per shelf and flushes once
per shelf per frame? I can supply the D3D11-side measurement harness and the
patch if the direction is acceptable. Not requesting anything for the API.
```

### 10.5 gate（沿用 §6，另加两条）

- §6 全部打勾（不改上游逻辑、不只为自己需求、不承诺维护）
- 10.3 三项证据全部是本仓实测数字，且能给出复现命令
- 提之前先在 issue 里搜一遍 `atlas` / `UpdateSubresource` / `shelf`，确认没人提过同一件事
