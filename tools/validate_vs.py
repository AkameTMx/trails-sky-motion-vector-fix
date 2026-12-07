"""Check that vertex-shader blobs are accepted by the local D3D11 driver (ID3D11Device::CreateVertexShader).

Usage: python validate_vs.py <file-or-glob> [...]
Exit code 0 if every blob is accepted, 1 otherwise. Windows only.
"""
import ctypes, glob, os, sys
from ctypes import c_void_p, c_uint, c_size_t, POINTER, byref, c_int


def make_validator():
    d3d11 = ctypes.WinDLL("d3d11.dll")
    dev, ctx, fl = c_void_p(), c_void_p(), c_uint()
    # D3D_DRIVER_TYPE_HARDWARE = 1, D3D11_SDK_VERSION = 7
    hr = d3d11.D3D11CreateDevice(None, 1, None, 0, None, 0, 7, byref(dev), byref(fl), byref(ctx))
    if hr != 0:
        raise OSError("D3D11CreateDevice failed: 0x%08x" % (hr & 0xffffffff))
    vt = ctypes.cast(ctypes.cast(dev, POINTER(c_void_p))[0], POINTER(c_void_p))
    create_vs = ctypes.WINFUNCTYPE(c_int, c_void_p, c_void_p, c_size_t, c_void_p, POINTER(c_void_p))(vt[12])
    release_t = ctypes.WINFUNCTYPE(c_uint, c_void_p)

    def validate(blob):
        vs = c_void_p()
        hr = create_vs(dev, blob, len(blob), None, byref(vs))
        if vs:
            release_t(ctypes.cast(ctypes.cast(vs, POINTER(c_void_p))[0], POINTER(c_void_p))[2])(vs)
        return hr & 0xffffffff
    return validate


if __name__ == "__main__":
    validate = make_validator()
    bad = 0
    for pattern in sys.argv[1:]:
        for path in glob.glob(pattern):
            hr = validate(open(path, "rb").read())
            if hr:
                bad += 1
            print("%-50s hr=0x%08x %s" % (os.path.basename(path), hr, "OK" if hr == 0 else "FAILED"))
    sys.exit(1 if bad else 0)
