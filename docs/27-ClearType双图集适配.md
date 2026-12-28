# 27 - ClearType 双图集 ABI：差距清单与适配计划（工单）

- 时间：2026-12-26 13:0x（本地）
- 触发：`ref/` 第二次同步时发现上游 master 在当天 12:0x–12:34 合入 ClearType 双图集，本仓后端未跟。
- 状态：第 1 步（`ref/` 同步）、第 2 步前置门槛（dual-source 探针，§3.1）、第 2 步本体（符号/overlay/惰性伴随图集/上传通路，§7）均已完成，C1–C4 PASS；**采样通路（第 4 步）未做**，画面输出仍与旧版逐字节相同。

## 1. 上游这次到底加了什么

`ref/NOTICE.md` 有完整哈希表，这里只列与后端相关的部分。

| 契约面 | 形态 | 本仓现状 |
| --- | --- | --- |
| `void ui_gpu_refresh_cleartype(void)` | **全局函数，无 `UiGpu*` 参数**；重读 SPI 的字体平滑设置与 `BLOOD_UI_CLEARTYPE` 环境变量 | **未导出**（唯一缺的 `ui_gpu_*`） |
| `UiWinSurface.is_overlay` | 结构体新增字段；overlay 表面禁用 ClearType，伴随图集 0 字节 | 未读 |
| `ui_text_set_cleartype(t, bool)` | 开关；切换会让已缓存字形失效 | 未调用 |
| `ui_text_atlas_rgba(t)` | RGBA8 伴随图集（2048²，惰性） | 未上传 |
| `ui_text_take_dirty_rgba` / `ui_text_mark_dirty_rgba_range` | 伴随图集的脏行区间（与 A8 图集同构） | 未接 |
| `ui_text_set_ct_mask(t, bits, cap)` | 每 `GlyphInst` 1 bit，标记该字形可走 ClearType | 未传 |
| `ui_text_has_icon_glyph` | 图标字形判定 | 未用 |
| `shaders.hlsl` 双源字形管线 | 3x1 ClearType + gamma 空间解析逆 + `draw_pad` 打包对比度/BGR | 未移植（SM5 头需重生成） |

参考实现：上游 `pkg/ui/win/d3d12_win.c`（+2430/−281 行），关键接线点 —— `ui_gpu_refresh_cleartype` 定义在 234 行、`is_overlay` 判定在 3328 行、`set_ct_mask` 在 3343/3352 行、`atlas_rgba` + `take_dirty_rgba` 在 3506–3510 行。

## 2. 设计草案（D11 侧）

**2.1 纹理与视图**
- 新增 `atlas_tex_rgba`（`DXGI_FORMAT_R8G8B8A8_UNORM`，2048²，16 MB）+ `atlas_srv_rgba`。
- **惰性创建**：仅当 `ui_text_atlas_rgba()` 首次返回非 NULL 时才建；`is_overlay` 为真时永不创建。
- `upload_atlas_rgba_rows(y0, rows)` 与现有 `upload_atlas_rows` 同构（box 上传、`SrcRowPitch = UI_ATLAS_DIM * 4`）。

**2.2 每帧**
- `ui_text_begin_frame()` 之后按 `ct_allowed` 调 `ui_text_set_cleartype`。
- 形状前 `ui_text_set_ct_mask(g->text, g->ct_bits, MAX_GLYPHS)`，形状后清空（与 d3d12 一致）。
- `render` 里：`any_ct_glyph` 时取 `ui_text_atlas_rgba`，`take_dirty_rgba` 有脏才上传一次。

**2.3 采样分支**
- `GlyphInst.clip_ix` 的低位已用于 clip 槽，ClearType 位不能挤进去 —— 用 `ct_bits` 按 `GlyphInst` 序号索引，在填 vertex 时决定 `t3.uv / t4.uv` 走哪张图集。
- shader：双图集 + `draw_pad` 打包参数（对比度 1000..2200、BGR bit16）。SM5 目标不变（`vs_5_0`/`ps_5_0`），用 `tools/gen_shaders.c` 重新生成字节头。

**2.4 全局状态**
- `ui_gpu_refresh_cleartype()` 无 `UiGpu*`，故 ClearType 参数存文件级静态（与上游 d3d12 同做法），下一次 `render` 生效。

## 3. 判据（先定后写，避免"看起来对"）

| 编号 | 判据 | 手段 |
| --- | --- | --- |
| C1 | `ui_gpu_refresh_cleartype` 符号存在且可调用 | 链接探针直接引用该符号并跑一次，exit 0 |
| C2 | overlay 表面 0 字节伴随图集 | `is_overlay=true` 建 GPU，形状一段中文后 `ui_text_atlas_rgba()` 返回 NULL |
| C3 | 非 overlay + ClearType 开：伴随图集非空且水位与 A8 图集同量级 | 复用 `verify/atlas_cap.c` 的扫描法，统计 RGBA 图集 high_water |
| C4 | 每帧伴随图集上传次数 ≤1、字节 = 行数×2048×4 | 后端 env 开关打计数 |
| C5 | ClearType 开/关的像素差异落在字形边缘（不是整屏） | 同一帧两次渲染回读 diff，差异像素必须全部落在字形包围盒内 |
| C6 | 关掉 ClearType（或 overlay）时输出与当前版本逐字节相同 | 现有 A6/A7 判据回归 |

**C1 是硬门槛**：本机若无法编出 dual-source 混合所需的最小 shader，后面的都白做。

### 3.1 前置探针实测（2026-12-26 15:0x 本地，**已通过**）

探针 `verify/p7_dualsrc.c`：8×8 `R8G8B8A8_UNORM` 离屏 RT，PS 固定输出 `t0=(0,0,0,0)`（预乘黑墨）、`t1=(0.5,0.5,0.5,1)`（50% 覆盖），四种模式读回（设备 FL `0xB000` = 11_0，`ps_5_0` 520 B）：

| 模式 | 混合配置 | 实测 | 判定 |
| --- | --- | --- | --- |
| A 仅清绿 | — | `R=0 G=255 B=0 A=255` | 清屏/回读通路 OK |
| B 画但不混合 | `OMSetBlendState(NULL)` | `R=0 G=0 B=0 A=0` | `t0` 到达 RT |
| C **上游 ClearType 原样配置** | `Src=ONE / Dest=INV_SRC1_COLOR / SrcA=ZERO / DestA=ONE` | `R=0 G=128 B=0 A=255` | **`t1` 被混合器读取** ← 门槛 |
| D `SRC1_COLOR` 当源因子 | `Src=SRC1_COLOR / Dest=ZERO` | `R=0 G=0 B=0 A=0` | 见下，属预期 |

**结论：`DUALSRC=OK`** —— HD 7480D / FL 11_0 支持 dual-source blending，`SV_Target1` 可作为混合因子参与运算，**上游 ClearType 管线在本机可原样移植**，不必退到"三次 pass / alpha 近似"的替代路径。

**同时纠正一条上一版的误判**（很重要，别再踩）：早先版本把探针写成 `Src=SRC1_COLOR / Dest=ZERO` 再断言"应当得到 `t1` 的颜色"，读出黑色后判为 `DUALSRC=NO`。这是**探针的语义错误**：`SRC1_COLOR` 是**混合因子**，乘的是**源颜色**（`t0` = 黑），所以结果必然是黑；`t1` 本身从不作为颜色输出。D11 的 dual-source 正确用法只有上游那一种：**源色走 `t0`，`t1` 只作为 `INV_SRC1_*` 之类的因子去衰减目标**。判据必须照上游的真实配置写，不能自己发明组合。

另外两条环境事实（供后续判据复用）：`D3DCompile(ps_5_0)` 接受 `struct { float4 t0 : SV_Target0; float4 t1 : SV_Target1; }` 并生成 `dcl_output o0/o1` 两路输出（`D3DDisassemble` 已核对）；`CreateBlendState` 对 `INV_SRC1_COLOR` 不返回失败。

> 探针踩坑：`near()` 不能用作函数名（Windows 头里 `near`/`far` 是遗留关键字宏），改名 `close_to()`；读回缓冲是 `R8G8B8A8_UNORM`，内存序是 **R,G,B,A**（不是 BGRA），打印时必须显式标通道名，否则会把"红"读成"蓝"。

## 4. 已知风险 / 未知

1. ~~**dual-source blending 在 FL 11_0 / HD 7480D 上是否可用未验**~~ → **已验，可用**（见 §3.1，`DUALSRC=OK`）。原担忧作废，仍保留一条注意：本机**只支持"上游那一种"用法**（`t0` 出源色 + `t1` 作目标衰减因子），自创的 `SRC1_*` 组合别指望能出颜色。
2. **SM5 vs 上游默认 DXIL**：我们一直是 `vs_5_0/ps_5_0`（`d3dcompiler_47`），上游默认 SM6。ClearType 的 gamma 逆解若用了 SM6 才有的指令，需要手工降级。
3. **显存**：伴随图集 16 MB，本机 UMA 768 MB 可接受；但它和 A8 的 4 MB 叠加后，`docs/26` 的容量结论仍成立（伴随图集与 A8 同尺寸同语义，行数一致）。
4. **`ui_text_set_scale` 会让两张图集同时失效**（`atlas_full` 是文本对象级状态），所以 scale 抖动时重栅格化成本翻倍——这是上游设计，不改。

## 5. 顺序（不跳步）

1. ~~前置探针：dual-source blending 最小可行验证（C1 门槛）~~ → **已过，`DUALSRC=OK`**（§3.1，`verify/p7_dualsrc.c`）。
2. 符号与结构体对齐：导出 `ui_gpu_refresh_cleartype`、读 `is_overlay`、惰性建 RGBA 图集（此时还不采样）。**已落地，见 §7**（测试树搭法与四个坑见 §8）。
3. 上传通路：`take_dirty_rgba` → `upload_atlas_rgba_rows`，加 C4 计数。**已随第 2 步一并通（§7，C4 PASS）**。
4. 采样通路：`ct_bits` + shader 双图集分支 + 重新生成 SM5 头。
5. 判据 C2–C6 全跑，回归 A1–A8。
6. 文档与 README 状态更新；公开仓同步仍按用户指示暂缓。

## 6. 明确不做

- 不把 A8 图集改成 4096（上游用双图集解决容量，见 `docs/26`）。
- 不移植上游 `shell_win.c` 侧新增（`blood_win_system_appearance` / `ui_win_wheel_delta_pt` / `BLOOD_WIN_TITLEBAR_NO_F11` / `UI_BUTTON_*`）——那是 shell，不是 GPU 后端。
- 不在本仓改上游 `text_win.c`（只读，问题走上游 issue）。
- **不做第 6 项的分帧上载实现**（2026-12-28 决定）：代价已测清（§12），稳态占用已测清（`31`）。名字上它仍是「未做」，但**触发条件是硬的**：只有当 RGBA 伴随图集自己变成瓶颈（例如上游把双图集放到 4096 → 64 MB）时才实现；2048² 下首帧那 31 ms 落在窗口出现之前，属启动延迟而不是掉帧，一次性传完即可。真到那天要连带做「先传后画 + 按行遮画」，否则未上传行的字形会整字隐形（§12 第 4 条）。

## 7. 第 2 步落地记录：符号 + overlay + 惰性伴随图集（2026-12-26 15:1x 本地）

代码只动 `src/win/d3d11_win.c` 一个文件，全部新代码在 `#if UI_HAVE_CLEARTYPE_ABI` 里；哨兵是头里的 `BLOOD_WIN_TITLEBAR_NO_F11`（0.0.23 的 `ui_win.h` 没有它），所以**旧工具链上整块被编掉**，仍是原来的 A8 单图集后端。

落地内容：

1. `void ui_gpu_refresh_cleartype(void)` —— 与上游 d3d12 同语义：`SPI_GETFONTSMOOTHING` / `SPI_GETFONTSMOOTHINGTYPE` / `SPI_GETFONTSMOOTHINGCONTRAST`（clamp 1000..2200，0 → 1400）/ `SPI_GETFONTSMOOTHINGORIENTATION`（记 BGR）+ `BLOOD_UI_CLEARTYPE`（0 强关 / 1 强开含 headless）。配置存文件级静态 + `SRWLOCK`，下一次 `render` 生效。
2. `is_overlay` 从 `UiWinSurface` 读入 `g->is_overlay`，overlay 表面永不建伴随图集。
3. `ensure_atlas_rgba()` —— 惰性建 2048² `R8G8B8A8_UNORM` + SRV，条件：非 overlay **且** `ui_text_atlas_rgba()` 已非 NULL。
4. `upload_atlas_rgba_rows()` —— 与 A8 版同构，`SrcRowPitch = UI_ATLAS_DIM * 4`，并累计 `atlas_rgba_uploads` / `atlas_rgba_rows`。
5. 每帧：`render` 里按 `!is_overlay && env!=0 && kind!=DCOMP && (env==1 || (!headless && os_en))` 决定 `ct_frame`，先 `ui_text_set_cleartype`，形状前 `ui_text_set_ct_mask(ct_bits, MAX_GLYPHS)`、形状后 `set_ct_mask(NULL,0)`；取 `take_dirty_rgba` 后上传一次。
6. 自证出口：`UI_D3D11_CT_TRACE=1` 打开关决策与形状后伴随图集指针；`UI_D3D11_ATLAS_STAT=1` 在 `ui_gpu_destroy` **释放之前**打 `overlay/tex/uploads/rows`。

判据结果（`verify/p8_ctatlas.c`，600 个 CJK 字 @14px、headless、`BLOOD_UI_CLEARTYPE=1`）：

| 判据 | 实测 | 结论 |
| --- | --- | --- |
| C1 符号存在可调用 | dev `bench/ui` 链接通过（此前唯一未定义符号就是 `ui_gpu_refresh_cleartype`） | PASS |
| C2 overlay 0 字节伴随图集 | overlay 面：`rgba_ptr=NULL`、`uploads=0 rows=0`，同面 A8 `a8_high=73` 正常出字 | PASS |
| C3 非 overlay 伴随图集非空 | `rgba_high=74`（A8 = 73，同量级）、`rgba_ink=114,716` 像素 | PASS |
| C4 每帧 ≤1 次上传 | 首帧 `uploads=1 rows=2048`（= 16 MB，上游 fresh 分配就是整表脏），后续帧只传脏行 | PASS |

耗时（本机 A4-5300 / HD 7480D，仅参考）：首帧开 CT 的 `render` 约 38–77 ms（600 字形 CT 栅格化 + 16 MB 上传），同场景灰度帧约 7–10 ms。稳态帧不重复付这个代价。

**仍未做**：采样通路（`ct_bits` 选 uv + shader 双图集 + SM5 字节头重生成）没接，所以**画面输出与旧版逐字节相同**（C6 自然成立，C5 要等采样通路）。也就是说：数据侧已经双图集齐备，像素侧还是 A8 —— 这是第 3/4 步。

## 8. dev 测试树：怎么搭、四个必踩的坑（2026-12-26）

上游新 ABI 只在 dev 分支，0.0.23 已发布的 `pkg/ui/win/ui_win.h` 里一个都没有，所以端到端验证必须用 dev 源码树。搭法（都在 `build/`，不入库）：

```
gh api repos/anomalyco/blood/tarball/dev > build\blood-dev.tgz     # 53 MB，约 10 s
tar -xzf build\blood-dev.tgz -C build                              # → build/anomalyco-blood-5c0f91d
copy src\win\d3d11_win.c  <tree>\pkg\ui\win\d3d11_win.c
copy src\shaders_sm5.h    <tree>\pkg\ui\win\shaders_sm5.h
# package.blood：win/d3d12_win.c → win/d3d11_win.c；libs 里 "d3d12" → "d3d11"
blood build bench/ui
```

四个坑，全是"看起来是别人错、其实是自己错"：

1. **默认分支是 `dev`，不是 `master`**。`gh api repos/anomalyco/blood/tarball/master` 直接 404；先 `gh api repos/anomalyco/blood` 看 `default_branch`。dev HEAD `5c0f91d` 的 `ui_win.h`/`text_win.c`/`d3d12_win.c`/`shaders.hlsl` 与 `ref/` 快照逐字节相同（本地 12:34 那份就是它）。
2. **`blood check pkg/ui` 在 dev 树上过不了 0.0.23 编译器**：`pkg/abi/export_tests/live_export_tests.blood:26` 报 `Option parameter requires a handle...`（新语言特性，只有测试包用）。但 **`blood build bench/ui` 能过**——它不拉 `abi.export_tests`。所以验证用 build，别用 check，也别急着判"dev 不兼容 0.0.23"。
3. **`src/win/ui_win.h` 会遮蔽 `-I` 给的 dev 头**。`d3d11_win.c` 用 `#include "ui_win.h"`，引号形式先找同目录，于是拿到本仓那份旧副本（15,786 B）→ `UI_HAVE_CLEARTYPE_ABI=0` → CT 代码整块没编，探针报"伴随图集没分配"却查不出原因，白折腾一轮。**编译后端时要指 dev 树里的副本**（`<tree>\pkg\ui\win\d3d11_win.c`），或把旧副本挪走。
4. **`SetEnvironmentVariableA` 改的环境 CRT 的 `getenv` 看不到**。后端读的是 `getenv`，探针里必须 `_putenv("BLOOD_UI_CLEARTYPE=1")`（或从外部 PowerShell 设），否则 CT 永远关着。

另有一条统计纪律：**统计要打在 `release_gpu_objects` 之前**。释放会把 `atlas_tex_rgba` 置 NULL、计数器看着像 0，上一版就是这样读出 `tex=0000 uploads=0` 并差点误判"没建图集"。

## 9. 第 4 步落地记录：采样侧（双图集 shader + 逐字形选路）（2026-12-26 本地）

数据侧（第 2 步）之后，字形位图已经有两份（A8 灰度 / RGBA 亚像素），但绘制仍全是灰度通道。第 4 步把像素侧接上，改动仍集中在 `src/win/d3d11_win.c`，加 `tools/gen_shaders.c` 的两个新入口。

1. **着色器**：`tools/gen_shaders.c` 的 `k_specs` 追加 `glyph_ct_vs`（vs_5_0，2,772 B）/ `glyph_ct_fs`（ps_5_0，9,552 B），重新生成 `src/shaders_sm5.h`（13 个入口，其余 11 个字节数不变，旧头备份 `build/shaders_sm5.bak.h`）。
2. **绑定**：`t8` 绑伴随图集（`atlas_srv_rgba`，未建时用 `dummy_srv`）；`DrawCB` 第 4 个字段 `draw_pad` 透传对比度，`set_draw_cb(g, base, clip, img_flags, pad)`。
3. **逐字形选路**：`glyph_ct_get()` 读 `ct_bits`，`draw_glyphs()` 按位把实例段切成连续同值区间——CT 段换 `glyph_ct_vs/fs` + `blend_ct`（`ONE / INV_SRC1_COLOR / ZERO / ONE`）+ `draw_pad`，灰度段用原 PSO，画完立刻恢复 `blend_opaque`（镜像上游 `d3d12_win.c:2449-2474`）。`draw_layer` 加 `use_ct / ct_pad` 透传，四处字形绘制改调 `draw_glyphs`。
4. **draw_pad**：`ct_read_cfg` 带出 `bgr` 与 `contrast`，合成 `g->ct_pad = clamp(contrast,1000..2200，0→1400) | (bgr ? 0x10000 : 0)`（低 16 位对比度、bit16 BGR 反极性，同上游语义）。
5. **热重载**：`SHADER_VS_COUNT 5→6`、`SHADER_PS_COUNT 6→7`，`k_vs_entries` / `k_ps_entries` 末尾补 `glyph_ct_vs` / `glyph_ct_fs`，采纳段补 `vs[5] / ps[6]`，候选槽 `cand_vs[6] / cand_ps[7]`。

判据（新增 `verify/p9_ctsample.c`：同一 `UiGpu` 同一几何连画两遍，pass0 强关 CT、pass1 强开 CT，各自回读 RGBA 落盘，比较交给外部脚本）：

| 判据 | 实测 | 结论 |
| --- | --- | --- |
| C5 差异只落在字形边缘 | 差异 2,299 px，包围盒 `(12,44)-(401,60)` 正是那一行 16 pt 文字；**每个差异像素的 8 邻域内都有 ink，越界 0 个**；其中 2,216 px 满足 `R≠B`（真亚像素着色），墨迹像素 2,071 → 2,204（+6.4%），平均梯度 164.1 → 146.5（边缘更平顺） | PASS |
| C6 关 CT 与改动前逐字节相同 | 以 `build/d3d11_win.pre_ct_sample.c` + `build/shaders_sm5.bak.h` 重建基线可执行文件，同一探针跑出的 `_ctoff.rgba` 与当前版**完全一致（差异 0 字节 / 460,800 B）** | PASS |
| 全量构建 | dev 树 `blood build bench/ui` 通过（`ok: built bench.ui.main -> ui.exe`），本机零安装工具链 | PASS |

一个真 bug：**VS 创建循环上界还是 `5u`**，`vs_glyph_ct` 永远是 NULL → `ct_use=0` → 灰度路径照旧，画面与旧版一模一样（C6 会"假 PASS"）。`UI_D3D11_CT_TRACE=1` 的 `ct-usebits` 一行（`srv/vs/ps/blend/use`）把它照出来了，改成 `6u` 后 `ct-enter first=0 count=38`、`ct-draw seg pad=0x4b0`（对比度 1200、RGB 面板）。**结论：CT 通路的自证必须打到"段是否真被画"这一层，光看 `ct_frame=1` 和图集非空会漏。**

`0x4b0` 也顺带说明 `draw_pad` 通了：本机 SPI 对比度 1200、方向 RGB，与系统设置一致。

## 10. 第 5 步：判据总跑 + 窗口态上屏（2026-12-26 本地）

第 4 步之后按 docs/27 §5 第 5 条把 C + A 两组判据全跑一遍，并补了窗口态那一格。

**回归（两条工具链各跑一遍，证明"旧头整块编掉"没有退化）**

| 探针 | 链接的头 | 结果 |
| --- | --- | --- |
| `a6_matrix` | 旧 `src/win/ui_win.h`（CT 编掉） | TRI / STROKE / IMAGE / VIBRANCY / GRAY 五项全 PASS，`GRAY readback=188`（sRGB RTV 在位） |
| `a7_glyph` | 旧头 + `text_dw.c` | 8 项全 PASS（5 glyph、图集有真实覆盖、脏行窄且在图集内、ink 落屏、字距分段、笔位对齐、缓存命中 6→11、脏行被消费） |
| `p3_state` | 旧头 + `text_dw.c` | J1 save_png / J2 resize 整帧 / J3 图集整表重传 全 PASS |
| `p8_ctatlas` | dev 头 + CT 版 `text_win` | C2 overlay 0 字节 / C3 `rgba_high=74 ink=114,716` / C4 首帧 `uploads=1 rows=2048` 全 PASS |
| `p9_ctsample` | dev 头 | C5 / C6 全 PASS（见 §9） |
| `a8_present` | 旧头 + `text_dw.c`，交互会话 | 7 项全 PASS：640×480 客户区、swapchain 建成、60 帧 avg 0.064 ms、屏幕截图红块 `0,0,255`、灰 `188`、非空白 |

这一步还揪出第 4 步遗留的一处**假守卫**：`bind_common` 里 t8 绑定（`atlas_srv_rgba`）原本写在了 `#if UI_HAVE_CLEARTYPE_ABI` 外面，于是拿 0.0.23 的旧头编译直接报 `no member named 'atlas_srv_rgba'` —— §7 承诺的"旧工具链整块编掉"其实已被破坏，只是之前没拿旧头编过。改成 `#if`/`#else` 两支（旧头只绑 dummy）、补编译验证后才恢复。

**窗口态 ClearType（新增 `verify/p10_ctwindow.c`，`session1_run.exe` 在交互会话跑）**

离屏证据说明不了"经 swapchain + DWM 之后亚像素还在不在"，所以另开一格：建 640×480 可见窗口 → `UI_WIN_SURFACE_HWND` → `BLOOD_UI_CLEARTYPE=1` + `ui_gpu_refresh_cleartype()` → 18 pt 文字画 12 帧 → `GetDC(NULL)`+`BitBlt` 抓客户区 → 判据只认屏幕像素。

实测（`build/p10_win.bgra`）：

| 判据 | 实测 | 结论 |
| --- | --- | --- |
| 文字上屏 | 文字带（y=46..62）ink 1,504 px | PASS |
| **真亚像素** | 其中 **1,295 px（86.1%）满足 `R≠B`** —— 灰度通路不可能产生 | PASS |
| 整体 | 探针自判 `PASS 3 FAIL 0`，进程退出码 0 | PASS |

`86.1%` 这个比例本身就是证据：若 CT 没生效，字形边缘的 R/B 会严格相等（灰度覆盖度），比例应接近 0。

至此 docs/27 §5 的第 1–5 条全部完成；只剩第 6 条（README 状态与公开仓同步），公开仓按用户指示继续暂缓。

## 11. 给上游 myzig#30 的基线数据（2026-12-27 本地，探针 verify/p11_ab.c）

上游要六项，1/2/3 是硬前置。这三项现在都有实测；其中一项推翻了我们自己在 issue 里的描述。

### 11.1 先更正：代码里没有"按 1/3 px 拆三份"

issue 第 8 节写"覆盖率按 1/3 px 拆三份 → RGBA8 伴随图集"，那是**概念描述**，不是实现。真实链路是：

- `pkg/ui/win/text_win.c`（上游代码）里 `IDWriteGlyphRunAnalysis::CreateAlphaTexture(DWRITE_TEXTURE_CLEARTYPE_3x1, …)` 一次拿到**系统算好的** 3 倍宽 RGB 位图，三通道由 DWrite 自己产出；
- 我们的后端只是把这三通道 1:1 拷进 RGBA8 伴随图集（`R,G,B, alpha=255`），**没有任何拆分公式**；
- 因此上游问的"把积分窗口从 1px 改成 1/3px，还是取三个固定子样本"，两条都不是我们的做法。zfly 走的是解析式积分，没有现成的三通道等价物，这一段是他们要自己设计的，不是抄。

### 11.2 本机四个 SPI 原值（必须在交互会话读）

```
SPI smoothing=1(ok=1) type=2(ok=1) orient=1(ok=1) contrast=1200(ok=1)
os_cleartype_enabled=1 bgr=0
```

- 常量口径：`FE_FONTSMOOTHINGSTANDARD=1`、`FE_FONTSMOOTHINGCLEARTYPE=2`；`ORIENTATIONBGR=0`、`ORIENTATIONRGB=1`。
- 即：本机开 ClearType、**RGB 极性**、对比度 **1200**（不是代码里 1400 的兜底值 → gamma 实际是 1.2，不是 1.4）。
- **Session 0 里读不到真值**：同一支探针在 agent 所在会话（session 0）跑，`SPI_GETFONTSMOOTHINGTYPE` 直接返回 FALSE，`ORIENTATION` 回一个 1200 的垃圾值。上游若有自动化探针跑在服务里，`os_enabled` 会被判成 0，这是环境问题不是代码问题。

### 11.3 A/B 六组（13/14/16 px × 浅底深字/深底浅字）

同一串文字（中英混排 45 个字形）、同一几何，只切 `BLOOD_UI_CLEARTYPE`。ink = |lum−bg|>20 的像素；sub = 其中 R≠B(≥8) 的像素；edge = 横向 |Δlum| 的均值（只在 ink 邻域内）；inksum = Σ|lum−bg|。

| px | 底 | ink off→on | sub on（占 ink） | inksum 变化 | edge 变化 |
| --- | --- | --- | --- | --- | --- |
| 13 | 浅 | 1991 → 2013 | 1668（82.9%） | **−4.2%** | −7.7% |
| 13 | 深 | 1835 → 1906 | 1530（80.3%） | **+6.7%** | −1.5% |
| 14 | 浅 | 2161 → 2165 | 1779（82.2%） | **−4.2%** | −6.2% |
| 14 | 深 | 1976 → 2047 | 1641（80.2%） | **+5.7%** | −0.5% |
| 16 | 浅 | 2889 → 2877 | 2199（76.4%） | **−7.3%** | −4.8% |
| 16 | 深 | 2671 → 2511 | 1982（78.9%） | **+0.9%** | −1.2% |

读法：

- **亚像素确实落地了**：76–83% 的 ink 像素带 R≠B，窗口态那版是 86.1%，同一量级。
- **墨量是"浅底变淡、深底变浓"**，方向不对称，幅度 ±7% 以内；这是 DWrite 的 CLEARTYPE 3x1 覆盖率 + 我们 gamma 1.2 的组合结果，不是各向同性的"变清楚"。
- **边缘能量一律下降**（浅底 5–8%，深底 0.5–1.5%）：亚像素把横向硬边摊开，所以"梯度更高"这个指标不能当清晰度判据，上游要选就选墨量/亚像素占比或人眼 A/B。
- 渲染耗时是**含首次图集上传的那一帧**（6.9 → 16–26 ms），不是稳态；稳态要另测。

产物：`build/p11_<px>_<light|dark>_ct<off|on>.png` 共 12 张（PNG，未缩放）。

### 11.4 4 个横向亚像素相位的真实命中率（2026-12-27，myzig#30 第 4 项）

**做法**：`build/anomalyco-blood-5c0f91d/pkg/ui/win/text_win_stat.c` 是 `text_win.c` 的插桩副本（只加计数，**不改上游、不动 `ref/`**），探针 `verify/p12_phase.c` 渲一页 8 行中文正文（13/14/16px 混排），起点 x 分 10.0 / 10.5 两种，各跑一遍。

| 场景 | 落字总数 | phase0 | phase1 | phase2 | phase3 |
|---|---|---|---|---|---|
| x=10.0（整数起点） | 255 | 177（69.4%） | 21（8.2%） | 40（15.7%） | 17（6.7%） |
| x=10.5（半像素起点） | 510 | 217（42.5%） | 38（7.5%） | 217（42.5%） | 38（7.5%） |

- **相位不恒 0**：整数起点下仍有 30.6% 的落字落在非零相位，其中 phase2（正好半像素）占 15.7%；起点带 0.5 时 phase0/phase2 各占 42.5%。原因是 `emit_glyph` 用的是**浮点笔位累加**（`subbin = floor((gx-floor(gx))*4)&3`），比例字体的 advance 会带 .25/.5/.75 小数，只有纵向 `snap_y=round(base_px-dy)` 被吸附，横向不吸附。
- **单相位不是无损**：若永久只做 phase0，非零相位字形会横移「原相位小数 − 0」那么多，按分布加权，整数起点平均错位 **0.15px**、半像素起点 **0.29px**（13px 字下面这是肉眼可见的行内疏密不齐）。所以 zfly 那边"恒 0 就永久单相位"的前提不成立，只能按"接受 0.15–0.29px 错位"换容量。
- **容量代价**：4 相位每条目独立入图集（key 里带 subbin），本次 255 次落字产出 219 个条目（≈0.86 条/落字），不存在跨相位复用。
- **逐字形亚像素占比（第 1 项的口径）**：全场景聚合 78.7%（整数起点）/ 78.8%（半像素起点），`sub/ink`；逐字形分布主峰在 60–79%（占 73% 条目），尾部 10–19% 有 9/18 个——对应「一、二、十」这类极扁字与标点，正是 DWrite 包围盒退化那类样本。

> 统计口径：ink = CT 位图内 `max(R,G,B) ≥ 16`；subpixel = ink 且 `max−min ≥ 8`；只统计 `has_ct` 条目。

## 12. 第 6 项：首帧 16 MB 上载的真实代价（2026-12-28，探针 `verify/p15_uploadcost.c`）

此前 §11 只留了一句「首帧 16 MB 能否按脏行分帧上传、铺满前字形是否完整，无数据」。本节把它量了：真实 D3D11 设备（本机 HD 7480D）、`D3D11_USAGE_DEFAULT` 纹理、`UpdateSubresource` + `End(EVENT)` + `Flush` + 轮询到完成的墙钟时间，每项 15 次取中位并给 min/max。

| 项 | 数据量 | 中位 | 最小 | 最大 |
|---|---|---|---|---|
| 空 flush 基线（不传数据） | 0 | 0.12 ms | 0.12 | 4.25 |
| RGBA8 伴随图集全表（首帧行为） | 16 MB | **31.1 ms** | 8.7 | 41.6 |
| 同帧内拆 4 次 4 MB 传完 | 16 MB | **27.8 ms** | 8.6 | 34.8 |
| 同帧内拆 16 次 1 MB 传完 | 16 MB | **29.9 ms** | 8.6 | 36.6 |
| 只传 1 条带 512 行（一帧一带） | 4 MB | **3.7 ms** | 2.4 | 25.7 |
| 只传 1 条带 128 行（一帧一带） | 1 MB | **0.9 ms** | 0.8 | 22.7 |
| A8 图集全表（对照） | 4 MB | 4.7 ms | 2.9 | 38.6 |
| A8 一条带 128 行 | 1 MB | 0.43 ms | 0.39 | 21.1 |

读法与结论：

1. **16 MB 一次性落地的代价是真的**：min 8.7 ms、median 31 ms、max 41.6 ms。对照 §11 的「首帧开 CT 的 render 38–77 ms」——上载就占掉其中约 30 ms（约 39–79%），其余是 CT 栅格化。也就是说首帧那笔账主要在拷贝，不在 DWrite。
2. **同帧内拆小调用没用**：4×4 MB 与 16×1 MB 与一次 16 MB 基本同价（27.8 / 29.9 / 31.1 ms）。所以病根不是「单次调用太大」，而是**同一帧里要落地的字节数**；`UpdateSubresource` 从系统内存到驱动 staging 的 CPU 拷贝本身是主要成本（一次 16 MB 调用的 `cpu` 分段就 33 ms）。
3. **跨帧一带才真正压峰值**：一帧只传 512 行 → 3.7 ms，128 行 → 0.9 ms，都能塞进 16.7 ms 预算；但代价是这些字节要摊到 4–16 帧上。
4. **分帧的正确性约束**：CT 采样走 RGBA 图集的 uv，某行未上传时该行像素为 0 → **依赖该行的字形在这一帧整字隐形（不是缺笔，是整个字消失）**。所以跨帧方案必须「先传后画」，即按行遮画（只画已上传行覆盖的字形），或干脆在这几帧不画文字。首帧场景反而简单：这 30 ms 落在窗口出现之前，属**启动延迟**而不是掉帧，一次性传完即可。
5. **4096 的连带影响**：若上游把双图集放到 4096，RGBA 伴随图集就是 64 MB，按线性外推 1 帧内落地 ≈ 120 ms 级（本机不可接受），届时**必须**分帧 + 按行遮画，或放弃 CT 伴随图集。

> 口径提醒：本机同时在跑后台任务，min 与 median 差 3–4 倍，绝对数字只能当量级；关键是**同一帧内的字节数决定峰值**这个结论，逐项都可以单独复现（`build\p15_uploadcost.exe 15`）。

> 稳态占用（不是上载耗时）见 `docs/31`：2048² 下 R8 图集 4.00 MB + RGBA 伴随图集 16.00 MB = 20 MB；4096² 即 80 MB。判据 P20 用 `UI_D3D11_ATLAS_STAT=N` 每 N 帧从后端直接报出这三个数。
## 13. 0.0.25 复跑：窗口态 CT 改成「屏外窗口 + 重定向面取图」（2026-12-28 20:0x）

§10 那一格当初是居中弹窗 3 秒、屏幕 `BitBlt`。用户要求不要再上屏，于是给 `verify/p10_ctwindow.c` 加了两个开关：

- `P10_OFFSCREEN=1`：窗口改 `WS_POPUP` + `WS_EX_TOOLWINDOW|WS_EX_NOACTIVATE`、位置 `-32000,-32000`、`SW_SHOWNOACTIVATE`；取图改 `PrintWindow(hwnd, memDC, PW_RENDERFULLCONTENT)`（读 DWM 重定向面）。
- `P10_CT=0`：`BLOOD_UI_CLEARTYPE=0`，跑阴性对照。
- 两个都不带 = 原来的居中上屏 + `BitBlt` 老路。

**0.0.25 上的实测**（`session1_run_cmd.exe` 送进 session 1，全程未上屏）：

| 组 | 判据 | 结果 |
| --- | --- | --- |
| CT 开 | `ink=1504 subpixel=1295 (86.1%)` | PASS 3 / FAIL 0 |
| CT 关（对照） | `ink=1356 subpixel=0 (0.0%)` | SUBPIXEL FAIL（预期） |

程序自证 `window rect: -32000,-32000 640x480 | virtual screen: 0,0 1366x768 | intersects=0`；日志 `ct env=1 os=1 opaque=1 allowed=1 frame=1 overlay=0 headless=0 kind=2`。

数字与 §10 的 0.0.23 那次完全一致（1,504 / 1,295 / 86.1%），所以两条判据可以并作一条看：**窗口态 CT 在 0.0.25 上仍然成立**。

口径提醒：`PrintWindow` 拿的是 DWM 重定向面，不是屏幕像素；它证明了"swapchain + DWM 之后亚像素还在"，但**不能**替代表"肉眼在屏幕上看到"这件事——不过 0.0.23 已经用真屏幕 `BitBlt` 证过一次同样数字，两者叠起来就闭合了。
