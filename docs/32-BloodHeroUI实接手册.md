# 32 - BloodHeroUI 实接手册（把 `ui` 换成我们的 D3D11 树）

一句话：**接法是「换源」而不是「改代码」** —— 上游 `pkg/ui/package.blood` 的 windows 段只差两行（`win/d3d12_win.c` → `win/d3d11_win.c`、`libs` 里 `d3d12` → `d3d11`），窗口/输入/IME/UIA 仍走上游 `shell_win.c` / `uia_win.c`，所以把 BloodHeroUI 的 `ui` 依赖指到我们的树，它的 211 个场景就跑在 D3D11 后端上。

状态：**第 1–3 步已实跑通过，211 个场景全域跑过一遍不崩、全部出图，上游自带 `checks` 的 245 个图标两档缩放零空格**，第 4 步的帧数据判读与双主题全域已完成；只剩「人眼视觉判读」由用户看图。实测：`blood check hero/gallery` → `ok: check`；`blood build gallery.main -o gallery-app.exe` → 成功；`--list-scenes` → **211** 条；8 个场景出图全部正常，且**换新后端前后四张图 SHA256 逐字节相同**。

---

## 1. 版本账（先对版本，再看步骤）

| 对象 | 版本 / 提交 | 备注 |
| --- | --- | --- |
| 我们的编译器 | Blood **0.0.23**（`<toolchain>/b023\bin\blood.exe`） | 键 `BLOOD_CC` / `BLOOD_CPU=x86-64`，见 `12` |
| **join 根（实跑用的树）** | **`build\blood-0.0.23`**：0.0.23 release 源码树（无 `.git`） | windows 段已是 D3D11；`pkg/{svg,color,image,motion,ui}` 齐全 |
| 我们的后端源码 | `src\win\d3d11_win.c`（含 ClearType 双图集，161346 B） | 已复制进该树（旧版 145446 B 备份在 `build\backup_old_023\`） |
| BloodHeroUI HEAD | `9ba142d`（2026-12-28）toolchain **0.0.25** | **不要用 HEAD** |
| BloodHeroUI `v0.2.0` tag | = `9ba142d`（同一提交） | 也不要直接用它 |
| **最后一个 0.0.23 提交** | **`23227ca`**（2026-12-28，`v0.2.0: native Charts family (#13)`） | **接 0.0.23 就 pin 这个** |

### 1.1 二阶漂移：同一台 0.0.23 编译器，`ui` 有两套 API

这是本轮实跑撞出来的**最贵的一条**，比「用哪个 commit」更靠前：

| 树 | `pkg/ui/motion/` 里有什么 | `ui.motion.SWIFT` |
| --- | --- | --- |
| `build\blood-0.0.23`（0.0.23 **release** 源码） | `motion.blood` `spring.blood` `tokens.blood` `track.blood` `book` `morph` `size` `style` | **有**（`tokens.blood:3 namespace ui.motion`） |
| `build\anomalyco-blood-5c0f91d`（master 快照） | 只剩 `track.blood`（`namespace ui.motion`）；`book/morph/size/style` 已改 `namespace ui.engine` | **没有** |

后果：在 master 快照上跑 `blood check hero/gallery` 会停在
`ui.motion.SWIFT is not bound (hero/gallery/demos/dates.blood:88:45)` 与 `ui.motion.SNAP.enter is not bound (hero/gallery/demos/icons.blood:65:154)` —— 因为上游 12-26 那次把 motion 从 `ui` 搬走了，而 BloodHeroUI 是照 0.0.23 release 的 `ui` 写的。

**结论：BloodHeroUI 的 join 根必须是 0.0.23 release 源码树，不能是我们日常开发用的 master 快照。** 我们的 D3D11 后端跟着回迁到 0.0.23 树；`#if defined(BLOOD_WIN_TITLEBAR_NO_F11)` 决定是否编 ClearType 那一套（见 `src\win\d3d11_win.c:400`），该树的 `ui_win.h` 没有这个宏，所以自动走旧 A8 单图集路径。

取证命令（克隆到 `build\bloodhero-reading`，gitignore 内）：

```powershell
git show 23227ca:workspace.blood        # toolchain: "0.0.23"
git show 9ba142d:workspace.blood        # toolchain: "0.0.25"（HEAD 与 v0.2.0 都是它）
git rev-list -n1 v0.2.0                 # → 9ba142d
Select-String -Path build\blood-0.0.23\pkg\ui\motion\*.blood -Pattern '^namespace '
```

顺带订正 `29 §4` 的一处旧账：那份 U1–U6 是更早快照的清单；**`23227ca` 的 `docs/agents/components.md` 已经列到 U1–U8**（U7 = `ui.web` 从不画三角形，`ui.web/js/render.js` 没绑 `tri`；U8 = 弹簧落地容差被写死 0.01，千级位移上要 0.5 s 才停）。0.0.25 版文档标题改成「0.0.25 U1–U8」。U 编号本身不影响我们能否跑，只影响「跟官方像不像」。

## 2. 需要改的只有一处：后端换源

上游原版（`https://raw.githubusercontent.com/anomalyco/blood/5c0f91d/pkg/ui/package.blood`，实测抓回）：

```blood
windows: Link {
    c_sources: ["linux/wayland_stubs.c", "win/d3d12_win.c", "win/text_win.c", "win/shell_win.c", "win/uia_win.c"]
    libs: ["d3d12", "dxgi", "dwrite", "dcomp", "dwmapi", "imm32", "ole32", "oleaut32", "dxguid", "user32", "gdi32"]
}
```

我们的那一份（`build\blood-0.0.23\pkg\ui\package.blood:50`，实测为下面这两行）：

```blood
c_sources: ["linux/wayland_stubs.c", "win/d3d11_win.c", "win/text_win.c", "win/shell_win.c", "win/uia_win.c"]
libs: ["d3d11", "dxgi", "dwrite", "dcomp", "dwmapi", "imm32", "ole32", "oleaut32", "dxguid", "user32", "gdi32"]
```

两行差异，其余（`text_win.c` DirectWrite、`shell_win.c` Win32/DComp/IME、`uia_win.c` 无障碍）完全一致 —— 这就是「只换 GPU 层」的字面含义，也是为什么不需要动 BloodHeroUI 的任何 `.blood` 代码。

## 3. 换 `ui` 就得把 `ui.*` 一起搬（最容易踩的一步）

`ui` 在本树不是单包，而是 14 个 `package.blood`：

| 子包 | 路径（相对 `pkg/ui`） | gallery 用到 |
| --- | --- | --- |
| `ui` | `package.blood` | ✅ |
| `ui.tokens` | `tokens/package.blood` | ✅ |
| `ui.doc` | `doc/package.blood` | ✅（components） |
| `ui.app` | `app/package.blood` | ✅ |
| `ui.web` | `web/package.blood` | ✅ |
| `ui.authority` / `ui.handoff` / `ui.render_plan` | 同名目录 | 间接（`ui` 的 deps） |
| `ui.desktop` / `ui.inbox` / `ui.inbox.darwin` / `ui.terminal` / `ui.android` / `ui.examples` | 同名目录 | ❌ 不用 |

BloodHeroUI 各清单里 `ui` 相关依赖（`23227ca` 原文）：

- `gallery/package.blood`：`ui`、`ui.tokens`、`ui.app`、`ui.web`、`color`、`image`（全部 `.Blood`）
- `packages/components/package.blood`：`ui`、`ui.doc`、`ui.tokens`、`motion`、`svg`、`color`
- `packages/headless/package.blood`：`ui`、`image`
- `packages/scene/package.blood`：`ui`

**所以「只把 `ui` 一行改成本地」会立刻缺 `ui.tokens`/`ui.app`/`ui.web` 等** —— 要么把它们逐个改成本地成员，要么整体保留 `.Blood` 只换 `ui`（不推荐：那样 `ui.tokens` 走 0.0.23 的 tag、`ui` 走我们的树，类型面容易对不上）。手册采用前者：**凡是从 `ui` 家族拿的，全走本地成员**。

## 4. 接法 A（推荐，第 1–3 步已实跑）

### 4.1 搭骨架（scratch，不进仓库）

```powershell
$root = '<repo>\build\blood-0.0.23'   # 0.0.23 release 树，gitignore 内
# 1) BloodHeroUI 已 pin 到 23227ca 的副本 source（只读参考）
git -C <repo>\build\bloodhero-reading checkout 23227ca
# 2) 复制成 hero\（剔除 .git），再加 workspace 成员
robocopy <repo>\build\anomalyco-blood-5c0f91d\hero "$root\hero" /E /NFL /NDL /NJH /NJS
Remove-Item "$root\hero\workspace.blood" -Force
Remove-Item "$root\hero\package.lock" -Force
```

要点（全是实测踩出来的）：

- `hero/workspace.blood` **删掉**（嵌套工作区无意义，grants 已合并到根）。
- `hero/package.lock` **删掉** —— 不删就报 `package.lock: external dependency needs blood pkg lock`。
- `hero/examples/*` 与 `hero/adapters/terminal` 先不挂成员 —— 少一个成员就少一份编译面；真要跑示例再加。

### 4.2 改 workspace.blood（成员 + grants）

```blood
Workspace {
    members: ["std", "compiler", "pkg/**", "docs", "apps/*", "bench/compress",
              "bench/everyday/etl", "bench/everyday/todobackend", "bench/everyday/webhook-hub",
              "bench/ui", "bench/wasm/resolver-probe",
              "hero/packages/*", "hero/gallery", "hero/checks", "hero/benchmarks"]
}
```

0.0.23 release 树的根 `workspace.blood` **只有 `members`，没有 `grants` 段**（实测），所以照原样只追加四个 hero 成员即可。

### 4.3 改清单：把 `source: .Blood` 去掉、`allow_callbacks` 删掉、**`allow_ffi` 必须留**

规则：

1. `ui` 家族与本树已有的 `color`/`image`/`motion`/`svg` 一律去 `source: .Blood`，变成工作区成员引用；
2. `allow_callbacks: [...]` **整条删掉**；
3. **`allow_ffi: true` 必须保留** —— 它才是把 `ui` 的原生 C 源拉进链接的开关。

| 文件 | 改后形态 |
| --- | --- |
| `hero/gallery/package.blood` | `Dep { name: "ui", allow_ffi: true }`；`ui.tokens` / `ui.app` / `ui.web` / `color` / `image` 只剩 `Dep { name: ... }` |
| `hero/packages/components/package.blood` | `Dep { name: "ui", allow_ffi: true }`，其余同上，`allow_callbacks` 删净 |
| `hero/packages/headless/package.blood`、`hero/packages/scene/package.blood`、`hero/checks/package.blood`、`hero/benchmarks/package.blood` | `Dep { name: "ui", allow_ffi: true }` |
| `hero/packages/core/package.blood`、`hero/packages/theme/package.blood` | 里面 `Dep { name: "color", source: .Blood }` 也要去 `source`，否则报 lock 错 |

> **两处订正（都是本轮实测，推翻本手册上一版）**
> 1. `allow_ffi` / `allow_callbacks` **不是**「都要保留」。原版 `allow_callbacks` 必须删：本地成员留着会报
>    `packages/components/package.blood: 7:9: 'allow_callbacks' wants callbacks approved only on an external (.Blood or .Git) dependency that is also granted allow_ffi: true`。
> 2. 但把 `allow_ffi: true` 一起删掉会**编译过、链接炸**：`blood build gallery.main` 报
>    `native link failed` + **21 个 `undefined symbol: blood_ui_*`**（`blood_ui_measure_text` / `blood_ui_present_frame` / `blood_ui_ime_commit` / `blood_ui_open` / `blood_ui_close` / `blood_ui_set_theme` …），且 DB 里 **一个 `d3d11`/`text_win` 的 C 对象都没有** —— 说明 `ui` 的原生源压根没被编进去。加回 `Dep { name: "ui", allow_ffi: true }` 后立刻 `ok: built`。
>    判据口径：**看链接错误里有没有 `blood_ui_*` 未定义符号**；有就是 `allow_ffi` 丢了，不是后端代码的问题。

### 4.4 判据（这一步不建 GPU）

```powershell
$env:BLOOD_CC='<clang-shim>'; $env:BLOOD_CPU='x86-64'
$env:BLOOD_DB='<work>\.blooddb-hero023'   # 必须在 checkout 之外！
Set-Location <repo>\build\blood-0.0.23
& '<toolchain>/b023\bin\blood.exe' check hero/gallery
```

- `BLOOD_DB` 放在 checkout 内会直接报 `cache directory "...\.blood-db" is inside checkout "..."; choose a directory outside the checkout`，check 连跑都不跑。
- 过：`ok: check`（exit 0）。**实测两次通过**（一次原始、一次把所有成员清单都加上 `allow_ffi` 后复跑）；2 核上冷建 DB 约 4–5 min，增量约 10–12 s。
- 反向对照（证明它真解析了 hero 的文件，不是空跑）：`check hero/gallery/demos/dates.blood` → `ok: check`、exit 0；`check hero/gallery/nosuch.blood` → exit 2。
- 失败点优先级：① motion 未绑定 → join 根用错了（回 §1.1，必须是 0.0.23 release 树）；② 缺 `ui.*` 成员（§3 的表没搬全）；③ `allow_callbacks` 没删；④ `allow_ffi` 删了 → 链接期 `blood_ui_*` 未定义；⑤ `package.lock` 没删；⑥ caps/grants 没合（`hero.capture` 要 `.Fs/.Process`）。

## 5. 接法 B（`.Path` 指外部树）——能做，但成员表要跟着改

`blood guide packages`（0.0.23 实测输出）原文：

> `.Path { path: "../shared" }` names a workspace folder relative to this package

也就是说 `.Path` 只能指向**工作区内的文件夹**，不能指向工作区外的任意盘路径。所以接法 B 实质是：把 `hero` 抄进我们的树（或把 `pkg/ui` 抄进 `hero-src`），再用 `.Path` 写相对路径。两种接法的成员覆盖面一样，A 更省事。

## 6. 验证阶梯（按 CPU 从少到多，一次只跑一档）

`blood build` 的入口写法是 **`包名.入口`**（`gallery/package.blood` 里有 `entry: "gallery.main"`），不是路径式：`blood build hero/gallery/main` 会报 `expected exactly one build entry`。

| 步 | 命令 | 通过判据 | 状态 / 数字 |
| --- | --- | --- | --- |
| 1 | `blood check hero/gallery` | `ok: check`（exit 0） | **通过**（两次；日志 `<work>\hero023_check.txt`、`check3.txt`） |
| 2 | `blood build gallery.main -o gallery-app.exe` → `.\gallery-app.exe --list-scenes` | 打印 **211** 个场景名 | **通过**：`ok: built`，exe 5,224,448 B；`--list-scenes` **211 行**（前缀分布 shell 场景 26 个名字 + `tile` 82 + `state` 20 + `focused` 83） |
| 3 | `--scene tile:button --theme light --scale 2 --snap button.png` 等 | 出图非空白、颜色合理 | **通过**：8 个场景全部出图（见 §6.1） |
| 4 | `--scene focused:tabs --fps 120 --frames 360 --trace tabs.json` 等批场景 | 全页无花屏、`--trace` 有帧数据 | **通过**：`focused:tabs` 60 帧唯一摘要 = 1（不抖）、`focused:spinner --motion full` 40 帧 40 摘要（动画在走）、211 场景亮暗双跑全出图，详见 §6.5 |

### 6.1 第 3 步实测数字（新后端 161346 B，CT 关）

| 场景 | 出图 | 尺寸 | 采样色数 | 深色像素占比 | 判读 |
| --- | --- | --- | --- | --- | --- |
| `tile:button`（light, scale 2） | 6395 B | 1248×722 | 68 | — | 底色 `245,245,245`、主色 `#0485F7` 约 2550 采样点 → 真按钮 |
| `overview`（light, 1200×800） | 79491 B | — | — | — | 与旧后端逐字节相同 |
| `overview`（dark, 1200×800） | 86256 B | — | — | — | 同上 |
| `focused:tabs` | 9068 B | — | — | — | 同上 |
| `tile:linechart`（light） | 6602 B | 624×361 | 36 | 0.08% | 折线图有内容 |
| `forms`（light） | 71515 B | 1200×800 | 346 | 0.67% | 表单有文字墨迹 |
| `modal-open`（dark） | 77703 B | 1200×800 | 463 | 96.38% | 深色主题正确铺满 |
| `colors`（light） | 100910 B | 1200×800 | 6051 | 2.09% | 色板网格 |

### 6.2 新旧后端对比（本轮最硬的判据）

同一个 join 树、同一条命令序列，只换 `pkg\ui\win\{d3d11_win.c,shaders_sm5.h}`（旧 145446 B → 新 161346 B）：

```
button.png   old D0B7B3BCD6A54B15  new D0B7B3BCD6A54B15  same=True
ov_light.png old 08263B4CB6CAF334  new 08263B4CB6CAF334  same=True
ov_dark.png  old 8A5BB9C786F9227F  new 8A5BB9C786F9227F  same=True
tabs.png     old 8A044A5498298842  new 8A044A5498298842  same=True
```

SHA256 全等 ⇒ **新后端在 0.0.23 旧 ABI 下走 A8 单图集路径时行为与旧后端完全一致，零视觉回归**。ClearType 双图集那一套在新 ABI 树上另有 P13/P17/P18/P19/P20 判据覆盖（`docs/27`、`docs/31`）。

> **防误读**：退出时那行 ui d3d11: fence N arms, M pending probes 里的 M 是 ence_pending_hits（src\win\d3d11_win.c:582/3584），语义是「ui_gpu_pending_fence 被问一次、答一次『还在飞』」的**轮询计数**，不是未回收 query 对象数。headless 模式没有 present，探针本来就不退；新旧后端 M 从 5955 变 14120（同为 360 帧）只是轮询次数变了，**不能据此判泄漏或回归**。真正的判据是出图 SHA256 与 P 系判据。

### 6.3 全域扫描：211 个场景全跑一遍（新后端，CT 关）

`--list-scenes` 的 211 个名字逐个跑一次 `--snap`，每张留 20 s 超时、产物落 `build\sweep211\`：

```powershell
$scenes = Get-Content scenes.txt                     # --list-scenes 的输出
foreach($s in $scenes){
  $p = "build\sweep211\" + ($s -replace '[:/\\]','_') + '.png'
  Start-Process .\gallery-app2.exe -ArgumentList @('--scene',$s,'--theme','light','--snap',$p) -Wait
}
```

结果（`<work>\sweep211.csv` + 图片逐张解码校验）：

| 判据 | 数字 |
| --- | --- |
| 场景数 / 出图数 | 211 / **211**（无缺失、无 0 字节、无超时） |
| 尺寸分布 | 624×361 ×102（82 tiles + 20 states）、726×420 ×83（focused）、1200×800 ×26（shell） |
| 解码失败 | 0 |
| 采样色数 < 3 | 3 张（`tile:skeleton` 灰占位、`tile:closebutton` 一个叉、`tile:spinner` 一段弧）—— 细笔画在 13 px 抽样下本就近似纯色，**不是空白** |
| 体积区间 | 1438 B（`tile:skeleton`）～ 100910 B（`colors`） |

这条扫描只是「不崩、能出图、尺寸对」；它**不判**视觉正确性（有没有花屏/错位得看图，或走第 4 步的 `--trace` 帧数据）。

### 6.4 上游自带验收件 `checks` 也跑通了（245 个图标全覆盖）

`hero/checks/main.blood` 是 BloodHeroUI 自己的图标覆盖校验：35×7=245 个 `hero.theme.IconName` 走 `hero.capture.command` 在 1120×224 画布上铺满，支持 `--scale 1|2` 两档。

```powershell
blood build checks.main -o hero-checks.exe        # ok: built（2,933,248 B）
.\hero-checks.exe --list-scenes                   # icons
.\hero-checks.exe --scene icons --theme light --scale 1 --snap icons_s1.png
.\hero-checks.exe --scene icons --theme light --scale 2 --snap icons_s2.png
```

判据（逐格扫 245 个 32×32 / 64×64 格，偏离纯白的像素计为墨迹）：

| 档 | 画布 | 空格数 | 每格墨迹（像素） |
| --- | --- | --- | --- |
| scale 1 | 1120×224 | **0 / 245** | 平均 149.8，min 32，max 272 |
| scale 2 | 2240×448（2×2 抽样） | **0 / 245** | 平均 144.8，min 32，max 256 |

**245 个图标在我们的 D3D11 后端上两档缩放全部落地，无一空格** —— 这是「换源不改码」这条路线能成立的最直接证据。

### 6.5 第 4 步：帧数据判读 + 双主题全域（数字口径）

`--trace FILE --trace-pixels` 会给每帧一个 `rgba_digest`（64 hex），正好用来看「动画在走 / 画面不抖」：

| 场景 | 帧数 | 唯一 digest | 判读 |
| --- | --- | --- | --- |
| `focused:tabs`（静止态，`--motion` 默认） | 60 | **1** | 画面完全稳定，无闪烁、无逐帧漂移 |
| `focused:spinner`（`--motion full`） | 40 | **40** | 动画时钟真的在走，每帧都产出新像素；`wants_frame` 40/40 为真 |

单帧 CPU（`cpu_ns`，headless 无 present）：`tabs` 8.8–19.4 µs、`spinner` 27.1–75.6 µs —— 这个数量级说明帧调度本身不是瓶颈。

**全域双主题**：211 个场景在 light 与 dark 各跑一遍，全部出图。

| 检查 | light | dark |
| --- | --- | --- |
| 出图数 | 211/211 | 211/211 |
| 0 字节 / 解码失败 | 0 / 0 | 0 / 0 |
| 纯黑块（>5%）| 0 | — |
| 洋红清屏色 | 0 | — |
| 近纯色图（主色 >99.9%） | 0 | 1（`tile:progresscircle`，小控件在深色卡上，9 px 抽样下的正常表现） |
| 大块纯白（>20%，dark 下会暴露主题没生效） | — | 0 |

主题确实生效（平均亮度，12 px 抽样）：`overview` 247 → 25、`forms` 248.6 → 26.5、`colors` 239.3 → 31.5、`modal-open` 181.3 → 19.2、`buttons` 247.8 → 26.6（**light/dark 亮度比 7.6–9.9**）。

> 视觉正确性（有没有局部错位、字重怪、圆角发毛）**只能靠人眼看图**。为此把 211 张按 12 列拼成联络表：`<work>\contact_tiles.png`（82）、`contact_focused.png`（83）、`contact_states.png`（20）、`contact_tiles_dark.png`（82，暗色）。

**人眼判读结论（2026-12-28）**：用户逐张看过亮、暗两套图，结论「都挺不错」—— 未见局部错位、字重异常、圆角发毛。**至此 §6 四步阶梯全部通过**，四步各有独立判据（check / 场景数 / 出图 / 帧数据+人眼），没有一步是靠推断补的。

**逐图说明页（给手机看）**：把 211 场景 × 亮/暗导出成静态页，每张图配一段「这是什么控件、该看哪些细节」，支持按四组筛选、亮暗切换、名字/说明搜索，文案集中在 `lanzone_meta.json`（211 条，无回退到通用描述）。用 `lan-jumpbox` 技能起服务（`serve -Dir <页面目录> -Port 8899` + `up -Route dnat`），WiFi 侧设备开 `http://<跳板机 wlan IP>:8899/`；**电脑在 USB 共享网段时 `<pc-ip>` 在 WiFi 侧不可路由**，别把电脑 IP 发给手机。

## 7. 已知卡点（按严重度）

1. **二阶漂移**（已实锤）：BloodHeroUI@23227ca 依赖的是 0.0.23 **release** 的 `ui`（`ui.motion.*` 那套），不是 master 快照。用错树 → `ui.motion.SWIFT is not bound`。见 §1.1。
2. **`allow_ffi` 是链接开关**（已实锤）：删了它 → 编译过、链接 21 个 `blood_ui_*` 未定义。见 §4.3 订正 2。
3. **外部纹理注册缺口**（上游 `#4127`）：本仓只有 `ui_gpu_upload_external_pixels` / `ui_gpu_clear_external_texture`（像素级），**没有「注册外部 `ID3D11Texture2D`」入口**。gallery 的 `ui.web` 嵌页与图片类控件大概率卡这里。真要跑通只有两条路：上游补 API 后跟进，或该场景标记不支持 —— **不在后端加特化路径**（`29 §6`）。
4. **本树 CT 打不开**：0.0.23 的 `ui_win.h` 没有 `BLOOD_WIN_TITLEBAR_NO_F11`，ClearType 分支被 `#if` 关掉；要看 CT 效果得在 master 快照那套新 ABI 上做（`27`/`31`），两边不要混着判。
5. **A8 单通道图集**：245 个图标走矢量 slab，理论上不吃图集；`checks` 的两档缩放校验若走掩码图集要单独看。
6. **混合态变体数量**：按钮/卡片半透明叠层依赖线性光补偿（`hero.for_blend`），变体够不够只有真跑才知道。
7. **U1–U8 语义差异**：不影响能否上屏，只影响「像不像官方」。U7（web 不画三角形）、U8（弹簧容差）在 `23227ca` 已写明。

## 8. 纪律与当前状态

- 兼容对象永远是**上游 0.0.23**；BloodHeroUI 的要求与上游冲突时以上游为准。
- 不改它仓库、不提 issue 到它仓库（只读参考）；Apache-2.0 的 NOTICE 义务因「只依赖不复制源码」不触发。
- 当前状态：**第 1–4 步全部通过**（check 两次、`--list-scenes` 211、8 图新旧后端 SHA256 全等、211×2 全域出图、245 图标零空格、帧数据不抖/动画在走、人眼判读「都挺不错」）。本机编译经用户授权后执行，同一时刻只许一个构建/探针（`28`）。
- 这套 gallery 的定位是**实接验收夹具，不是兼容目标**：它证明「任何按 `pkg/ui` 公共 ABI 写的 Blood UI 代码（含第三方组件库）都能跑在我们后端上」，而不证明「与上游逐像素一致」。
- 复跑提示：`check` 约 10–12 s（增量）；`build gallery.main` 全量约 90–210 s；出图每张 < 2 s。所有产物都在 `build\blood-0.0.23\` 与 `<work>\`（gitignore 外，不入库）。
## 9. 版本跟踪（2026-12-28 核对）：上游 v0.0.25 对 v0.0.23 的 ABI 差量

上游现状：最新 stable **v0.0.25**（2026-12-27 06:47Z），`dev` 分支 2026-12-28 09:31Z 仍在推。我们 pin 在 **v0.0.23**，区间 `v0.0.23...v0.0.25` = **1055 commits**（compare 只回 250 条提交 / 300 个文件，已截断）。

**结论：适配层不需要改，差量是纯超集 + 纯注释/宏增量。**

| 头文件 | v0.0.23 | v0.0.25 | 差量 |
| --- | --- | --- | --- |
| `ui/ui_host_abi_gen.h`（59 个 `blood_ui_*`） | SHA256 `6B7EFB146394` | 相同 | **零变化** |
| `ui/ui_clips.h` | SHA256 `F8CC053F783A` | 相同 | **零变化** |
| `ui/win/ui_win.h` 原型 | 23 | 27 | **0 删除、0 修改、+4** |
| `ui/ui_host_abi.h` | 247 行 | 261 行 | 全增量（宏/注释），结构体不动 |

新增 4 个入口：

```
void     ui_gpu_refresh_cleartype(void);                    // 重读 SPI_GETFONTSMOOTHING* 与 env 覆盖，可在 WM_SETTINGCHANGE 调
bool     ui_gpu_reload_shaders_async(UiGpu*, const uint8_t*, uint64_t);
void     ui_gpu_set_shader_ready_cb(UiGpu*, void (*cb)(void*), void *ctx);
uint64_t ui_gpu_shader_reload_status(UiGpu*, uint8_t*, uint64_t);
```

后三个与 `docs/24` 的 F3 热重载三接口**逐字相同**（`reload_shaders_async` / `set_shader_ready_cb` / `shader_reload_status`，含 `state<<32 | elapsed_ms<<36 | msg_len<<52` 状态打包）——即上游已把我们的接口正式纳入 ABI。`refresh_cleartype` 我们 `d3d11_win.c` 里已实现（2 处引用），但 `src/win/ui_win.h` **缺声明**（26/27）。

`ui_host_abi.h` 增量三条：`UI_A11Y_ROLE_RADIO_BUTTON 12` / `UI_A11Y_ROLE_IMAGE 13`；指针键位 `UI_BUTTON_LEFT/RIGHT/MIDDLE` + `UI_BUTTON_SHIFT 16` + `UI_BUTTON_MASK 0x00030000`（`HostEvent.mods` bit16..17，与 `UI_MOD_*` bit0..4、`UI_WHEEL_PHASE_MASK` bit16..18 靠 `kind` 区分）；`EV_RESIZE` 载荷语义写明为 **1/16 pt**（`width = a/16.0`）。三者都在 shell 层消费，后端不碰。

**接得上吗**：用上游 0.0.25 的 `win/shell_win.c`（254039 B）逐符号核对，它引用 **23 个 `ui_gpu_*`**，我们后端定义 **27 个**（多 4 个 device-removed/recover 调试用），`missing = 0`。`ui_gpu_render` 与 `ui_gpu_text` 签名逐字未变。

**要不要迁**（两条都已确认）：

1. 上游 `pkg/ui/win/` 仍然**只有 `d3d12_win.c`**（新增 `dwrite_c.h` / `shaders.hlsl` / `shaders_dxil.inc`），没有 D3D11 —— 我们依旧是"换源"路线：`package.blood` 的 `windows` 段把 `win/d3d12_win.c` 换成 `win/d3d11_win.c`，`libs` 去掉 `d3d12` / `dcomp`。
2. `ui_gpu_read_pixels` 的注释在 0.0.25 补写成"**sRGB-encoded linear-premultiplied**"（旧版只写 tight BGRA8），与我们 `save_png` 反预乘的修法一致（PNG 要 straight alpha），无需改码。

迁移成本（按 0.0.23 那次的实测）：换源 + 改 `package.blood` + 补 1 个声明 ≈ 1 小时内；重跑 §6 四步阶梯 ≈ 半小时（211×2 出图约 2 min）；CT 判据 C1–C6 要等 CPU 空档。**收益**：能吃 BloodHeroUI `v0.2.0`（`9ba142d`，2026-12-28 03:13Z，要求工具链 0.0.25，含 native Charts family），且摆脱 0.0.23 的 motion 二阶漂移。