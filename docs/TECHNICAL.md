# Technical details

This document explains what goes wrong in the game's motion vectors, why, and exactly what the fix changes. For how the problem was found, see [INVESTIGATION.md](INVESTIGATION.md).

- [1. Rendering background](#1-rendering-background)
- [2. How the game computes motion vectors](#2-how-the-game-computes-motion-vectors)
- [3. Root cause: fp32 cancellation in absolute world space](#3-root-cause-fp32-cancellation-in-absolute-world-space)
- [4. The fix: camera-relative evaluation with a shared constant](#4-the-fix-camera-relative-evaluation-with-a-shared-constant)
- [5. Implementing it as a bytecode patch](#5-implementing-it-as-a-bytecode-patch)
- [6. Runtime: the ReShade add-on](#6-runtime-the-reshade-add-on)
- [7. Verification](#7-verification)
- [Coverage](#coverage)
- [Other Falcom games](#other-falcom-games)
- [8. Open questions](#8-open-questions)

---

## 1. Rendering background

The game (Falcom's in-house engine, DX11 only) uses a **deferred renderer**. During the G-buffer pass every opaque draw writes, among other targets, a **velocity** render target:

| Target | Format | Content |
|---|---|---|
| G-buffer 0 | RGBA16F | colour / lighting inputs |
| G-buffer 1 | RGBA16_UINT | packed material data |
| G-buffer 2 | RGBA8_UINT | packed material data |
| G-buffer 3 | RG16_UINT | packed data |
| **velocity** | **R16G16_FLOAT** | screen-space motion in **pixels** |
| depth | R32 | |

The velocity is written by the pixel shader from two interpolated clip-space positions that the vertex shader outputs (this frame's and last frame's):

```
velocity_px = prevPixel - curPixel + jitterDelta
```

The anti-aliasing pass (TAA, or an upscaler hooked by OptiScaler) reads this target to find, for every pixel, where it was in the previous frame, and blends in history from that position. The motion vector is **trusted per pixel**, so error in it turns directly into a misaligned history sample.

Spatial AA modes (off, FXAA, SMAA) don't use velocity, which is why they never shimmered. The more an AA mode relies on history, the worse the shimmer was (TAA < FSR < DLAA / FSR 4).

## 2. How the game computes motion vectors

Characters are skinned and instanced. The relevant resources, as seen in the vertex shaders:

| Resource | Slot | Layout |
|---|---|---|
| `bones_g` | `t0`, StructuredBuffer, stride 48 | `float4x3` bone matrices. Current palette at `boneAddress + i`, previous palette at `boneAddress + maxBoneCount_g + i` (`maxBoneCount_g` = 50000) |
| `instances_g` | `t15`, StructuredBuffer, stride 160 | world matrix rows at byte offsets 0/16/32, previous-frame world matrix rows at 48/64/80, `boneAddress` at 144 |
| scene constant buffer | `cb0` | `viewInv` rows 4–7 (camera position = `cb0[4..6].w`), `viewProj` = `cb0[16..19]`, viewport size = `cb0[24]`, `prevViewProj` = `cb0[75..78]`, jitter delta = `cb0[79]` |

Per vertex, the shader computes (HLSL-style pseudocode):

```hlsl
float3 s     = skin(position, bones_g[boneAddress + i]);                    // current pose
float3 sPrev = skin(position, bones_g[boneAddress + maxBoneCount_g + i]);   // previous pose

float3 world     = mul(instance.world,     float4(s,     1));   // dp4 against rows 0/16/32
float3 worldPrev = mul(instance.prevWorld, float4(sPrev, 1));   // dp4 against rows 48/64/80

float4 clip      = mul(viewProj,     float4(world,     1));     // dp4 ... cb0[16..19]  -> SV_Position and an interpolator
float4 clipPrev  = mul(prevViewProj, float4(worldPrev, 1));     // dp4 ... cb0[75..78]  -> interpolator
```

Many shaders have variations: rigid (unskinned) meshes, wind displacement added to the world position (`world += windOffset * weight`), or the bone matrix folded into the instance rows. All 1,752 shaders that write a previous-frame position share the core pattern above, and all compiled with `refactoringAllowed` and no `precise`.

## 3. Root cause: fp32 cancellation in absolute world space

Everything above is done in **absolute world coordinates**, in 32-bit floats. In the test scene (Rolent outskirts), the character stood around world position **(-832, 10, 748)**. The view-projection matrix correspondingly carries large translation terms (for example `cb0[16].w` = 1607.7).

Each clip-space component is a dot product in which large terms (around ±1000) almost cancel to give a small result. For example, for a point at the camera position (captured values):

```
clip.x = 1.4487 * (-831.6) + (-0.0000290) * 11.1 + (-0.5382) * 748.7 + 1607.7  ≈ -0.0001
         (≈ -1204.8)                                (≈ -403.0)          (+1607.7)
```

In fp32, a number around 1000 has a spacing (ULP) of about 6e-5 to 1.2e-4. The result inherits that **absolute** error while the value itself is tiny. Dividing by clip-space w (about 1 for a close-up camera) and scaling to 2560 px wide output gives errors on the order of **0.1 px**. The same happens independently for the previous-frame position, and the velocity is the difference of the two, so the errors don't cancel.

It is also **different for every vertex**, because each vertex has different inputs and therefore different rounding. A character that isn't moving still gets a velocity field that scatters randomly by about 0.1 px from vertex to vertex. That scatter changes from frame to frame too, because skinning and wind animate continuously and the camera jitters sub-pixel for TAA. Thin, high-contrast features (iris edges, hair strands, cloth patterns) get their history fetched from slightly wrong, changing positions: shimmer.

Measured on a native capture (recomputing the exact result in float64 from the captured vertex data, bones, instances and constants, and comparing with what the GPU produced):

| Draw | True velocity (median) | Velocity error, median | p90 | p99 | max |
|---|---|---|---|---|---|
| Face (native DX11) | 0.096 px | 0.119 px | 0.252 px | 0.364 px | 0.426 px |
| Eye (native DX11) | 0.105 px | 0.101 px | 0.148 px | 0.250 px | 0.265 px |
| Eye (DXVK) | - | 0.076 px | 0.166 px | 0.199 px | 0.247 px |

The error is as large as the true motion. A plain numpy fp32 implementation of the same math produces the same error (face: median 0.113, p99 0.368), so **the GPU and driver are computing correctly**; the precision loss is in the formula itself.

## 4. The fix: camera-relative evaluation with a shared constant

The standard remedy is to do the subtraction of large numbers *once, exactly*, before any multiplication. Let `C` be the camera position (the translation column of `viewInv`, `cb0[4..6].w`), `T` the instance translation (row `.w` values), `W3` the instance's 3×3 rotation/scale and `M3` the xyz columns of a view-projection row.

```
rel  = W3 · s + (T − C)          T − C is small and computed with one subtraction per component
clip = M3 · rel + K              (identical to M · (world, 1) mathematically)
```

with a per-draw constant `K = M · (C, 1)`. `rel` is small (a character is within a few metres of the camera), so it carries about 1e-7 m of rounding instead of 1e-4.

**`K` still involves large numbers**, and computing it independently for the current and previous matrices would reintroduce an error of up to about 0.07 px. Simulation showed that projecting camera-relative positions alone is not enough. The fix therefore derives the previous-frame constant from the current one:

```
Kcur  = Mcur · (C, 1)
Kprev = Kcur + (Mprev − Mcur) · (C, 1)
```

`Kcur` has some rounding error `e`, but **the same `e` appears in `Kprev`**, and it is the same for every vertex of the draw. In the velocity (`clipPrev − clipCur`) it cancels. The term `(Mprev − Mcur)` is small, exactly zero when the camera hasn't moved, so it adds almost no error of its own.

Simulated error with this scheme: median **1.1–1.5e-4 px**, max **6e-4 px**, which is about 1000x better than the original.

A first version computed `K` in double precision (`ftod`/`dmul`/`dadd`/`dtof`). It was accepted by the driver but produced wrong values in replay (current position off by thousands of pixels). That was not investigated further (it could equally be an assembler encoding issue); the shared-constant fp32 version needs no doubles and is just as accurate.

## 5. Implementing it as a bytecode patch

The game only ships compiled DXBC (shader model 5.0) in `pac\steam\shader.pac`, uncompressed. The build pipeline (`tools/build_shaders.py`) does:

1. **Extract:** scan the archive for DXBC containers and keep each unique vertex shader (2,259 in 2nd Chapter), named by its DXBC checksum.
2. **Find the layout:** read the shader's reflection data (RDEF chunk, `tools/dxbc_reflect.py`). This gives the constant-buffer slot of `cb_scene`, the registers of `viewProj_g`, `prevViewProj_g` and `viewInv_g`, and the slot of `instances_g` plus the byte offsets of its `world` / `prevWorld` members. The register numbers in section 2 are 2nd Chapter's values. Reading them by name per shader means the tool doesn't depend on them, which matters for 1st Chapter or a game update that moves a variable.
3. **Disassemble** with 3DMigoto's `cmd_Decompiler -d`.
4. **Patch** the assembly text with that layout (`tools/patch_vs.py`).
5. **Reassemble** with `cmd_Decompiler -a --copy-reflection <original>`: this keeps the original input/output signatures and reflection data, so the replacement is interface-identical.
6. **Validate** with `ID3D11Device::CreateVertexShader` on the local GPU.

### What the patcher looks for

- The four `dp4 oN.c, rW.xyzw, cb0[75..78].xyzw` that produce the previous clip position. Shaders without them have no motion vectors and are left alone (507 shaders).
- The four `dp4 …, cb0[16..19]` that produce the current clip position.
- For each, the source register `rW` must have `w = 1`, and each of `rW.x/y/z` must come from one of these shapes:

| Shape | Assembly pattern | Seen in |
|---|---|---|
| standard | `dp4 rW.c, rS.xyzw, rR.xyzw`, with `rR` loaded from `t15` (stride 160) at offset 0/16/32 (current) or 48/64/80 (previous) | rigid and skinned meshes |
| composite | as above, but `rR = mad(rQ.wwww, l(0,0,0,1), rP)` with `rQ` the instance row | bone matrix folded into the instance row |
| wind | `mad rW.xyz, A, B, rV.swz` where `rV` is standard/composite | foliage and cloth wind displacement |
| swizzled | any of the above with permuted load/position swizzles (`t15.yxzw`, `r1.yxzw`) | compiler reordering |

Anything else makes the patcher **skip the whole shader** rather than guess.

### What it emits

The original instructions are kept (other outputs, like the world position used for lighting, still use them). The patcher **adds** code:

- at the top: the camera position and the constants `Kcur`, `Kprev`;
- next to each world-position `dp4`: the matching camera-relative component (`(row.w − C.c) + dot(s, row.xyz)`);
- and **replaces** each of the 8 clip `dp4`s with `dp3(rel, M.xyz) + K.c`.

`dcl_temps` grows by 10 for the new temporaries; existing registers are never reused, so the original data flow is undisturbed.

Example, the previous-position path of a face shader (`f59a6160…`):

```asm
; original
ld_structured_indexable(structured_buffer, stride=160)(...) r2.xyzw, r0.x, l(48), t15.xyzw
mov r1.w, l(1.000000)
dp4 r2.x, r1.xyzw, r2.xyzw
...
dp4 o6.x, r2.xyzw, cb0[75].xyzw
dp4 o6.y, r2.xyzw, cb0[76].xyzw
dp4 o6.z, r2.xyzw, cb0[77].xyzw
dp4 o6.w, r2.xyzw, cb0[78].xyzw

; patched
; prologue: r15 = (C, 1); r11 = Kcur; r12 = Kprev = Kcur + (Mprev - Mcur)·(C, 1)
mov r15.x, cb0[4].w
mov r15.y, cb0[5].w
mov r15.z, cb0[6].w
mov r15.w, l(1.000000)
dp4 r11.x, cb0[16].xyzw, r15.xyzw
add r13.xyzw, cb0[75].xyzw, -cb0[16].xyzw
dp4 r14.x, r13.xyzw, r15.xyzw
add r12.x, r11.x, r14.x
...                                            ; same for y, z, w
ld_structured_indexable(structured_buffer, stride=160)(...) r2.xyzw, r0.x, l(48), t15.xyzw
mov r1.w, l(1.000000)
add r10.x, r2.w, -cb0[4].w                     ; T.x - C.x
dp3 r10.y, r1.xyzx, r2.xyzx                    ; W3 row · s
add r9.x, r10.y, r10.x                         ; rel.x
dp4 r2.x, r1.xyzw, r2.xyzw                     ; (original, kept)
...
dp3 r10.z, r9.xyzx, cb0[75].xyzx
add o6.x, r10.z, r12.x                         ; clipPrev.x = M3 · rel + Kprev.x
...
```

## 6. Runtime: the ReShade add-on

`addon/shimfix.c` is a single-file ReShade add-on in plain C (no ReShade headers needed; the few structures and enum values it uses are declared locally for add-on API version 20).

- It registers for the `create_pipeline` event, which ReShade raises for every D3D11 shader creation.
- For each vertex shader subobject it reads the DXBC checksum (bytes 4–19) and looks for `shimfix\<checksum>.cso`.
- If found, it points the subobject at the replacement bytecode and returns `true`, so ReShade creates the shader from the patched bytecode instead.
- Results are cached per checksum in memory: each file is read once per session, even though the game creates the same shader thousands of times.
- Logging: one line per distinct replaced shader, plus a summary on exit, in `shimfix\shimfix_log.txt`.
- Optional: create an empty `shimfix\dump.on` to have it write every original vertex shader to `shimfix\dump\` (used during the investigation).

Because only bytecode is swapped at creation time, nothing in the game's resource bindings, constant buffers or draw calls changes.

## 7. Verification

1. **Replay against ground truth.** With RenderDoc, the native AMD capture was replayed with the patched face and eye shaders substituted. The post-transform outputs were compared with an exact float64 evaluation:

   | Draw | Velocity error before (median / max) | After (median / max) |
   |---|---|---|
   | Face | 0.119 / 0.426 px | 0.00014 / 0.00058 px |
   | Eye | 0.101 / 0.265 px | 0.00011 / 0.00049 px |

   The current-position output also became more accurate (face: median error 0.074 px → 0.013 px).
2. **Driver acceptance.** All 1,745 patched shaders pass `CreateVertexShader` on the RX 9070 XT (Adrenalin 26.11.2).
3. **Determinism.** Building from the repository reproduces the tested shader set byte-for-byte.
4. **In game** (native DX11, RX 9070 XT):
   - With the earlier diagnostic patch (velocity forced to jitter only), the shimmer disappeared.
   - With the real fix, the shimmer is gone with game TAA, game FSR and OptiScaler FSR 4 (`ffx_12`).
   - No ghosting when moving or turning the camera, and no misplaced geometry.
   - Tested in Rolent outskirts and in cutscenes.

## Coverage

| | Count |
|---|---|
| Unique vertex shaders in `shader.pac` (game 1.5.0.0) | 2,259 |
| …without motion-vector output (untouched) | 507 |
| …with motion-vector output | 1,752 |
| …patched | **1,745** |
| …skipped (unrecognised shape, left original) | 7 |

Skipped shaders (left original, so they behave exactly like the unmodified game):

| Checksum | Reason |
|---|---|
| `27a732cda7fe6cf070bbd8ad6edb127c` | current position not projected via `cb0[16..19]` dp4s |
| `f4f7749e6d2374be60ed115320fe0620` | current position not projected via `cb0[16..19]` dp4s |
| `44729390c14ac64e595fff9ff0964953` | instance matrix assembled by component shuffling (`mov r6.zw, r5.zzzw`) |
| `aed6a76331e5b80d0e56f103c6d54975` | same |
| `c616db5d8f53c3114a994feb6d15611e` | same |
| `dc3bd0328032962025b9c2bbbc55f707` | same |
| `98b417012f0a9a2c2789fad899e94e8a` | wind variant where `world.w` is not a literal 1 |

None of them were among the 209 vertex shaders the game created during a Rolent session.

## Other Falcom games

- **Trails in the Sky 1st Chapter** uses the same engine and the same `pac\steam\shader.pac` format, so the build tool is expected to work unchanged. It has not been tested yet.
- **Daybreak-engine games** (e.g. *Trails beyond the Horizon*) are not supported. Findings from a read-only look at *Trails beyond the Horizon*, for a future update:
  - **Archive:** shaders are in `asset_shader.p3a` (magic `PH3ARCV`, version 1200). It has a 48-byte header (entry count at offset 16, entry size 304 at offset 44), then 304-byte entries: a 256-byte name (e.g. `asset/dx11/shader/basic#3f0668ce.fxo`), followed by compression type, compressed size, uncompressed size, offset and two hashes (u64 each). Compression type 3 is zstd with a shared dictionary, stored after the entry table as `P3ADICT` + u64 size + data. All 11,243 unique shaders decompressed correctly with the `zstandard` package.
  - **Same data, different addresses:** `cb_scene` at `cb0`, `viewProj_g` at register 16, `viewInv_g` at 4, but **`prevViewProj_g` at 85**. `instances_g` is at `t15` with **stride 192 and `prevWorld` at byte 128**: full 4×4 matrices. 1,469 of 1,494 vertex shaders have motion-vector inputs.
  - **Different code shape:**
    - The previous position is computed inside `if_nz cb0[94].y`.
    - Its `w` comes from a fourth matrix row (`dp4 … row 3`) instead of a literal `1.0`, in plain and bone-folded ("composite") variants.
    - Patching these needs a variant of the patcher: an exactly-affine row 3 gives `w == 1.0`, and a runtime fallback can handle the rest.
    - Before that work, check whether the game shows the shimmer at all.

## 8. Open questions

- **Why it is visible only on AMD's native DX11 driver.** Captures show the same per-vertex noise on DXVK, which doesn't shimmer, and the AMD driver evaluates the vertex shaders as exactly as any fp32 implementation. The TAA pass was compared on both paths and is identical (formats, samplers, viewport). Something downstream must differ in how sensitive it is to sub-pixel velocity noise, for example interpolation, rasterisation or derivative behaviour. It was not pinned down, because removing the noise fixes it on every path.
- **Whether the double-precision variant failed because of the driver or the assembler.** It doesn't matter for the fix.
