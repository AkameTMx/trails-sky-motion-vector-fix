# Technical details

SkySteady consists of four fixes for one underlying problem, plus a separate fix for gaps in a map model (§13). The problem: the game does its position math in 32-bit floats in absolute world coordinates, and its maps lie hundreds or thousands of units from the origin, where a float can only resolve about 0.1 mm. Sections 1–8 cover the first and largest fix, the **motion vectors** (TAA/FSR shimmer). The next three are small, CPU-side patches of the running game's code: **attached objects** (§9), the **skeleton** (§10) and the **first-person camera** (§11). §12 explains how those patches are kept safe. For how the shimmer was found, see [INVESTIGATION.md](INVESTIGATION.md).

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
- [9. Attached objects: a CPU-side precision fix](#9-attached-objects-a-cpu-side-precision-fix)
- [10. Skeleton: bone matrices in double precision](#10-skeleton-bone-matrices-in-double-precision)
- [11. First-person camera: the rounded look-at point](#11-first-person-camera-the-rounded-look-at-point)
- [12. How the CPU-side patches stay safe](#12-how-the-cpu-side-patches-stay-safe)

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

Spatial modes (off, FXAA, SMAA) don't use velocity. There the shimmer was absent or much weaker, and hard to tell apart from ordinary aliasing. The more an AA mode relies on history, the worse the shimmer was (TAA < FSR < DLAA / FSR 4).

The fix corrects this **input**. It doesn't modify the game's TAA pass, so any artefacts of that pass's own design (history filtering, clamping, sharpening) are outside its scope.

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

Everything above is done in **absolute world coordinates**, in 32-bit floats. In the test scene, the character stood around world position **(-832, 10, 748)**. The view-projection matrix correspondingly carries large translation terms (for example `cb0[16].w` = 1607.7).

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

**Since 2.0.0, `Kcur` comes from the projection matrix.** The view matrix maps the camera position to the origin, so mathematically `Kcur = viewProj · (C, 1) = proj · (0, 0, 0, 1)`: the fourth column of `proj_g`, which holds small, exact numbers. The game's `viewProj`, however, contains the view translation (about −R·C, ~1,500 at typical positions) rounded to fp32, so `Mcur · (C, 1)` misses that column by up to 3e-4 clip units. The miss changes whenever the camera rotates, so the whole image of every patched draw wobbles slightly while the camera turns. When a shader's `cb_scene` has `proj_g`, the patcher now uses its fourth column as `Kcur`, as long as it agrees with the computed value to within 0.01. That check guards against passes in which `proj_g` belongs to a different camera; if it fails, the computed value is kept. `Kprev` keeps its offset from `Kcur`, so velocities are unchanged.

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

`addon/skysteady.c` is a single-file ReShade add-on in plain C. It doesn't need the ReShade or ImGui headers: the few structures and enum values it uses are declared locally for add-on API version 20. `addon/skysteady.rc` adds the version information that ReShade shows in its Add-ons tab.

**Motion vectors (shader replacement):**
- It registers for the `create_pipeline` event, which ReShade raises for every D3D11 shader creation.
- For each vertex shader subobject it reads the DXBC checksum (bytes 4–19) and looks for `skysteady\<checksum>.cso`.
- If found (and the fix is switched on), it points the subobject at the replacement bytecode and returns `true`, so ReShade creates the shader from the patched bytecode instead.
- Results are cached per checksum in memory: each file is read once per session, even though the game creates the same shader thousands of times.
- Because only bytecode is swapped at creation time, nothing in the game's resource bindings, constant buffers or draw calls changes. For the same reason, switching this fix takes effect for shaders created afterwards; a restart switches it completely.

**CPU-side fixes:** at load time the add-on installs the hooks for §9–§11 (see §12 for how they are found and kept safe).

**Switches:** each fix can be switched on or off while the game runs (some take effect later, see README).
- The settings panel appears under the add-on's entry in ReShade's **Add-ons** tab. ReShade hands add-ons its Dear ImGui functions as a table of function pointers (`ReShadeGetImGuiFunctionTable`). The add-on asks for the ImGui 1.86 table (version 18600, which ReShade keeps for compatibility) and calls the six entries it needs by index. If the table isn't available, the panel is skipped and the settings file still works.
- The state is saved in `skysteady\settings.ini`, section `[fixes]`, keys `MotionVectors`, `Attachments`, `Skeleton`, `Camera` (1 = on, the default; 0 = off).
- The CPU hooks stay installed when switched off. They check the switch each time they run and then take the game's original path.
- A fix whose game code wasn't found shows "not available" in the panel.

**Log:** `skysteady\skysteady_log.txt` gets one line per distinct replaced shader, the result of installing each hook, every switch change, and a summary on exit.

**Debugging aids:**
- An empty `skysteady\dump.on` writes every original vertex shader to `skysteady\dump\` (used during the investigation).
- An empty `skysteady\skelfix.diag` logs the skeleton fix's counters once per second.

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
   - Tested in field areas and in cutscenes.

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

None of them were among the 209 vertex shaders the game created during a test session.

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

## 9. Attached objects: a CPU-side precision fix

### Symptom

Rigid objects attached to a character (glasses, a camera held in the hand) shake relative to the character by a fraction of a millimetre every frame. It is visible up close, mostly in field areas. It is independent of the shader fix: it happens with the add-on off, with AA off and at any frame rate. In a frame capture the glasses are a separate, bone-less draw with their own instance matrix. Across consecutive frames, their offset from the head moved by −0.27, +0.24, −0.02, +0.09, −0.05 mm along one axis, flipping sign each frame. Spring bones (`DynamicBone`, the wind-driven hair and cloth physics) were ruled out: the affected props have none.

### Root cause

The engine's actor update (`sora_2nd.exe` v1.5.0.0, function at RVA `59AF80`) loops over an actor's attachments. For each one it computes the child's new world transform (row vectors, translation in row 3):

```
T = inverse(B · inverse(C)) · Off · L
```

- `C`: the child's root node world matrix, from the previous frame.
- `B`: the child's attach-node world matrix, from the previous frame.
- `Off`: an optional attachment offset.
- `L`: the parent's locator world matrix, for example a head or hand bone.

`inverse(B · inverse(C)) = C · inverse(B)` is the attach node's inverse local transform: a small, constant matrix, and exactly the identity when the attach node is the root (as for glasses). The game computes it in fp32 from world matrices with translations around 1,600 units, where the fp32 spacing is 0.12 mm. Two inverses and a product of such matrices leave ~0.03–0.3 mm in the translation. The error ends up in this frame's `C` and `B`, which are the inputs to the next frame's computation. The feedback settles into a two-frame oscillation instead of a fixed offset. In the running game, the glasses record had `C` and `B` bit-identical (so the exact result is the identity), while the game's fp32 order gave a translation of (−0.03, 0, −0.12) mm.

It was found with a read-only memory scan for the glasses' instance matrix, hardware write breakpoints on it to find the writing code, and static disassembly of the loop.

### The fix

`install_attachfix` runs when the add-on loads:

1. It searches the exe's `.text` section for the 251-byte loop body (`+59B0A0`), with the call targets as wildcards. It continues only if there is **exactly one** match.
2. It writes a stub into memory allocated within ±2 GB of the code. The stub first checks the "Attachments" switch. When the switch is off, it runs the two instructions the hook replaced and returns to the game's own code. When it's on, it calls `af_compute` with the transform objects the game already has in `rdx` and `rbx`, the attachment record (`r12`) and the frame (`rbp`), then continues at the child-update call (`+59B183`).
3. It replaces the 8 bytes at `+59B0B8` (`lea rcx,[rbp-0x10]` / `add rdx,0x40`) with `jmp stub` plus 3 NOPs, using one aligned 8-byte atomic store.

`af_compute` evaluates the whole transform in double precision:
- `Z = C · inverse(B)`: both matrices are converted to double and moved by −C.translation, which leaves the product unchanged and keeps the numbers small. Then `B` is inverted (Gauss-Jordan with partial pivoting). For root-attached objects `Z` is the identity to within ~1e-14. A degenerate matrix gives the identity and is counted in the log. `Z` is also written where the game keeps it (`[rbp-0x50]`).
- `L`: the locator's world matrix is taken from the skeleton fix's exact chain of local matrices (§10) when available, otherwise from the game's stored fp32 matrix. That way, attached objects follow the smooth skeleton rather than the rounded locator; with an fp32 `L` they would jitter relative to a fixed skeleton.
- `T = Z · Off · L` is rounded to float once and written to `[rbp+0x50]`, which the game passes to the child update.

No volatile register is live at the resume point. The stub and `af_compute` preserve all non-volatile registers and the stack alignment.

### Verification

- **Offline:** `af_compute` was tested against float64 references for live matrices of a pair of glasses and for random attachments at ±3,000 units. The error was ≤ 1e-5 mm, against 0.03–0.28 mm for the game's fp32 order.
- **In game:** glasses and hand-held props no longer shake, either on their own or relative to the character's hands and face.

## 10. Skeleton: bone matrices in double precision

### Symptom

Characters' bodies, most visibly their fingers seen up close, move in tiny steps (0.1–0.4 mm) instead of smoothly while they idle or animate. It happens with AA off and at any frame rate, so it is not a motion-vector problem.

### Root cause

The engine keeps a node hierarchy (scene node: parent at +0x08, first child +0x10, next sibling +0x18, transform +0x28; transform: local 4×4 at +0, world 4×4 at +0x40). The node update (`+5DF910`, `rcx` = transform, `rdx` = parent world or NULL) computes `W = L · W_parent` in fp32, **in world space**, one level at a time. At x ≈ 1,600 every level rounds the translation to a 0.12 mm grid.

The GPU bone palette of a skinned mesh is built per bone (`+624210`) as `P = Bind · (W · inverse(R))`, where `R` is the character's root world matrix. `W · inverse(R)` brings the bone back into character space, but the rounding picked up along the chain stays in. Measured live on a finger bone: the character-space position computed the game's way had a mean frame-to-frame jerk of 0.098 mm (max 0.37 mm); chaining the local matrices in double gave 0.0006 mm. The previous-frame palette (`+624710`) does the same with saved copies of `W` and `R`.

### The fix

Four hooks:

1. **Node update entry (`+5DF910`):** records transform → parent in a lock-free hash table (2^17 entries, 8-way, with a timestamp; entries older than 250 ms are ignored, so stale data after a scene change is never used).
2. **Current palette (`+62436E`, per bone):** computes `W` in double by walking up the recorded parents to the top of the hierarchy and multiplying the local matrices back down. Each level is checked against the game's stored fp32 world matrix:
   - **Matches** (translation within 4 ulp + 1e-7, rotation within 4e-6 relative): the double result is used.
   - **Translation matches but rotation doesn't:** the game overwrites the rotation after the node update. This happens for look-at heads and spring bones (hair, cloth). The rotation rows are taken from the stored matrix and the translation from the chain.
   - **Neither matches:** the chain restarts from the stored matrix at that level.

   The result is multiplied by `inverse(R)` computed in double from the same fp32 `R` that the GPU multiplies with, so the rendered bone lands on the exact world position. `R` is captured once per mesh (bone 0) and identified by the game's own fp32 inverse, per thread. The result is written where the game expects the rows, and the exact `W` is cached by bone.
3. **Saving the previous pose (`+624641`):** after drawing, the game copies `R` and every `W` of each drawn mesh into that mesh's own "previous" storage (`+624550`). The hook saves the exact `W` of each bone along with it, keyed by the address of the game's copy and tagged with its fp32 value.
4. **Previous palette (`+62481A`):** takes the exact `W` saved for that copy, if the tag is still bit-identical, and multiplies it by the exact inverse of the saved `R`. Otherwise it takes the game's own path.

**Why the previous pose is stored per mesh (2.0.1).** Meshes of one character share bones: the face, eyebrows and irises can all use the head bone. The game builds the palettes mesh by mesh, previous then current. Version 2.0.0 kept one cached value per bone, so the first mesh's current palette overwrote the value that the next mesh needed for its previous palette. That mesh then paired an exact current pose with a rounded previous one, a motion-vector error of up to 0.4 mm, visible as a faint shake of small face details under TAA or FSR. Keeping two values per bone and choosing by the fp32 tag wouldn't be enough: when a bone moves by less than one grid step, both frames have the same tag.

**Reading while the game writes (2.0.2).** The game may update the same transforms on another thread. Versions 2.0.0 and 2.0.1 read an ancestor's matrices separately to start the chain, to check a level and to multiply. If the game rewrote the ancestor between two of those reads, the check passed on the new data while the running product still came from the old, and the bone ended up near the map origin: a triangle stretched into a beam for one draw. Now every matrix is copied once, and the copy that was checked is the one that is used, so a half-written or outdated matrix fails the check of its level. In addition, the result must agree with the bone's stored `W` to within 16 fp32 grid steps (1e-4 for the rotation); in recordings of normal play it is within about 4. Otherwise the game's own path is used, and the log counts it under "discarded results".

Anything unknown (a transform without a recorded parent, no root captured) falls back to the game's computation. When the "Skeleton" switch is off, all four hooks return to the game's path immediately.

**What didn't work:**
- An earlier version stopped the walk at the character's root node and accepted levels within 2 mm.
- A later one anchored the walk at the root with a 1 mm tolerance.

Both caused a visible jerk of the whole body every few seconds. The root nodes drift slightly while a character idles, and their fp32 world translation jumps by one grid step (0.126 mm) every few hundred milliseconds; any anchor at that level carries the jump into every bone. The final version doesn't anchor at all: it walks to the top of the hierarchy and uses the exact inverse of `R`.

### Verification

- **Offline:** a synthetic 12-level chain at x ≈ 1,622, run for 200 frames in four modes (static, rotating root, overridden rotation, drifting root). The position error was ≤ 0.00002 mm against 0.30–0.41 mm for the game's order, and the frame-to-frame motion was identical to the exact animation. With two meshes sharing a bone, the motion error of the second mesh was 0.24–0.43 mm in 2.0.0 and is ≤ 0.00004 mm since 2.0.1.
- **Offline, concurrent updates:** guard pages and single-stepping change one ancestor at every possible read of the calculation (reset to real, real to reset, last frame to this frame, this frame to next). 2.0.1 gave a wrong bone in 155 of 2,064 cases, by up to 1,590 m; 2.0.2 in none of its 556 (it reads less often).
- **Live:** in a busy field scene, about 1 million node updates and 43,000 bones per second were computed exactly, with no fallbacks. While the game isn't updating its nodes, for example when paused, bones can fall back to the game's values. Of 13.3 million previous-frame bones in a test session, 0.2% took the game's path (37% in a 2.0.0 session).
- **In game:** fingers and limbs move smoothly, with no periodic jerk, and eyebrows and irises are steady with FSR. Attached props stay fixed to the hands.

## 11. First-person camera: the rounded look-at point

### Symptom

Outdoors, the whole image judders in the last moment of a camera turn, when the camera is moving very slowly. Indoors it doesn't happen. AA mode and frame rate don't matter.

### Root cause

The first-person camera controller (`+271A20`) builds its look-at point as `target = eye + R · (0, 0, 0.1)`: a point 10 cm in front of the eye, stored in fp32 world coordinates (`+27265F` to `+2726BE`). The view-axes builder (`+5C3D50`) later recovers the view direction as `eye − target`. At x ≈ 1,621 the target's x coordinate can only take values 0.122 mm apart, so the view direction can only change in steps of about 1.2e-3 rad, which is **about 2.4 px** at screen centre (2560 px wide).

A recording of 3,561 frames from the camera object in memory shows exactly that. While the camera decelerates, the per-frame turn is 2.4, 0, 2.4, 0, 0, 2.4… px instead of a smooth decrease. The eye itself doesn't move. Indoors the coordinates are small and the steps are tiny. Third-person cameras keep the target metres away, which makes the effect there about 50 times smaller.

The motion-vector shaders weren't involved. The judder is in the camera matrix itself.

### The fix

Two hooks, written as plain machine code with no function calls:

1. **Controller (`+272696`):** right after the game computes `target = eye + offset`, the stub stores the exact `offset` (a small vector with full fp32 precision), together with the `eye` and `target` it produced, in a small block of memory.
2. **View axes (`+5C3D87`):** the stub first runs the game's own `d = eye − target`. If the switch is on and the camera's eye and target are bit-identical to the stored ones, it replaces `d` with `−offset`, the exact direction.

The look-at point itself is not changed, so everything else that reads it behaves exactly as before. During camera blends and in other camera modes the values don't match, and the game's own result is used. The log reports how often the exact direction was used.

### Verification

In game, slow first-person turns stop smoothly. In a test session the exact direction was used for 14,584 frames.

## 12. How the CPU-side patches stay safe

The fixes in §9–§11 and §13 change the running game's code in memory, never the files on disk. The add-on is careful about where and how it does that:

- **Found by content, not by address.** Each hook site is located by a byte pattern of 66–251 bytes from `sora_2nd.exe` v1.5.0.0, with only call targets as wildcards. The patterns include the instructions' data offsets, so a match means the code really is the same. A hook is installed only if its pattern occurs **exactly once** in the exe's `.text` section. Otherwise the fix is reported as "not available" in the panel and the log, and that code isn't touched. This is what happens after a game update that changes the code, or on another game.
- **Small, verifiable stubs.** The hook sites are replaced with a 5-byte `jmp` to a stub placed within ±2 GB of the code. The stub replays the instructions it replaced, or calls a C function that does the math. The stubs are generated from bytes at runtime, so any C compiler can build the add-on, and they were checked with a disassembler.
- **Writes happen before the game runs the code.** The add-on loads with the graphics device, before the game's world update starts. The attachment hook is written with a single atomic 8-byte store.
- **Fallback everywhere.** Each fix checks its switch on every call, and checks its inputs (recorded parents, matching values). When anything is off or unknown, the game's original computation runs.
- **The add-on stays loaded.** Once a hook is installed, the add-on pins itself in memory, since the game's code now jumps into it.

**Other games and versions:** the patterns are from 2nd Chapter v1.5.0.0. On *Trails in the Sky 1st Chapter* (same engine, untested), any pattern that occurs exactly once is the same code and its fix applies; the others report "not available".

## 13. Map holes: gaps in a map model

### Symptom

On map `mp5400` (2nd Chapter) you can see through the world in two places: at the side of a bridge where it meets the grass, and under the edge of a tunnel's floor.

### Root cause

Faces are missing in `asset/common/model/mp5400.mdl`. It is not a culling or precision problem.

- **Bridge** (mesh 17, part 0): the ledge runs to z = -390, but the trim and wall under it end at z = -388.5.
- **Tunnel** (mesh 14, part 1): the floor (y = 0) ends at z = -295.35, 0.125 units above the ground outside, and the step has no front. The collision mesh has the same step, so the heights are intended.

### The fix

Models store each vertex attribute as a separate list. The game reads a list into its own memory, then creates the GPU buffer from it. The hook (`+595D64`) sits between the two and edits existing vertices; it adds none.

- **Bridge:** 40 vertices move from z = -388.5 to -390, and their texture coordinates continue at the same rate.
- **Tunnel:** floor tile 837–840 is stretched over its neighbour 905–908, which has the same width and lies in the same plane. The freed neighbour becomes the front of the step, with the floor's texture continued over the edge.

A list is changed only if its header and a 64-bit hash of its whole content match the original, so no other model is affected. The edit happens while a map loads, so the switch takes effect the next time the area is loaded. The fix is used only when the game's exe is `sora_2nd.exe`; in other games no hook is installed and the switch is not shown.

The separate model `mp5401`, another version of the same area, is not changed.

### Verification

Offline, the real stub was run over all 5,641 vertex lists of 46 models: exactly the 6 intended lists change, and none with the switch off.
