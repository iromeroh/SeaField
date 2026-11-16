"""Starfield REFL (reflection) blobs, as used by IMAD records: parse the schema and decode/encode the DIFF.

    python refl.py schema <file.refl>         class tree with field offsets
    python refl.py diff <file.refl>           the values the record changes, as paths

Layout (decoded 2026-11-15 from Starfield.esm IMADs):
  BETH  u32 version(4), u32 chunk count
  STRT  null-terminated strings; names/types refer to them by byte offset
  TYPE  u32 class count
  CLAS  u32 name, u32 0, u16 flags, u16 field count, then per field: u32 name, u32 type, u16 offset, u16 size
        type = STRT offset of a class, or a built-in 0xFFFFFFxx
  DIFF  u32 root class name, then a struct diff: repeated (u16 field index, value), closed by 0xFFFF;
        a struct-typed value is itself a struct diff.
"""
import struct
import sys

BUILTIN = {0xFFFFFF01: 'null', 0xFFFFFF02: 'String', 0xFFFFFF03: 'List', 0xFFFFFF04: 'Map', 0xFFFFFF05: 'Ref',
           0xFFFFFF08: 'int8', 0xFFFFFF09: 'uint8', 0xFFFFFF0A: 'int16', 0xFFFFFF0B: 'uint16', 0xFFFFFF0C: 'int32',
           0xFFFFFF0D: 'uint32', 0xFFFFFF0E: 'int64', 0xFFFFFF0F: 'uint64', 0xFFFFFF10: 'bool', 0xFFFFFF11: 'float',
           0xFFFFFF12: 'double'}
SCALAR = {'int8': '<b', 'uint8': '<B', 'int16': '<h', 'uint16': '<H', 'int32': '<i', 'uint32': '<I',
          'int64': '<q', 'uint64': '<Q', 'bool': '<?', 'float': '<f', 'double': '<d'}


class Refl:
    def __init__(self, data: bytes):
        self.data = data
        self.chunks = []
        o = 0
        while o < len(data):
            tag = data[o:o + 4].decode('latin1')
            n = struct.unpack_from('<I', data, o + 4)[0]
            self.chunks.append((tag, o + 8, n))
            o += 8 + n
        strt = next(c for c in self.chunks if c[0] == 'STRT')
        self.strt = data[strt[1]:strt[1] + strt[2]]
        self.classes = {}
        for tag, start, n in self.chunks:
            if tag != 'CLAS':
                continue
            name, _, flags, count = struct.unpack_from('<IIHH', data, start)
            fields = []
            for i in range(count):
                fname, ftype, foff, fsize = struct.unpack_from('<IIHH', data, start + 12 + 12 * i)
                fields.append((self.s(fname), self.type_name(ftype), foff, fsize))
            self.classes[self.s(name)] = {'flags': flags, 'fields': fields}

    def s(self, off):
        return self.strt[off:self.strt.index(b'\0', off)].decode()

    def type_name(self, t):
        return BUILTIN.get(t, None) or self.s(t)

    # --- DIFF ---
    def diff_chunks(self):
        return [(start, n) for tag, start, n in self.chunks if tag == 'DIFF']

    def decode_diff(self):
        out = []
        for start, n in self.diff_chunks():
            root = self.s(struct.unpack_from('<I', self.data, start)[0])
            pos = self._struct(root, start + 4, root, out)
            assert pos <= start + n, (pos, start + n)
        return out

    def _value(self, tname, pos, path, out):
        if tname in SCALAR:
            fmt = SCALAR[tname]
            v = struct.unpack_from(fmt, self.data, pos)[0]
            out.append((path, tname, v, pos))
            return pos + struct.calcsize(fmt)
        if tname == 'String':
            n = struct.unpack_from('<H', self.data, pos)[0]
            out.append((path, tname, self.data[pos + 2:pos + 2 + n].rstrip(b'\0').decode(errors='replace'), pos))
            return pos + 2 + n
        if tname == 'Ref':   # u32 id type tag (0xFFFFFF0D), u32 form ID (seen in WTHS RDIF)
            tag, form = struct.unpack_from('<II', self.data, pos)
            out.append((path, tname, f'{form:08X}', pos))
            return pos + 8
        if tname in self.classes:
            return self._struct(tname, pos, path, out)
        raise NotImplementedError(f'{path}: type {tname} at {pos}')

    def _struct(self, cname, pos, path, out):
        fields = self.classes[cname]['fields']
        while True:
            idx = struct.unpack_from('<H', self.data, pos)[0]
            pos += 2
            if idx == 0xFFFF:
                return pos
            fname, ftype, _, _ = fields[idx]
            pos = self._value(ftype, pos, f'{path}.{fname}', out)


    # --- encoding ---
    def encode_struct(self, cname, tree: dict) -> bytes:
        """tree: {field name: value | dict}, in any order; written in schema order."""
        fields = self.classes[cname]['fields']
        index = {f[0]: i for i, f in enumerate(fields)}
        out = bytearray()
        for name in sorted(tree, key=lambda n: index[n]):
            i = index[name]
            ftype = fields[i][1]
            out += struct.pack('<H', i)
            out += self.encode_value(ftype, tree[name])
        out += b'\xff\xff'
        return bytes(out)

    def encode_value(self, tname, value) -> bytes:
        if tname in SCALAR:
            return struct.pack(SCALAR[tname], value)
        if tname == 'String':
            raw = value.encode() + b'\0'
            return struct.pack('<H', len(raw)) + raw
        if tname in self.classes:
            return self.encode_struct(tname, value)
        raise NotImplementedError(tname)

    def with_diff(self, root: str, tree: dict) -> bytes:
        """A copy of this blob whose only DIFF chunk holds `tree` (schema and strings kept)."""
        root_off = self.strt.index(root.encode() + b'\0')
        body = struct.pack('<I', root_off) + self.encode_struct(root, tree)
        out = bytearray()
        for tag, start, n in self.chunks:
            if tag == 'DIFF':
                out += b'DIFF' + struct.pack('<I', len(body)) + body
            else:
                out += self.data[start - 8:start + n]
        return bytes(out)


def main():
    cmd, path = sys.argv[1], sys.argv[2]
    r = Refl(open(path, 'rb').read())
    if cmd == 'schema':
        for cname, c in r.classes.items():
            print(f'{cname}  (flags {c["flags"]:#x})')
            for i, (fname, ftype, foff, fsize) in enumerate(c['fields']):
                print(f'   [{i:2d}] +{foff:#06x} {fsize:#5x}  {fname}: {ftype}')
    else:
        for p, t, v, pos in r.decode_diff():
            print(f'{p} = {v!r}  ({t} @ {pos})')


if __name__ == '__main__':
    main()
