# 15 · 全线程现场：minidump + 全部线程栈

> 2026-12-25。`docs/14` 补上了「崩在哪一行」，但只覆盖**崩溃线程**。
> 真出现死锁 / 卡死 / 某个后台线程把状态搞坏时，要看的是「崩的那一刻别的线程都在干什么」——
> 这正是 WinDbg 里 `~*k` 干的事。本轮补上这一段，仍然零安装。

---

## 0. 为什么这条不能靠 JSON 解决

`crash_dump` 的 JSON 是在 handler 里现场算的，只能拿到**当前线程**的栈（`RtlVirtualUnwind` 顺着自己的 CONTEXT 走）。

要看别的线程，必须趁进程还没被拆掉时抓它们的寄存器快照。这件事 Windows 已经替你做了 —— `MiniDumpWriteDump` 会遍历全部线程写 CONTEXT + 栈内存。

---

## 1. 方案

| 环节 | 做什么 | 依赖 |
|---|---|---|
| 崩溃瞬间 | `crash_dump_install_ex(json, dmp)` → handler 里先落 minidump，再写 JSON | `dbghelp.dll`（**System32 自带**） |
| 事后 | `dmp_threads.exe <dmp>` 解析，逐线程输出 RIP + 栈上返回地址候选 | 无 |
| 落成源码行 | `sym_addr.exe -rva ...`（复用 `docs/14`） | 无 |

**`dbghelp.dll` 是 Windows 系统组件，不是 Debugging Tools 的一部分。** 所以这一步依然零安装 —— 不需要装 SDK、不需要装 WinDbg。

dump 类型用 `MiniDumpNormal`（0x0）：含模块表、线程表、每线程栈内存、异常流。实测 36 KB，足够。

---

## 2. 实测

靶子：`crash_bait.exe` 起 3 个后台线程（一个等事件、一个循环 Sleep、一个死循环自增），主线程穿三层函数后空指针读。

```
dmp        : build\crash_mt.dmp
file_size  : 36238
modules    : 13
threads    : 6
mem_ranges : 12
main_mod   : <repo>\verify\crash_bait_O0.exe  base=0x7FF7179D0000 size=974848
exception  : tid=5292 code=0xC0000005 addr=0x7FF7179D1632

--- thread 0  tid=5292  [FAULTING] ---
  rip  0x00007FF7179D1632  [crash_bait_O0.exe + 0x1632]  rva=5682
  stack (由内向外):
    rva=5598
    rva=5438
    rva=5098
```

7 个 RVA 全部符号化成功，无一落空：

| 线程 | RVA | 行号 | 源码 | 含义 |
|---|---|---|---|---|
| 0（崩溃） | 5682 | 49 | `int v = *p;` | **崩溃指令** |
| 0 | 5598 | 55 | `int r = layer3(p);` | layer2 的调用点 |
| 0 | 5438 | 61 | `int r = layer2(p);` | layer1 的调用点 |
| 0 | 5098 | 91 | `int r = layer1(NULL);` | main 的调用点 |
| 3 | 5232 | 28 | `return 0;` | `bg_wait` 等事件返回 |
| 4 | 5273 | 33 | `Sleep(1000);` | `bg_tick` 在睡 |
| 5 | 5309 | 41 | `x++;` | `bg_spin` 在算 |

崩溃线程的 `rip rva=5682` 与 JSON 里的 `address_rva: 5682` **完全一致**，两条独立采集路径互相印证。

线程 1、2 的 RIP 在 `ntdll.dll + 0xA6F14`（`NtWaitForSingleObject` 附近），栈上没有主模块地址 —— 这是正确的：它们确实停在 ntdll 里，还没返回用户代码。

---

## 3. 踩到的两个坑

### 3.1 faulting 线程的 CONTEXT 要用 ExceptionStream，不能用 ThreadList

第一版直接读每个线程的 `ThreadContext`，结果崩溃线程的 RIP 指向 `ntdll.dll + 0xA5234`。

原因：`ThreadList` 里存的是 **dbghelp 被调用那一刻**的现场，而此时本线程已经走在异常派发路径上了。真正崩溃那一刻的寄存器在 `ExceptionStream.ThreadContext` 里。

改成：`tid == ExceptionStream.ThreadId` 时优先用 `ExceptionStream.ThreadContext`。改完 `rip` 立刻对上 `address_rva`。

### 3.2 浅栈扫描必须限定 `.text`

第一版用「落在模块映像内」判断，结果混进一条 `.rdata` 的地址（rva 918344）。那是栈上存的某个函数指针 / 数据指针，被当成了返回地址。

改成从磁盘 PE 读 `.text` 的 `[RVA, RVA+Size)`，只认这个区间。噪音消失，顺序也干净了。

### 3.3 栈方向

从 `rsp` 往上读，先遇到的是**最内层**的返回地址。第一版反序打印，把最外层排到了最前面，语义错了。改成按 `rsp` 递增输出即可。

---

## 4. 已知边界

### 4.1 这是「浅栈」，不是完整 unwind

实现是：从 `rsp` 起扫 512 字节（64 个 QWORD），挑落在 `.text` 内的值当返回地址候选。

**为什么不用 `RtlVirtualUnwind` 做完整展开**：它会通过 `FunctionEntry->UnwindData`（一个 RVA）自己加到 `ImageBase` 上去解引用 `UNWIND_INFO`。离线场景下那个地址属于已经死掉的进程，直接访问就是二次崩溃。

要完整 unwind 有两条路：
- 自己实现 x64 unwind opcode 解释器（`UWOP_PUSH_NONVOL` / `UWOP_ALLOC_LARGE` / `UWOP_SET_FPREG` / `UWOP_SAVE_NONVOL` 等十来种）
- 或者把 minidump 的内存映射回真实地址后 `VirtualAlloc` 占位，再喂给 `RtlVirtualUnwind` —— 脆弱，不做

浅栈的实用价值：**能看出「这条线程在哪个函数里、上一层大概是谁」**，定位死锁/卡住足够了。精确到帧号的那种需求才需要完整 unwind。

### 4.2 只符号化主模块

别的模块（DLL）的地址会标出 `[模块名 + RVA]`，但不会落成源码行 —— 因为 `sym_addr` 只读了一个 exe 的 `.debug_line`。

### 4.3 内联帧看不到

`-O2` 下内联展开的调用在栈上没有独立帧，浅栈扫不出来。和 `docs/14` §3.4 是同一个根源。

---

## 5. 复现

```powershell
Set-Location <repo>
$zig = 'zig'

# 靶子（带 minidump 支持；-ldbghelp 是系统的 dbghelp，不需要 SDK）
& $zig cc -target x86_64-windows-gnu -mcpu=baseline -O0 -gdwarf-4 `
  -o verify\crash_bait_O0.exe verify\crash_bait.c verify\crash_dump.c -ldbghelp

# 解析器
& $zig cc -target x86_64-windows-gnu -mcpu=baseline -O2 `
  -o verify\dmp_threads.exe verify\dmp_threads.c -ldbghelp

# 跑崩（模式 0 空指针读；第三个参数是 dmp 落点）
$wd = Join-Path $PWD 'build'
Start-Process -FilePath (Join-Path $PWD 'verify\crash_bait_O0.exe') `
  -ArgumentList 'crash_mt.json','0','crash_mt.dmp' -WorkingDirectory $wd -Wait

# 展开全部线程
& .\verify\dmp_threads.exe build\crash_mt.dmp --rva-list

# 落成源码行（把上一步 -rva 那一行粘过来）
& .\verify\sym_addr.exe -exe verify\crash_bait_O0.exe -rva 5682 5598 5438 5098
```

---

## 6. 现在这套东西覆盖到哪

| 能力 | 状态 |
|---|---|
| 崩在哪一行 + 崩溃线程栈 | ✅ `docs/14` |
| 崩的那一刻**全部线程**在哪 | ✅ 本文 |
| 读还是写、访问了哪个地址 | ✅ `crash_dump` 的 `av_kind` / `av_address` |
| 输出格式适合 AI 直接读 | ✅ JSON + 纯文本 |
| 断点 / 单步 / 看变量 | ❌ 需要 LLDB（约 200 MB） |
| 完整帧号 unwind | ❌ 见 §4.1 |
| 非主模块（DLL）的源码行 | ❌ 见 §4.2 |
