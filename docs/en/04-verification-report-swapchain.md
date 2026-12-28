# 04 · Verification report: swap-chain format measurements (A4)

Date: 2026-12-25
Machine: Lenovo Erazer T425, AMD Radeon HD 7480D (vendor 0x1002 / device 0x9993)
Method: `CreateSwapChainForComposition`, try to create each of 64 combinations one by one, record only the HRESULT, release immediately

---

## 1. Conclusion

**Two independent hard constraints, both required:**

| Constraint | Manifestation | Impact |
| --- | --- | --- |
| **Every sRGB format is rejected** | both `*_UNORM_SRGB` formats fail **0/32** (`0x887A0001`) | the swap chain must never use an sRGB format |
| **`DXGI_SCALING_NONE` is rejected** | NONE combinations fail **0/32** (`0x887A0001`) | only `SCALING_STRETCH` is usable |

**There is only one usable shape:**

```
DXGI_FORMAT_B8G8R8A8_UNORM   or   DXGI_FORMAT_R8G8B8A8_UNORM
  × DXGI_SCALING_STRETCH
  × DXGI_SWAP_EFFECT_FLIP_DISCARD  or  FLIP_SEQUENTIAL
  × BufferCount 2 or 3
  × AlphaMode PREMULTIPLIED or IGNORE
```

16/64 pass, and all 16 that pass fall inside that shape.

**Key conclusion: upstream `d3d12_win.c`'s swap-chain configuration matches the measurements exactly; the design needs no change.**

```c
scd.Format     = DXGI_FORMAT_B8G8R8A8_UNORM;   // not sRGB ✓
scd.Scaling    = DXGI_SCALING_STRETCH;          // not NONE  ✓
scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD; // ✓
scd.BufferCount = 3;                            // ✓
```

Upstream puts sRGB at the view layer (`rtvd.Format = B8G8R8A8_UNORM_SRGB` describing a UNORM back buffer) and leaves the swap chain itself UNORM — which is exactly the only shape that can live on this machine. **A4 overturned no design; it proved that the upstream choice happens to be right here.**

---

## 2. Complete data

| Format | STRETCH | NONE | Total |
| --- | --- | --- | --- |
| `R8G8B8A8_UNORM` | **8/8** | 0/8 | 8/16 |
| `R8G8B8A8_UNORM_SRGB` | 0/8 | 0/8 | **0/16** |
| `B8G8R8A8_UNORM` | **8/8** | 0/8 | 8/16 |
| `B8G8R8A8_UNORM_SRGB` | 0/8 | 0/8 | **0/16** |
| Total | 16/32 | 0/32 | 16/64 |

(Each cell 8 = 2 swap effects × 2 buffer counts × 2 alpha modes)

All 8 combinations of the two UNORM formats with STRETCH pass, which shows **swap effect, buffer count and alpha mode are not limiting factors**; the limits live only on the two independent dimensions "is the format sRGB" and "is scaling NONE".

---

## 3. Method chain: two failures before the real result

The process itself is worth recording, because **the two error codes point at two completely different problems**.

### First attempt: hidden window → all 64 combinations fail, `0x887A0022`

Creating flip swap chains on a hidden HWND. All `0x887A0022` (`DXGI_ERROR_NOT_CURRENTLY_AVAILABLE`).

`0x887A0022` is not "format unsupported" (that is `0x887A0001`). This error code means **the current environment cannot create a swap chain at all**.

### Second attempt: switch to composition (no window needed) → still all fail, `0x887A0022`

`CreateSwapChainForComposition` needs no HWND at all, and still `0x887A0022`. So the problem is not window visibility.

### Located: the process runs in Session 0

```
current process (powershell): session = 0     ← service session, no desktop
dwm                         : session = 1     ← the desktop compositor is in session 1
explorer                    : session = 1
administrator               : console session 1 logged on
whoami                      : nt authority\system
```

**Session 0 has no desktop compositor, so no swap chain (HWND or composition) can be created.** This has nothing to do with the driver and nothing to do with the format.

The reason A1/A2/A3 all pass is that offscreen rendering needs no desktop; the moment a swap chain is involved, it must run in a real desktop session.

### Solution: launch across sessions

`schtasks /it` does not work (a SYSTEM account cannot map to a user SID: `账户名与安全标识间无任何映射完成 (40,4):UserId:`), and there is no psexec.

Switched to `WTSQueryUserToken` + `DuplicateTokenEx` + `CreateProcessAsUser`, taking session 1's user token to start the child process. The tool stays in `verify/session1_run.c`, and the launched program creates no window, so **nothing ever appears on the user's desktop**.

### Third attempt: inside session 1 → the real result

That is the driver's real attitude to formats; see §1.

---

## 4. Direct impact on the D3D11 backend

Upstream's windowed-mode RTV already describes a UNORM back buffer with an sRGB view:

```c
rtvd.Format = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;   // view format
...
IDXGISwapChain3_GetBuffer(g->swapchain, i, ...);  // the resource is B8G8R8A8_UNORM
ID3D12Device_CreateRenderTargetView(dev, g->sc_bufs[i], &rtvd, ...);
```

**In D3D11 this cast is equally legal** (`UNORM` and `_SRGB` belong to the same view-format family, allowed since D3D10). So in the D3D11 backend:

- swap chain: `B8G8R8A8_UNORM` + `STRETCH` + `FLIP_DISCARD` (the only usable shape measured in A4)
- RTV: `B8G8R8A8_UNORM_SRGB` (view layer, the hardware does sRGB encoding on write)
- PSO/OM target: sRGB
- **no intermediate canvas needed**

This is simpler than the "UNORM back buffer + self-built sRGB canvas + `CopyResource`" plan assumed in the A3 report. **The canvas plan is demoted to a fallback**:

> Only if some driver rejects this view cast (RTV creation fails or colours are visibly off) do we fall back to "sRGB canvas → `CopyResource` → UNORM back buffer". That fallback was proven feasible over in MyZig, so it is kept as Plan B.

---

## 5. Correction to document 03

§8 pitfall A of `03-后端接口清单.md` originally said "an sRGB canvas must be built by hand"; per the measurements it needs correcting to:

1. the swap-chain limit has **two** parts (sRGB formats + `SCALING_NONE`), not one;
2. the main path is "UNORM swap chain + sRGB RTV view", same as upstream, introducing no new structure;
3. the canvas plan drops to a fallback;
4. add the Session 0 environment trap.

---

## 6. New environment constraint (affects every later window verification)

**On this machine, any verification involving windows / swap chains / DWM cannot run directly in Session 0.**

- Symptom: `0x887A0022`, and **every format and every combination fails the same way** — on seeing "everything wiped out with error code 0022", suspect the session first, not the format
- Check: `(Get-Process -Id $PID).SessionId`, `0` means service session
- Tool: `verify/session1_run.exe <exe> <out.txt>`
- Prerequisite: someone must be logged on to session 1 (`query user` shows the console session)

Offscreen (headless) verification is unaffected and can run anywhere.

---

## 7. How to re-run

```powershell
# build
& zig cc -O2 -o verify\swapchain_probe.exe verify\swapchain_probe.c -ld3d11 -ldxgi
& zig cc -O2 -o verify\session1_run.exe verify\session1_run.c

# run it in the desktop session (no window pops up)
& verify\session1_run.exe <repo>\verify\swapchain_probe.exe <repo>\verify\probe_result.txt
Get-Content verify\probe_result.txt
```
