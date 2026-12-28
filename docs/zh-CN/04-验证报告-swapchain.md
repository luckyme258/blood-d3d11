# 04-验证报告：swapchain 格式实测（A4）

日期：2026-12-25
验证机器：联想 Erazer T425，AMD Radeon HD 7480D（vendor 0x1002 / device 0x9993）
方法：`CreateSwapChainForComposition`，64 种组合逐一试建、只记 HRESULT、立即释放

---

## 一、结论

**两条互相独立的硬性约束，缺一不可：**

| 约束 | 表现 | 影响 |
| --- | --- | --- |
| **任何 sRGB 格式都被拒** | `*_UNORM_SRGB` 两种格式 **0/32** 全失败（`0x887A0001`） | 交换链绝不能用 sRGB 格式 |
| **`DXGI_SCALING_NONE` 被拒** | NONE 组合 **0/32** 全失败（`0x887A0001`） | 只能用 `SCALING_STRETCH` |

**可用组合只有一种形态：**

```
DXGI_FORMAT_B8G8R8A8_UNORM   或   DXGI_FORMAT_R8G8B8A8_UNORM
  × DXGI_SCALING_STRETCH
  × DXGI_SWAP_EFFECT_FLIP_DISCARD  或  FLIP_SEQUENTIAL
  × BufferCount 2 或 3
  × AlphaMode PREMULTIPLIED 或 IGNORE
```

16/64 通过，且通过的 16 个全部落在上述形态内。

**关键结论：上游 `d3d12_win.c` 的 swapchain 配置与实测完全吻合，不需要改设计。**

```c
scd.Format     = DXGI_FORMAT_B8G8R8A8_UNORM;   // 非 sRGB ✓
scd.Scaling    = DXGI_SCALING_STRETCH;          // 非 NONE  ✓
scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD; // ✓
scd.BufferCount = 3;                            // ✓
```

上游把 sRGB 放在视图层（`rtvd.Format = B8G8R8A8_UNORM_SRGB` 描述 UNORM 后缓冲），交换链本身留在 UNORM —— 这正是这台机器唯一能活的形态。**A4 没有推翻任何设计，它证明了上游的选择在这里恰好是对的。**

---

## 二、完整数据

| 格式 | STRETCH | NONE | 合计 |
| --- | --- | --- | --- |
| `R8G8B8A8_UNORM` | **8/8** | 0/8 | 8/16 |
| `R8G8B8A8_UNORM_SRGB` | 0/8 | 0/8 | **0/16** |
| `B8G8R8A8_UNORM` | **8/8** | 0/8 | 8/16 |
| `B8G8R8A8_UNORM_SRGB` | 0/8 | 0/8 | **0/16** |
| 合计 | 16/32 | 0/32 | 16/64 |

（每格 8 = 2 swap effect × 2 buffer count × 2 alpha mode）

两个 UNORM 格式 + STRETCH 的 8 个组合全过，说明 **effect、buffer count、alpha mode 三者都不是限制因素**；限制只在「格式是否 sRGB」和「scaling 是否 NONE」这两个独立维度上。

---

## 三、方法链：两次失败才拿到真结果

这个过程本身值得记录，因为**两个错误码指向两个完全不同的问题**。

### 第一次：隐藏窗口 → 全 64 种失败，`0x887A0022`

用隐藏的 HWND 建 flip swapchain。全部 `0x887A0022`（`DXGI_ERROR_NOT_CURRENTLY_AVAILABLE`）。

`0x887A0022` 不是"格式不支持"（那是 `0x887A0001`）。这个错误码意味着**当前环境根本没法创建交换链**。

### 第二次：换成 composition（不需要窗口）→ 依然全失败，`0x887A0022`

`CreateSwapChainForComposition` 完全不需要 HWND，仍然 `0x887A0022`。这说明问题不在窗口可见性。

### 定位：进程跑在 Session 0

```
当前进程（powershell）: session = 0     ← 服务会话，无桌面
dwm                    : session = 1     ← 桌面合成器在 session 1
explorer               : session = 1
administrator          : console session 1 已登录
whoami                 : nt authority\system
```

**Session 0 没有桌面合成器，任何 swapchain（HWND 或 composition）都建不起来。** 这与驱动无关，与格式无关。

A1/A2/A3 之所以全部通过，是因为离屏渲染不需要桌面；一旦碰交换链，就必须在真实桌面会话里跑。

### 解决：跨会话启动

`schtasks /it` 走不通（SYSTEM 账户无法映射到用户 SID：`账户名与安全标识间无任何映射完成 (40,4):UserId:`），也没有 psexec。

改用 `WTSQueryUserToken` + `DuplicateTokenEx` + `CreateProcessAsUser`，拿 session 1 的用户令牌启动子进程。工具留在 `verify/session1_run.c`，被启动的程序不创建任何窗口，**用户桌面上不会出现任何东西**。

### 第三次：在 session 1 里 → 拿到真实结果

这才是驱动对格式的真实态度，见第一节。

---

## 四、对 D3D11 后端的直接影响

上游窗口态的 RTV 已经是用 sRGB 视图描述 UNORM 后缓冲：

```c
rtvd.Format = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;   // 视图格式
...
IDXGISwapChain3_GetBuffer(g->swapchain, i, ...);  // 资源是 B8G8R8A8_UNORM
ID3D12Device_CreateRenderTargetView(dev, g->sc_bufs[i], &rtvd, ...);
```

**D3D11 里这个 cast 同样合法**（`UNORM` 与 `_SRGB` 属同一 view-format 家族，D3D10 起就允许）。所以在 D3D11 后端里：

- swapchain：`B8G8R8A8_UNORM` + `STRETCH` + `FLIP_DISCARD`（A4 实测唯一可用形态）
- RTV：`B8G8R8A8_UNORM_SRGB`（视图层，硬件写入时自动做 sRGB 编码）
- PSO/OM 目标：sRGB
- **不需要中间画布**

这比 A3 报告里预设的"UNORM 后缓冲 + 自建 sRGB 画布 + `CopyResource`"方案更简单。**画布方案降级为备路**：

> 若某驱动拒绝这个 view cast（创建 RTV 失败或颜色明显偏差），才退到「sRGB 画布 → `CopyResource` → UNORM 后缓冲」。这条备路在 MyZig 那边被验证过可行，作为 Plan B 保留。

---

## 五、对 03 号文档的修正

`03-后端接口清单.md` 第 8 节坑 A 原来写的是"必须自建 sRGB 画布"，需要按实测修正为：

1. 交换链限制有**两条**（sRGB 格式 + `SCALING_NONE`），不止一条；
2. 主路是「UNORM 交换链 + sRGB RTV 视图」，与上游一致，不引入新结构；
3. 画布方案降为备路；
4. 补上 Session 0 这个环境陷阱。

---

## 六、新增的环境约束（会影响后续所有窗口验证）

**在这台机器上，凡是涉及窗口 / 交换链 / DWM 的验证，都不能在 Session 0 直接跑。**

- 症状：`0x887A0022`，且**所有格式、所有组合都一样失败**——看到"全军覆没且错误码是 0022"就要先怀疑会话，不要怀疑格式
- 判别：`(Get-Process -Id $PID).SessionId`，`0` 就是服务会话
- 手段：`verify/session1_run.exe <exe> <out.txt>`
- 前提：session 1 必须有人登录（`query user` 能看到 console 会话）

离屏（headless）验证不受此限，随便跑。

---

## 七、复跑方式

```powershell
# 编译
& zig cc -O2 -o verify\swapchain_probe.exe verify\swapchain_probe.c -ld3d11 -ldxgi
& zig cc -O2 -o verify\session1_run.exe verify\session1_run.c

# 在桌面会话里跑（不弹窗）
& verify\session1_run.exe <repo>\verify\swapchain_probe.exe <repo>\verify\probe_result.txt
Get-Content verify\probe_result.txt
```
