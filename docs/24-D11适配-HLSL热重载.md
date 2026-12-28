# 24 · D11 适配：HLSL 热重载三接口（F3）

> 上游 `ref/ui_win.h:197-203`（master）新增了 3 个热重载 ABI，本后端此前**根本不存在这三个符号**
> ——Blood 程序在 D11 档调用 `ui_gpu_reload_shaders_async` 会直接链不上。
> 本篇记录把它们补齐的过程、与上游 D3D12 实现的差异、判据数字，以及过程中踩到的两个真坑
> （warning 误判成错误、destroy 与 worker 的 use-after-free 竞态）。

## 1. 契约（照上游原文，不改语义）

| 接口 | 语义 |
| --- | --- |
| `void ui_gpu_set_shader_ready_cb(UiGpu*, void (*cb)(void*), void *ctx)` | 注册"这次重载有结果了"的回调；回调在 worker 线程里、状态落地后调用 |
| `bool ui_gpu_reload_shaders_async(UiGpu*, const uint8_t *hlsl_src, uint64_t len)` | 拷一份源码进堆、起/唤醒 worker、置 `BUSY` 返回 true；参数非法/无设备/关停中返回 false |
| `uint64_t ui_gpu_shader_reload_status(UiGpu*, uint8_t *msg_out, uint64_t msg_cap)` | 打包返回 `gen_u32 | state<<32 | elapsed_ms_u16<<36 | msg_len_u12<<52`，state `0=IDLE 1=BUSY 2=OK 3=ERROR` |

`MAX_SHADER_SRC_BYTES = 8 MiB`、`D3DCOMPILE_OPTIMIZATION_LEVEL3`、`pInclude=NULL`（纯内存编译，
不读文件系统）、`pSourceName="shaders.hlsl"`、FXC 的 `error X3501`（入口不存在）当成
`MISSING` 而不是错误、`gen` 只在**结果落地时**自增（`BUSY` 那次不算）——全部与上游一致。

## 2. 与上游 D3D12 版的结构差异（只有一处）

上游的候选对象是**每窗口的 7 个 PSO**（`override_psos[]`），提交即生效。
本后端**没有 PSO、没有 InputLayout**（`IASetInputLayout(c, NULL)`，5 个 VS 只吃
`SV_VertexID`/`SV_InstanceID`），shader 挂在**进程级** `UiWinShared` 的 11 个槽上：

| 槽 | 入口（顺序固定） |
| --- | --- |
| `vs_quad/vs_tri/vs_glyph/vs_stroke/vs_image` | `quad_vs tri_vs glyph_vs stroke_vs image_vs` |
| `ps_quad/ps_vibrancy/ps_tri/ps_glyph/ps_stroke/ps_image` | `quad_fs vibrancy_fs tri_fs glyph_fs stroke_fs image_fs` |

因此：

1. 候选落在 `UiGpu`（每窗口），**换代在 UI 线程下一帧开头**（`ui_gpu_render` 里
   `shader_commit(g, g->shared)`，位置在 `ic_prefix` 裁剪之后、任何绘制绑定之前）。
   这么做的理由：D3D11 immediate context 是在飞命令共享的，worker 直接换槽容易撞上"帧里绑着
   即将 Release 的对象"；推迟到帧首只有 UI 线程在换，边界干净。
2. 只换**这份源码里真的定义了的入口**，其余槽保留基线（`NULL` 候选直接跳过），
   所以"只写 `quad_vs`/`quad_fs` 的最小源码"不会把 tri/glyph/stroke/image 打空。
3. 配对规则镜像上游 `k_ui_pso_specs`：`quad_fs|vibrancy_fs` 需要 `quad_vs`；
   `vs_quad` 需要 `quad_fs` 或 `vibrancy_fs`；`tri/glyph/stroke/image` 必须 vs+ps 成对；
   一条入口都没有 → `no supported shader entry points found`。
4. **编译目标是 `vs_5_0`/`ps_5_0`，不是上游写的 5.1**：本机 `d3dcompiler_47.dll` 只能编 SM5，
   且 D3D11 FL11_0 设备本来就不收 5.1 的 DXBC（`docs/README` 术语表 SM5/SM6 一条）。

## 3. 判据与实测数字（`verify/p6_shader_reload.c`）

headless 320×240、8 个不透明 quad、`UI_D3D11_SKIP_STATIC=0`（每帧真画）。一次实跑：

| 判据 | 内容 | 实测 |
| --- | --- | --- |
| C1 | 重载 `ref/shaders.hlsl` 原文（33,984 B）→ `OK`、`gen` +1、msg 非空、**生效后整屏 `px_diff=0`** | `state=OK gen=1 ms=1420 msg="Shaders reloaded (1420 ms)" px_diff=0` |
| C2 | 语法错误源码 → `ERROR`、msg 非空、**画面不变（旧 shader 继续用）** | `state=ERROR msg="error X3000: unrecognized identifier 'this_is_not_hlsl'" px_diff=0` |
| C3 | 只定义 `quad_vs`+`quad_fs`（全屏纯红）→ `OK`、**整屏变红** | `center=BGRA(0,0,255,255) red_px=76800/76800` |
| C5 | 回调对账：三次状态落地 = 三次回调 | `cb_count=3` |
| C4 | `reload` 刚发出就 `ui_gpu_destroy` → 不崩不挂 | `destroy_ms=39.1`（上限 5000） |

连跑 5 次：`5/5 RESULT PASS total_fail=0`（C4 是竞态判据，单跑一次不算数）。

C1 的 1420 ms 是 `-O3 + SM5` 下把 11 个入口全部重编一遍的真实耗时（另一跑 2280 ms，
2 核机上下浮动大）。它发生在 worker 线程，UI 线程只付 `shader_commit` 的几次指针交换。

### 3.1 2026-12-26 复跑（着色器表扩到 13 入口后，新增 C6）

ClearType 采样侧给表里加了 `glyph_ct_vs` / `glyph_ct_fs`，热重载表随之从 5 VS / 6 PS 变成 6 VS / 7 PS。这带来一个必须亲眼确认的问题：**拿一份没有这两个入口的旧 HLSL 去热重载，会不会整批拒载**。

机制（`src/win/d3d11_win.c`）：`compile_hlsl_entry` 把 FXC 的 `X3501`（入口不存在）单独识别成 `UI_COMPILE_MISSING`，只有真语法错误才算 `UI_COMPILE_ERR`；`MISSING` 的入口留空槽、创建对象时跳过、**保留基线**。配对检查只在“只给一对中的一个”时报错（上游同款策略）。

实测（新增判据 C6：把 `ref/shaders.hlsl` 里两个 CT 入口整个函数删掉再喂，`removed=2`）：

| 判据 | 实测 |
| --- | --- |
| C1 同源码重编 | `state=OK gen=1 ms=2407 src_bytes=39988 px_diff=0` |
| C2 坏源码 | `state=ERROR msg="error X3000: unrecognized identifier 'this_is_not_hlsl'" px_diff=0` |
| C3 最小 override | `center=BGRA(0,0,255,255) red_px=76800/76800` |
| **C6 缺 CT 入口的旧 HLSL** | `state=OK gen=4 ms=2024 removed=2 px_diff_vs_C1=0` —— 重载成功、其余入口全换新、画面回到原基线 |
| C5 回调对账 | `cb_count=4`（C1+C2+C3+C6） |
| C4 在飞时 destroy | `destroy_ms=161.4`（上限 5000） |

结论：**旧 HLSL 热重载不会踩坑，不需要放宽任何策略**。仍在的唯一边界是“只写一个 CT 入口、另一个不写”——那种情况整批拒绝并报 `glyph_ct_fs requires matching glyph_ct_vs`，属于故意保留的保护。

与此同时 C1 的耗时从 1,420 ms 涨到 2,407 ms，原因是入口从 11 个变成 13 个（多两个 SM5 全量编译），仍全在 worker 线程，UI 线程只付指针交换。

## 4. 踩到的两个真坑

### 4.1 warning 被当成错误（原样重载直接报 ERROR）

第一版 `compile_hlsl_entry` 照"有 err blob 就是失败"写，结果原样重载 `shaders.hlsl` 得到：

```
state=ERROR msg="shaders.hlsl(169,5): warning X4000: use of potentially uninitialized variable (shadow_rounded_box)"
```

FXC 在**成功**时也可能回 err blob（只有 warning）。上游的判据是
`if (SUCCEEDED(hr) && code) return OK;`——先看 `hr`，再看 blob。改成同一顺序后
warning 不再妨碍成功，C1 才转 PASS。

### 4.2 destroy 与 worker 的 use-after-free（0xC0000005，时有时无）

现象：加一行 `printf` 就不崩、去掉就崩——典型时序竞态。

根因：`ui_gpu_destroy` 原来是**先** `release_gpu_objects(g,true)`（内部 `shared_release`，
refcount 归 0 就 `shared_destroy` + `free(s)`）、**后**才 join worker。worker 醒来后第一件事是
`s = g->shared; shared_retain(s);`，如果这中间 UI 已经把 `UiWinShared` 释放掉，它就是
对已释放内存做 `AcquireSRWLockExclusive` → AV。

修法：`shader_shutdown_join(g)` 提到 `ui_gpu_destroy` 的**最前面**（`if (!g) return;` 之后），
先停 worker 再释放任何 GPU 对象；另在 worker 里加一道兜底
（`if (s && !s->device)` → 按 ERROR 落地，不碰任何 D3D 对象）。
修完连跑 5 次全绿，`destroy_ms` 从 557–681 ms 降到 39 ms（worker 被 shutdown 及时唤醒，
不用把 11 个入口编完）。

## 5. 回归（同一份源码重编全部探针）

| 探针 | 结果 | 关键数字 |
| --- | --- | --- |
| `p1_skip`（M1） | ALL PASS | skip path 仍绿 |
| `p2_dirty`（M2） | ALL PASS（含 J2） | `partial=0.036 ms full=0.151 ms drop=76.2%`（阈值 70%） |
| `p3_state`（M3） | ALL PASS | PNG / 图集整表重传 / resize 全绿 |
| `p5_fence`（F1+F2） | PASS | `total_fail=0`，PNG 外部解码 `delta=(-1,-1,0,0)` / `(0,0,0,0)` |

注意 `p2_dirty` 的 J2 这次是 PASS，而 `docs/23 §4` 记录的是 FAIL：两次的 `full` 分别是
0.077 ms 和 0.151 ms，`partial` 一直在 0.035–0.042 ms。**这台 2 核机的 full 帧抖动接近 2 倍**，
70% 的阈值正好卡在抖动区间里——`docs/23 §4` 的结论（阈值与基线脱钩）不变，
只是这一跑恰好过了。真要稳定，得把阈值改成"相对基线取绝对值",不在本轮范围。

> **2026-12-26 补记**：J2 判据已按"相对 + 绝对"双条件改写（`verify/p2_dirty.c`：`partial p50`
> 必须同时 <= `full p50 × 0.60` 且 <= `0.060 ms`，并额外打印两侧 `p90/p10` 抖动比）。
> 上表"阈值 70%"是改动前的旧口径。修订后重编重跑 4 次全 PASS：
> `ratio 0.24–0.26`、`partial 0.036–0.039 ms`、`full 0.151–0.153 ms`、`drop 74.2–76.5%`。

## 6. 复现

```powershell
# 编译（缓存目录必须显式给，SYSTEM 账户下默认缓存不可写）
$env:ZIG_LOCAL_CACHE_DIR='<repo>\.zig-local'
$env:ZIG_GLOBAL_CACHE_DIR='<repo>\.zig-global'
zig cc -O2 -I <repo>\src -I <repo>\src\win `
  -o <repo>\build\p6_reload.exe `
  <repo>\verify\p6_shader_reload.c <repo>\verify\text_stub.c `
  <repo>\src\win\d3d11_win.c -ld3d11 -ldxgi

# 跑（C4 是竞态判据，至少连跑 5 次看有没有 0xC0000005）
1..5 | ForEach-Object {
  $p = Start-Process <repo>\build\p6_reload.exe -NoNewWindow -Wait -PassThru `
       -RedirectStandardOutput "<repo>\build\p6_$_.txt" `
       -RedirectStandardError "<repo>\build\p6_err_$_.txt"
  "run $_ exit=$($p.ExitCode)"
}
```

## 7. 仍缺的（不在本篇范围）

- `ui_gpu_debug_error_count` 恒 0（D3D11 无 InfoQueue，设计取舍）。
- `crash_dump_install_ex` 未接进 Blood 程序本体。
- `smoke.exe` 窗口会话超时（`docs/20 §6`）仍未查明，窗口态真程序验收被它挡着。
- 图集 2048²→4096² 未实测。
- `src/win/ui_win.h` 只是从 0.0.23 快照**补了这 3 个声明**（其余 master 新增的 shell 接口
  如 `blood_win_set_window_opacity`、`ui_win_debug_error_count` 等不属于后端，没搬）。
