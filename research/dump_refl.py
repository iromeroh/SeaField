"""Dump the REFL (reflection) blob of vanilla records: dump_refl.py <Data dir> <outdir> <formid hex>..."""
import re, sys
from pathlib import Path
from pyfield.core.loadorder import LoadOrder
data, out = sys.argv[1], Path(sys.argv[2]); out.mkdir(parents=True, exist_ok=True)
with LoadOrder.open(data, ['Starfield.esm']) as lo:
    p = lo.plugins[0]
    want = {int(x, 16) for x in sys.argv[3:]}
    for r in p.records('IMAD'):
        if r.form_id & 0xFFFFFF in want:
            b = r.get('REFL').data
            (out / f'{r.editor_id}.refl').write_bytes(b)
            strs = [m.group().decode() for m in re.finditer(rb'[\x20-\x7e]{4,}', b)]
            print(r.editor_id, len(b), strs[:400])
