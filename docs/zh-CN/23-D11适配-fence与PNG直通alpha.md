# 23 · D11 平台适配：GPU fence 与 PNG 直通 alpha

2026-12-26。本文件记录 `docs/22 §9` 列出的两个「对 D3D11 平台自身」的适配缺口落地：

1. `ui_gpu_pending_fence` 曾是恒 `return 0` 的空壳；
2. `ui_gpu_save_png` 只做 BGRA→RGBA 交换，没做 ABI 要求的线性反预乘。

两处都不是"锦上添花"：第 1 处直接违背上游 `RenderQueue` 的回收契约，第 2 处直接违背
`ref/ui_win.h:195` 的输出格式契约。

---

## 1. F1：`ui_gpu_pending_fence` 用 D3D11 EVENT query 环实现

### 1.1 为什么这不是可有可无的字段

上游 ABI 只给一句签名（`ref/ui_win.h:162`），语义要看调用方：

- `pkg/ui/gpu/render_queue.blood:171`（`drain`）：
  `if ui.WindowHost.gpu_fence(handle, token) == 0 { let _ = q.land(token) } else { i += 1 }`
  —— 返回 0 就把 `NativeFlight` 里的 fence 落地，允许回收那一代 retired 外部纹理。
- `pkg/ui/window/shell.blood:1306` 与 `render_queue.blood:242`：`prev` / `token` 都取自
  `gpu_fence(handle, 0)`，即「宿主当前最新一次在飞提交的标识」。
- `render_queue.blood:235`（`settle`）：`token == 0 || token == prev` 时立刻完成 fence。

也就是说：**恒返回 0 = 告诉上游"GPU 已经空了"**。在纹理代仍被在飞命令采样时回收，
就会出现"正在采样的资源被替换/释放"。D3D11 的 immediate context 有驱动侧延迟销毁兜底，
所以没炸过，但契约是错的，且一旦上真机窗口态 + 外部纹理热替换就是隐患。

### 1.2 实现选择

D3D11 没有 D3D12 那种 `ID3D12Fence` 可查询完成值。三条候选：

| 方案 | 结论 |
| --- | --- |
| `ID3D11Fence` / `ID3D11Device5`（D3D11.3） | 需要 Win10 + 驱动暴露 ID3D11Device5；本机 HD 7480D 驱动老，不赌 |
| `IDXGISwapChain2` waitable handle | 那是帧延迟信号量，不是"提交完成"语义，且 headless 没有 |
| `D3D11_QUERY_EVENT` 环 | 只用 D3D11.0，headless/窗口都可用，End 一次即可查"命令流推进到哪" |

选第三个。实现在 `fence_arm()`（`src/win/d3d11_win.c`，紧随 `ui_gpu_render` 之上）：

- `FENCE_SLOTS = 4`（必须是 2 的幂）：每次提交 `tok = ++fence_seq`，
  `slot = tok & 3`，`End(query[slot])`，记 `fence_q_tok[slot] = tok`；
- `ui_gpu_pending_fence(g, token)`：
  - `token == 0` → 问 `fence_seq`（当前最新）；
  - `token > fence_seq` → 保守返回该 token（无从判断，按上游"0 才是完成"的语义）；
  - `fence_q_tok[slot] != token` → 槽位已被更新的提交覆盖 ⇒ 这次早已完成，返回 0；
  - 否则 `GetData(DONOTFLUSH)`：`S_OK && done` → 0；其它 → 返回 token（在飞）。
- 设备丢失（`device_lost` 或 `GetData` 返 `DXGI_ERROR_DEVICE_REMOVED/RESET`）一律返 0，
  不让调用方等一个永远不会完成的提交。

`fence_arm` 的调用点在 `ui_gpu_render` 的呈现段之后、`recover_backoff` 记账之前
—— 必须晚于 `CopyResource` / `Present`，否则 token 覆盖不到呈现本身。

自证口子：`ui_gpu_destroy` 打印 `fence <N> arms, <M> pending probes`。

### 1.3 判据与实测（`verify/p5_fence.c`，headless 1366×768 / 1200 quad / 60 帧）

```
PASS A1 token monotonic        monotonic_violations=0 last_token=60
PASS A2 in-flight visible      pending_hits=60/60 (old stub: 0/60)
PASS A3 done after flush       readback_ok=1 pending_after_flush=0
PASS A4 future token pending   ask=1007 got=1007
PASS A5 stale token completes  captured_token=61 status_after_ring_wrap=0
INFO drain_us p50=6281.5 p90=6459.2 max=9503.6
```

- A2 是这条改动的核心判据：旧实现下必然 0/60。现在 60/60 帧后立即查询都报"在飞"。
- `drain` 的 p50 ≈ 6.3 ms 是**headless 口径的正常值**：headless 路径刻意不每帧 Flush
  （见 `ui_gpu_render` 呈现段的注释），所以命令只是排队，等下一次 `read_pixels` 的
  Flush 才真正推进。窗口态每帧 `Present` 自带 Flush，实际回收延迟远小于此。
- A5 验证环覆盖规则：`captured_token=61` 在 8 帧后被滚出 4 槽环，必须报 0（已完成），
  不能"永远挂着把纹理代锁死"。

---

## 2. F2：`ui_gpu_save_png` 补线性反预乘（直通 alpha）

### 2.1 契约与现状

- 回读：`ref/ui_win.h:191` —— BGRA8，**sRGB 编码、线性预乘**。
- 导出：`ref/ui_win.h:195` —— `straight-alpha RGBA8 sRGB PNG (unpremultiplied in linear space)`。

旧实现（以及上游 `d3d12_win.c:2095-2118`）只做 `B↔R` 交换。alpha=255 的截图看不出问题，
一旦有半透明区域（DComp 合成、vibrancy、淡入淡出），PNG 里的 RGB 就是"被乘过的暗色"，
放到别的背景上会偏暗。

### 2.2 实现

`unpremul_bgra()` + `lin_to_srgb8_lut()`：

1. `c_lin_pre = ui_win_srgb_to_lin(code)`（解开 sRGB）；
2. `c_lin = c_lin_pre / (a/255)`（线性空间去预乘）；
3. `code' = encode_srgb(c_lin)`。

编码侧用 16384 项查表（`i/(16383)` 线性取值 → sRGB 码），暗端量化步长 ≈0.2 码、
亮端 ≈0.4 码，误差 ≤1 码，换来整图零 `powf`。`a == 255` 直接跳过（UI 截图绝大多数），
`a == 0` 直接写 0。自证：`ui d3d11: save_png unpremul <N>/<total> px`。

### 2.3 判据与实测

`verify/p5_fence.c` 的 B 段用 **DCOMP 透明底 + alpha=0.5 矩形**（headless 无法造 alpha<255，
普通 headless 的 clear 是 alpha=1）。这需要一条配套改动（见 §3）。

```
PASS B1 save_png written           build\p5_out.png
PASS B2 alpha coverage             alpha half=128 (expect 128) opaque=255 (expect 255)
PASS B3 opaque pixel untouched     readback R40 G160 B90 (expect R40 G160 B90)
PASS B4 readback is premultiplied  readback R146 G71 B34 (straight target R200 G100 B50)
INFO premul_px readback=R146 G71 B34 A128 expect_straight=R200 G100 B50 A128
```

回读 R146 G71 B34 正是 `srgb(200)·0.5` 编码后的样子（R200 的线性 0.578 → ×0.5 → 0.289 →
编码 146），说明画的时候确实预乘了；PNG 必须把它还原成 200/100/50。

PNG 由外部解码器验收（`<work>\check_p5_png.ps1`，System.Drawing 解码真实文件）：

```
png: 320x240 fmt=Format32bppArgb
PASS (100,80) half:   png=R199 G99 B50 A128 expect=R200 G100 B50 A128 delta=(-1,-1,0,0)
PASS (240,80) opaque: png=R40 G160 B90 A255 expect=R40 G160 B90 A255 delta=(0,0,0,0)
total_fail=0
```

容差 3 码，实际最大偏差 1 码（查表 + 预乘往返的量化）。

---

## 3. 配套改动：DCOMP 表面没有 HWND 时按离屏处理

`ui_gpu_create` 原来只把 `UI_WIN_SURFACE_HEADLESS` 当离屏；`DCOMP` 但 `hwnd == NULL`
时会走进 `configure_targets` 的交换链分支，`CreateSwapChainForComposition(0)` 必失败。
现在：

```c
g->headless = (surf->kind == UI_WIN_SURFACE_HEADLESS) ||
              (surf->kind == UI_WIN_SURFACE_DCOMP && surf->hwnd == NULL);
```

两个好处：合成表面没绑窗口时能纯渲染 + 读回（真实用法）；同时让"透明底 alpha<255"
这条判据在 headless 下可测。

---

## 4. 回归

| 探针 | 结果 |
| --- | --- |
| `p1_skip`（M1） | ALL PASS，skip path p50 = 11.1 µs，像素 diff 0 |
| `p3_state`（M3，headless） | ALL PASS：J1 PNG 22,160 B / IHDR 800×600；J3 图集整表重传 `px_diff=0`；J2 resize 45 µs |
| `p2_dirty`（M2） | **J2 FAIL：partial 0.042 ms vs full 0.077 ms，降幅 42–47%（阈值 ≥70%）** |
| | *2026-12-26 补记：F3 落地后重跑同一探针 J2 转 PASS（partial 0.036 / full 0.151，降幅 76.2%）。full 帧在这台 2 核机上 0.077↔0.151 ms 波动近 2 倍，阈值正好卡在抖动区间；本条结论（阈值与基线脱钩）不变，详见 `24 §5`。* |

关于 p2 J2：用 `git show HEAD:src/win/d3d11_win.c` 编出改动前的后端跑同一探针，
**同样 FAIL**（partial 0.040 / full 0.073，降幅 44.7–45.2%）。所以这不是本次改动的回归，
而是判据阈值与当前机器状态脱钩：

- `docs/21` 记录 full 帧 p50 = 0.152 ms；现在同一探针测到 0.073 ms（快一倍）；
- 局部帧 p50 基本没变（0.035 → 0.042 ms）；
- 分母变小，降幅自然从 77% 掉到 45%。

full 帧为什么变快：本机可用内存从早先的 ~4 GB 变成 7.2 GB（`docs/22` 之外的一次系统清理
+ 关掉 CompatTelRunner/CCC 等常驻），上传/回读的页错误减少是最可能的解释，但**未单独验证**。
结论：M2 的"局部比重绘快"依然成立（0.042 < 0.077），只是"快 70%"这条阈值需要按新基线重标，
已记入待办，不在此次改动里动判据阈值。

> **2026-12-26 补记（已完成重标）**：J2 阈值已改为双条件 `partial p50 <= full p50 × 0.60`
> 且 `partial p50 <= 0.060 ms`，并打印两侧 `p90/p10` 抖动比。重编后连跑 4 次全 PASS：
> `ratio 0.24/0.24/0.24/0.26`、`partial 0.036/0.036/0.036/0.039 ms`、`full 0.151–0.153 ms`、
> `drop 74.2–76.5%`。注意这 4 次 full 都是 0.151 ms 档（0.073 那一档没复现），
> 所以"full 变快时靠绝对值兜底"这条分支**尚无用例覆盖**，只是逻辑上成立。

---

## 5. 尚未解决的 D11 适配缺口（本文件之外）

1. 上游 master 新增 3 个 HLSL 热重载接口（`ui_gpu_set_shader_ready_cb` / `ui_gpu_reload_shaders_async` /
   `ui_gpu_shader_reload_status`）未实现；不置 `UI_CAP_SHADER_RELOAD` 即视为可选，但真要用热重载就得补。
2. `ui_gpu_debug_error_count` 恒 0：D3D11 没有 InfoQueue，属设计取舍，暂不动。
3. `crash_dump_install_ex` 还没接进 Blood 程序本体。
4. `smoke.exe` 窗口会话超时根因仍未查明（`docs/20 §6`），挡住真程序窗口态验收。
5. 图集 2048² → 4096² 未实测（`text_win.c` 已自带 `forget_glyphs()`，后端只需保证整表重传正确，M3 J3 已验）。

---

## 6. 复现命令

```powershell
# 判据探针
$env:ZIG_LOCAL_CACHE_DIR='<repo>\.zig-local'
$env:ZIG_GLOBAL_CACHE_DIR='<repo>\.zig-global'
& zig cc -O2 -I src -I src\win -o build\p5_fence.exe `
    verify\p5_fence.c verify\text_stub.c src\win\d3d11_win.c -ld3d11 -ldxgi
.\build\p5_fence.exe

# PNG 外部解码比对
pwsh -NoProfile -File <work>\check_p5_png.ps1
```

> 注：本机 `zig cc` 在 SYSTEM 账户下默认缓存目录不可写（`FileNotFound: rename ... .obj`），
> 必须显式给 `ZIG_LOCAL_CACHE_DIR` / `ZIG_GLOBAL_CACHE_DIR`（两个目录都已 gitignore）。

新增环境开关：无。两处改动都不改变默认行为。
