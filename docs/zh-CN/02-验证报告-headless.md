# A2 / A3 验证报告：headless 端到端 + 性能实测

日期：2026-12-25
接续：`01-验证报告.md`（A1，shader 编译通过 11/11）
验证机器：联想 Erazer T425，AMD A4-5300 + Radeon HD 7480D，feature level 11_0

---

## 一、结论

| 项目 | 结果 |
| --- | --- |
| A2 端到端（设备→缓冲→draw→回读） | **通过，逐像素精确** |
| A3 性能（1366×768，1200 quad） | **5.2 ms/帧 ≈ 192 fps** |
| 60 fps 预算占用 | **31%**，余量 3.2 倍 |

用上游原始 `shaders.hlsl` 的 `quad_vs` / `quad_fs`（编成 SM 5.0），在本机硬件设备上完成了一整帧绘制并回读校验，像素结果与独立计算完全一致（0 个意外像素）。然后按真实屏幕尺寸和真实 quad 数量测了吞吐。

**方案在"能跑"和"够快"两件事上都已拿到数字证据。**

---

## 二、A2：端到端闭环

程序：`verify/d3d11_headless.c`

```powershell
& zig cc -O2 -o verify\d3d11_headless.exe verify\d3d11_headless.c -ld3d11 -ldxgi
& verify\d3d11_headless.exe ref\shaders.hlsl
```

跑通的环节（每一步都有 [ ok ] 回执）：

1. `D3D11CreateDevice` 硬件设备，feature level **0xB000 (11_0)**
2. `D3DCompile` → `vs_5_0` / `ps_5_0`，`CreateVertexShader` / `CreatePixelShader`
3. 256×256 `R8G8B8A8_UNORM` 离屏目标 + staging 纹理
4. `FrameCB`(b0, 16B) / `DrawCB`(b1, 16B) 常量缓冲；`QuadInst`(t0) 结构化缓冲，`sizeof(QuadInst)=80` 与 shader 声明一致
5. 采样器、光栅化状态（`CULL_NONE`，刻意去掉绕序这个失败变量）
6. 无顶点缓冲、`IASetInputLayout(NULL)`、`DrawInstanced(6, 1)`——顶点完全由 `SV_VertexID` 生成
7. `CopyResource` → `Map` 回读 256×256×4 像素

判定：屏幕上一个 (64,64) 起点、128×128 的红方块，外部黑底。

```
centre (128,128) = 255,0,0,255
corner (4,4)     = 0,0,0,255
expected inside = 16384 px, got red = 16384
outside = 49152 px, got black = 49152
unexpected px = 0

PASS: geometry and colour match exactly
```

**16384 = 128×128，一个不多一个不少。** 这证明几何链路全对：`unit_quad` 的两个三角形、`to_ndc` 的 y 翻转、`SV_InstanceID` 索引、StructuredBuffer 的 80 字节步长、SRV 绑定，全部正确。没有一像素的偏移或漏画。

### 2.1 第一次跑失败，但失败本身是证据

第一版我把 `fill` 的高低 16 位写反了（`(1.0<<16)|0` 想表达红，实际 shader 里低 16 位才是 r），结果画出来是**纯绿**：

```
unexpected ( 64, 64) =   0,255,  0,255     <- 该红的地方是绿
expected inside = 16384 px, got red = 0
outside = 49152 px, got black = 49152      <- 但几何完全正确
```

几何 16384/49152 分毫不差、颜色精确地红绿互换 —— 这恰好证明 `unpack_f16x4` 确实按 `v.x` 低字节=r、高字节=g 解包，shader 真的在执行而不是空跑。改对位序后一次通过。

这条记下来：**写实例数据时 f16 通道位序是 `x=(r,g)`、`y=(b,a)`，低位在前。**

---

## 三、A3：性能实测

程序：`verify/bench.c`，1366×768（真实面板分辨率）、1200 个 quad 铺成 40×30 网格覆盖全屏、240 帧、GPU 侧 `TIMESTAMP` 查询计时。

```powershell
& zig cc -O2 -o verify\bench.exe verify\bench.c -ld3d11 -ldxgi
& verify\bench.exe ref\shaders.hlsl
```

```
bench: 1366x768, 1200 quads/frame, 240 frames, FL B000

clear + draw (240 frames)
  GPU total   :  1248.20 ms   ->  5.201 ms/frame    192.3 fps
  CPU submit  :    0.053 ms   ->    0.2 us/frame

draw only (240 frames)
  GPU total   :  1266.66 ms   ->  5.278 ms/frame    189.5 fps
  CPU submit  :    0.016 ms   ->    0.1 us/frame

isolated frame (60 samples): avg 5.178 ms, best 5.148 ms  (query freq 50000000 Hz)
```

三次独立测量互相印证（5.20 / 5.28 / 5.18 ms），查询频率 50 MHz 正常，数字可信。

### 3.1 三个可以直接用的推论

**推论一：填充率是瓶颈，不是 draw call。**
`clear + draw` = 5.201 ms，`draw only` = 5.278 ms，差值在噪声内（甚至反向）。全屏 4.2 MB 的 clear 几乎不要钱，5.2 ms 全部花在 `quad_fs` 的逐像素着色上。

→ 后续优化优先级：**先砍像素成本**（减少重绘面积、脏矩形、避免全屏 alpha 混合层），而不是合并 draw call。

**推论二：CPU 侧完全不是瓶颈。**
提交 1200 个实例的一帧命令只要 0.1~0.2 µs（这是异步入队的耗时，不代表真实帧成本，但足以说明 CPU 提交可以忽略）。

**推论三：预算余量 3.2 倍。**
60 fps 的预算是 16.7 ms，现在最简路径用 5.2 ms。留给混合、圆角 SDF、阴影、文字图集的余量是 11.5 ms。

### 3.2 这个 5.2 ms 的边界（不要误用）

测的是**最简路径**：`kind=0`（纯色直角矩形）、`flags=0`（无 clip）、`radii=0`（无圆角）、`border=0`（无描边）、`shadow=0`（无阴影）、Opaque 无混合。走的是 `quad_fs` 里 `max_rad <= 0.01` 的 AABB 快速分支。

真实界面会明显更贵：

| 特性 | 影响 | 预判 |
| --- | --- | --- |
| alpha 混合（玻璃、浮层、vibrancy） | 每像素读写 + blend state | 中度，可能 +30~60% |
| 圆角 SDF | 走完整 `sdf_rrect` 分支，指令数大增 | 中度 |
| 高斯阴影 `shadow_rounded_box` | 多项式 erf，每像素几十条指令 | **重度，是最大单项风险** |
| 文字图集 `glyph_fs` | 74% 屏幕覆盖换成字形采样 | 待测 |
| 实际覆盖面积 | 真实 UI 通常 < 40% 屏 | 显著下降 |

结论：**5.2 ms 是下限锚点，不是真实帧时间。**但 3.2 倍余量足够兜住上述开销，乐观。

---

## 四、这次仍然没证明的

1. **有混合 + 圆角 + 阴影的真实 UI 帧时间**——需要构造完整实例数据才能测，属后端实现阶段。
2. **文字路径**（`glyph_vs`/`glyph_fs` + R8 图集 + DirectWrite 光栅化）完全没碰。这是 UI 的真实主力路径。
3. **swapchain / 窗口呈现**——headless 只到 offscreen RT，`DCOMP` 和 `HWND` 两种 surface 都还没建。
4. **SM5 与 SM6 的像素级差异**——本次只和"我自己算的期望值"比，没和上游 D3D12/WARP 产物比。严格对拍需要上游跑一遍出基准图。
5. **长时间运行稳定性**——只跑了 240 帧，没测内存增长。

---

## 五、踩到的构建坑（补充 A1 记录）

| 坑 | 现象 | 解法 |
| --- | --- | --- |
| mingw 无 `libd3dcompiler.a` | `-ld3dcompiler` 报 `unable to find dynamic system library` | 运行时 `LoadLibrary` + `GetProcAddress` |
| mingw 的 `Begin/End/GetData` 签名 | 参数要 `ID3D11Asynchronous*`，传 `ID3D11Query*` 编译报错 | 显式转换后使用 |

`-ld3d11`、`-ldxgi` 均可用。

---

## 六、更新后的工作量判断

A1 之后估算 3~4 周。A2/A3 通过后：

- 设备 + 离屏目标 + 常量/结构化缓冲 + 管线状态 + 回读：**这套骨架已经在 `d3d11_headless.c` 里跑通了**，移植成 `ui_gpu_*` 实现是改造而非重写。
- 剩余不确定项收敛到三处：**swapchain 三种 surface**、**文字图集路径**、**阴影/混合的性能兜底**。

维持 3~4 周，但风险曲线比 A1 之后更平——最难的"能不能画出来"已经被证明了。

---

## 七、下一步

1. `docs/03-后端接口清单.md`：18 个 `ui_gpu_*` → D3D11 对象与调用序列的映射表。
2. 把 `d3d11_headless.c` 的骨架改造成 `src/d3d11_win.c` 的 `ui_gpu_create` / `ui_gpu_render` / `ui_gpu_read_pixels`。
3. 补 `DCOMP` 与 `HWND` 两种 swapchain 路径，先做 `HWND`（flip-discard）。
