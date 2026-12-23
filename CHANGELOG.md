# Changelog

## 2.1.0

**New: Map hole fix** (2nd Chapter only). A fix for missing textures in a late game area, where you could see through the map in two spots. It has its own tickbox, on by default, and takes effect the next time the area is loaded. No game files are changed. In other games the tickbox isn't shown. Details, including the location: [docs/TECHNICAL.md](docs/TECHNICAL.md#13-map-holes-gaps-in-a-map-model).

The other fixes are unchanged.

**Upgrading from 2.0.x:** replace `skysteady.addon64`. There are no new files, and the shaders don't need rebuilding.

## 2.0.2

**Fixed:** very rarely, part of a character could shoot out like a beam for an instant while the skeleton fix was on. Versions 2.0.0 and 2.0.1 are affected, so updating is recommended.

The game updates its skeletons on one thread while another draws them. The skeleton fix read the matrices of a bone's parents more than once, and if the game rewrote one in between, that bone was drawn far away for a single draw. In a 40-minute recording this happened to 25 of roughly 300 million bones. Each matrix is now read once, and the result must agree with the game's own matrix, otherwise the game's is used.

**Tested:** offline, by changing a parent at every possible point of the calculation (2.0.1: 155 of 2,064 cases wrong; 2.0.2: none of 556).

**Upgrading from 2.0.0 or 2.0.1:** replace `skysteady.addon64`. The shaders are unchanged and don't need rebuilding.

## 2.0.1

**Fixed:** with the skeleton fix on, small face details such as eyebrows and irises could shake very slightly when TAA or an upscaler (FSR, DLSS/DLAA) was used.

A character consists of several meshes that share bones. The skeleton fix kept one precise "last frame" position per bone, so the first mesh to be drawn replaced it and the others got motion vectors based on the game's rounded one. Each mesh now keeps its own precise previous pose. In a test session, the share of bones using the game's rounded previous pose fell from 37% to 0.2%.

**Changed:** the settings panel now says that the motion-vector fix corrects the input for TAA and FSR, not TAA or FSR themselves.

**Upgrading from 2.0.0:** replace `skysteady.addon64`. The shaders are unchanged and don't need rebuilding.

## 2.0.0: SkySteady

The project is now called **SkySteady**. Version 1.x, "shimfix", fixed only the motion vectors. 2.0.0 adds three fixes for shaking that has the same cause (32-bit rounding far from the map origin) and lets you switch each fix on or off.

**New fixes** (CPU-side; they work on every GPU and need no build step):
- **Attached objects:** glasses and hand-held props no longer shake on characters. The game's attachment calculation fed its own rounding error back into the next frame; it now runs in double precision and follows the exact skeleton.
- **Skeleton:** fingers and limbs move smoothly instead of in 0.1–0.4 mm steps. The bone matrices sent to the GPU are computed in double precision from the chain of local matrices.
- **First-person camera:** slow camera turns outdoors stop smoothly instead of juddering in ~2 px steps. The view direction is taken from the exact offset instead of a look-at point that was rounded 10 cm in front of the eye.

**Settings panel:** each fix has a tickbox under SkySteady in ReShade's Add-ons tab, all on by default. Changes are saved in `skysteady\settings.ini`. The CPU-side fixes switch immediately; the motion-vector fix applies to shaders loaded afterwards.

**Motion-vector shaders:** the per-draw constant `Kcur` is now taken from the projection matrix, where it is exact, instead of the rounded view-projection matrix. This removes a sub-pixel wobble of patched draws while the camera turns. Rebuild your shaders to get it.

**Renamed files:**

| 1.x | 2.0.0 |
|---|---|
| `shimfix.addon64` | `skysteady.addon64` |
| `shimfix\` | `skysteady\` |
| `shimfix\shimfix_log.txt` | `skysteady\skysteady_log.txt` |

The build tool installs into `skysteady\` and reminds you to delete the old files. SkySteady warns if `shimfix.addon64` is still loaded.

**Other:**
- The add-on carries version information, which ReShade shows in its Add-ons tab.
- The `*.off` switch files are replaced by the settings.

**Tested:** 2nd Chapter v1.5.0.0 with ReShade 6.8.0, all four fixes. 1st Chapter is untested; the CPU-side fixes report "not available" if its code differs.

## 1.0.0: shimfix

First release. Camera-relative motion vectors fix the TAA/FSR shimmer on characters on AMD's native DX11 driver, so OptiScaler's FSR 4 can be used. The fix consists of a ReShade add-on that swaps in patched vertex shaders, and a build tool that generates those shaders from the user's own copy of the game.
