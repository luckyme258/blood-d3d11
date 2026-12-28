# 16 · LLDB：补上交互式调试（2026-12-25）

## 1. 为什么要装它

`docs/14`、`docs/15` 把「崩了看现场」补上了：`crash_dump.c` 出 JSON、`sym_addr` 把 RVA 翻成源码行、`dmp_threads` 出全线程 minidump。这三样解决了**事后**定位。

但 9 场景对比里有一项始终空着：**断点 / 单步 / 看变量**。这不是事后分析，是「程序停在那里，我改一个值再看一遍」。`crash_dump` 那一套结构上做不到——它只在崩溃那一刻采一次样。

结论是：**9 项差距里 8 项不需要装东西，只有这一项需要，而它只需要 150 MB，不是 6–9 GB 的 MSVC 全家桶。**

因此本轮只装 LLDB，**只当调试器，构建链一行不改**。

## 2. 装了什么、在哪、多大

```
<local-path>
├── lldb.cmd              # 启动器，转发到 bin\lldb.exe
└── bin\                  # 150 MB / 16 个文件
    ├── lldb.exe                    0.2 MB   启动器
    ├── lldb-server.exe            21.6 MB   远程/attach 用
    ├── lldb-argdumper.exe          0.1 MB
    ├── lldb-dap.exe                0.5 MB   VSCode DAP 适配
    ├── liblldb.dll               118.7 MB   调试器本体
    ├── python310.dll               4.3 MB   ← 必带，见坑 2
    ├── python310.zip               2.5 MB   ← 必带，见坑 3
    └── msvcp140*.dll / vcruntime140*.dll / concrt140.dll / ucrtbase.dll
```

来源：`clang+llvm-18.1.8-x86_64-pc-windows-msvc.tar.xz`（936.2 MB，GitHub release）。
**没有安装器，没有注册表，没有 PATH 污染，删目录即卸载。**

## 3. 三个坑（全部实测踩过）

### 坑 1：Windows 自带 `bsdtar` 解不了 xz

```
bsdtar 3.4.3 - libarchive 3.4.3 zlib/1.2.5.f-ipp bz2lib/1.0.6
```

依赖列表里**只有 zlib 和 bz2lib，没有 lzma**。`tar -tf x.tar.xz` 直接 `exit=1`。
包本身是好的，头 6 字节 `FD 37 7A 58 5A 00` 是标准 xz 魔数。

解不开不是文件坏，是工具缺解码器。

**解法**：本机有 `python`（3.15.2），Python 的 `tarfile` 自带 lzma：

```powershell
& python E:\tools\unxz.py E:\tools\llvm-18.1.8-win64.tar.xz E:\tools\llvm18
```

`unxz.py` 逐条 `tf.extract(m, dst, filter="fully_trusted")` 并每 2000 条打进度——936 MB 的 xz 解到 4.5 GB 要几分钟，没有进度会误判卡死。
实测解出 **4,552 MB**。

### 坑 2：缺 `python310.dll`，`lldb.exe` 直接 `0xC0000135`

第一次跑：

```
& lldb.exe --version
exit=-1073741515        # 0xC0000135 = STATUS_DLL_NOT_FOUND
```

裸 `0xC0000135` 不知道缺哪个，得有 dumpbin——而本机没有 Windows SDK。
于是写了 `verify/pe_imports.py`（纯 `struct` 解 PE 导入目录，不依赖 pefile）：

```
== liblldb.dll
   python310.dll        ← 就是它
   MSVCP140.dll
   KERNEL32.dll / PSAPI.DLL / ADVAPI32.dll / WS2_32.dll / RPCRT4.dll
   dbghelp.dll / USER32.dll / OLEAUT32.dll / VERSION.dll
   ...
```

**LLVM 18 的 Windows 包是用 Python 3.10 编的，但没把 `python310.dll` 打进去。**官方要求用户自己装 Python。

不需要装 Python，8.2 MB 的 embeddable zip 就够：

```
https://www.python.org/ftp/python/3.10.11/python-3.10.11-embed-amd64.zip
```

### 坑 3：还缺标准库，报 `No module named 'encodings'`

只放 `python310.dll` 不够：

```
Fatal Python error: init_fs_encoding: failed to get the Python codec of the filesystem encoding
ModuleNotFoundError: No module named 'encodings'
  sys.path = [
    '...\bin\python310.zip',   ← 它是把 lldb.exe 当解释器，去 bin 下找
    '.\DLLs', '.\lib', '...\bin',
  ]
```

Python 把 `lldb.exe` 当解释器，`sys.prefix` 为空，于是去 `bin\python310.zip` 找 `encodings`。

**解法**：把 embeddable 包里的 `python310.zip` 也复制到 `bin\`。放进去后 `EXIT=0`、输出 `lldb version 18.1.8`。

## 4. 实测：四项能力全通

靶子 `verify/lbtest.c`（有函数、参数、局部变量、全局变量、循环），
`zig cc -target x86_64-windows-gnu -mcpu=baseline -O0 -gdwarf-4`，830,464 B。

### 4.1 断点 + 栈 + 变量

```
(lldb) b add
Breakpoint 1: where = lbtest.exe`add + 16 at lbtest.c:8, address = 0x0000000140001140
(lldb) run
* thread #1, stop reason = breakpoint 1.1
    frame #0: lbtest.exe`add(a=0, b=0) at lbtest.c:8
   5   	static int g_counter = 0;
   7   	static int add(int a, int b) {
-> 8   	    int s = a + b;
(lldb) frame variable
(int) a = 0
(int) b = 0
(int) s = 658
```

**源码窗口带箭头直接显示当前行**，参数当场可见——这是 `crash_dump` 结构上给不了的。

### 4.2 单步

```
(lldb) next
    frame #0: lbtest.exe`add(a=0, b=0) at lbtest.c:9
-> 9   	    return s;
(lldb) frame variable
(int) a = 0
(int) b = 0
(int) s = 0            ← 从 658 变成 0，说明第 8 行真的执行了
```

### 4.3 循环重复命中

`continue` 三次，分别命中 `add(a=0,b=0)` → `add(a=0,b=10)` → `add(a=20,b=20)`，
与 `total` 依次 0 → 10 → 40 的累加逻辑吻合，程序最终 `final total=60` 与裸跑一致。

### 4.4 崩溃现场 + 全线程栈

靶子 `verify/crash_bait_O0.exe`（-O0，`layer3` 空指针读）：

```
* thread #1, stop reason = Exception 0xc0000005 encountered at address 0x7ff663ea1632:
                          Access violation reading location 0x00000000
  * frame #0: crash_bait_O0.exe`layer3(p=0x0000000000000000) at crash_bait.c:49
    frame #1: crash_bait_O0.exe`layer2(p=0x0000000000000000) at crash_bait.c:55
    frame #2: crash_bait_O0.exe`layer1(p=0x0000000000000000) at crash_bait.c:61
    frame #3: crash_bait_O0.exe`main(argc=2, argv=0x000001a6f1fe67a0) at crash_bait.c:91
    frame #4: crash_bait_O0.exe
    frame #5: kernel32.dll`BaseThreadInitThunk + 16
    frame #6: ntdll.dll`RtlUserThreadStart + 43
```

**关键差异**：这是**完整 unwind**，不是 `dmp_threads` 的浅栈扫描。
`layer3 → layer2 → layer1 → main` 四层逐帧精确，连 `p=0x0` 都带出来，末尾系统帧也完整。

`thread backtrace all` 六线程：

| 线程 | 最新业务帧 | 行号 | 源码 |
|---|---|---|---|
| #1（崩溃） | `layer3(p=0x0)` | 49 | `int v = *p;` |
| #1 | `layer2(p=0x0)` | 55 | `int r = layer3(p);` |
| #1 | `layer1(p=0x0)` | 61 | `int r = layer2(p);` |
| #1 | `main(argc=2)` | 91 | `int r = layer1(NULL);` |
| #3 | `bg_wait(p=0x0)` | 27 | `WaitForSingleObject` |
| #4 | `bg_tick(p=0x0)` | 33 | `Sleep(1000);` |
| #5 | `bg_spin(p=0x0)` | 0 | （死循环，无行映射） |

比起 `dmp_threads` 手工解析 minidump，这里**连系统 DLL 帧都能解析**（`KernelBase!WaitForSingleObjectEx`、`SleepEx`、`RtlDelayExecution`）。

## 5. 与自研组合的能力对照

| 能力 | crash_dump + sym_addr + dmp_threads | LLDB 150 MB |
|---|---|---|
| 崩溃后定位到源码行 | 有 | 有（更直接，带参数值） |
| 全线程栈 | 有（浅栈，需手工解析 dump） | 有（完整 unwind，含系统帧） |
| 断点 | 无 | 有 |
| 单步 | 无 | 有 |
| 看/改变量 | 无（只能看崩溃帧） | 有 |
| 条件断点 / 数据断点 | 无 | 有 |
| 事后离线分析（拿到客户机器上的 dump） | 有，零依赖 | **有，但需在目标机上放 150 MB** |
| 零安装 | 是（只用 System32） | 是（绿色解压，不用注册表/安装器） |

**两者不是替代关系**：`crash_dump` 那一套体积近乎为零、可以在用户机器上静默部署，适合「崩了以后回传证据」；LLDB 适合「我在开发机上，停下来看发生了什么」。**两条路都留**。

## 6. 边界（明确没做到）

1. **`script` 命令不可用**。Python 绑定 `_lldb.cp310-win_amd64.pyd` 自己有 118.7 MB（把整个 LLDB 又静态链了一遍），只为 `script` 与自定义 formatter 服务。本轮没装，启动时 stderr 会有一行 `No module named 'lldb'`，**不影响任何核心调试**。要 `script` 就再从包里把这个 pyd 抠出来。
2. **不认 PDB / CodeView**。目标必须带 DWARF（`-gdwarf-4`）。裸 `-g` 在 zig cc 下会产 CodeView（见 `docs/13`），LLDB 读不了。
3. **DWARF 5 未验证**。zig 预编译 libc 用的是 DWARF 5，`sym_addr` 会跳过（`skipped 42`）；LLDB 原生支持 v5，但本轮靶子全是 `-gdwarf-4`，**v5 没有实测**。
4. **`-O1` 以上行号会漂移**。内联重排导致，MSVC 也一样。要精确单步用 `-O0`。
5. **`bg_spin` 显示 `crash_bait.c:0`**。`volatile x++` 死循环被优化到无行号映射，属正常。

## 7. 复现

```powershell
# 1. 下包（936 MB；aria2c 16 线程 + gh-proxy 镜像）
& <tools>/ari2c\aria2-1.37.0-win-64bit-build1\aria2c.exe -x16 -s16 -k1M --file-allocation=none `
  -d E:\tools -o llvm-18.1.8-win64.tar.xz `
  https://gh-proxy.com/https://github.com/llvm/llvm-project/releases/download/llvmorg-18.1.8/clang+llvm-18.1.8-x86_64-pc-windows-msvc.tar.xz

# 2. 解压（bsdtar 解不了 xz，用 Python）
& python E:\tools\unxz.py E:\tools\llvm-18.1.8-win64.tar.xz E:\tools\llvm18

# 3. 补 Python 3.10 的两个文件（否则 0xC0000135 / No module named 'encodings'）
#    下载 python-3.10.11-embed-amd64.zip 后
Copy-Item E:\tools\python310\python310.dll      E:\tools\llvm18\clang+llvm-18.1.8-x86_64-pc-windows-msvc\bin\
Copy-Item E:\tools\python310\python310.zip      E:\tools\llvm18\clang+llvm-18.1.8-x86_64-pc-windows-msvc\bin\

# 4. 抠最小集到 <local-path> 2 节清单），然后删原始 4.5 GB 解压树
```

日常用法：

```powershell
# 交互式
& <local-path> <repo>\verify\lbtest.exe

# 批处理（命令写文件，用 -s；-o 传带空格的命令会丢正文）
& <local-path> -b -s cmds.txt -- prog.exe
```

`cmds.txt` 示例：

```
settings set target.run-args 参数1 参数2
b add
run
bt
frame variable
next
continue
quit
```

## 8. 与构建链的关系

**零改动。** `BLOOD_CC` 还是 `<clang-shim>`（zig cc 垫片），`BLOOD_CPU` 还是 `x86-64`，`BLOOD_DEBUG=1` 还是注入 `-gdwarf-4`——而这些 DWARF 正好是 LLDB 要读的格式。

装 LLDB 之前垫片就有 `BLOOD_DEBUG` 开关（`docs/13`），本轮只是给这些 DWARF 找了个消费者。**构建链没有任何一行因为装 LLDB 而改变。**
