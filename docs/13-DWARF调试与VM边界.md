# 13 · DWARF 调试信息打通 与 VM 引擎边界

> 基准：Blood v0.0.23（commit `5451f8f8`）· 验证时间 2026-12-25 18:00–18:05
> 环境：联想 Erazer T425 / A4-5300 / Radeon HD 7480D / Win11
> 前提：零安装编译链（见 `docs/12`），`BLOOD_CC=<clang-shim>`、`BLOOD_CPU=x86-64`

## 0. 要解决的问题

零安装方案（垫片冒充 clang → 转发 `zig cc`）能编能跑，但产物**没有任何调试信息**：垫片在链接阶段把 `/DEBUG`、`/PDB:`、`/Wl,/…` 全部丢弃，因此既没有 PDB，也连 DWARF 都没有。后果是崩溃只能靠 printf。

问题：能不能不装 6–9 GB 的 LLVM + VS Build Tools，把调试能力做回来？

**结论：能。** mingw 路线本来就有 DWARF，是我们自己没要。补上之后得到 6 个 `.debug_*` 段，覆盖断点 / 单步 / 变量 / 调用栈 / 行号映射——PDB 日常用途的绝大部分。

## 1. 关键发现：裸 `-g` 产的是 CodeView，不是 DWARF

`zig cc` 在 Windows target 下，`-g` 默认产 **CodeView**（COFF 里的 `.debug$S` / `.debug$T`）。而 lld 在 `windows-gnu` 下**不合成 PDB**，于是 CodeView 白存，PE 里什么都没有。

实测三段对照（同一份 `int f(void){return 1;}`）：

| 编译参数 | COFF section | 有 DWARF 吗 |
|---|---|---|
| 无 `-g` | `.text .data .bss .xdata .debug$S .debug$T .pdata` | ❌ |
| `-g` | 同上，`.debug$S`=372 `.debug$T`=7872 | ❌（是 CodeView） |
| `-g -gdwarf-4` | 追加 `.debug_abbrev` `.debug_info` `.debug_str` `.debug_line` | ✅ |
| `-gdwarf-4`（单独） | 同 `-g -gdwarf-4` | ✅ |

**必须显式写 `-gdwarf-4`。**

## 2. 改动（`tools/clang_shim.c`）

三处，都在垫片里，上游与 `pkg/ui` 源码零改动。

### 2.1 新增调试注入（`BLOOD_DEBUG=1` 开关）

```c
int want_debug = 0;
{ const char *d = getenv("BLOOD_DEBUG"); if (d && *d && strcmp(d, "0") != 0) want_debug = 1; }
if (is_compile && want_debug) nargv[j++] = (char *)"-gdwarf-4";
```

- 默认不注入，`BLOOD_DEBUG=1` 才开，与现有 `ZFLY_*` 钩子文化一致
- 只加在**编译**调用（`-c`）上，不加在链接调用上
- 选 `-gdwarf-4` 而非 `-g`，理由见 §1

### 2.2 顺手修掉一个真 bug：`-E` 被误判成链接

早期版本只认 `-c` 判定编译，而 Blood 会先跑一次 `-E -MD -MF dep-N.d` 做**头文件依赖扫描**。这次调用没有 `-c`，于是被当成链接，导致：

1. `-Wl,/…`、`/PDB:` 等过滤逻辑误作用于预处理命令行（无害但错）
2. **给它追加了 `synch_shim.obj`**（真正的隐患）

改为：

```c
int is_compile = 0;
for (int i = 1; i < argc; i++) {
    const char *a = argv[i];
    if (strcmp(a,"-c")==0 || strcmp(a,"-E")==0 || strcmp(a,"-S")==0) is_compile = 1;
    else if (a[0]=='-' && a[1]=='M') is_compile = 1;
}
int is_link = !is_compile;
```

后续所有 `if (!is_compile)` 改判 `if (is_link)`。

## 3. 实测数字

| 项目 | 无调试 | `BLOOD_DEBUG=1` | 变化 |
|---|---|---|---|
| `blood build bench/ui` 耗时 | 90 s | 108.4 s | **+20%** |
| `ui.exe` 体积 | 2,367,488 B | 2,873,344 B | **+21%** |
| PE section 数 | 8 | 14 | +6 |
| 运行结果 | `all_ok:true` | `all_ok:true` | 无影响 |
| 峰值内存 | 14 MiB | 14 MiB | 无变化 |
| 运行耗时 | 0.4 s | 0.5 s | 无实质差异 |

### 3.1 PE 里的 6 个 DWARF 段

```
.debug_abbrev     5,120 B
.debug_info     196,608 B   ← 主体
.debug_line      37,888 B   ← 行号表，断点的地基
.debug_loc      182,272 B   ← 变量位置
.debug_ranges    18,432 B
.debug_str       65,024 B
```

### 3.2 内容自证（`.debug_str` 摘录）

不是空段，里面是真实的名字与路径：

```
clang version 22.1.8
<local-path>
<local-path>
blood_linux_stage_layer
blood_linux_layer_active
DXGI_FORMAT_R8G8B8A8_UNORM
uint64_t
request / count / handle
```

- 5 个 C 源（`d3d11_win.c` `shell_win.c` `text_win.c` `uia_win.c` `wayland_stubs.c`）路径全部命中
- 有函数名、类型名、局部变量名 —— 具备源码级调试所需的全部要素

### 3.3 附带发现：zig 内置 clang 是 22.1.8

`.debug_str` 里的 producer 字符串写着 `clang version 22.1.8`，而垫片冒充的身份是 `17.0.6`。也就是说：**功能上用的是 clang 22，只是对 Blood 谎报 17**。这不影响正确性，但说明"版本号"这一层纯属接口需要。

## 4. VM 引擎边界（`--engine vm`）

### 4.1 它是什么

Blood 有一条不产原生机器码的执行路径，只服务**测试**。证据来自 CLI：

- `blood test … [--engine vm|native]` —— **只有 `test` 有 `--engine`**
- `blood run` 的选项只有 `--dev --release --symbols --target`，**没有 `--engine`**
- 帮助原文：`--trace is a switch that traces one test, one seed or one replay **on the VM**`
- 环境变量：`BLOOD_TEST_VM=1`（VM lane for pure tests）、`BLOOD_TEST_CC=clang|libllvm`

### 4.2 能做什么 / 不能做什么

| 能力 | 结论 |
|---|---|
| 跑单测（不产原生码） | ✅ 实测 0.9 s、`executed=1 passed=1`（native 要 7.4 s） |
| trace 单个测试（逐条） | ✅ `--trace TEST` / `--trace --replay TOKEN` |
| 跑完整程序入口（main / 窗口） | ❌ `run` 没有引擎选项，做不到 |
| 替代 PDB 做整程序调试 | ❌ 不是这个定位 |

**结论：VM 是"逻辑层快速验证器"，不是"整程序调试器"。** 价值在于改一行逻辑后跑测试只要 0.9 s 且能 trace，比 native 快 8 倍；不能用它替代符号调试。

### 4.3 顺带排除：`--symbols` 不管调试信息

`blood build --symbols` 实测：probe 抓到 37,809 B 调用记录，**一条 `-g` 都没有**，产物仍是 2,367,488 B。`--symbols` 与调试信息无关。

## 5. 还差什么

调试信息**已经产出**，缺的是一个能读 DWARF 的调试器：

| 方案 | 体积 | 能给什么 |
|---|---|---|
| `llvm-dwarfdump` 单文件 | 约 20–30 MB | 只验证/反查，不能断点 |
| 精简 LLDB（`lldb.exe` + `liblldb.dll` + 依赖） | 约 200 MB | 断点 / 单步 / 看变量 / 调用栈 |
| 完整 LLVM 安装 | 1.3–1.8 GB | 同上 + 全套工具 |
| 官方 MSVC + Windows SDK | 6–9 GB | 加 PDB + WinDbg `!analyze` + VS 集成 |

对"崩了能定位"这个诉求，200 MB 的 LLDB 已经够；6–9 GB 只买到 WinDbg 生态和 VS 图形集成。

## 6. 复现

```powershell
$env:BLOOD_CC='<clang-shim>'
$env:BLOOD_CPU='x86-64'
$env:BLOOD_DEBUG='1'          # 开 DWARF
cd <repo>\build\blood-0.0.23
& <toolchain>/b023\bin\blood.exe build bench/ui -o ui_dbg.exe
& .\ui_dbg.exe                 # 应输出 all_ok:true
```

PE 段自检：读 section 表，确认存在 `.debug_info` / `.debug_line` / `.debug_str` / `.debug_abbrev` / `.debug_loc` / `.debug_ranges` 六段。

## 7. 未验 / 已知边界

- **LLDB 实际断点未验证**：本机没有 LLDB，目前只证明"调试段存在且内容正确"，没有证明"调试器能挂上去"。这是下一步。
- 仍无 PDB：`/DEBUG`、`/PDB:` 依旧被丢弃（`windows-gnu` 下无意义）。WinDbg 的 `!analyze -v`、VS 图形调试不可用。
- 未做 minidump：崩溃现场自动落盘还没写。
- `.debug_loc` 有 182 KB，说明变量位置信息包含在内，但未做端到端"在调试器里看变量"的验证。
