# SkySteady: precision fixes for Trails in the Sky 1st & 2nd Chapter

A ReShade add-on, plus a build tool, that makes *Trails in the Sky 1st Chapter* and *2nd Chapter* (PC, DirectX 11) look **steady**. It removes shimmer and several kinds of shaking that all have the same cause. The game does its position math in 32-bit floats measured from the centre of the map, and its maps lie hundreds or thousands of units from that centre, where a 32-bit float can only resolve about 0.1 mm. Small as that is, it shows up as visible jitter. It also fixes missing textures in a late game area of 2nd Chapter.

| Fix | What you see without it | Who's affected |
|---|---|---|
| **Motion vectors** | Shimmer on characters' eyes, hair and clothing, mostly in windy areas and cutscenes. Caused by noisy motion vectors, so it is strongest with TAA, FSR and FSR 4, which rely on them | Seen on AMD with native DX11; not seen on NVIDIA or through DXVK |
| **Attached objects** | Glasses and hand-held props shake on the character | Everyone |
| **Skeleton** | Fingers and limbs move in tiny steps instead of smoothly | Everyone |
| **First-person camera** | The whole picture judders at the end of a slow camera turn, outdoors | Everyone |
| **Map hole fix** | Missing textures in a late game area | Everyone, 2nd Chapter only |

Each fix can be switched on or off in ReShade's Add-ons tab. All are on by default. No game files are modified.

*Formerly "shimfix", which had only the motion-vector fix. See [Upgrading from shimfix 1.x](#upgrading-from-shimfix-1x).*

**Game support**

| Game | Status |
|---|---|
| Trails in the Sky 2nd Chapter (v1.5.0.0) | **All five fixes tested** in game on an RX 9070 XT |
| Trails in the Sky 1st Chapter | **Not yet tested.** Same engine. The motion-vector fix is expected to work, since the build tool reads each game's shader layout automatically. The attached-object, skeleton and camera fixes apply only if the add-on finds exactly the same game code. If not, they show as "not available" and stay out of the way. The map hole fix is for 2nd Chapter only and isn't shown. Feedback welcome. |
| Daybreak-engine games (Trails through Daybreak, Trails beyond the Horizon, …) | Not supported. Different archive format and shader code; see [docs/TECHNICAL.md](docs/TECHNICAL.md#other-falcom-games). |

## Contents

- [How it works (short version)](#how-it-works-short-version)
- [Why you build the shaders yourself](#why-you-build-the-shaders-yourself)
- [Requirements](#requirements)
- [Installation](#installation)
- [Upgrading from shimfix 1.x](#upgrading-from-shimfix-1x)
- [Settings](#settings)
- [Using it with OptiScaler (FSR 4)](#using-it-with-optiscaler-fsr-4)
- [Checking that it works](#checking-that-it-works)
- [Uninstalling](#uninstalling)
- [Game updates](#game-updates)
- [Limitations and known issues](#limitations-and-known-issues)
- [FAQ](#faq)
- [Repository layout](#repository-layout)
- [Credits and license](#credits-and-license)

Deeper reading:
- [docs/TECHNICAL.md](docs/TECHNICAL.md): root causes, the math of each fix, how the shader patch and the in-memory patches work, verification.
- [docs/INVESTIGATION.md](docs/INVESTIGATION.md): how the problems were tracked down, including what was ruled out.
- [docs/BUILDING.md](docs/BUILDING.md): build tool reference, compiling the add-on, packaging a release.
- [CHANGELOG.md](CHANGELOG.md): what changed in each version.

## How it works (short version)

**Motion vectors.** Temporal anti-aliasing and upscalers (game TAA, FSR, DLSS/DLAA, FSR 4 via OptiScaler) reuse the previous frame. They rely on a per-pixel motion vector that says where each pixel was one frame ago. The game computes it by projecting every vertex twice (this frame and last frame) in absolute world coordinates and subtracting the results. Both positions pick up rounding noise that doesn't cancel. A character who is standing still therefore gets motion vectors that jump randomly by 0.1–0.4 px, and fine detail shimmers. SkySteady swaps in rewritten vertex shaders that work **relative to the camera**, where the numbers stay small. The projection is mathematically the same, with about 1000 times less noise. The shaders are replaced while the game loads them, matched by checksum. This corrects the motion vectors that TAA and FSR *receive*. It doesn't change the game's TAA or FSR themselves.

**Attached objects, skeleton, camera.** These three come from the game's own CPU code, so they happen on every GPU and with AA off. The add-on finds each piece of code by its exact bytes when it loads, and redirects it to an equivalent calculation in double precision:
- **Attached objects:** where an object such as glasses sits on its character. The game's version fed its own rounding error back into the next frame, so glasses rocked by about ±0.25 mm.
- **Skeleton:** the bone matrices sent to the graphics card. The game builds them bone by bone in world coordinates, rounding at every step.
- **First-person camera:** the view direction. The game derives it from a look-at point only 10 cm ahead of the eye, which outdoors can only move in steps that turn the view by about 2 pixels.

**Map hole fix.** This one isn't about rounding: a few surfaces are missing in a map model. The add-on corrects the model's data in memory while the area loads, and only if that data matches the original exactly.

If the expected code isn't found exactly once, for example after a game update, that fix doesn't apply and the add-on says so. The game's code is changed in memory only.

## Why you build the shaders yourself

The fixed shaders are modified copies of the game's own compiled shaders, so they are not distributed here. Instead, the build tool generates them from **your own installed copy of the game**:
1. It reads the game's shader archive (read-only).
2. It finds every vertex shader that writes motion vectors, using the names stored in the shaders themselves.
3. It patches those shaders and checks that your GPU driver accepts them.
4. It writes them into the game folder.

It takes a few minutes, once per game version. The other fixes don't need any build step.

## Requirements

- *Trails in the Sky 1st Chapter* or *2nd Chapter* (Steam), on native DirectX 11.
- **ReShade 6.8.0 or newer, the "with full add-on support" build.** The normal ReShade build refuses to load add-ons. Developed and tested with ReShade 6.8.0.
- For building the shaders (the motion-vector fix):
  - **Python 3.8+** from [python.org](https://www.python.org/downloads/). Tick "Add python.exe to PATH" in the installer.
  - **3DMigoto's `cmd_Decompiler.exe`**: download `3Dmigoto_v1.4.10.7z` from the [3DMigoto releases](https://github.com/bo3b/3Dmigoto/releases/tag/1.4.10) and extract its `cmd_Decompiler` folder, for example with [7-Zip](https://www.7-zip.org). Version 1.4.10 is the tested one.
- Windows 10/11, 64-bit.

## Installation

1. **Install ReShade with add-on support** for the game's exe (`sora_2nd.exe` for 2nd Chapter):
   - Download the *"with full add-on support"* installer from [reshade.me](https://reshade.me).
   - Select the game's exe and choose **Microsoft DirectX 10/11/12**. ReShade installs itself as `dxgi.dll` in the game folder.
   - You don't need to pick any effect shaders.
2. **Download SkySteady**: the latest release zip, which contains `skysteady.addon64` and the `tools\` folder.
3. **Copy `skysteady.addon64`** into the game folder, next to the game's exe. All fixes except the motion-vector fix now work.
4. **Build and install the fixed shaders** for the motion-vector fix. On AMD this is the main fix; on NVIDIA you can skip it. Open a command prompt in the extracted folder and run:
   ```bat
   python tools\build_shaders.py --install ^
       --game "C:\Program Files (x86)\Steam\steamapps\common\Trails in the Sky 2nd Chapter" ^
       --decompiler "<path to>\cmd_Decompiler\cmd_Decompiler.exe"
   ```
   Use your own game folder and decompiler paths. When it finishes it prints `done: N fixed shaders in ...\skysteady` (for 2nd Chapter v1.5.0.0, N = 1745). The folder then looks like this:
   ```
   Trails in the Sky 2nd Chapter\
   ├─ sora_2nd.exe
   ├─ dxgi.dll              (ReShade)
   ├─ skysteady.addon64     (this add-on)
   └─ skysteady\
      ├─ 0001a2b3....cso    (fixed shaders)
      ├─ settings.ini       (created when you change a setting)
      └─ skysteady_log.txt
   ```
   To only check whether a game is supported, without building anything, use `--detect` (no decompiler needed).
5. Start the game from Steam as usual.

## Upgrading

**From SkySteady 2.0.x:** close the game and replace `skysteady.addon64`. There are no new files, and the fixed shaders stay valid.

**From shimfix 1.x:**

1. Delete `shimfix.addon64` and the `shimfix\` folder from the game folder.
2. Follow steps 2–4 of [Installation](#installation). Rebuild the shaders even if you had them: version 2.0.0 also improves them slightly (see the [changelog](CHANGELOG.md)).

If the old add-on is still there, SkySteady shows a warning in its settings panel and its log. The old `*.off` switch files are no longer used; use the settings panel instead.

## Settings

Press **Home** in game, open the **Add-ons** tab and expand **SkySteady**. Each fix has a tickbox, with a short explanation underneath:

- **Motion vectors**: takes effect for shaders the game loads after the change. Restart the game to switch it completely.
- **Attached objects**, **Skeleton**, **First-person camera**: take effect immediately.
- **Map hole fix**: takes effect the next time the area is loaded. Only shown in 2nd Chapter.

The settings are saved in `skysteady\settings.ini`. You can also edit that file directly (`1` = on, `0` = off). A fix whose game code wasn't found, or the motion-vector fix without built shaders, shows "not available".

## Using it with OptiScaler (FSR 4)

ReShade must be `dxgi.dll`, so **OptiScaler must use a different proxy name**. `winmm.dll` is known to work. In `OptiScaler.ini`:

```ini
[Upscalers]
Dx11Upscaler = ffx_12     ; DX11-on-12 FFX path, needed for FSR 4 in a DX11 game
```

In the game, select the upscaler OptiScaler hooks (this game provides FSR 2 inputs; OptiScaler sets `UseFsr2Dx11Inputs` automatically for it). Then open the OptiScaler overlay (Insert by default) and pick FSR 4. Native AA (ratio 1.0) and upscaling both work.

Tested setup: 2nd Chapter, native DX11, ReShade 6.8.0 (`dxgi.dll`) + SkySteady, OptiScaler 10.0.0-dev (`winmm.dll`), `ffx_12`. OptiScaler reports `fsr4: fp8` on the RX 9070 XT.

With the motion-vector fix, AMD users can stay on native DX11 instead of switching to DXVK, which OptiScaler's FSR 4 path needs on Windows.

## Checking that it works

The settings panel shows each fix as available or "not available". After you quit the game, `skysteady\skysteady_log.txt` has the details:

```
---- SkySteady 2.1.0 loaded (dump=0) ---- fixes: motion vectors on, attachments on, skeleton on, camera on, map holes on
1745 fixed shaders in the skysteady folder
attach fix applied (hook at exe+59B0B8)
skeleton fix applied (hooks at exe+5DF910, +62436E, +62481A, +624641)
camera fix applied (hooks at exe+272696, +5C3D87)
map holes fix applied (hook at exe+595D64)
...
unload: VS creations 3377, replaced 2580 (distinct fixed shaders 141, read failures 0), dumped 0
```

- `replaced` should be greater than 0, and `read failures` should be 0. `replaced 0` usually means the game was updated and the shader checksums changed: rebuild the shaders.
- Each `... fix applied` line means that fix is active. `not applied` means the game code wasn't recognised; the rest still works.
- If the log is missing, the add-on wasn't loaded. Check that you installed the *add-on support* build of ReShade, and look in `ReShade.log` for `Registered add-on "SkySteady"`.

## Uninstalling

Delete `skysteady.addon64` and the `skysteady\` folder. To remove ReShade too, delete `dxgi.dll`, `ReShade.ini`, `ReShade.log` and `ReShadePreset.ini`, or run the ReShade installer and choose Uninstall.

The add-on never writes to game files. The CPU-side fixes change only the running game in memory, so nothing needs restoring.

## Game updates

- **Shaders:** replacement shaders are matched by the original shader's DXBC checksum. If a patch changes a shader, its checksum changes and the old replacement is simply **not used**: the game falls back to the original shader. That is harmless, but the fix stops applying to the changed shaders. To update, run the build command from step 4 again.
- **CPU-side fixes:** the add-on looks for the code it changes by exact byte patterns. If an update changes that code, the fix shows "not available" and the game runs its own code; everything else keeps working. The add-on then needs an update.

## Limitations and known issues

- **A few unusual shaders are left unpatched.** On 2nd Chapter, 7 of 1,752 motion-vector shaders use code shapes the patcher doesn't recognise. They are left original rather than patched by guesswork. None of them were among the shaders the game loaded during testing. The build tool lists any skipped shaders; the 2nd Chapter list is in [docs/TECHNICAL.md](docs/TECHNICAL.md#coverage).
- **First load of each shader may stutter once.** The patched shaders count as new to the GPU driver, so the driver compiles them the first time they appear. After that, the driver's shader cache handles them as usual.
- **Tested on one AMD RDNA4 system (RX 9070 XT) with 2nd Chapter v1.5.0.0.** Other GPUs and 1st Chapter are untested. The motion-vector shimmer was only observed on AMD's native DX11 driver, but the other fixes address problems that should appear on every GPU.
- **The first-person camera fix covers the first-person camera.** The normal third-person camera keeps its look-at point metres away, where the same rounding is about 50 times smaller and not visible.

## FAQ

**Does this fix the game's TAA?**
No. It fixes the motion vectors the game hands to TAA, FSR and other temporal methods. In testing, the shimmer appeared with both the game's TAA and FSR, and went away with both once the motion vectors were corrected, so it wasn't specific to the game's TAA. Any flicker, blur or ghosting that comes from the TAA itself is a separate matter, and SkySteady doesn't change it.

**Does the shimmer happen with anti-aliasing off?**
It was much weaker with AA off, FXAA or SMAA, and hard to judge, because fine detail looks noisy in those modes anyway. AA off doesn't use motion vectors, so don't expect this fix to clean up ordinary aliasing. The other fixes do help with AA off.

**Why does the shimmer only show on AMD's native DX11 driver?**
This is not fully explained. Captures show the **same motion-vector noise** with AMD native DX11 and with DXVK (DX11 to Vulkan) on the same PC. The AMD driver also calculates the shaders exactly as accurately as a reference fp32 implementation. So the noise is the game's, not a driver miscalculation. Why it becomes visible on AMD's native driver and not elsewhere is still open; the TAA pass itself was compared and is identical. Removing the noise at the source fixes it. Details: [docs/INVESTIGATION.md](docs/INVESTIGATION.md).

**Does this change how the game looks?**
Only where the game was wrong. Positions move by hundredths of a millimetre or hundredths of a pixel, toward the exact values. The map hole fix adds the missing surfaces in one area. Other geometry, lighting, materials and animation are untouched, and moving objects still get correct motion vectors, so there is no extra ghosting.

**Can I use DXVK with this?**
For the shimmer there is no need, since DXVK already hides it. The point of the motion-vector fix is to stay on native DX11, which OptiScaler's FSR 4 path requires on Windows. The other fixes work either way.

**Is it safe?**
Single-player games, no anti-cheat. The add-on replaces vertex shader bytecode while it's being loaded, and redirects a few small pieces of the running game's code in memory. Each redirect is applied only if the add-on finds exactly the code it expects, and falls back to the game's own code whenever anything is unexpected. It never modifies game files and is removed by deleting two items. The build tool only reads the game's archive and writes into `skysteady\`. Details: [docs/TECHNICAL.md](docs/TECHNICAL.md#12-how-the-cpu-side-patches-stay-safe).

**Does it affect performance?**
No FPS change was noticed in testing.
- Each patched shader runs about 50 extra simple arithmetic instructions per vertex, with no extra memory reads.
- The skeleton fix does some double-precision math per bone, a few tens of thousands of bones per second in busy scenes.
- The other fixes are negligible.

**Why "SkySteady"?**
The original fixes each make something steadier that the rounding made shake: motion vectors, props, bones and the camera.

## Repository layout

```
addon/skysteady.c        ReShade add-on (plain C, single file): shader replacement, the CPU-side fixes, settings panel
addon/skysteady.rc       version information shown in ReShade (optional)
tools/build_shaders.py   game folder -> extract -> detect layout -> disassemble -> patch -> assemble -> validate
tools/patch_vs.py        the shader rewrite (camera-relative motion vectors)
tools/dxbc_reflect.py    reads shader reflection data (constant buffer / structured buffer layouts)
tools/archives.py        finds and extracts the shaders from the game's archive
tools/validate_vs.py     checks patched shaders with ID3D11Device::CreateVertexShader
docs/TECHNICAL.md        root causes and how the fixes work
docs/INVESTIGATION.md    investigation history and evidence
docs/BUILDING.md         build tool reference, compiling the add-on, packaging a release
CHANGELOG.md             version history
```

## Credits and license

- [ReShade](https://reshade.me) by crosire: the add-on API this project uses.
- [3DMigoto](https://github.com/bo3b/3Dmigoto): its `cmd_Decompiler` is used to disassemble and reassemble the shaders.
- [OptiScaler](https://github.com/optiscaler/OptiScaler): the FSR 4 path the motion-vector fix was made to enable.
- [RenderDoc](https://renderdoc.org): frame captures and shader replay used during the investigation.
- [Capstone](https://www.capstone-engine.org): disassembler used to analyse the game code and check the hook stubs.

The code in this repository is released under the MIT License (see [LICENSE](LICENSE)).

*Trails in the Sky* is a trademark of Nihon Falcom Corporation. This project is not affiliated with or endorsed by Nihon Falcom, AMD or the authors of the tools above. No game files or shaders are included in this repository or its releases; they are generated from your own copy of the game.
