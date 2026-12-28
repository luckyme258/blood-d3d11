# 14 · Crash-site capture and symbolisation (the no-PDB equivalent)

> 2026-12-25. Closes the gap named in `docs/13 §5`: **the artefact now carries DWARF, but when the process dies nobody can turn an address back into a source line**.
> This round produced two tools plus an unexpected finding, all measured with numbers.

---

## 0. The problem

The zero-install arrangement (`docs/12`) uses `zig cc` + mingw linking, so the artefact carries DWARF (`docs/13`) instead of a PDB. The consequences:

- when the process dies at `0xC0000005`, only an exit code is left — no file / line / call stack
- WinDbg's `!analyze -v` is unavailable (it wants a PDB)
- no `llvm-symbolizer` / `addr2line` (LLVM is not installed here)

Goal: **after a crash, the AI can read directly "which file, which line, and what the call stack was"**, without pulling in a 6–9 GB MSVC toolchain.

---

## 1. Approach: two tools, one job each

| Tool | When | What it does |
|---|---|---|
| `verify/crash_dump.c` | runtime (in-process) | `SetUnhandledExceptionFilter` catches the exception and writes a self-describing JSON: exception code, read/write, fault address, faulting RVA, list of frame RVAs |
| `verify/sym_addr.c` | offline (afterwards) | reads `.debug_line` from the PE and turns an RVA back into `file:line` |

Why split in two: the crash handler runs in a context where **the heap may already be corrupt**, so it **must not allocate, must not read the disk, must not parse DWARF**. Online it only stores addresses (pure stack operations plus one `WriteFile`); parsing is left to the offline half.

### 1.1 Why RVAs rather than absolute addresses

Under ASLR the base differs on every load (measured `0x7FF61E0C0000`, `0x7FF76BBF0000`, `0x7FF60CFB0000` across three runs). Only an RVA (offset from the module base) can be matched against the link-time addresses in `.debug_line`. `sym_addr` normalises both sides to RVA before comparing.

### 1.2 The crash handler's three hard constraints

They are written in the header comment of `verify/crash_dump.c`; the reasons again here:

1. **call no API that might allocate** — the heap may be corrupt, and `malloc` would deadlock or crash again
2. **use only pre-allocated static buffers + `CreateFileW` / `WriteFile`** — one path, straight through
3. **return `EXCEPTION_EXECUTE_HANDLER` right after writing** — no cleanup, no attempt to recover

Stack walking uses `RtlLookupFunctionEntry` + `RtlVirtualUnwind` (x64 SEH's `.pdata`, no dbghelp dependency), and all stack reads go through `ReadProcessMemory` — it fails cleanly on an out-of-range address, unlike a raw pointer dereference that crashes a second time.

---

## 2. Measured numbers

### 2.1 Access violation (null read), compiled `-O0`, four levels of nesting

`crash_bait.exe` (859,648 B) → crash → `crash.json` → `sym_addr.exe`:

```
rva          line     file
------------ -------- ----------------------------------------
5090         20       verify/crash_bait.c
5006         26       verify/crash_bait.c
4846         32       verify/crash_bait.c
4684         52       verify/crash_bait.c
15256        -        <no line info>
```

Checked line by line against the source:

| RVA | Resolved | That source line |
|---|---|---|
| 5090 | `crash_bait.c:20` | `int v = *p;` ← **the faulting instruction itself** |
| 5006 | `crash_bait.c:26` | `int r = layer3(p);` |
| 4846 | `crash_bait.c:32` | `int r = layer2(p);` |
| 4684 | `crash_bait.c:52` | `int r = layer1(NULL);` ← the call site in main |

**All four frames of the call stack hit exactly, every line number correct.** This is what `!analyze -v` gives you on the PDB route.

Frame 5, `15256`, is mingw's `__tmainCRTStartup` with no line info — see §4.2.

### 2.2 Access violation (null write)

```
4667         50       verify/crash_bait.c
```

Source line 50 is `*np = 1;` ✓

The JSON also has `av_kind: "write"`, `av_address: 0` — **read/write distinguished correctly**. That field is the key to the real cause: `read` means a bad pointer was dereferenced, `write` means something wrote to a bad address.

### 2.3 Integer division by zero: caught by zig's own tracer instead

`1 / zero` did not reach our collector; stderr showed directly:

```
thread 1872 panic: division by zero
<repo>\verify\crash_bait.c:46: 0x7ff76bbf11f7 in main (crash_bait.obj)
        volatile int bad = 1 / zero;

<local-path> 0x7ff76bbf3b97 in __tmainCRTStartup (crt2.obj)
    ret = _tmain (argc, argv, envp);
```

**That output is stronger than ours**: it gives `file:line`, the function name, the owning `.obj`, **and the source text of that line**, and it can symbolise mingw's `crt2.obj` too.

The exit code is `3` (not `0xC0000094`) — it took zig's panic path, not the Windows exception path.

### 2.4 The division of labour (as measured)

| Crash type | Who catches it | Output |
|---|---|---|
| null read / write (`0xC0000005`) | our `crash_dump` | JSON + offline symbolisation → exact line numbers |
| integer division by zero (SIGFPE) | zig CRT's panic | a stack trace with source lines, printed directly |
| stack overflow / illegal instruction | untested | — |

The reason is in `<local-path> mingw's SEH layer only takes over when the user explicitly calls `signal()`, and does not install `SIGSEGV` by default; division by zero goes through zig's injected panic path.

---

## 3. Implementation notes for `sym_addr.c`

### 3.1 Section names must go through the string table

A PE section name is only 8 bytes, so names like `.debug_line` (11 characters) are truncated to the `/29` form with an offset into the COFF string table. Without parsing that, no debug section will ever match.

String table position = `file.e_lfanew` → `FileHeader.PointerToSymbolTable + NumberOfSymbols * 18`. Measured on this artefact: `PointerToSymbolTable=859136`, `NumberOfSymbols=0`, so the string table sits right there — and **the symbol table itself is empty** (see §4.2).

Measured section table:

```
.text     va=0x001000  vsz=487078
.rdata    va=0x078000  vsz=287360
.pdata    va=0x0E0000  vsz=10356     ← x64 unwind, what crash_dump's stack walk relies on
/4        va=0x0E5000  vsz=690       ← .debug_line and friends
/29       va=0x0E6000  vsz=6088
/41       va=0x0E8000  vsz=2901
/18       va=0x0E9000  vsz=2847
```

### 3.2 The `.debug_line` state machine implements v2–v4 only

zig's `-gdwarf-4` lands on v4. v5's header is structurally different (`directory_entry_format` / `file_name_entry_format`), so the tool skips those units wholesale and reports `skipped N`.

Measured `units: 2 (skipped 42)` — the two are our own `crash_bait.c` and `crash_dump.c`; the 42 skipped are the libc objects zig precompiles in (which carry DWARF 5). **Does not affect our code.**

### 3.3 The 1-based `dir_index` convention (a trap we hit)

The first version did `dirs[file.dir_index]` directly, and the path came out as `<local-path> — visibly misaligned.

Cause: DWARF says `dir_index == 0` means the CU's `comp_dir`, and only `N >= 1` means `include_directories[N-1]`. With `dirs[dir_index - 1]` the correct `verify/crash_bait.c` appears.

### 3.4 Line numbers drift under `-O1` (inherent to DWARF, not a tool bug)

Same source, compiled `-O1`, crashes at `int v = *p;` yet resolves to line 33 (`return r + pad[0];`). After inlining reorders things, the line number registered for that machine code in DWARF *is* 33.

**Conclusion: for exact locations use `-O0` or `-O1 -fno-inline`; `-O2` only guarantees "roughly around here".** This matches MSVC + PDB behaviour on optimised builds; it is not specific to this approach.

---

## 4. Known boundaries (an honest list)

### 4.1 DWARF 5 units are not parsed

`skipped 42`. Currently only affects zig's precompiled libc / crt. If CRT internals ever need symbolising, v5 header parsing has to be added.

### 4.2 No COFF symbol table → CRT frames get no function name

Measured `NumberOfSymbols = 0`: **lld does not write a COFF symbol table when linking a PE** (it only keeps the string table for long section names).

Consequence: `sym_addr`'s `-sym` nearest-symbol feature finds no entries at all (`coff_syms: 0`), so a frame like `__tmainCRTStartup` can only be given as an address, not a name.

Fix: parse `.debug_info` for `DW_TAG_subprogram` (read `DW_AT_low_pc` / `DW_AT_high_pc` / `DW_AT_name`) — the same source PDB uses. About 150–200 lines, not done.

### 4.3 Stack overflow untested

On `EXCEPTION_STACK_OVERFLOW` the stack is already exhausted and `RtlVirtualUnwind` may crash again. Unverified. A workable hardening is `SetThreadStackGuarantee` to keep a few KB in reserve.

### 4.4 Not wired into the Blood program body yet

So far only verified on `crash_bait.exe` (pure C). To use it in `smoke.exe` / `ui.exe`, a Blood-side FFI declaration calling `crash_dump_install()` is needed, or link-time injection. Not done.

---

## 5. Reproduction

```powershell
Set-Location <repo>
$zig = 'zig'

# 1) build the bait (with -gdwarf-4; bare -g is CodeView, see docs/13)
& $zig cc -target x86_64-windows-gnu -mcpu=baseline -O0 -gdwarf-4 `
  -o verify\crash_bait_O0.exe verify\crash_bait.c verify\crash_dump.c

# 2) build the symboliser
& $zig cc -target x86_64-windows-gnu -mcpu=baseline -O2 `
  -o verify\sym_addr.exe verify\sym_addr.c

# 3) crash it (mode 0 null read / 1 divide by zero / 2 null write)
$wd = Join-Path $PWD 'build'
Start-Process -FilePath (Join-Path $PWD 'verify\crash_bait_O0.exe') `
  -ArgumentList 'crash_O0.json','0' -WorkingDirectory $wd -Wait

# 4) symbolise
& .\verify\sym_addr.exe -exe verify\crash_bait_O0.exe -crash build\crash_O0.json

# diagnostics
& .\verify\sym_addr.exe -exe verify\crash_bait_O0.exe -stats
& .\verify\sym_addr.exe -exe verify\crash_bait_O0.exe -near 5090    # table entries near an RVA
```

**Mind `-mcpu=baseline`**: this machine's A4-5300 has no AVX2; `-mcpu=x86-64` reports "not a valid CPU name", and `x86_64_v3` dies with `0xc000001d`.

---

## 6. Conclusion

- **The "look at the crash site" gap is closed**: an access violation resolves to the source line, the four-level call stack is written out, and the read/write direction is right.
- **No PDB, no dbghelp, no external tool**: a 208 KB collector plus a 229 KB parser, sources in `verify/`.
- **Unexpected gain**: the zig CRT ships a stronger tracer (with source lines) that only covers the panic path. The two routes complement each other and cover every crash type seen so far.
- Only two real gaps remain: DWARF 5 header parsing (affects libc internals) and the `DW_TAG_subprogram` index (affects function names for CRT frames).
