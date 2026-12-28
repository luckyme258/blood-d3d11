# 15 · Whole-thread picture: minidump plus every thread's stack

> 2026-12-25. `docs/14` closed "which line did it crash on", but only for the **faulting thread**.
> When a real deadlock / hang happens, or a background thread corrupts state, what you want is "what were the other threads doing at the moment it died" —
> exactly what `~*k` does in WinDbg. This round adds that, still zero-install.

---

## 0. Why this cannot be solved with JSON

`crash_dump`'s JSON is computed live inside the handler, so it can only reach **the current thread's** stack (`RtlVirtualUnwind` walking its own CONTEXT).

To see other threads you must grab their register snapshots while the process has not been torn down yet. Windows already does this for you — `MiniDumpWriteDump` walks every thread and writes CONTEXT + stack memory.

---

## 1. Approach

| Step | What | Depends on |
|---|---|---|
| at the crash | `crash_dump_install_ex(json, dmp)` → the handler writes the minidump first, then the JSON | `dbghelp.dll` (**ships in System32**) |
| afterwards | `dmp_threads.exe <dmp>` parses it, printing RIP plus return-address candidates per thread | nothing |
| into source lines | `sym_addr.exe -rva ...` (reuses `docs/14`) | nothing |

**`dbghelp.dll` is a Windows system component, not part of Debugging Tools.** So this step is still zero-install — no SDK, no WinDbg.

The dump type is `MiniDumpNormal` (0x0): module table, thread table, per-thread stack memory, exception stream. Measured 36 KB, enough.

---

## 2. Measurements

Bait: `crash_bait.exe` starts 3 background threads (one waiting on an event, one sleeping in a loop, one spinning and incrementing), and the main thread walks through three nested functions then does a null read.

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
  stack (innermost first):
    rva=5598
    rva=5438
    rva=5098
```

All 7 RVAs symbolised successfully, none missing:

| Thread | RVA | Line | Source | Meaning |
|---|---|---|---|---|
| 0 (faulting) | 5682 | 49 | `int v = *p;` | **the faulting instruction** |
| 0 | 5598 | 55 | `int r = layer3(p);` | call site in layer2 |
| 0 | 5438 | 61 | `int r = layer2(p);` | call site in layer1 |
| 0 | 5098 | 91 | `int r = layer1(NULL);` | call site in main |
| 3 | 5232 | 28 | `return 0;` | `bg_wait` returned from the event wait |
| 4 | 5273 | 33 | `Sleep(1000);` | `bg_tick` asleep |
| 5 | 5309 | 41 | `x++;` | `bg_spin` spinning |

The faulting thread's `rip rva=5682` matches `address_rva: 5682` in the JSON **exactly**, so two independent capture paths corroborate each other.

Threads 1 and 2 have RIPs in `ntdll.dll + 0xA6F14` (near `NtWaitForSingleObject`), with no main-module address on their stacks — which is correct: they really are parked inside ntdll and have not returned to user code.

---

## 3. Two traps hit

### 3.1 The faulting thread's CONTEXT must come from ExceptionStream, not ThreadList

The first version read each thread's `ThreadContext` directly, and the faulting thread's RIP pointed at `ntdll.dll + 0xA5234`.

Cause: `ThreadList` holds the state **at the moment dbghelp was called**, and by then this thread is already inside the exception dispatch path. The registers at the true moment of the fault are in `ExceptionStream.ThreadContext`.

Changed to: when `tid == ExceptionStream.ThreadId`, prefer `ExceptionStream.ThreadContext`. The `rip` then matched `address_rva` immediately.

### 3.2 Shallow stack scanning must be restricted to `.text`

The first version judged by "falls inside the module image", which let a `.rdata` address through (rva 918344). That was some function or data pointer stored on the stack, taken for a return address.

Changed to read `.text`'s `[RVA, RVA+Size)` from the PE on disk and accept only that range. The noise disappeared and the order came out clean.

### 3.3 Stack direction

Reading upwards from `rsp`, the first thing encountered is the **innermost** return address. The first version printed in reverse order, putting the outermost frame first — semantically wrong. Printing in increasing `rsp` order fixes it.

---

## 4. Known boundaries

### 4.1 This is a "shallow stack", not a full unwind

The implementation scans 512 bytes (64 QWORDs) from `rsp` and picks the values that fall inside `.text` as return-address candidates.

**Why not do a full walk with `RtlVirtualUnwind`**: it takes `FunctionEntry->UnwindData` (an RVA), adds it to `ImageBase` itself, and dereferences `UNWIND_INFO`. Offline, that address belongs to a dead process, and touching it is an immediate second crash.

A full unwind would need either:
- our own x64 unwind opcode interpreter (`UWOP_PUSH_NONVOL` / `UWOP_ALLOC_LARGE` / `UWOP_SET_FPREG` / `UWOP_SAVE_NONVOL`, a dozen or so), or
- mapping the minidump's memory back to the real addresses with `VirtualAlloc` placeholders and feeding it to `RtlVirtualUnwind` — fragile, not doing it

The practical value of the shallow stack: **it shows which function a thread is in and roughly who its caller is**, which is enough to locate a deadlock or a hang. Only frame-number-exact needs demand a full unwind.

### 4.2 Only the main module is symbolised

Addresses in other modules (DLLs) are shown as `[module + RVA]` but not turned into source lines — `sym_addr` only reads one exe's `.debug_line`.

### 4.3 Inlined frames are invisible

Under `-O2` an inlined call has no separate frame on the stack, so a shallow scan cannot see it. Same root cause as `docs/14 §3.4`.

---

## 5. Reproduction

```powershell
Set-Location <repo>
$zig = 'zig'

# the bait (with minidump support; -ldbghelp is the system dbghelp, no SDK needed)
& $zig cc -target x86_64-windows-gnu -mcpu=baseline -O0 -gdwarf-4 `
  -o verify\crash_bait_O0.exe verify\crash_bait.c verify\crash_dump.c -ldbghelp

# the parser
& $zig cc -target x86_64-windows-gnu -mcpu=baseline -O2 `
  -o verify\dmp_threads.exe verify\dmp_threads.c -ldbghelp

# crash it (mode 0 null read; the third argument is where the dmp goes)
$wd = Join-Path $PWD 'build'
Start-Process -FilePath (Join-Path $PWD 'verify\crash_bait_O0.exe') `
  -ArgumentList 'crash_mt.json','0','crash_mt.dmp' -WorkingDirectory $wd -Wait

# expand every thread
& .\verify\dmp_threads.exe build\crash_mt.dmp --rva-list

# into source lines (paste the -rva line from the previous step)
& .\verify\sym_addr.exe -exe verify\crash_bait_O0.exe -rva 5682 5598 5438 5098
```

---

## 6. What this toolkit covers now

| Capability | Status |
|---|---|
| which line it crashed on + the faulting thread's stack | ✅ `docs/14` |
| where **every thread** was at the moment of the crash | ✅ this document |
| read or write, and which address | ✅ `crash_dump`'s `av_kind` / `av_address` |
| an output format the AI can read directly | ✅ JSON + plain text |
| breakpoints / stepping / variables | ❌ needs LLDB (about 200 MB) |
| full frame-number unwind | ❌ see §4.1 |
| source lines for non-main modules (DLLs) | ❌ see §4.2 |
