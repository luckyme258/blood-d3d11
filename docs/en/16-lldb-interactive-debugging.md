# 16 · LLDB: adding interactive debugging (2026-12-25)

## 1. Why install it

`docs/14` and `docs/15` closed the "look at the crash site" gap: `crash_dump.c` writes JSON, `sym_addr` turns RVAs into source lines, `dmp_threads` produces an all-thread minidump. Those three solve **post-mortem** location.

But one item in the nine-scenario comparison stayed empty: **breakpoints / single stepping / looking at variables**. That is not post-mortem analysis, it is "stop the program there, change one value, look again". The `crash_dump` stack cannot do that by construction — it samples once, at the moment of the crash.

The conclusion: **8 of the 9 gaps need nothing installed, only this one does, and it needs 150 MB, not a 6–9 GB MSVC suite.**

So this round installs LLDB only, **as a debugger only; not a single line of the build chain changes**.

## 2. What was installed, where, how big

```
<local-path>
├── lldb.cmd              # launcher, forwards to bin\lldb.exe
└── bin\                  # 150 MB / 16 files
    ├── lldb.exe                    0.2 MB   launcher
    ├── lldb-server.exe            21.6 MB   for remote/attach
    ├── lldb-argdumper.exe          0.1 MB
    ├── lldb-dap.exe                0.5 MB   VSCode DAP adapter
    ├── liblldb.dll               118.7 MB   the debugger itself
    ├── python310.dll               4.3 MB   ← required, see trap 2
    ├── python310.zip               2.5 MB   ← required, see trap 3
    └── msvcp140*.dll / vcruntime140*.dll / concrt140.dll / ucrtbase.dll
```

Source: `clang+llvm-18.1.8-x86_64-pc-windows-msvc.tar.xz` (936.2 MB, GitHub release).
**No installer, no registry, no PATH pollution; delete the directory and it is uninstalled.**

## 3. Three traps (all hit in practice)

### Trap 1: Windows' bundled `bsdtar` cannot unpack xz

```
bsdtar 3.4.3 - libarchive 3.4.3 zlib/1.2.5.f-ipp bz2lib/1.0.6
```

The dependency list has **only zlib and bz2lib, no lzma**. `tar -tf x.tar.xz` exits with `exit=1` straight away.
The archive itself is fine: the first 6 bytes `FD 37 7A 58 5A 00` are the standard xz magic.

It does not unpack because the tool lacks the decoder, not because the file is broken.

**Fix**: this machine has `python` (3.15.2), and Python's `tarfile` carries lzma:

```powershell
& python E:\tools\unxz.py E:\tools\llvm-18.1.8-win64.tar.xz E:\tools\llvm18
```

`unxz.py` calls `tf.extract(m, dst, filter="fully_trusted")` per member and prints progress every 2000 entries — unpacking a 936 MB xz into 4.5 GB takes minutes, and without progress you would misjudge it as hung.
Measured output: **4,552 MB**.

### Trap 2: missing `python310.dll`, `lldb.exe` dies at `0xC0000135`

First run:

```
& lldb.exe --version
exit=-1073741515        # 0xC0000135 = STATUS_DLL_NOT_FOUND
```

A bare `0xC0000135` does not say which DLL is missing, and finding out needs dumpbin — while this machine has no Windows SDK.
So `verify/pe_imports.py` was written (pure `struct`, parsing the PE import directory, no pefile dependency):

```
== liblldb.dll
   python310.dll        ← that is the one
   MSVCP140.dll
   KERNEL32.dll / PSAPI.DLL / ADVAPI32.dll / WS2_32.dll / RPCRT4.dll
   dbghelp.dll / USER32.dll / OLEAUT32.dll / VERSION.dll
   ...
```

**LLVM 18's Windows build is compiled against Python 3.10 but does not ship `python310.dll`.** Officially the user is expected to install Python.

No Python install needed: the 8.2 MB embeddable zip is enough:

```
https://www.python.org/ftp/python/3.10.11/python-3.10.11-embed-amd64.zip
```

### Trap 3: the standard library is still missing — `No module named 'encodings'`

Dropping in `python310.dll` alone is not enough:

```
Fatal Python error: init_fs_encoding: failed to get the Python codec of the filesystem encoding
ModuleNotFoundError: No module named 'encodings'
  sys.path = [
    '...\bin\python310.zip',   ← it treats lldb.exe as the interpreter and looks under bin
    '.\DLLs', '.\lib', '...\bin',
  ]
```

Python treats `lldb.exe` as the interpreter, `sys.prefix` is empty, so it goes looking for `encodings` in `bin\python310.zip`.

**Fix**: copy the embeddable package's `python310.zip` into `bin\` as well. After that `EXIT=0` and it prints `lldb version 18.1.8`.

## 4. Measured: all four capabilities work

Bait `verify/lbtest.c` (functions, arguments, locals, globals, a loop),
`zig cc -target x86_64-windows-gnu -mcpu=baseline -O0 -gdwarf-4`, 830,464 B.

### 4.1 Breakpoint + stack + variables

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

**The source window shows the current line with an arrow**, and the arguments are visible on the spot — something `crash_dump` cannot give you by construction.

### 4.2 Stepping

```
(lldb) next
    frame #0: lbtest.exe`add(a=0, b=0) at lbtest.c:9
-> 9   	    return s;
(lldb) frame variable
(int) a = 0
(int) b = 0
(int) s = 0            ← went from 658 to 0, so line 8 really executed
```

### 4.3 Loop hits repeatedly

Three `continue`s hit `add(a=0,b=0)` → `add(a=0,b=10)` → `add(a=20,b=20)`,
matching the accumulation where `total` goes 0 → 10 → 40, and the program ends with `final total=60`, the same as a bare run.

### 4.4 Crash site + all-thread stacks

Bait `verify/crash_bait_O0.exe` (`-O0`, `layer3` null read):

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

**Key difference**: this is a **full unwind**, not `dmp_threads`' shallow scan.
`layer3 → layer2 → layer1 → main` are frame-exact, even `p=0x0` comes along, and the trailing system frames are complete.

`thread backtrace all`, six threads:

| Thread | Latest user frame | Line | Source |
|---|---|---|---|
| #1 (faulting) | `layer3(p=0x0)` | 49 | `int v = *p;` |
| #1 | `layer2(p=0x0)` | 55 | `int r = layer3(p);` |
| #1 | `layer1(p=0x0)` | 61 | `int r = layer2(p);` |
| #1 | `main(argc=2)` | 91 | `int r = layer1(NULL);` |
| #3 | `bg_wait(p=0x0)` | 27 | `WaitForSingleObject` |
| #4 | `bg_tick(p=0x0)` | 33 | `Sleep(1000);` |
| #5 | `bg_spin(p=0x0)` | 0 | (infinite loop, no line mapping) |

Compared with `dmp_threads` parsing a minidump by hand, here **even system DLL frames resolve** (`KernelBase!WaitForSingleObjectEx`, `SleepEx`, `RtlDelayExecution`).

## 5. Capability comparison against our own toolkit

| Capability | crash_dump + sym_addr + dmp_threads | LLDB 150 MB |
|---|---|---|
| locate the crash to a source line | yes | yes (more directly, with argument values) |
| all-thread stacks | yes (shallow, needs manual dump parsing) | yes (full unwind, system frames included) |
| breakpoints | no | yes |
| single stepping | no | yes |
| read / change variables | no (only the faulting frame) | yes |
| conditional / data watchpoints | no | yes |
| offline post-mortem (a dump from a customer machine) | yes, zero dependencies | **yes, but 150 MB must be on the target machine** |
| zero install | yes (System32 only) | yes (green unpack, no registry/installer) |

**The two are not substitutes**: the `crash_dump` stack is close to zero size and can be deployed silently on a user machine, which suits "crash happened, send the evidence back"; LLDB suits "I am on the dev box, stop it and look". **Keep both roads.**

## 6. Boundaries (explicitly not done)

1. **The `script` command is unavailable.** The Python binding `_lldb.cp310-win_amd64.pyd` is 118.7 MB on its own (it statically links all of LLDB again) and only serves `script` and custom formatters. Not installed this round, so startup prints one stderr line `No module named 'lldb'`, **which does not affect any core debugging**. For `script`, extract that pyd from the package.
2. **No PDB / CodeView support.** The target must carry DWARF (`-gdwarf-4`). Bare `-g` under zig cc produces CodeView (see `docs/13`), which LLDB cannot read.
3. **DWARF 5 unverified.** zig's precompiled libc uses DWARF 5, which `sym_addr` skips (`skipped 42`); LLDB supports v5 natively, but every bait this round was `-gdwarf-4`, so **v5 was not measured**.
4. **Line numbers drift from `-O1` up.** Caused by inlining reorder; MSVC does the same. Use `-O0` for exact stepping.
5. **`bg_spin` shows `crash_bait.c:0`.** The `volatile x++` infinite loop was optimised to have no line mapping, which is normal.

## 7. Reproduction

```powershell
# 1. fetch the archive (936 MB; aria2c with 16 threads through a gh-proxy mirror)
& <tools>/ari2c\aria2-1.37.0-win-64bit-build1\aria2c.exe -x16 -s16 -k1M --file-allocation=none `
  -d E:\tools -o llvm-18.1.8-win64.tar.xz `
  https://gh-proxy.com/https://github.com/llvm/llvm-project/releases/download/llvmorg-18.1.8/clang+llvm-18.1.8-x86_64-pc-windows-msvc.tar.xz

# 2. unpack (bsdtar cannot do xz; use Python)
& python E:\tools\unxz.py E:\tools\llvm-18.1.8-win64.tar.xz E:\tools\llvm18

# 3. add the two Python 3.10 files (otherwise 0xC0000135 / No module named 'encodings')
#    after downloading python-3.10.11-embed-amd64.zip
Copy-Item E:\tools\python310\python310.dll      E:\tools\llvm18\clang+llvm-18.1.8-x86_64-pc-windows-msvc\bin\
Copy-Item E:\tools\python310\python310.zip      E:\tools\llvm18\clang+llvm-18.1.8-x86_64-pc-windows-msvc\bin\

# 4. extract the minimal set into <local-path> (see the list in section 2), then delete the original 4.5 GB tree
```

Everyday use:

```powershell
# interactive
& <local-path> <repo>\verify\lbtest.exe

# batch (write the commands to a file and use -s; passing a spaced command via -o loses the body)
& <local-path> -b -s cmds.txt -- prog.exe
```

Example `cmds.txt`:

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

## 8. Relation to the build chain

**Zero changes.** `BLOOD_CC` is still `<clang-shim>` (the zig cc shim), `BLOOD_CPU` is still `x86-64`, `BLOOD_DEBUG=1` still injects `-gdwarf-4` — and that DWARF is exactly the format LLDB reads.

The shim already had the `BLOOD_DEBUG` switch before LLDB was installed (`docs/13`); this round merely found a consumer for that DWARF. **Not one line of the build chain changed because LLDB was installed.**
