# Investigation summary

How the shimmer was traced to the motion vectors and then to fp32 precision, including the hypotheses that turned out to be wrong. This is useful if you hit a similar issue in another game on this engine.

## Starting point

- **Symptom:** temporal shimmer on eye irises, hair and clothes of characters standing still, most visible in windy areas and cutscenes.
- **Only on AMD's native DX11 driver** (RX 9070 XT, Adrenalin 26.11.2). DXVK (DX11 → Vulkan) on the same PC: no shimmer. NVIDIA native DX11 on another PC: no shimmer.
- **Depends on the AA mode:**

  | AA mode | Shimmer |
  |---|---|
  | Off / FXAA / SMAA | none or minimal (hard to judge: fine detail is noisy in these modes anyway) |
  | TAA | visible |
  | FSR (game) | worse |
  | DLAA / FSR 4 (OptiScaler) | worst |

  These are observations by eye from before the investigation; AA off was not re-tested or captured. The shimmer was clearly strongest in the modes that reuse history through per-pixel motion vectors, so the motion vectors were the prime suspect.
- Ruled out beforehand: in-game settings, Adrenalin settings, frame-rate cap and vsync, clean driver install.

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

1. **Velocity target inspection.** Native capture in an outdoor field area, camera still, close-up of a character. The velocity target (R16G16_FLOAT, in pixels) is smooth on static scenery (|v| ≈ 0.016 px). On the character it is noisy from vertex to vertex, with a radial "starburst" on each iris: every vertex of the iris fan has a different velocity, although the eye moves rigidly.
2. **Comparison with DXVK.** The DXVK capture showed **the same per-vertex pattern**. The earlier assumption that the noise was native-only was corrected: the noise is in the game's math on every path.
3. **Exactness test.** For the face and eye draws, the vertex shader was re-implemented in float64 using the captured vertices, bone palettes (`bones_g`, current and previous), instance data (`instances_g`, world and previous world) and scene constants. The result was compared with the GPU's post-transform output:

   | | GPU velocity error (median / p99) | numpy fp32 (median / p99) |
   |---|---|---|
   | native face | 0.119 / 0.364 px | 0.113 / 0.368 px |
   | native eye | 0.101 / 0.250 px | 0.100 / 0.252 px |
   | DXVK eye | 0.076 / 0.199 px | 0.099 / 0.242 px |

   The noise is as large as the true idle motion (about 0.1 px). It comes from fp32 cancellation, because positions sit around (-832, 10, 748). The AMD driver calculates exactly as well as any fp32 implementation.
4. **Simulated fixes.** Projection-only camera-relative math still left 0.07–0.2 px of error. Full camera-relative math with a high-precision per-draw constant reached about 1e-4 px. The shared-constant fp32 form (see [TECHNICAL.md](TECHNICAL.md#4-the-fix-camera-relative-evaluation-with-a-shared-constant)) was just as accurate.
5. **Diagnostic in game.** All 140 motion-vector vertex shaders the game loaded were patched so that the previous position equals the current one (velocity = camera jitter only). **The shimmer disappeared on native AMD DX11, with TAA and with FSR.** This confirmed the motion vectors as the cause. Because it happened with both, the shimmer wasn't specific to the game's own TAA shader, which was not modified. The diagnostic discards real motion, so it was only a test.
6. **Real fix.** The camera-relative patch was verified in RenderDoc replay against the float64 reference (about 1000x lower error), tested in game (no shimmer, no ghosting), then extended from the 140 loaded shaders to all 1,745 recognisable shaders in `shader.pac`.
7. **FSR 4.** Native DX11 + ReShade with the add-on (`dxgi.dll`) + OptiScaler (`winmm.dll`, `Dx11Upscaler = ffx_12`): FSR 4 runs and the shimmer is gone.

## Dead ends worth knowing about

- **3DMigoto 1.4.10 crashes the game at startup** (access violation in `sora_2nd.exe` during shader loading), even with no shader overrides. Its wrapped swap chain returns `E_NOINTERFACE` for `IDXGISwapChain2/3`, which the game queries right after creating the swap chain and apparently uses without checking. The ReShade add-on route avoids this.
- **The game won't launch outside Steam** (exits with code 1), so RenderDoc has to be attached through a Steam launch option: `"<RenderDoc>\renderdoccmd.exe" capture -w %command%`.
- **Double-precision constants** were accepted by the driver but gave wrong results in replay. The shared-constant fp32 scheme made them unnecessary.

## Later: the shaking (version 2.0.0)

After the shimmer fix, three smaller problems became visible. All were the same kind of fp32 rounding, but in the game's CPU code, so they happened on every GPU and with AA off. Each was tracked down the same way, without modifying anything until the cause was clear:

1. **Measure in the running game.** A read-only memory scan finds the object's matrix (for example a pair of glasses, a finger bone, the camera). A sampler then reads it every frame while the game is focused; the game pauses when it isn't.
2. **Separate the symptom from the noise.** Comparing with an exact double-precision recomputation shows how much of the motion is real.
   - Glasses: a ±0.25 mm two-frame oscillation relative to the head.
   - Fingers: 0.1–0.4 mm steps from the world-space bone chain.
   - First-person camera: 2.4 px steps in the view direction from a look-at point stored 10 cm ahead.
3. **Find the code.** Hardware write breakpoints on the matrix give the instruction that writes it. Data breakpoints report the instruction *after* the write. Static disassembly of the surrounding function shows the formula.
4. **Test offline first.** Each fix was compiled into a small test program that runs it against synthetic or recorded data at large coordinates, and its machine-code stubs were checked with a disassembler before anything ran in the game.

Four lessons:
- **A tolerance is not neutral.** The first skeleton versions accepted small mismatches against the game's matrices, or anchored at the character's root. Root nodes drift across the fp32 grid while a character idles, so that turned into a periodic whole-body jerk. The final version uses no anchor and no tolerance where the game's values are exact.
- **The obvious suspect isn't always the cause.** For the camera judder, the rounded view translation in the view-projection matrix was a real error and is now fixed in the shaders (TECHNICAL §4), but the visible judder came from the look-at point.
- **Current and previous must be equally precise.** In 2.0.0 the skeleton fix sometimes paired an exact current pose with the game's rounded previous one. With AA off that is invisible; with TAA or FSR it made eyebrows and irises shake faintly. Version 2.0.1 fixes it (TECHNICAL §10). Test such fixes with temporal AA both on and off.
- **Check and use the same copy.** The game changes its matrices on another thread. Reading a value once to check it and again to use it put single bones hundreds of metres away, about once per ten million bones. A recorder that compared every result with the game's own matrix found it within minutes, although nobody saw it happen in that session. Version 2.0.2 fixes it (TECHNICAL §10).

Details: [TECHNICAL.md](TECHNICAL.md), sections 9–12.

## Notes for a bug report

- **To Falcom:** motion vectors are evaluated in absolute world space in fp32, giving 0.1–0.4 px per-vertex velocity noise on characters away from the world origin. Camera-relative evaluation (or a previous-position delta computed relative to the current one) removes it. The fix in this repository demonstrates it.
- **To AMD:** the same noisy velocity data shimmers visibly only on the native DX11 driver, not through DXVK on the same GPU. Native DX11 evaluates the vertex shaders correctly, so the difference lies downstream of the vertex stage. Root cause not identified.
