# Trails in the Sky 1st & 2nd Chapter: motion-vector shimmer fix (AMD)

A ReShade add-on, plus a build tool, that removes the **temporal shimmer** on characters in *Trails in the Sky 1st Chapter* and *2nd Chapter* (PC, DirectX 11) **on AMD graphics cards**. The shimmer shows on eye irises, hair and clothing when characters stand still, especially in windy areas and cutscenes. It is caused by imprecise **motion vectors** in the game's vertex shaders. The add-on swaps in corrected shaders at load time; no game files are modified.

> **Only needed on AMD GPUs.** The shimmer was only observed with AMD's native DirectX 11 driver. NVIDIA GPUs (native DX11) and AMD through DXVK don't show it, so if you're on NVIDIA you don't need this.

With the fix, AMD users can stay on native DX11 instead of switching to DXVK, so **OptiScaler's FSR 4 (DX11-on-12, `ffx_12`) works without the shimmer**.

| | Before | After |
|---|---|---|
| Motion-vector error on a character's face (vs. exact fp64 reference) | 0.12 px typical, 0.43 px worst | 0.00014 px typical, 0.0006 px worst |
| Game TAA / game FSR / OptiScaler FSR 4 on native AMD DX11 | shimmer on irises, hair, cloth | clean |

**Game support**

| Game | Status |
|---|---|
| Trails in the Sky 2nd Chapter (v1.5.0.0) | **Tested**: 1,745 shaders fixed, verified in game on an RX 9070 XT |
| Trails in the Sky 1st Chapter | **Expected to work, not yet tested.** Same engine and shader format, and the tool reads each game's layout automatically. Feedback welcome. |
| Daybreak-engine games (Trails through Daybreak, Trails beyond the Horizon, …) | Not supported. Different archive format and shader code; see [docs/TECHNICAL.md](docs/TECHNICAL.md#other-falcom-games). |

## Contents

- [How it works (short version)](#how-it-works-short-version)
- [Why you build the shaders yourself](#why-you-build-the-shaders-yourself)
- [Requirements](#requirements)
- [Installation](#installation)
- [Using it with OptiScaler (FSR 4)](#using-it-with-optiscaler-fsr-4)
- [Checking that it works](#checking-that-it-works)
- [Uninstalling](#uninstalling)
- [Game updates](#game-updates)
- [Limitations and known issues](#limitations-and-known-issues)
- [FAQ](#faq)
- [Repository layout](#repository-layout)
- [Credits and license](#credits-and-license)

Deeper reading:
- [docs/TECHNICAL.md](docs/TECHNICAL.md): root cause, the math of the fix, how the shader patch works, verification.
- [docs/INVESTIGATION.md](docs/INVESTIGATION.md): how the bug was tracked down, with what was ruled out.
- [docs/BUILDING.md](docs/BUILDING.md): build tool reference, and compiling the add-on from source.

## How it works (short version)

Temporal anti-aliasing and upscalers (game TAA, FSR, DLSS/DLAA, FSR 4 via OptiScaler) reuse the previous frame. They rely on a per-pixel **motion vector** that says where each pixel was one frame ago.

The game computes that motion vector by projecting every vertex twice (this frame and last frame) and subtracting the results. It does this in **absolute world coordinates**, and the playable areas are hundreds of units from the world origin (around x = -832, z = 748 in Rolent). At that distance a 32-bit float has only about 4 decimal places left. The two projected positions each pick up rounding noise, and the noise does not cancel when they are subtracted. A character who is standing still therefore gets motion vectors that jump randomly by 0.1–0.4 px per vertex, per frame. The temporal upscaler trusts them, so it samples the history slightly wrong in a different way every frame, and fine detail shimmers.

The fix rewrites the position math to be **camera-relative**: positions are taken relative to the camera before being projected, so the numbers stay small and keep full precision. The per-draw constant that moves things back into absolute space is shared between the "this frame" and "last frame" paths, so its rounding error cancels exactly. The result is mathematically the same projection with roughly 1000x less noise.

The add-on hooks shader creation (via the ReShade add-on API). When the game creates one of the affected vertex shaders, it is replaced by the patched version from the `shimfix\` folder, identified by the shader's checksum.

## Why you build the shaders yourself

The fixed shaders are modified copies of the game's own compiled shaders, so they are not distributed here. Instead, the build tool generates them from **your own installed copy of the game**:
1. It reads the game's shader archive (read-only).
2. It finds every vertex shader that writes motion vectors, using the names stored in the shaders themselves.
3. It patches those shaders and checks that your GPU driver accepts them.
4. It writes them into the game folder.

It takes a few minutes, once per game version.

## Requirements

- *Trails in the Sky 1st Chapter* or *2nd Chapter* (Steam), **AMD GPU** on native DirectX 11, i.e. **no DXVK**.
- **ReShade 6.8.0 or newer, the "with full add-on support" build.** The normal ReShade build refuses to load add-ons. Developed and tested with ReShade 6.8.0.
- For building the shaders:
  - **Python 3.8+** from [python.org](https://www.python.org/downloads/). Tick "Add python.exe to PATH" in the installer.
  - **3DMigoto's `cmd_Decompiler.exe`**: download `3Dmigoto_v1.4.10.7z` from the [3DMigoto releases](https://github.com/bo3b/3Dmigoto/releases/tag/1.4.10) and extract its `cmd_Decompiler` folder, for example with [7-Zip](https://www.7-zip.org). Version 1.4.10 is the tested one.
- Windows 10/11, 64-bit.

## Installation

1. **Install ReShade with add-on support** for the game's exe (`sora_2nd.exe` for 2nd Chapter):
   - Download the *"with full add-on support"* installer from [reshade.me](https://reshade.me).
   - Select the game's exe and choose **Microsoft DirectX 10/11/12**. ReShade installs itself as `dxgi.dll` in the game folder.
   - You don't need to pick any effect shaders.
2. **Download this project**: the latest release zip, which contains `shimfix.addon64` and the `tools\` folder.
3. **Copy `shimfix.addon64`** into the game folder, next to the game's exe.
4. **Build and install the fixed shaders.** Open a command prompt in the extracted folder and run:
   ```bat
   python tools\build_shaders.py --install ^
       --game "C:\Program Files (x86)\Steam\steamapps\common\Trails in the Sky 2nd Chapter" ^
       --decompiler "C:\tools\cmd_Decompiler\cmd_Decompiler.exe"
   ```
   Use your own game folder and decompiler paths. When it finishes it prints `done: N fixed shaders in ...\shimfix` (for 2nd Chapter v1.5.0.0, N = 1745). The folder then looks like this:
   ```
   Trails in the Sky 2nd Chapter\
   ├─ sora_2nd.exe
   ├─ dxgi.dll              (ReShade)
   ├─ shimfix.addon64       (this add-on)
   └─ shimfix\
      ├─ 0001a2b3....cso    (fixed shaders)
      └─ ...
   ```
   To only check whether a game is supported, without building anything, use `--detect` (no decompiler needed).
5. Start the game from Steam as usual.

## Using it with OptiScaler (FSR 4)

ReShade must be `dxgi.dll`, so **OptiScaler must use a different proxy name**. `winmm.dll` is known to work. In `OptiScaler.ini`:

```ini
[Upscalers]
Dx11Upscaler = ffx_12     ; DX11-on-12 FFX path, needed for FSR 4 in a DX11 game
```

In the game, select the upscaler OptiScaler hooks (this game provides FSR 2 inputs; OptiScaler sets `UseFsr2Dx11Inputs` automatically for it). Then open the OptiScaler overlay (Insert by default) and pick FSR 4. Native AA (ratio 1.0) and upscaling both work.

Tested setup: 2nd Chapter, native DX11, ReShade 6.8.0 (`dxgi.dll`) + shimfix, OptiScaler 10.0.0-dev (`winmm.dll`), `ffx_12`. OptiScaler reports `fsr4: fp8` on the RX 9070 XT.

## Checking that it works

After you quit the game, open `shimfix\shimfix_log.txt`:

```
---- shimfix loaded (dump=0) ----
fixed VS 355670fd354bbe69b188d1dd83e2b50a (8796 bytes)
...
unload: VS creations 1523, replaced 1164 (distinct fixed shaders 74, read failures 0), dumped 0
```

- `replaced` should be greater than 0, and `read failures` should be 0.
- If the log is missing, the add-on wasn't loaded. Check that you installed the *add-on support* build of ReShade and look in `ReShade.log` for `Registered add-on "shimfix"`.
- `replaced 0` usually means the game was updated and the shader checksums changed: rebuild the shaders.

You can also press Home in game: ReShade's **Add-ons** tab lists `shimfix`.

## Uninstalling

Delete `shimfix.addon64` and the `shimfix\` folder. To remove ReShade too, delete `dxgi.dll`, `ReShade.ini`, `ReShade.log` and `ReShadePreset.ini`, or run the ReShade installer and choose Uninstall.

The add-on never writes to game files, so nothing needs restoring.

## Game updates

Replacement shaders are matched by the original shader's DXBC checksum. If a patch changes a shader, its checksum changes and the old replacement is simply **not used**: the game falls back to the original shader. That is harmless, but the fix stops applying to the changed shaders. To update, run the build command from step 4 again.

## Limitations and known issues

- **A few unusual shaders are left unpatched.** On 2nd Chapter, 7 of 1,752 motion-vector shaders use code shapes the patcher doesn't recognise. They are left original rather than patched by guesswork. None of them were among the shaders the game loaded during the investigation's shader dump (Rolent area). The build tool lists any skipped shaders, and the 2nd Chapter list is in [docs/TECHNICAL.md](docs/TECHNICAL.md#coverage).
- **First load of each shader may stutter once.** The patched shaders count as new to the GPU driver, so the driver compiles them the first time they appear. After that the driver's shader cache handles them as usual.
- **Tested on one AMD RDNA4 system (RX 9070 XT) with 2nd Chapter.** Other AMD generations and 1st Chapter are untested but expected to behave the same.
- **Not needed on NVIDIA, and not needed with DXVK.** Neither shows the shimmer. The fix is harmless there, but it hasn't been tested on them.

## FAQ

**Why does it only shimmer on AMD's native DX11 driver?**
This is not fully explained. Captures show the **same motion-vector noise** with AMD native DX11 and with DXVK (DX11 to Vulkan) on the same PC. The AMD driver also calculates the shaders exactly as accurately as a reference fp32 implementation. So the noise is the game's, not a driver miscalculation. Why it becomes visible on AMD's native driver and not elsewhere is still open; the TAA pass itself was compared and is identical. Removing the noise at the source fixes it. Details: [docs/INVESTIGATION.md](docs/INVESTIGATION.md).

**Does this change how the game looks?**
Only the motion vectors and, by a hundredth of a pixel, the vertex positions. Geometry, lighting and materials are untouched. Moving objects still get correct motion vectors, so there is no extra ghosting.

**Can I use DXVK with this?**
There is no need: DXVK already hides the shimmer. The point of the fix is to stay on native DX11, which OptiScaler's FSR 4 path requires on Windows.

**Is it safe?**
Single-player games, no anti-cheat. The add-on only replaces vertex shader bytecode while it's being loaded. It never modifies game files and is removed by deleting two items. The build tool only reads the game's archive and writes into `shimfix\`.

**Does it affect performance?**
Each patched shader runs about 40–50 extra simple arithmetic instructions per vertex, with no extra memory reads. That is small next to the game's skinning and lighting work, and no FPS change was noticed in testing.

## Repository layout

```
addon/shimfix.c          ReShade add-on (plain C, single file)
tools/build_shaders.py   game folder -> extract -> detect layout -> disassemble -> patch -> assemble -> validate
tools/patch_vs.py        the shader rewrite (camera-relative motion vectors)
tools/dxbc_reflect.py    reads shader reflection data (constant buffer / structured buffer layouts)
tools/archives.py        finds and extracts the shaders from the game's archive
tools/validate_vs.py     checks patched shaders with ID3D11Device::CreateVertexShader
docs/TECHNICAL.md        root cause and how the fix works
docs/INVESTIGATION.md    investigation history and evidence
docs/BUILDING.md         build tool reference, compiling the add-on, packaging a release
```

## Credits and license

- [ReShade](https://reshade.me) by crosire: the add-on API this fix uses.
- [3DMigoto](https://github.com/bo3b/3Dmigoto): its `cmd_Decompiler` is used to disassemble and reassemble the shaders.
- [OptiScaler](https://github.com/optiscaler/OptiScaler): the FSR 4 path this fix was made to enable.
- [RenderDoc](https://renderdoc.org): frame captures and shader replay used during the investigation.

The code in this repository is released under the MIT License (see [LICENSE](LICENSE)).

*Trails in the Sky* is a trademark of Nihon Falcom Corporation. This project is not affiliated with or endorsed by Nihon Falcom, AMD or the authors of the tools above. No game files or shaders are included in this repository or its releases; they are generated from your own copy of the game.
