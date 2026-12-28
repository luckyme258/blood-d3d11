[English](README.md) | **简体中文**

# blood-d3d11

给 [Blood](https://github.com/anomalyco/blood) 的 `pkg/ui` 补一个 **D3D11 渲染后端**，让这套工具包能在没有 D3D12 驱动的机器上跑起来。

本仓是一个私有开发仓的公开镜像。它是**生成的**，不是手工改出来的 —— 见「让这份镜像保持诚实」。

## 为什么

上游的 Windows 后端（`pkg/ui/win/d3d12_win.c`）只支持 D3D12 + DXIL。在老一些的集成显卡上根本没有 D3D12 驱动，Windows 只能退回 WARP —— 软件光栅化，在低端 CPU 上撑不住一帧 UI 的时间预算。但契约本身早就定义好了：`ui_win.h` 声明了 `ui_gpu_*` 这一组函数，宿主外壳并不关心由哪个图形 API 来实现它们。

所以本仓不是重写 GUI，而是实现一个接口：`ui_gpu_*` 契约（Blood v0.0.25 起 27 个原型）。窗口管理、输入、IME、文字整形与无障碍仍留在上游代码里。

## 仓里有什么

| 路径 | 内容 |
| --- | --- |
| `src/win/d3d11_win.c` | 后端本体：每个 `ui_gpu_*` 入口、HLSL SM5 管线、ClearType 伴随图集、fence 查询、PNG 回读 |
| `src/shaders_sm5.h` | HLSL 编译成 SM5 字节数组（已入库，所以构建不需要 DXC） |
| `src/win/ui_win.h` | 本后端编译时对照的契约 |
| `tools/` | 着色器生成、clang→`zig cc` 垫片、后端搬运脚本、CPU 预算包装器、本镜像的发布器 |
| `verify/` | 约 48 个探针程序 —— 下面每一个数字都是它们跑出来的 |
| `docs/` | 工程笔记与逐里程碑验证报告，按语言分目录：`docs/zh-CN/`（中文，权威源）与 `docs/en/`（英文译文）。语言政策与命名约定见 `docs/README.md`；先读 `docs/zh-CN/00-`*（需求与验收），再读 `01-`* / `02-`* / `08-`*（前三份验证报告），或者看一页纸的 `docs/zh-CN/35-项目总说明.md` |

上游源码快照**不**在本仓转存；按 `docs/zh-CN/34-`* 记录的 commit 去上游取。

## 状态（Blood v0.0.25）

- `blood check` / `blood build` 对 v0.0.25 头文件通过；迁移只动了两个文件（`d3d11_win.c`、`shaders_sm5.h`）加 `pkg/ui/package.blood` 里两个锚点。
- [BloodHeroUI](https://github.com/Porabuild/BloodHeroUI) gallery：**211 场景 × 亮/暗 = 422/422 出图**，无尺寸不一致，与 v0.0.23 基线**零结构级差异**（`p64 > 10 %`：0 帧）。
- 245 图标网格：**245/245 格有墨、0 空白**，且与 v0.0.23 基线逐字节相同 —— 图标通路不走文本层。
- 文字场景与 v0.0.23 **不是**逐字节相同，这是预期内的：上游把文本光栅化换成了 DirectWrite。拿旧哈希当回归线只会造出假失败；实际用的判据是「尺寸相等 + 像素差分布 + 零结构级差异」。
- 窗口态 ClearType（真 `HWND` 交换链 → `Present` → DWM）：有墨像素里 **86.1 %** 满足 R≠B —— 亚像素着色经受住了合成。同一探针关掉 ClearType 报 **0.0 %**，说明这条判据确实能失败。

精确数字与判读阶梯：`docs/zh-CN/33-`*（v0.0.25 迁移）、`docs/zh-CN/27-`*（ClearType 双图集）、`docs/zh-CN/32-`*（gallery 实接）、`docs/zh-CN/34-`*（本镜像怎么生成）。目前有十篇带完整英文译文：`00-`*、`01-`*、`02-`*、`08-`*（需求与前几条判据）、`26-`*、`27-`*、`28-`*、`31-`*（图集容量、ClearType、编译开销、显存账）、`33-`*（迁移）与 `35-`*（总说明）。其余按尽力而为推进，进度记在 `docs/en/README.md`。

## 构建

你需要一套 Blood 工具链（v0.0.25 或更新）和它能调用的 C 编译器。在没有 MSVC 或 Windows SDK 的 Windows 上，`tools/bloodclang-setup.ps1` 会装一个小 `.exe` 垫片，把工具链对 `clang.exe` 的调用转发给 `zig cc`，后者自带 LLVM 前端与 mingw 运行时。在老 CPU 上有两件事会咬人：

- 设 `BLOOD_CPU=x86-64` —— 默认的 `-march=x86-64-v3` 假定有 AVX2，在 Haswell 之前的机器上会以 `0xc000001d` 死掉；
- 一次只构建一个目标。两线程机器上单次 `blood build` 已经占掉一半 CPU；再起第二个构建或一个探针，就是硬冻结的来源。

`tools/blood-lowcpu.ps1` 把一次构建包在预算内（绑到一半逻辑 CPU、优先级降到 `BelowNormal`）。

## 让这份镜像保持诚实

`tools/publish_public.py` 从私有仓生成这棵树：

- 一张**白名单**决定什么能出去（`src/`、`tools/`、`verify/` 源码、`docs/**/*.md`、`docs/img/**/*.png`、`LICENSE`）—— 参考快照、构建产物与二进制在构造上就被排除在外；
- 本机绝对路径、工具链位置、SSH 私钥路径、私网地址与机器名一律换成稳定占位符；
- 跑完之后只要还有东西像本机路径、私网 IP 或 token，这次运行就**失败**（exit 3），所以不可能误提交一次泄露。

刷新镜像的方式就是跑那个脚本并提交结果。内容从不反向流动：改动属于私有仓，本仓不得就地编辑。

## 许可

MIT —— 见 `LICENSE`。上游 Blood 同样为 MIT；源自上游的文件保留其原始条款，并在本仓文档中标注出处。
