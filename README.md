# blood-d3d11

**Blood 语言 `pkg/ui` 的 D3D11 GPU 后端实现 · 公开镜像仓**

A D3D11 GPU backend for the [Blood](https://github.com/anomalyco/blood) UI package ABI (`pkg/ui`), published as a public mirror.

---

## 这个仓库是什么

上游 Blood 的 `pkg/ui`（Windows 侧）用一组 C 函数作为后端契约 —— 共 **23 个 `ui_gpu_*`** 函数（创建/销毁、帧提交、纹理与图集上传、读回、PNG 导出、设备丢失恢复等）。上游自带 D3D12 实现；本仓库是同一套 ABI 的 **D3D11 实现**，面向没有 D3D12 的老机器（本项目开发机是 AMD A4-5300 + HD 7480D，只有 D3D11）。

形态上刻意保持**单文件 C99**：`pkg/ui/win/d3d11_win.c`，加上少量头文件依赖，可以直接替换上游 `pkg/ui/win/` 里的同名文件使用。

## 当前状态

| 里程碑 | 内容 | 判据 |
| --- | --- | --- |
| M1 | 静态帧整帧跳过（入参与上一帧逐字节相同则不 clear/draw/Present） | 6/6；跳过路径 p50 **10.6 µs**；跳过 120 帧回读与关闭回读逐字节 diff=0 |
| M2 | 脏矩形局部重绘（scissor + 图元剔除） | 5/5；只改 0.08% 屏时 render p50 **0.152 → 0.035 ms（−77%）**；真窗口 **369/370** 帧走局部 |
| M3 | 最小化/resize 状态机 + `save_png` + 图集整表重传 | headless 3/3、window 3/3；PNG 像素级外部校验 `diff_px = 0 / 480000` |

ABI 覆盖：**23/23 个 `ui_gpu_*` 全部实现**，无缺失。

## 内容同步状态

**本仓库目录内容尚未迁入**（仓库建立于 2026-12-26）。代码、判据探针与文档将由主开发仓按白名单单向同步过来，规则见 [`AGENTS.md`](AGENTS.md)。

## 仓库关系（重要）

| 仓库 | 可见性 | 角色 |
| --- | --- | --- |
| `blood_ui` | private | 主开发仓 / 试验场：实现、判据、崩溃转储、踩坑复盘 |
| `blood-d3d11` | **public** | 对外镜像：只放可公开的成品，**只读** |

**单向写入**：只有 `blood_ui` 能向本仓库推送内容。本仓库自身、以及任何其它仓库都不作为内容来源 —— 这是安全限制，不是建议。

## 上游与许可

- 上游：[`anomalyco/blood`](https://github.com/anomalyco/blood)（MIT）。`ref/` 下若出现上游头文件，均为**只读快照**，来源路径与 SHA-256 记录在该目录的 `NOTICE.md` 中。
- 本项目代码：[MIT](LICENSE)。

## 兼容性提示（照实录，不是通用承诺）

开发与验证只在以下环境做过：Windows 10/11 + 单 GPU（AMD 核显 HD 7480D，UMA 768 MB）+ Blood 0.0.23 工具链。已知的硬约束写在文档里（例如：交换链只接受 `B8G8R8A8_UNORM` + `STRETCH` + `FLIP_DISCARD`；实际只有 1 个后缓冲；sRGB 视图必须建在 TYPELESS 资源上）。换到别的硬件上这些约束未必成立。
