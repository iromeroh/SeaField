"""Byte-pattern search in .text: bytesearch.py <exe> <hex pattern, '..' = any byte>...
   --ptr 0x<va>...   find 8-byte absolute pointers to va (vtable slots)
   --vt 0x<va>...    name the class whose vtable contains slot va (walks back to the RTTI locator)"""
import re, struct, sys
from xrefs import PE

pe = PE(sys.argv[1]); mode = sys.argv[2]; args = sys.argv[3:]
q = lambda va: struct.unpack_from('<Q', pe.m, pe.va2off(va))[0]

def rtti_name(col):
    o = pe.va2off(col)
    if o is None: return None
    sig, off, cd, td = struct.unpack_from('<IIII', pe.m, o)
    if sig != 1: return None
    to = pe.va2off(pe.base + td + 0x10)
    if to is None: return None
    end = pe.m.find(b'\0', to)
    return pe.m[to:end].decode(errors='replace'), off

if mode == '--ptr':
    for a in args:
        needle = struct.pack('<Q', int(a, 16)); i = pe.m.find(needle)
        while i >= 0:
            print(a, 'ptr at', hex(pe.off2va(i))); i = pe.m.find(needle, i + 1)
elif mode == '--vt':
    for a in args:
        slot = int(a, 16)
        for k in range(0, 400):
            r = rtti_name(q(slot - 8 * (k + 1)))
            if r:
                print(a, f'= {r[0]} (this-offset {r[1]:#x}) vtable {hex(slot - 8 * k)} index {k}'); break
else:
    va, vs, ra, rs = pe.secs['.text']
    blob = bytes(pe.m[ra:ra + rs])
    for h in [mode] + args:
        pat = re.compile(b''.join(b'.' if h[i:i + 2] == '..' else re.escape(bytes.fromhex(h[i:i + 2]))
                                  for i in range(0, len(h), 2)), re.S)
        hits = [pe.base + va + m.start() for m in pat.finditer(blob)]
        print(h, len(hits), [hex(x) for x in hits[:30]])
