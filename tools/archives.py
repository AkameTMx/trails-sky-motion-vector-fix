"""Find compiled shaders (DXBC) in a game folder.

Supported: Trails in the Sky 1st/2nd Chapter, which keep their shaders uncompressed in `pac\\steam\\shader.pac`
("FPAC" archive). The archive is scanned for DXBC headers, so its directory format doesn't need to be parsed.

Not supported yet: P3A archives ("PH3ARCV", Daybreak-engine titles such as Trails beyond the Horizon). Their
entries are zstd-compressed, and those games' shaders use a different code shape (see docs/TECHNICAL.md).
"""
import mmap, os, struct

P3A_MAGIC = b"PH3ARCV\0"
SKIP_DIRS = {"skysteady", "shimfix", "build"}


def scan_dxbc(buf):
    """Yield every well-formed DXBC container in a bytes-like object."""
    pos, n = 0, len(buf)
    while True:
        pos = buf.find(b"DXBC", pos)
        if pos < 0:
            return
        ok = False
        if pos + 32 <= n:
            total, nchunks = struct.unpack_from("<II", buf, pos + 24)
            ok = 32 < total < (4 << 20) and 0 < nchunks < 32 and pos + total <= n
        if not ok:
            pos += 4
            continue
        yield bytes(buf[pos:pos + total])
        pos += total


def is_p3a(path):
    with open(path, "rb") as f:
        return f.read(8) == P3A_MAGIC


def iter_dxbc(path):
    """Yield all DXBC blobs stored uncompressed in one file."""
    with open(path, "rb") as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as m:
        yield from scan_dxbc(m)


def find_shader_files(game):
    """Files in the game folder whose name contains 'shader' (e.g. pac\\steam\\shader.pac)."""
    out = []
    for root, dirs, files in os.walk(game):
        dirs[:] = [d for d in dirs if d.lower() not in SKIP_DIRS and not d.startswith("_")]
        for fn in files:
            low = fn.lower()
            if "shader" in low and os.path.splitext(low)[1] in (".pac", ".p3a"):
                out.append(os.path.join(root, fn))
    return sorted(out)
