# Investigation summary

How the shimmer was traced to the motion vectors and then to fp32 precision, including the hypotheses that turned out to be wrong. This is useful if you hit a similar issue in another game on this engine.

## Starting point

- **Symptom:** temporal shimmer on eye irises, hair and clothes of characters standing still, most visible in windy areas and cutscenes.
- **Only on AMD's native DX11 driver** (RX 9070 XT, Adrenalin 26.11.2). DXVK (DX11 → Vulkan) on the same PC: no shimmer. NVIDIA native DX11 on another PC: no shimmer.
- **Depends on the AA mode:**

  | AA mode | Shimmer |
  |---|---|
  | Off / FXAA / SMAA | none or minimal |
  | TAA | visible |
  | FSR (game) | worse |
  | DLAA / FSR 4 (OptiScaler) | worst |

  Only modes that reuse history through per-pixel motion vectors shimmer, so the motion vectors were the prime suspect.
- Ruled out by the user beforehand: in-game settings, Adrenalin settings, frame-rate cap and vsync, clean driver install.

## Tools

- **RenderDoc 1.47:** frame captures of native DX11 and DXVK at the same spot. Analysis was scripted through its Python API: reading the velocity target, post-transform vertex data, buffers and constants, and replaying the frame with substituted shaders.
- **D3DDisassemble / 3DMigoto cmd_Decompiler:** shader disassembly and reassembly.
- **numpy:** an exact float64 re-implementation of the vertex shaders, fed with the captured data.
- **ReShade add-on API:** runtime shader replacement. 3DMigoto was tried first but crashes this game (see below).

## Hypotheses and results

| # | Hypothesis | Result |
|---|---|---|
| H1 | Shaders use minimum precision (`min16float`), and AMD runs them at fp16 | **Ruled out.** No min-precision declarations in any character vertex/pixel shader or in the TAA shader. |
| H2 | AMD's compiler reorders math differently for the current and previous paths (no `precise`, `refactoringAllowed` set) | **Ruled out as a driver bug.** The GPU output matches a reference fp32 evaluation as closely as numpy does (see below). |
| H3 | Previous-frame data (bones, matrices) is stale because of driver buffer renaming | **Not supported.** Buffers are `Map(WRITE_DISCARD)` once per frame and there are no deferred contexts. The per-vertex noise pattern is not what a stale whole-object matrix would produce (smooth but wrong motion). |
| H4 | Velocity target format or precision changed by the driver | **Ruled out.** R16G16_FLOAT on both native and DXVK, with identical TAA formats and samplers. |
| H5 | Position mismatch between depth prepass and main pass | Not the cause (it would show without AA too). |
| H6 | Animation rate vs render rate mismatch (frame pacing) | **Withdrawn.** It was based on a non-consecutive capture pair; frame cap and vsync changes had no effect. |
| - | **fp32 cancellation in absolute world space** | **Confirmed** (below). |

## Key steps

1. **Velocity target inspection.** Native capture at Rolent outskirts, camera still, close-up of a character. The velocity target (R16G16_FLOAT, in pixels) is smooth on static scenery (|v| ≈ 0.016 px). On the character it is noisy from vertex to vertex, with a radial "starburst" on each iris: every vertex of the iris fan has a different velocity, although the eye moves rigidly.
2. **Comparison with DXVK.** The DXVK capture showed **the same per-vertex pattern**. The earlier assumption that the noise was native-only was corrected: the noise is in the game's math on every path.
3. **Exactness test.** For the face and eye draws, the vertex shader was re-implemented in float64 using the captured vertices, bone palettes (`bones_g`, current and previous), instance data (`instances_g`, world and previous world) and scene constants. The result was compared with the GPU's post-transform output:

   | | GPU velocity error (median / p99) | numpy fp32 (median / p99) |
   |---|---|---|
   | native face | 0.119 / 0.364 px | 0.113 / 0.368 px |
   | native eye | 0.101 / 0.250 px | 0.100 / 0.252 px |
   | DXVK eye | 0.076 / 0.199 px | 0.099 / 0.242 px |

   The noise is as large as the true idle motion (about 0.1 px). It comes from fp32 cancellation, because positions sit around (-832, 10, 748). The AMD driver calculates exactly as well as any fp32 implementation.
4. **Simulated fixes.** Projection-only camera-relative math still left 0.07–0.2 px of error. Full camera-relative math with a high-precision per-draw constant reached about 1e-4 px. The shared-constant fp32 form (see [TECHNICAL.md](TECHNICAL.md#4-the-fix-camera-relative-evaluation-with-a-shared-constant)) was just as accurate.
5. **Diagnostic in game.** All 140 motion-vector vertex shaders the game loaded were patched so that the previous position equals the current one (velocity = camera jitter only). **The shimmer disappeared on native AMD DX11, with TAA and with FSR.** This confirmed the motion vectors as the cause. The diagnostic discards real motion, so it was only a test.
6. **Real fix.** The camera-relative patch was verified in RenderDoc replay against the float64 reference (about 1000x lower error), tested in game (no shimmer, no ghosting), then extended from the 140 loaded shaders to all 1,745 recognisable shaders in `shader.pac`.
7. **FSR 4.** Native DX11 + ReShade/shimfix (`dxgi.dll`) + OptiScaler (`winmm.dll`, `Dx11Upscaler = ffx_12`): FSR 4 runs and the shimmer is gone.

## Dead ends worth knowing about

- **3DMigoto 1.4.10 crashes the game at startup** (access violation in `sora_2nd.exe` during shader loading), even with no shader overrides. Its wrapped swap chain returns `E_NOINTERFACE` for `IDXGISwapChain2/3`, which the game queries right after creating the swap chain and apparently uses without checking. The ReShade add-on route avoids this.
- **The game won't launch outside Steam** (exits with code 1), so RenderDoc has to be attached through a Steam launch option: `"<RenderDoc>\renderdoccmd.exe" capture -w %command%`.
- **Double-precision constants** were accepted by the driver but gave wrong results in replay. The shared-constant fp32 scheme made them unnecessary.

## Notes for a bug report

- **To Falcom:** motion vectors are evaluated in absolute world space in fp32, giving 0.1–0.4 px per-vertex velocity noise on characters away from the world origin. Camera-relative evaluation (or a previous-position delta computed relative to the current one) removes it. The fix in this repository demonstrates it.
- **To AMD:** the same noisy velocity data shimmers visibly only on the native DX11 driver, not through DXVK on the same GPU. Native DX11 evaluates the vertex shaders correctly, so the difference lies downstream of the vertex stage. Root cause not identified.
