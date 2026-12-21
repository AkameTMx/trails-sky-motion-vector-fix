# Building

There are two parts: the **add-on** (`skysteady.addon64`) and the **fixed shaders** for the motion-vector fix (`skysteady\*.cso`). The shaders are generated on the user's PC from their own copy of the game, so neither the repository nor the releases contain game data.

## Fixed shaders: `tools/build_shaders.py`

### Requirements

- Windows 10/11 with a D3D11-capable GPU. The GPU is only used to validate the results; skip that with `--no-validate`.
- Python 3.8 or newer. No extra packages needed.
- **3DMigoto's `cmd_Decompiler.exe`.** Download `3Dmigoto_v1.4.10.7z` from <https://github.com/bo3b/3Dmigoto/releases/tag/1.4.10> and extract the `cmd_Decompiler` folder. Other versions may assemble slightly differently; 1.4.10 is the tested one.

### Check a game

```bat
python tools\build_shaders.py --game "<game folder>" --detect
```

This reads the shader archive and reports what it found, without changing anything and without needing the decompiler. Example for 2nd Chapter:

```
1/6 reading shader archives
    ...\Trails in the Sky 2nd Chapter\pac\steam\shader.pac
    2259 unique vertex shaders
2/6 reading shader reflection
    2198 vertex shaders have motion-vector inputs
     2198 x  cb_scene=cb0 viewProj=[16] prevViewProj=[75] viewInv=[4]  instances=t15 world@0 prevWorld@48
Detection only. Run again with --decompiler to build the fixed shaders.
```

The last line is the **layout**: where this game keeps the camera, the two view-projection matrices and the per-instance world matrices. It is read from each shader's own reflection data (variable names `viewProj_g`, `prevViewProj_g`, `viewInv_g`, `instances_g.world` / `.prevWorld`), so nothing is hard-coded per game. If no shader has these names, the tool says the fix does not apply.

### Build

```bat
python tools\build_shaders.py --install ^
    --game "C:\Program Files (x86)\Steam\steamapps\common\Trails in the Sky 2nd Chapter" ^
    --decompiler "<path to>\cmd_Decompiler\cmd_Decompiler.exe"
```

- With `--install`, the fixed shaders are written to `<game>\skysteady\`. Without it they go to `build\skysteady\` (or `--out <folder>`).
- If the game folder still has `shimfix.addon64` or a `shimfix\` folder from version 1.x, the tool reminds you to delete them.
- `--archive <file>` names the shader archive explicitly if auto-detection doesn't find it. Auto-detection looks for files named like `shader.pac`.
- `--work <folder>` sets the scratch folder (default `build\`).

Expected output for 2nd Chapter v1.5.0.0:

```
4/6 patching
    patched 1745, no motion-vector output 446, skipped 7
      skipped 27a732cda7fe6cf070bbd8ad6edb127c: cur clip group size
      ...
done: 1745 fixed shaders in ...\skysteady
```

For that version, the result is byte-identical to the shader set that was tested in game. (The counts are the same as in 1.x, but the shaders differ: since 2.0.0, `Kcur` is taken from the projection matrix; see TECHNICAL §4.) For another game or version, compare the counts: a high skip rate means the shaders have a code shape the patcher doesn't know. That is safe, since skipped shaders stay original, but the fix will be incomplete.

### Individual tools

```bat
:: patch one disassembled shader; with original.bin the layout is read from its reflection data
:: (exit code 0 = patched, 3 = no motion vectors, 4 = skipped)
python tools\patch_vs.py in.asm out.asm original.bin

:: check blobs against the local D3D11 driver
python tools\validate_vs.py "build\skysteady\*.cso"
```

## Add-on

The add-on is a single C file with no dependencies beyond the Windows SDK headers. It doesn't need the ReShade or ImGui headers, and it uses no inline assembly (the hook stubs are written as bytes at runtime), so any C compiler for x64 Windows works. `skysteady.rc` adds the version shown in ReShade's Add-ons tab; it is optional.

**Zig** (a small self-contained C compiler; `winget install zig.zig`):

```bat
cd addon
zig cc -shared -O2 -target x86_64-windows-gnu -o skysteady.addon64 skysteady.c skysteady.rc -lkernel32
```

**MSVC** (from a "x64 Native Tools Command Prompt"):

```bat
cd addon
rc /nologo skysteady.rc
cl /nologo /O2 /LD skysteady.c skysteady.res /Fe:skysteady.addon64 kernel32.lib
```

Copy `skysteady.addon64` next to the game's exe. It must be a 64-bit build, and ReShade must be the add-on-support build.

The CPU-side fixes find the game code by byte patterns (see TECHNICAL §12). After a game update, check the log or the settings panel: a fix shown as "not available" needs its pattern updated in `skysteady.c`.

## Packaging a release

A release zip should contain **only your own files**:

```
skysteady.addon64
tools\build_shaders.py
tools\patch_vs.py
tools\dxbc_reflect.py
tools\archives.py
tools\validate_vs.py
README.md
CHANGELOG.md
LICENSE
```

Do **not** include `.cso` files, a `build\` folder, `cmd_Decompiler` (users download it from 3DMigoto), `settings.ini`, or logs.
