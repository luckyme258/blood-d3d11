# 13 · DWARF debug info wired up, and the VM engine boundary

> Baseline: Blood v0.0.23 (commit `5451f8f8`) · verified 2026-12-25 18:00–18:05
> Machine: Lenovo Erazer T425 / A4-5300 / Radeon HD 7480D / Win11
> Prerequisite: the zero-install build chain (see `docs/12`), `BLOOD_CC=<clang-shim>`, `BLOOD_CPU=x86-64`

## 0. The problem

The zero-install arrangement (a shim pretending to be clang, forwarding to `zig cc`) builds and runs, but the output has **no debug info at all**: the shim drops `/DEBUG`, `/PDB:`, `/Wl,/…` during linking, so there is no PDB and not even DWARF. The consequence is that a crash can only be chased with printf.

The question: can debug capability be brought back without installing 6–9 GB of LLVM + VS Build Tools?

**Answer: yes.** The mingw route always had DWARF; we simply never asked for it. With that added we get six `.debug_*` sections covering breakpoints / single stepping / variables / call stacks / line mapping — most of what PDB is normally used for.

## 1. Key finding: bare `-g` produces CodeView, not DWARF

Under a Windows target, `zig cc`'s `-g` produces **CodeView** by default (`.debug$S` / `.debug$T` in the COFF). And lld under `windows-gnu` **does not synthesise a PDB**, so the CodeView is stored for nothing and the PE ends up empty.

Measured three-way comparison (same `int f(void){return 1;}`):

| Flags | COFF sections | DWARF? |
|---|---|---|
| no `-g` | `.text .data .bss .xdata .debug$S .debug$T .pdata` | ❌ |
| `-g` | same, `.debug$S`=372 `.debug$T`=7872 | ❌ (that is CodeView) |
| `-g -gdwarf-4` | plus `.debug_abbrev` `.debug_info` `.debug_str` `.debug_line` | ✅ |
| `-gdwarf-4` (alone) | same as `-g -gdwarf-4` | ✅ |

**`-gdwarf-4` must be written out explicitly.**

## 2. The changes (`tools/clang_shim.c`)

Three, all inside the shim; zero changes to upstream or to `pkg/ui` sources.

### 2.1 New debug injection (the `BLOOD_DEBUG=1` switch)

```c
int want_debug = 0;
{ const char *d = getenv("BLOOD_DEBUG"); if (d && *d && strcmp(d, "0") != 0) want_debug = 1; }
if (is_compile && want_debug) nargv[j++] = (char *)"-gdwarf-4";
```

- off by default, turned on by `BLOOD_DEBUG=1`, in keeping with the existing `ZFLY_*` hook culture
- added only to **compile** calls (`-c`), never to link calls
- `-gdwarf-4` rather than `-g`, for the reason in §1

### 2.2 Fixing a real bug along the way: `-E` was misread as a link

The early version only recognised `-c` as compilation, while Blood first runs `-E -MD -MF dep-N.d` for a **header dependency scan**. That call has no `-c`, so it was treated as a link, which meant:

1. the `-Wl,/…`, `/PDB:` filtering wrongly applied to a preprocessor command line (harmless but wrong)
2. **`synch_shim.obj` was appended to it** (the real hazard)

Changed to:

```c
int is_compile = 0;
for (int i = 1; i < argc; i++) {
    const char *a = argv[i];
    if (strcmp(a,"-c")==0 || strcmp(a,"-E")==0 || strcmp(a,"-S")==0) is_compile = 1;
    else if (a[0]=='-' && a[1]=='M') is_compile = 1;
}
int is_link = !is_compile;
```

and every later `if (!is_compile)` became `if (is_link)`.

## 3. Measured numbers

| Item | no debug | `BLOOD_DEBUG=1` | change |
|---|---|---|---|
| `blood build bench/ui` time | 90 s | 108.4 s | **+20%** |
| `ui.exe` size | 2,367,488 B | 2,873,344 B | **+21%** |
| PE section count | 8 | 14 | +6 |
| run result | `all_ok:true` | `all_ok:true` | no effect |
| peak memory | 14 MiB | 14 MiB | unchanged |
| run time | 0.4 s | 0.5 s | no material difference |

### 3.1 The six DWARF sections in the PE

```
.debug_abbrev     5,120 B
.debug_info     196,608 B   ← the bulk
.debug_line      37,888 B   ← line table, the foundation of breakpoints
.debug_loc      182,272 B   ← variable locations
.debug_ranges    18,432 B
.debug_str       65,024 B
```

### 3.2 Self-evidence from the contents (excerpt of `.debug_str`)

Not empty sections — real names and paths inside:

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

- all five C sources (`d3d11_win.c` `shell_win.c` `text_win.c` `uia_win.c` `wayland_stubs.c`) are present by path
- function names, type names and local variable names are there — everything source-level debugging needs

### 3.3 Side finding: the clang inside zig is 22.1.8

The producer string in `.debug_str` says `clang version 22.1.8`, while the identity the shim pretends to be is `17.0.6`. In other words: **functionally it is clang 22, it just lies to Blood that it is 17**. That does not affect correctness, but it shows the "version number" layer is purely an interface requirement.

## 4. The VM engine boundary (`--engine vm`)

### 4.1 What it is

Blood has an execution path that produces no native machine code, serving **tests** only. The evidence comes from the CLI:

- `blood test … [--engine vm|native]` — **only `test` has `--engine`**
- `blood run`'s options are only `--dev --release --symbols --target`, **with no `--engine`**
- help text: `--trace is a switch that traces one test, one seed or one replay **on the VM**`
- environment variables: `BLOOD_TEST_VM=1` (VM lane for pure tests), `BLOOD_TEST_CC=clang|libllvm`

### 4.2 What it can and cannot do

| Capability | Conclusion |
|---|---|
| run unit tests (no native code) | ✅ measured 0.9 s, `executed=1 passed=1` (native takes 7.4 s) |
| trace a single test (step by step) | ✅ `--trace TEST` / `--trace --replay TOKEN` |
| run a whole program entry point (main / a window) | ❌ `run` has no engine option, so no |
| replace PDB for whole-program debugging | ❌ not what it is for |

**Conclusion: the VM is a fast logic-level validator, not a whole-program debugger.** Its value is that after changing one line of logic a test run costs 0.9 s and can be traced, 8× faster than native; it cannot stand in for symbolic debugging.

### 4.3 Ruled out along the way: `--symbols` has nothing to do with debug info

`blood build --symbols` measured: the probe captured 37,809 B of call records, **not one `-g` among them**, and the output stayed at 2,367,488 B. `--symbols` is unrelated to debug info.

## 5. What is still missing

The debug info **is being produced**; what is missing is a debugger that can read DWARF:

| Option | Size | What it gives |
|---|---|---|
| a single-file `llvm-dwarfdump` | about 20–30 MB | verify/look up only, no breakpoints |
| a trimmed LLDB (`lldb.exe` + `liblldb.dll` + deps) | about 200 MB | breakpoints / stepping / variables / call stacks |
| a full LLVM install | 1.3–1.8 GB | the above + the whole toolset |
| official MSVC + Windows SDK | 6–9 GB | plus PDB + WinDbg `!analyze` + VS integration |

For the goal "when it crashes, I can locate it", 200 MB of LLDB is already enough; 6–9 GB only buys the WinDbg ecosystem and VS graphical integration.

## 6. Reproduction

```powershell
$env:BLOOD_CC='<clang-shim>'
$env:BLOOD_CPU='x86-64'
$env:BLOOD_DEBUG='1'          # turn DWARF on
cd <repo>\build\blood-0.0.23
& <toolchain>/b023\bin\blood.exe build bench/ui -o ui_dbg.exe
& .\ui_dbg.exe                 # should print all_ok:true
```

PE section self-check: read the section table and confirm the six sections `.debug_info` / `.debug_line` / `.debug_str` / `.debug_abbrev` / `.debug_loc` / `.debug_ranges` are present.

## 7. Unverified / known boundaries

- **Real LLDB breakpoints are unverified**: there is no LLDB on this machine, so all that is proven is "the debug sections exist and their contents are correct", not "a debugger can attach". That is the next step.
- Still no PDB: `/DEBUG`, `/PDB:` are still dropped (meaningless under `windows-gnu`). WinDbg's `!analyze -v` and VS graphical debugging are unavailable.
- No minidump yet: automatic crash-site capture has not been written.
- `.debug_loc` is 182 KB, so variable location information is included, but no end-to-end "read a variable in a debugger" verification was done.
