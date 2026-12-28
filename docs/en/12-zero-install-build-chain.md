# 12 · The zero-install build chain: using zig's clang in place of a real clang

- Date: 2026-12-25
- Conclusion: **`blood check / test / build / run / lint` all work on this machine, with no LLVM installed and no VS Build Tools installed**
- Cost: one 209 KB `.exe` shim + one 12 KB `.obj`
- Scope: measured on this machine (AMD A4-5300 / HD 7480D / FL 11_0 / Win11)

---

## 1. The problem

`build` / `run` / `test`(native) in Blood v0.0.23 all spawn an external `clang.exe`, and officially require Clang 16+ plus Windows SDK / MSVC libraries. This machine has neither: `<local-path> holds no `clang*.exe`, and the zig distribution ships no standalone `clang.exe` either (only `zig.exe`, `lib`, `doc`).

The only alternative channel upstream's hint offers is `blood test --engine vm`, which runs tests but produces no executable.

`BLOOD_CC=<path>` can point at any compiler path, but it must be a **real `.exe`** (Blood uses `CreateProcess`; a `.bat` is rejected).

## 2. The idea

The zig distribution contains the full LLVM/clang front end and the mingw-w64 runtime. Write an `.exe` shim that impersonates `clang.exe` and translates the calls it receives into `zig cc`, and Blood's build chain runs without paying any install cost.

Shim sources: `tools/clang_shim.c` (the forwarder), `tools/synch_shim.c` (the synchronisation-primitive shim). One-shot build: `tools/bloodclang-setup.ps1`.

## 3. How Blood actually calls clang (probe-measured)

A probe that records argv and compiles nothing (`tools/clang_probe.c`) exposed the call shapes; there are three kinds:

**① Identity probe**
```
clang.exe --version
```
It parses the version and target. Returning `clang version 17.0.6` + `Target: x86_64-pc-windows-msvc` is enough.

**② Compile (once per shard; 30 times for the hello package)**
```
clang.exe -c -O3 -march=x86-64-v3 -ffp-contract=off -Wno-override-module
  -ffunction-sections -fdata-sections -faddrsig -Werror=frame-larger-than
  -fms-runtime-lib=dll -ffile-compilation-dir=. -fdebug-compilation-dir=.
  -mno-incremental-linker-compatible --target=x86_64-pc-windows-msvc
  -o <out.o> -- <in.ll>
```
**The input is LLVM IR (`.ll`), not C source.** This step only does IR → COFF obj and needs no Windows SDK headers.

**③ Link (once; arguments go through an `@rsp` response file)**
```
clang.exe @<link.rsp> -o <out.exe> --target=x86_64-pc-windows-msvc -fms-runtime-lib=dll
  -fuse-ld=lld -Wl,/Brepro -Wl,/NODEFAULTLIB:libcmt -Wl,/STACK:8388608 -Wl,/OPT:REF
  -Wl,/OPT:SAFEICF -Wl,/DEBUG:NONE -Wl,/MANIFEST:NO
  -lkernel32 -lsynchronization -lbcrypt -lws2_32
  -llegacy_stdio_definitions -lmsvcrt -lucrt -lvcruntime
```
The rsp holds a pile of `.o` files plus one `blood-embed.res`.

dev/run mode differs: it also passes `-Xlinker /PDB:<path>` (as a pair) along with `/OPT:NOREF`, `/DEBUG`, `/pdbaltpath:`.

## 4. Nine traps and how each is handled

The shim translates arguments item by item; below is each trap's measured symptom and its fix.

| # | Symptom | Cause | Handling |
| --- | --- | --- | --- |
| 1 | `error: unknown clang option: "--"` | real clang uses `--` to mean "everything after this is an input file"; zig cc does not | drop `--` |
| 2 | `unable to parse target query 'x86_64-pc-windows-msvc': UnknownOperatingSystem` | zig's target syntax is `<arch>-<os>-<abi>` and rejects the vendor segment `pc` | rewrite as `-target x86_64-windows-msvc` |
| 3 | `failed to find libc installation: WindowsSdkNotFound` | under an msvc target zig insists on locating the Windows SDK | switch the target to `windows-gnu` and use zig's own mingw runtime |
| 4 | `available CPUs for architecture 'x86_64': ...` | zig spells it `-mcpu=`, not `-march=` | `-march=X` → `-mcpu=X`, hyphens become underscores |
| 5 | `unsupported linker arg: /NODEFAULTLIB:libcmt` | `-Wl,/xxx` carries link.exe-style arguments | discard every `-Wl,/…` at link time |
| 6 | `unable to find dynamic system library "synchronization"` / `"msvcrt"` | these two names are not in zig's library table (msvcrt is linked by default) | drop `-lsynchronization` `-lmsvcrt`, together with `-lucrt` `-lvcruntime` `-llegacy_stdio_definitions` |
| 7 | `undefined symbol: WaitOnAddress` / `WakeByAddressAll` | Win8+ synchronisation primitives; zig's kernel32 library table has no `WaitOnAddress` / `WakeByAddressAll` | add `synch_shim.obj`, which implements them via dynamic binding through `GetProcAddress` |
| 8 | `unsupported linker arg: -lkernel32` | dev/run passes `-Xlinker /PDB:…` as a pair; deleting only `/PDB:` lets `-Xlinker` swallow the next, legitimate argument | on seeing `-Xlinker`, drop it together with its value |
| 9 | the artifact crashes here with `0xc000001d` | Blood defaults to `-march=x86-64-v3` (= AVX2) and this A4-5300 has no AVX2 | set `BLOOD_CPU=x86-64` so Blood passes the baseline itself; measured, it passes `-march=x86-64` |

Item 9 is the same trap PR #3519 fixed upstream: the root cause is the default tier selecting AVX2.

## 5. Measured results

Environment: `BLOOD_CC=<clang-shim>`, `BLOOD_CPU=x86-64`

| Command | Result | Time |
| --- | --- | --- |
| `blood --version` | `blood 0.0.23 (#5451f8f8, store vintage #ce5d0f30)` | — |
| `blood check` | `ok: check` | 1.03 s |
| `blood test --engine vm` | `executed=1 passed=1 failed=0` | 0.9 s |
| `blood test` (native) | `executed=1 passed=1 failed=0` | 7.4 s |
| `blood lint` | `ok: 0 lint findings` | 8.6 s |
| `blood build` | `ok: built hello.main -> hello.exe`, **415,232 bytes** | 14.2 s |
| `blood build --release` | `ok: built hello.main -> hello_rel.exe`, 415,232 bytes | 13.3 s |
| `blood run` | prints **`hello from hello`**, exit 0 | 10.7 s |

The artifact is real: running `hello.exe` directly prints `hello from hello`, exits 0, 0.05 s.

`--release` and the dev artifact are the same size, because Blood's compilation units already carry `-O3` by default (see §3 ②); the difference `--release` makes does not show at this layer.

## 6. The boundaries of this setup

**What it does**: compile the Blood language itself (including std's 30 shards), link Windows executables, run them, run native tests, lint. In other words, **writing Blood programs and actually running them now works**.

**What it does not / has not**:

| Item | Note |
| --- | --- |
| MSVC ABI binaries | the artifact is mingw-linked (`windows-gnu`), not MSVC-linked. Interop with MSVC-built DLLs unverified |
| `.res` resource file | the rsp carries `blood-embed.res` and lld currently does not complain (it may be ignored). Whether the embedded resource really lands in the artifact is **unverified** |
| debug info | `/DEBUG` `/PDB:` are discarded, so dev artifacts have no PDB and `blood profile`'s symbolisation may be limited |
| `--emit ir` | also blocked on the clang identity probe; not verified through this shim |
| `pkg/ui` (the GUI package) | **not attempted**. It needs a Vulkan/graphics backend and is the next big target |

## 7. Reproducing it

```powershell
cd <repo>
.\tools\bloodclang-setup.ps1          # build the shim + set BLOOD_CC / BLOOD_CPU
cd verify\blood_probe\hello
blood build -o hello.exe
.\hello.exe
```

Note that `BLOOD_CC` / `BLOOD_CPU` only live in the current session; a new terminal needs the setup script again.
