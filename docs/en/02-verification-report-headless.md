# A2 / A3 verification report: headless end-to-end + performance measured

Date: 2026-12-25
Follows: `01-verification-report.md` (A1, shaders compiled 11/11)
Machine: Lenovo Erazer T425, AMD A4-5300 + Radeon HD 7480D, feature level 11_0

---

## 1. Conclusion

| Item | Result |
| --- | --- |
| A2 end-to-end (device → buffer → draw → readback) | **passes, pixel-exact** |
| A3 performance (1366×768, 1200 quads) | **5.2 ms/frame ≈ 192 fps** |
| Share of the 60 fps budget | **31 %**, 3.2× headroom |

Using `quad_vs` / `quad_fs` from the original upstream `shaders.hlsl` (compiled to SM 5.0), one full frame was drawn on this machine's hardware device and verified by readback, with pixel results exactly matching an independent computation (0 unexpected pixels). Throughput was then measured at the real screen size and a realistic quad count.

**The approach now has numbers for both "it runs" and "it is fast enough".**

---

## 2. A2: the end-to-end loop

Program: `verify/d3d11_headless.c`

```powershell
& zig cc -O2 -o verify\d3d11_headless.exe verify\d3d11_headless.c -ld3d11 -ldxgi
& verify\d3d11_headless.exe ref\shaders.hlsl
```

Steps that worked (each with an `[ ok ]` receipt):

1. `D3D11CreateDevice` hardware device, feature level **0xB000 (11_0)**
2. `D3DCompile` → `vs_5_0` / `ps_5_0`, `CreateVertexShader` / `CreatePixelShader`
3. 256×256 `R8G8B8A8_UNORM` off-screen target + staging texture
4. `FrameCB`(b0, 16 B) / `DrawCB`(b1, 16 B) constant buffers; `QuadInst`(t0) structured buffer, `sizeof(QuadInst)=80` matching the shader declaration
5. sampler, rasteriser state (`CULL_NONE`, deliberately removing winding order as a failure variable)
6. no vertex buffer, `IASetInputLayout(NULL)`, `DrawInstanced(6, 1)` — vertices are generated entirely from `SV_VertexID`
7. `CopyResource` → `Map` readback of 256×256×4 pixels

Verdict: a red 128×128 block at (64,64) on a black background.

```
centre (128,128) = 255,0,0,255
corner (4,4)     = 0,0,0,255
expected inside = 16384 px, got red = 16384
outside = 49152 px, got black = 49152
unexpected px = 0

PASS: geometry and colour match exactly
```

**16384 = 128×128, not one pixel more or less.** That proves the geometry chain is entirely correct: `unit_quad`'s two triangles, `to_ndc`'s y flip, `SV_InstanceID` indexing, the StructuredBuffer's 80-byte stride, the SRV binding — all right, with not one pixel of offset or omission.

### 2.1 The first run failed, and the failure is itself evidence

In the first version the high and low 16 bits of `fill` were swapped (`(1.0<<16)|0` was meant to be red, but in the shader the low 16 bits are r), so it drew **pure green**:

```
unexpected ( 64, 64) =   0,255,  0,255     <- green where red was expected
expected inside = 16384 px, got red = 0
outside = 49152 px, got black = 49152      <- but geometry is perfectly right
```

Geometry splitting exactly 16384/49152 and the colours being exactly swapped red↔green is precisely the proof that `unpack_f16x4` really unpacks `v.x` low byte = r, high byte = g, and that the shader is executing rather than idling. After fixing the order it passed first time.

Recorded here: **when writing instance data the f16 channel order is `x=(r,g)`, `y=(b,a)`, low half first.**

---

## 3. A3: performance measured

Program: `verify/bench.c`, 1366×768 (the real panel resolution), 1200 quads in a 40×30 grid covering the screen, 240 frames, timed with GPU-side `TIMESTAMP` queries.

```powershell
& zig cc -O2 -o verify\bench.exe verify\bench.c -ld3d11 -ldxgi
& verify\bench.exe ref\shaders.hlsl
```

```
bench: 1366x768, 1200 quads/frame, 240 frames, FL B000

clear + draw (240 frames)
  GPU total   :  1248.20 ms   ->  5.201 ms/frame    192.3 fps
  CPU submit  :    0.053 ms   ->    0.2 us/frame

draw only (240 frames)
  GPU total   :  1266.66 ms   ->  5.278 ms/frame    189.5 fps
  CPU submit  :    0.016 ms   ->    0.1 us/frame

isolated frame (60 samples): avg 5.178 ms, best 5.148 ms  (query freq 50000000 Hz)
```

Three independent measurements corroborate each other (5.20 / 5.28 / 5.18 ms), the query frequency is a normal 50 MHz, and the numbers are trustworthy.

### 3.1 Three immediately usable inferences

**Inference 1: fill rate is the bottleneck, not draw calls.**
`clear + draw` = 5.201 ms, `draw only` = 5.278 ms — the difference is inside the noise (even reversed). A full-screen 4.2 MB clear costs essentially nothing; all 5.2 ms goes into `quad_fs` per-pixel shading.

→ Optimisation priority: **cut pixel cost first** (reduce repainted area, dirty rectangles, avoid full-screen alpha-blend layers), not merging draw calls.

**Inference 2: the CPU side is not a bottleneck at all.**
Submitting a 1200-instance frame costs 0.1–0.2 µs (that is async enqueue time, not real frame cost, but it is enough to show CPU submission is negligible).

**Inference 3: 3.2× budget headroom.**
The 60 fps budget is 16.7 ms and the simplest path uses 5.2 ms. That leaves 11.5 ms for blending, rounded-corner SDF, shadows and the text atlas.

### 3.2 The boundary of this 5.2 ms (do not misuse it)

What was measured is the **simplest path**: `kind=0` (solid square-cornered rect), `flags=0` (no clip), `radii=0` (no rounded corners), `border=0` (no stroke), `shadow=0` (no shadow), Opaque with no blending. It takes the AABB fast branch in `quad_fs` where `max_rad <= 0.01`.

A real UI is markedly more expensive:

| Feature | Effect | Expectation |
| --- | --- | --- |
| alpha blending (glass, overlays, vibrancy) | per-pixel read-modify-write + blend state | medium, maybe +30–60 % |
| rounded-corner SDF | full `sdf_rrect` branch, many more instructions | medium |
| Gaussian shadow `shadow_rounded_box` | polynomial erf, dozens of instructions per pixel | **heavy — the single largest risk** |
| text atlas `glyph_fs` | 74 % screen coverage becomes glyph sampling | to be measured |
| actual coverage | a real UI usually covers < 40 % of the screen | significant drop |

Conclusion: **5.2 ms is a floor anchor, not a real frame time.** But 3.2× headroom is enough to absorb the above, so the outlook is optimistic.

---

## 4. What this still does not prove

1. **Real UI frame time with blending + rounded corners + shadows** — needs a full set of instance data; belongs to the backend implementation stage.
2. **The text path** (`glyph_vs`/`glyph_fs` + R8 atlas + DirectWrite rasterisation) was not touched at all. That is the UI's real main path.
3. **swapchain / windowed presentation** — headless stops at the off-screen RT; neither `DCOMP` nor `HWND` surfaces exist yet.
4. **SM5 vs SM6 pixel-level differences** — this round compared against "my own computed expectation", not against upstream D3D12/WARP output. A strict comparison needs upstream to produce a reference image.
5. **Long-run stability** — only 240 frames were run; memory growth was not measured.

---

## 5. Build pitfalls hit (additions to the A1 record)

| Pitfall | Symptom | Fix |
| --- | --- | --- |
| mingw has no `libd3dcompiler.a` | `-ld3dcompiler` reports `unable to find dynamic system library` | runtime `LoadLibrary` + `GetProcAddress` |
| mingw's `Begin/End/GetData` signatures | parameters take `ID3D11Asynchronous*`; passing `ID3D11Query*` fails to compile | cast explicitly |

`-ld3d11` and `-ldxgi` both work.

---

## 6. Revised effort estimate

After A1 the estimate was 3–4 weeks. Now that A2/A3 pass:

- device + off-screen target + constant/structured buffers + pipeline state + readback: **this skeleton already works in `d3d11_headless.c`**, so porting it into the `ui_gpu_*` implementation is adaptation, not rewriting.
- The remaining unknowns narrow to three places: **the three swapchain surfaces**, **the text atlas path**, **performance headroom for shadows/blending**.

The estimate stays 3–4 weeks, but the risk curve is flatter than after A1 — the hardest question, "can it draw at all", is answered.

---

## 7. Next steps

1. `docs/03-backend-interface-list.md`: the mapping table from the 18 `ui_gpu_*` functions to D3D11 objects and call sequences.
2. Turn the `d3d11_headless.c` skeleton into `ui_gpu_create` / `ui_gpu_render` / `ui_gpu_read_pixels` in `src/d3d11_win.c`.
3. Add the `DCOMP` and `HWND` swapchain paths, starting with `HWND` (flip-discard).
