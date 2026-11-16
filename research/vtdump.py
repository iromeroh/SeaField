"""List a vtable's functions with .pdata extents and disassemble them: vtdump.py <exe> <vtable va> <count> <outdir>"""
import struct, sys, os, subprocess
from xrefs import PE
pe = PE(sys.argv[1]); vt = int(sys.argv[2], 16); n = int(sys.argv[3]); out = sys.argv[4]
os.makedirs(out, exist_ok=True)
va, vs, ra, rs = pe.secs['.pdata']
runs = [struct.unpack_from('<III', pe.m, ra + i) for i in range(0, vs, 12)]
def extent(f):
    r = f - pe.base
    for b, e, u in runs:
        if b <= r < e: return pe.base + b, pe.base + e
    return f, f + 0x40
for i in range(n):
    f = struct.unpack_from('<Q', pe.m, pe.va2off(vt + 8 * i))[0]
    if pe.va2off(f) is None or not (pe.base + pe.secs['.text'][0] <= f < pe.base + pe.secs['.text'][0] + pe.secs['.text'][1]):
        break
    b, e = extent(f)
    print(f'{i:2d} {hex(f)} size {e - b:#x}')
    with open(os.path.join(out, f'vf{i:02d}_{f:x}.txt'), 'w') as fh:
        subprocess.run([sys.executable, os.path.join(os.path.dirname(os.path.abspath(__file__)), 'disasm_range.py'), sys.argv[1], hex(f), hex(e)], stdout=fh)
