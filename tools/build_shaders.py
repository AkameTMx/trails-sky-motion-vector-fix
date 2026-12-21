"""Build SkySteady's fixed vertex shaders (the motion-vector fix) from your own copy of Trails in the Sky 1st or 2nd Chapter.

    python tools/build_shaders.py --game "<game folder>" --detect
    python tools/build_shaders.py --game "<game folder>" --decompiler "<path>\\cmd_Decompiler.exe" [--install]

Steps
  1. Find the game's shader archive (pac\\steam\\shader.pac), read-only, and extract every unique DXBC
     vertex shader.
  2. Read each shader's reflection data to find its scene constants (viewProj_g, prevViewProj_g, viewInv_g)
     and instance data (instances_g.world / prevWorld). Shaders without them have no motion vectors.
     (--detect stops here and prints a report.)
  3. Disassemble with 3DMigoto's cmd_Decompiler (-d).
  4. Apply the camera-relative patch (tools/patch_vs.py) with the layout found in step 2.
  5. Reassemble with cmd_Decompiler (-a --copy-reflection), keeping the original reflection data.
  6. Check each result with ID3D11Device::CreateVertexShader on your GPU (skip with --no-validate).
  7. Write <out>\\<hash>.cso, where <hash> is the original shader's DXBC checksum: the add-on uses it to
     find the replacement. With --install, <out> is <game>\\skysteady.

Requires Python 3.8+ on Windows.
"""
import argparse, collections, os, shutil, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from archives import find_shader_files, iter_dxbc, is_p3a              # noqa: E402
from dxbc_reflect import Reflection, shader_stage                       # noqa: E402
from patch_vs import patch_asm, layout_from_reflection, PATCHED, NOT_APPLICABLE  # noqa: E402


def collect(game, archives):
    """Return {hash: blob} of unique vertex shaders, and the list of files read."""
    files = archives or find_shader_files(game)
    if not files:
        raise SystemExit("no shader archive found in %s (expected pac\\steam\\shader.pac); "
                         "pass it with --archive" % game)
    unsupported = [f for f in files if is_p3a(f)]
    if unsupported:
        raise SystemExit("%s is a P3A archive (Daybreak engine). Those games aren't supported yet; this tool "
                         "currently supports Trails in the Sky 1st and 2nd Chapter." % unsupported[0])
    vs = {}
    for path in files:
        for blob in iter_dxbc(path):
            h = blob[4:20].hex()
            if h not in vs and shader_stage(blob) == "vs":
                vs[h] = blob
    return vs, files


def run(cmd, cwd):
    return subprocess.run(cmd, cwd=cwd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--game", required=True, help="game folder")
    ap.add_argument("--archive", action="append", help="shader archive to read (repeatable; default: auto-detect)")
    ap.add_argument("--detect", action="store_true", help="only report what was found; no decompiler needed")
    ap.add_argument("--decompiler", help="path to 3DMigoto cmd_Decompiler.exe")
    ap.add_argument("--work", default=os.path.join(HERE, "..", "build"), help="scratch folder (default: build\\)")
    ap.add_argument("--out", help="output folder for <hash>.cso (default: <work>\\skysteady)")
    ap.add_argument("--install", action="store_true", help="write the .cso files to <game>\\skysteady")
    ap.add_argument("--no-validate", action="store_true", help="skip the CreateVertexShader check")
    a = ap.parse_args()
    if not a.detect and not a.decompiler:
        ap.error("--decompiler is required unless --detect is used")

    print("1/6 reading shader archives")
    vs, files = collect(a.game, a.archive)
    for f in files:
        print("    " + f)
    print("    %d unique vertex shaders" % len(vs))

    print("2/6 reading shader reflection")
    layouts, candidates = collections.Counter(), {}
    for h, blob in vs.items():
        lay = layout_from_reflection(Reflection(blob))
        if lay:
            candidates[h] = lay
            layouts[lay] += 1
    print("    %d vertex shaders have motion-vector inputs" % len(candidates))
    for lay, n in layouts.most_common():
        print("    %5d x  cb_scene=cb%d viewProj=[%d] prevViewProj=[%d] viewInv=[%d]  instances=t%d world@%d prevWorld@%d"
              % (n, lay.cb, lay.viewproj, lay.prev_viewproj, lay.campos, lay.inst_slot, lay.world, lay.prev_world))
    if not candidates:
        print("This game's shaders don't use the expected motion-vector data; the fix does not apply.")
        return
    if a.detect:
        print("Detection only. Run again with --decompiler to build the fixed shaders.")
        return

    work = os.path.abspath(a.work)
    orig, fix = os.path.join(work, "orig"), os.path.join(work, "fix")
    out = os.path.join(a.game, "skysteady") if a.install else os.path.abspath(a.out or os.path.join(work, "skysteady"))
    dec = os.path.abspath(a.decompiler)
    for d in (orig, fix, out):
        os.makedirs(d, exist_ok=True)

    print("3/6 disassembling")
    todo = []
    for h in sorted(candidates):
        with open(os.path.join(orig, h + ".bin"), "wb") as o:
            o.write(vs[h])
        if not os.path.exists(os.path.join(orig, h + ".asm")):
            todo.append(h + ".bin")
    for i in range(0, len(todo), 100):                  # keep the command line short
        run([dec, "-d"] + todo[i:i + 100], orig)

    print("4/6 patching")
    stats = {PATCHED: 0, NOT_APPLICABLE: 0}
    skipped, patched = [], []
    for h in sorted(candidates):
        p = os.path.join(orig, h + ".asm")
        if not os.path.exists(p):
            skipped.append((h, "disassembly failed"))
            continue
        status, text, msg = patch_asm(open(p, encoding="latin-1").read(), candidates[h])
        if status == PATCHED:
            with open(os.path.join(fix, h + ".asm"), "w", encoding="latin-1", newline="\n") as o:
                o.write(text)
            patched.append(h)
        elif status == NOT_APPLICABLE:
            stats[NOT_APPLICABLE] += 1
        else:
            skipped.append((h, msg))
    print("    patched %d, no motion-vector output %d, skipped %d" % (len(patched), stats[NOT_APPLICABLE], len(skipped)))
    for h, msg in skipped:
        print("      skipped %s: %s" % (h, msg))

    print("5/6 assembling")
    for h in patched:
        run([dec, "-a", "--copy-reflection", os.path.join(orig, h + ".bin"), h + ".asm"], fix)
    missing = [h for h in patched if not os.path.exists(os.path.join(fix, h + ".shdr"))]
    for h in missing:
        print("      assembler produced no output for %s (left unpatched)" % h)

    validate = None
    if not a.no_validate:
        print("6/6 validating on this GPU and writing output")
        from validate_vs import make_validator
        validate = make_validator()
    else:
        print("6/6 writing output (validation skipped)")
    ok = failed = 0
    for h in patched:
        src = os.path.join(fix, h + ".shdr")
        if not os.path.exists(src):
            continue
        blob = open(src, "rb").read()
        if validate and validate(blob):
            failed += 1
            print("      driver rejected %s (left unpatched)" % h)
            continue
        shutil.copyfile(src, os.path.join(out, h + ".cso"))
        ok += 1
    print("done: %d fixed shaders in %s%s" % (ok, out, "" if not failed else " (%d rejected)" % failed))
    old = [n for n in ("shimfix.addon64", "shimfix") if os.path.exists(os.path.join(a.game, n))]
    if a.install and old:
        print("note: the game folder still has %s from version 1.x of this fix (then called shimfix). Delete %s; "
              "skysteady.addon64 replaces it." % (" and ".join(old), "them" if len(old) > 1 else "it"))


if __name__ == "__main__":
    main()
