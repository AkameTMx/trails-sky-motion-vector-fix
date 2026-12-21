"""Camera-relative motion-vector patch for Trails in the Sky 1st/2nd Chapter vertex shaders.

Works on DXBC assembly in the format produced by 3DMigoto's cmd_Decompiler (`-d`).

The game computes, per vertex,
    cur  clip = viewProj     * (world     * skinned_cur )      dp4 ... cb_scene[viewProj_g]
    prev clip = prevViewProj * (prevWorld * skinned_prev)      dp4 ... cb_scene[prevViewProj_g]
in absolute world space. With the world origin hundreds of units away, both results carry
fp32 rounding noise that does not cancel in (prev - cur), so the motion vectors are noisy.

The patch rewrites both into a camera-relative form (C = camera position, viewInv_g translation):
    rel  = W3 * s + (T - C)              W3 = instance rotation/scale, T = instance translation
    clip = M3 * rel + K                  M3 = xyz columns of the view-projection rows
    Kcur  = Mcur * (C, 1)
    Kprev = Kcur + (Mprev - Mcur) * (C, 1)
Kprev is derived from Kcur, so the rounding error of K is shared and cancels in the velocity.
Mathematically Kcur is the projection matrix's 4th column (the view maps the camera to the origin), but the
game's viewProj carries a rounded view translation (about -R*C, ~1000 at typical map positions), which makes
Kcur wobble by up to ~5e-4 clip units as the camera turns: the whole image shakes slightly when the camera
moves slowly. When cb_scene also has proj_g, Kcur is taken from proj_g's 4th column instead (exact, small
numbers), unless the two differ by more than 0.01 (then the pass doesn't fill proj_g consistently and the
computed value is kept).

Register and offset numbers differ between games; they are passed in as a Layout, normally built from
the shader's own reflection data (see layout_from_reflection).

Recognised world-position shapes (per output component):
    standard  : world.c = dp4(S, Row_k)               Row_k loaded from the instance buffer
    composite : world.c = dp4(S, R), R = mad(Q.wwww, l(0,0,0,1), P), Q = instance row k
    wind      : world.xyz = mad(A, B, V.xyz) where V.xyz is standard/composite (any swizzle)
Anything else is skipped and the shader is left untouched.
"""
import re
from collections import namedtuple

# cb       : constant-buffer slot of cb_scene (cbN)
# viewproj : first register of viewProj_g;  prev_viewproj: first register of prevViewProj_g
# campos   : first register of viewInv_g (camera position = its rows' .w)
# inst_slot: texture slot of instances_g (tN); world / prev_world: byte offsets of the 3 matrix rows
# proj     : first register of proj_g, or None
Layout = namedtuple("Layout", "cb viewproj prev_viewproj campos inst_slot world prev_world proj", defaults=(None,))

SKY2 = Layout(cb=0, viewproj=16, prev_viewproj=75, campos=4, inst_slot=15, world=0, prev_world=48, proj=8)

LD = re.compile(r"^ld_structured_indexable\(structured_buffer, stride=\d+\)\([^)]*\) (r\d+)\.xyzw?, "
                r"(r\d+)\.(\w), l\((\d+)\), t(\d+)\.(?:[xyzw]{3}w|xyz)$")
WDP = re.compile(r"^dp4 (r\d+)\.([xyzw]), (r\d+)\.([xyzw]{3}w), (r\d+)\.xyzw$")
COMP = re.compile(r"^mad (r\d+)\.xyzw, (r\d+)\.wwww, l\(0\.0+, 0\.0+, 0\.0+, 1\.0+\), (r\d+)\.xyzw$")
WIND = re.compile(r"^mad (r\d+)\.xyz, (\S+), (\S+), (r\d+)\.([xyzw]{3})[xyzw]$")

NOT_APPLICABLE, PATCHED, SKIPPED = "n/a", "patched", "skipped"


class Skip(Exception):
    pass


def layout_from_reflection(refl):
    """Build a Layout from dxbc_reflect.Reflection, or None if the shader lacks the needed data."""
    cb = next((n for n, v in refl.cbuffers.items()
               if {"viewProj_g", "prevViewProj_g", "viewInv_g"} <= set(v)), None)
    inst = next((n for n, m in refl.structs.items() if {"world", "prevWorld"} <= set(m)), None)
    if cb is None or inst is None or cb not in refl.bindings or inst not in refl.bindings:
        return None
    v, m = refl.cbuffers[cb], refl.structs[inst]
    if any(v[k][0] % 16 for k in ("viewProj_g", "prevViewProj_g", "viewInv_g")):
        return None
    proj = v["proj_g"][0] // 16 if "proj_g" in v and v["proj_g"][0] % 16 == 0 else None
    return Layout(cb=refl.bindings[cb][1], viewproj=v["viewProj_g"][0] // 16,
                  prev_viewproj=v["prevViewProj_g"][0] // 16, campos=v["viewInv_g"][0] // 16,
                  inst_slot=refl.bindings[inst][1], world=m["world"], prev_world=m["prevWorld"], proj=proj)


def _dest(line):
    m = re.match(r"^\s*[a-z_0-9]+(?:\([^)]*\))* (r\d+|o\d+)\.?([xyzw]*)", line)
    return (m.group(1), m.group(2) or "xyzw") if m else (None, "")


def patch_asm(text, lay=SKY2):
    """Return (status, new_text_or_None, message)."""
    L = [l.rstrip("\r") for l in text.split("\n")]
    S_ = lambda i: L[i].strip()
    CB = "cb%d" % lay.cb
    CLIP = re.compile(r"^dp4 (\w+)\.([xyzw]), (r\d+)\.xyzw, %s\[(\d+)\]\.xyzw$" % CB)

    def last_write(reg, comp, before):
        for j in range(before - 1, -1, -1):
            d, mask = _dest(S_(j))
            if d == reg and comp in mask:
                return j
        return None

    def row_of(reg, before, base_off):
        """Index (0..2) of the instance-matrix row loaded into reg, or None."""
        j = last_write(reg, "w", before)
        m = LD.match(S_(j)) if j is not None else None
        if not m or m.group(1) != reg or int(m.group(5)) != lay.inst_slot:
            return None
        off = int(m.group(4)) - base_off
        return off // 16 if off in (0, 16, 32) else None

    def is_w1(reg, before):
        j = last_write(reg, "w", before)
        return j is not None and re.match(r"^mov %s\.w, l\(1\.0+\)$" % reg, S_(j))

    clip = {"cur": [], "prev": []}
    for i in range(len(L)):
        m = CLIP.match(S_(i))
        if m:
            r = int(m.group(4))
            if lay.viewproj <= r < lay.viewproj + 4:
                clip["cur"].append((i, m.group(1), m.group(2), m.group(3), r - lay.viewproj))
            if lay.prev_viewproj <= r < lay.prev_viewproj + 4:
                clip["prev"].append((i, m.group(1), m.group(2), m.group(3), r - lay.prev_viewproj))
    if len(clip["prev"]) != 4:
        return NOT_APPLICABLE, None, "no previous-position output"

    jt = next(i for i, l in enumerate(L) if l.strip().startswith("dcl_temps"))
    N = int(L[jt].split()[1])
    REL = {"cur": "r%d" % N, "prev": "r%d" % (N + 1)}
    X = "r%d" % (N + 2)
    K = {"cur": "r%d" % (N + 3), "prev": "r%d" % (N + 4)}
    DA, DB, DF = "r%d" % (N + 5), "r%d" % (N + 6), "r%d" % (N + 7)
    TR = {"cur": "r%d" % (N + 8), "prev": "r%d" % (N + 9)}
    inserts = {}

    def ins(j, lines):
        inserts.setdefault(j, []).extend(lines)

    def rel_component(which, W, c, before, base_off, t=None):
        """Emit code computing REL[which].t from world register W.c (last written before `before`).
        Returns None when handled, or the line index of an unrecognised write (caller handles it)."""
        t = t or c
        j = last_write(W, c, before)
        if j is None:
            raise Skip("%s %s.%s no write" % (which, W, c))
        m = WDP.match(S_(j))
        if not m or m.group(1) != W or m.group(2) != c:
            return j
        Sreg, SW, R = m.group(3), m.group(4), m.group(5)
        if len(set(SW[:3])) != 3:
            raise Skip("%s pos swizzle %s" % (which, SW))
        if not is_w1(Sreg, j):
            raise Skip("%s pos .w not 1" % which)
        k = row_of(R, j, base_off)
        if k is not None:                                       # standard
            if "xyz"[k] != t:
                raise Skip("row/component mismatch")
            ins(j, ["add %s.x, %s.w, -%s[%d].w" % (X, R, CB, lay.campos + k),
                    "dp3 %s.y, %s.%s, %s.xyzx" % (X, Sreg, SW[:3] + SW[0], R),
                    "add %s.%s, %s.y, %s.x" % (REL[which], t, X, X)])
            return None
        jr = last_write(R, "w", j)
        mc = COMP.match(S_(jr)) if jr is not None else None
        if mc and mc.group(1) == R:                             # composite
            Q, Pp = mc.group(2), mc.group(3)
            k = row_of(Q, jr, base_off)
            if k is None or "xyz"[k] != t:
                raise Skip("%s composite row not instance" % which)
            ins(jr, ["add %s.x, %s.w, -%s[%d].w" % (X, Q, CB, lay.campos + k),
                     "add %s.%s, %s.w, %s.x" % (TR[which], t, Pp, X)])
            ins(j, ["dp3 %s.y, %s.%s, %s.xyzx" % (X, Sreg, SW[:3] + SW[0], R),
                    "add %s.%s, %s.y, %s.%s" % (REL[which], t, X, TR[which], t)])
            return None
        raise Skip("%s %s.%s row source unknown: %s" % (which, W, c, S_(jr) if jr is not None else None))

    try:
        if len(clip["cur"]) != 4:
            raise Skip("cur clip group size")
        for which, base_off in (("cur", lay.world), ("prev", lay.prev_world)):
            grp = clip[which]
            srcs = set(g[3] for g in grp)
            if len(srcs) != 1:
                raise Skip("%s several clip sources" % which)
            W = srcs.pop()
            first = min(g[0] for g in grp)
            if not is_w1(W, first):
                raise Skip("%s world.w not 1" % which)
            pend = [rel_component(which, W, c, first, base_off) for c in "xyz"]
            if any(p is not None for p in pend):                # wind offset applied with one mad
                js = set(p for p in pend if p is not None)
                if len(js) != 1 or not all(p is not None for p in pend):
                    raise Skip("%s mixed world writes" % which)
                jm = js.pop()
                mw = WIND.match(S_(jm))
                if not mw or mw.group(1) != W:
                    raise Skip("%s world.x not dp4/mad: %s" % (which, S_(jm)))
                A, B, V, VS = mw.group(2), mw.group(3), mw.group(4), mw.group(5)
                for i_, c in enumerate("xyz"):
                    if rel_component(which, V, VS[i_], jm, base_off, c) is not None:
                        raise Skip("%s wind base not simple" % which)
                ins(jm, ["mad %s.xyz, %s, %s, %s.xyzx" % (REL[which], A, B, REL[which])])
    except Skip as e:
        return SKIPPED, None, str(e)

    L[jt] = "dcl_temps %d" % (N + 10)
    jfirst = next(i for i, l in enumerate(L)
                  if l.strip() and not l.strip().startswith(("dcl_", "//", "vs_")) and i > jt)
    kc = ["mov %s.x, %s[%d].w" % (DF, CB, lay.campos), "mov %s.y, %s[%d].w" % (DF, CB, lay.campos + 1),
          "mov %s.z, %s[%d].w" % (DF, CB, lay.campos + 2), "mov %s.w, l(1.000000)" % DF]
    for i, comp in enumerate("xyzw"):
        kc += ["dp4 %s.%s, %s[%d].xyzw, %s.xyzw" % (K["cur"], comp, CB, lay.viewproj + i, DF),
               "add %s.xyzw, %s[%d].xyzw, -%s[%d].xyzw" % (DA, CB, lay.prev_viewproj + i, CB, lay.viewproj + i),
               "dp4 %s.x, %s.xyzw, %s.xyzw" % (DB, DA, DF),
               "add %s.%s, %s.%s, %s.x" % (K["prev"], comp, K["cur"], comp, DB)]
    if lay.proj is not None:
        # Kcur := proj_g column 3 if it agrees with the computed Kcur to 0.01; Kprev keeps its offset from Kcur
        kc += ["mov %s.%s, %s[%d].w" % (DA, c, CB, lay.proj + i) for i, c in enumerate("xyzw")]
        kc += ["add %s.xyzw, %s.xyzw, -%s.xyzw" % (DF, K["cur"], DA),
               "max %s.xyzw, %s.xyzw, -%s.xyzw" % (DF, DF, DF),
               "max %s.xy, %s.xyxx, %s.zwzz" % (DF, DF, DF),
               "max %s.x, %s.x, %s.y" % (DF, DF, DF),
               "lt %s.x, %s.x, l(0.010000)" % (DF, DF),
               "add %s.xyzw, %s.xyzw, -%s.xyzw" % (DB, K["prev"], K["cur"]),
               "movc %s.xyzw, %s.xxxx, %s.xyzw, %s.xyzw" % (K["cur"], DF, DA, K["cur"]),
               "add %s.xyzw, %s.xyzw, %s.xyzw" % (K["prev"], K["cur"], DB)]
    ins(jfirst, kc)
    repl = {}
    for which in ("cur", "prev"):
        base = lay.viewproj if which == "cur" else lay.prev_viewproj
        for (i, O, c, Wr, row) in clip[which]:
            repl[i] = ["dp3 %s.z, %s.xyzx, %s[%d].xyzx" % (X, REL[which], CB, base + row),
                       "add %s.%s, %s.z, %s.%s" % (O, c, X, K[which], "xyzw"[row])]
    out = []
    for i, l in enumerate(L):
        out.extend(inserts.get(i, []))
        out.extend(repl[i] if i in repl else [l])
    return PATCHED, "\n".join(out), ""


if __name__ == "__main__":
    import sys
    if len(sys.argv) not in (3, 4):
        sys.exit("usage: patch_vs.py <in.asm> <out.asm> [original.bin]\n"
                 "  original.bin: the shader's DXBC, to read its register layout (default: Sky 2nd layout)\n"
                 "  exit 0 patched, 3 not applicable, 4 skipped")
    lay = SKY2
    if len(sys.argv) == 4:
        from dxbc_reflect import Reflection
        lay = layout_from_reflection(Reflection(open(sys.argv[3], "rb").read()))
        if lay is None:
            sys.stderr.write("n/a: no camera/motion-vector data in reflection\n")
            sys.exit(3)
    status, out, msg = patch_asm(open(sys.argv[1], encoding="latin-1").read(), lay)
    if status == PATCHED:
        open(sys.argv[2], "w", encoding="latin-1", newline="\n").write(out)
        sys.exit(0)
    sys.stderr.write("%s: %s\n" % (status, msg))
    sys.exit(3 if status == NOT_APPLICABLE else 4)
