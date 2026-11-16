"""Find code in [lo,hi) that references a float constant: constrefs.py <exe> <float> <lo> <hi>"""
import struct, sys
import numpy as np
from xrefs import PE
pe = PE(sys.argv[1]); val = float(sys.argv[2]); lo = int(sys.argv[3], 16); hi = int(sys.argv[4], 16)
needle = struct.pack('<f', val)
targets = []
for sec in ('.rdata', '.data'):
    va, vs, ra, rs = pe.secs[sec]; blob = pe.m[ra:ra + rs]; i = blob.find(needle)
    while i >= 0:
        if i % 4 == 0: targets.append(pe.base + va + i)
        i = blob.find(needle, i + 1)
arr, tva = pe.text(); n = arr.size - 4
s, e = lo - tva, hi - tva
a = arr[s:e + 4].astype(np.int64)
disp = a[:-4] | (a[1:-3] << 8) | (a[2:-2] << 16) | (a[3:-1] << 24)
disp = np.where(disp >= 1 << 31, disp - (1 << 32), disp)
pos = np.arange(s, e, dtype=np.int64) + tva
tgt = pos + 4 + disp
tset = np.array(targets, dtype=np.int64)
hits = np.nonzero(np.isin(tgt, tset))[0]
print(len(targets), 'constant copies;', len(hits), 'refs in range')
for h in hits: print(hex(int(pos[h])), '->', hex(int(tgt[h])))
