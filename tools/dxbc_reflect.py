"""Minimal DXBC reflection (RDEF chunk) reader: resource bindings, constant buffers, variables, struct members.

Only what the patcher needs: names, bind points, byte offsets. Shader model 4.x/5.0 layouts.
"""
import struct

D3D_SIT_CBUFFER, D3D_SIT_STRUCTURED = 0, 5
D3D_CT_CBUFFER, D3D_CT_RESOURCE_BIND_INFO = 0, 3


def chunks(blob):
    n = struct.unpack_from("<I", blob, 28)[0]
    for i in range(n):
        off = struct.unpack_from("<I", blob, 32 + 4 * i)[0]
        tag, size = blob[off:off + 4], struct.unpack_from("<I", blob, off + 4)[0]
        yield tag, blob[off + 8:off + 8 + size]


def shader_stage(blob):
    for tag, data in chunks(blob):
        if tag in (b"SHDR", b"SHEX"):
            return {0: "ps", 1: "vs", 2: "gs", 3: "hs", 4: "ds", 5: "cs"}.get(struct.unpack_from("<I", data, 0)[0] >> 16)
    return None


def _cstr(d, off):
    end = d.index(b"\0", off)
    return d[off:end].decode("latin-1")


class Reflection:
    """bindings: {name: (type, bind_point)}; cbuffers: {name: {var: (byte_offset, size)}};
    structs: {resource_name: {member: byte_offset}} for structured buffers."""

    def __init__(self, blob):
        self.bindings, self.cbuffers, self.structs = {}, {}, {}
        rdef = next((d for t, d in chunks(blob) if t == b"RDEF"), None)
        if rdef is None:
            return
        cb_count, cb_off, bind_count, bind_off, minor, major = struct.unpack_from("<IIIIBB", rdef, 0)
        sm5 = major >= 5
        bind_size = 40 if (major, minor) >= (5, 1) else 32
        for i in range(bind_count):
            name_off, typ, _rt, _dim, _ns, point = struct.unpack_from("<IIIIII", rdef, bind_off + i * bind_size)
            self.bindings[_cstr(rdef, name_off)] = (typ, point)
        var_size = 40 if sm5 else 24
        for i in range(cb_count):
            name_off, var_count, var_off, _size, _flags, ctype = struct.unpack_from("<IIIIII", rdef, cb_off + i * 24)
            cname = _cstr(rdef, name_off)
            vars_ = {}
            for v in range(var_count):
                vn, start, vsize, _vf, type_off = struct.unpack_from("<IIIII", rdef, var_off + v * var_size)
                vars_[_cstr(rdef, vn)] = (start, vsize)
                if ctype == D3D_CT_RESOURCE_BIND_INFO:         # structured buffer element type
                    self.structs[cname] = self._members(rdef, type_off, sm5)
            if ctype == D3D_CT_CBUFFER:
                self.cbuffers[cname] = vars_

    @staticmethod
    def _members(rdef, type_off, sm5):
        _cls, _typ, _rows, _cols, _elems, member_count, member_off = struct.unpack_from("<HHHHHHI", rdef, type_off)
        out = {}
        for m in range(member_count):
            mn, _mt, moff = struct.unpack_from("<III", rdef, member_off + m * 12)
            out[_cstr(rdef, mn)] = moff
        return out
