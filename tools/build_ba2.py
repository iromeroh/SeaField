"""Build build/SeaField - Main.ba2 (GNRL, uncompressed) from Aquatic Rebreather NIF/.mesh files and Papyrus .pex scripts.

Uses Bethesda's Archive2.exe (-format=General -compression=None) so .mesh, .nif, and .pex files load reliably in
Starfield (Starfield requires uncompressed GNRL entries for .mesh geometry buffers), then verifies every entry
byte-for-byte via both Archive2 -extract and PyField's independent BA2 reader.

Run: python player_diving/tools/build_ba2.py
"""
import hashlib
import json
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT.parent / 'PyField' / 'src'))
from pyfield.assets.ba2 import Archive  # noqa: E402

GAME = Path(json.loads((ROOT / 'config' / 'paths.json').read_text(encoding='utf-8'))['game_root'])
ARCHIVE2 = GAME / 'Tools' / 'Archive2' / 'Archive2.exe'
BREATHER_DATA = ROOT / 'build' / 'breather' / 'Data'
SCRIPTS_DATA = ROOT / 'build' / 'scripts'
OUT_BA2 = ROOT / 'build' / 'SeaField - Main.ba2'

EXPECTED_REL = sorted(
    [f'meshes/playerdiving/pd_breather_{v}.nif' for v in ('m', 'f', 'go')]
    + [f'geometries/playerdiving/breather_{v}_{p}.mesh'
       for v in ('m', 'f', 'go')
       for p in ('frame', 'tanks', 'seal', 'visor', 'glow')]
    + [
        'scripts/pd_seafieldnative.pex',
        'scripts/pd_crewmustermatscript.pex',
    ]
)


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def main():
    if not ARCHIVE2.is_file():
        sys.exit(f'Archive2.exe not found at {ARCHIVE2}')
    sources = {
        p.relative_to(BREATHER_DATA).as_posix().lower(): p.read_bytes()
        for p in BREATHER_DATA.rglob('*')
        if p.is_file()
    }
    if SCRIPTS_DATA.is_dir():
        for p in SCRIPTS_DATA.glob('*.pex'):
            sources[f'scripts/{p.name.lower()}'] = p.read_bytes()
    if sorted(sources) != EXPECTED_REL:
        sys.exit(f'Unexpected BA2 asset set: got {sorted(sources)}, expected {EXPECTED_REL}')

    with tempfile.TemporaryDirectory(prefix='pd_ba2_') as tmp:
        tmp_dir = Path(tmp)
        stage = tmp_dir / 'input'
        extracted = tmp_dir / 'extracted'
        for rel, raw in sorted(sources.items()):
            dst = stage / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_bytes(raw)

        tmp_ba2 = tmp_dir / OUT_BA2.name
        cmd_create = [
            str(ARCHIVE2), str(stage),
            f'-create={tmp_ba2}',
            f'-root={stage}',
            '-format=General',
            '-compression=None',
        ]
        res = subprocess.run(cmd_create, capture_output=True, text=True, timeout=60)
        if res.returncode != 0 or not tmp_ba2.is_file():
            sys.exit(f'Archive2 create failed ({res.returncode}):\n{res.stdout}\n{res.stderr}')

        cmd_extract = [str(ARCHIVE2), str(tmp_ba2), f'-extract={extracted}']
        res2 = subprocess.run(cmd_extract, capture_output=True, text=True, timeout=60)
        if res2.returncode != 0:
            sys.exit(f'Archive2 extract verify failed ({res2.returncode}):\n{res2.stdout}\n{res2.stderr}')

        got = {
            p.relative_to(extracted).as_posix().lower(): p.read_bytes()
            for p in extracted.rglob('*')
            if p.is_file()
        }
        assert sorted(got) == EXPECTED_REL, f'Archive2 extract member mismatch: {sorted(got)}'
        for k, raw in sources.items():
            assert got[k] == raw, f'Archive2 extract byte mismatch on {k}'

        # Independent PyField BA2 verification
        arc = Archive(tmp_ba2)
        assert arc.kind == 'GNRL' or arc.kind == b'GNRL', f'Unexpected BA2 kind: {arc.kind}'
        assert sorted(arc.members) == EXPECTED_REL, f'PyField BA2 member mismatch: {sorted(arc.members)}'
        for k, raw in sources.items():
            assert arc.read(k) == raw, f'PyField BA2 read mismatch on {k}'

        OUT_BA2.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(tmp_ba2, OUT_BA2)

    print(f'wrote {OUT_BA2} ({OUT_BA2.stat().st_size} bytes, {len(sources)} files, sha256={sha256(OUT_BA2.read_bytes())})')
    for k in EXPECTED_REL:
        print(f'  {len(sources[k]):>8}  {k}')


if __name__ == '__main__':
    main()
