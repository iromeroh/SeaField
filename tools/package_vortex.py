"""Build a Vortex / manual-install ZIP of PlayerDiving from the build that is deployed (tested) in the game.

Layout (Data/ at the ZIP root, as Vortex expects):
  Data/PlayerDiving.esm
  Data/SFSE/Plugins/PlayerDiving.dll
  Data/SFSE/Plugins/PlayerDiving.ini           the game's INI as tested (--example-ini: the repo example instead)
  Data/SFSE/Plugins/PlayerDiving.ini.example
  README_PlayerDiving.txt

--layout creations writes the same files with the game's Data folder as the ZIP root (no Data/ prefix), named
..._Creations_PC.zip, as ScreenSFSE's release ZIP (an SFSE mod cannot be a real Creation; this is the manual layout).
--layout both writes both ZIPs.

Every file must equal the game's copy (the tested build); --allow-untested skips that check.
Writes <out>/PlayerDiving_<version>_<date>[_Vortex|_Creations_PC].zip plus .zip.sha256 and .validation.json.

Usage: python tools/package_vortex.py --version 0.1 [--layout vortex|creations|both] [--out DIR] [--example-ini]
       [--allow-untested]
"""
import argparse
import datetime
import hashlib
import json
import subprocess
import zipfile
from pathlib import Path

import mod  # tools/mod.py: BUILT (source, game destination), DATA, INI, EXAMPLE, ROOT

DEFAULT_OUT = mod.ROOT.parent / 'Distribution'
SHA = lambda b: hashlib.sha256(b).hexdigest()

README = """PlayerDiving {version} ({date}, commit {commit})

Dive underwater on ocean planets (Starfield 1.16.244, SFSE plugin).
Requires: SFSE, Address Library for SFSE Plugins.

- C dives, Space rises; swimming forward while looking down/up also dives/rises.
- No air underwater unless your helmet is on (vanilla drowning otherwise).
- Underwater light drawn into the scene: distance fade per water type, the surface seen from below (sky window,
  waves that follow the weather's wind, sun glint), light shafts, day and night; third-person camera underwater.
- Enable PlayerDiving.esm in the load order (Vortex does this for you).
- Settings: Data\\SFSE\\Plugins\\PlayerDiving.ini (all keys documented in PlayerDiving.ini.example).
- Log: Documents\\My Games\\Starfield\\SFSE\\Logs\\PlayerDiving.log

Work-in-progress snapshot.
"""


def collect(check_deployed, example_ini):
    files = {}
    for src, dst in mod.BUILT:
        data = src.read_bytes()
        if check_deployed:
            assert dst.exists() and dst.read_bytes() == data, f'{dst} differs from the build (not the tested one)'
        files['Data/' + dst.relative_to(mod.DATA).as_posix()] = data
    ini = mod.EXAMPLE if example_ini or not mod.INI.exists() else mod.INI
    files['Data/SFSE/Plugins/PlayerDiving.ini'] = ini.read_bytes()
    return files, ini


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--version', required=True)
    ap.add_argument('--out', type=Path, default=DEFAULT_OUT)
    ap.add_argument('--example-ini', action='store_true', help='ship the repo example as PlayerDiving.ini')
    ap.add_argument('--allow-untested', action='store_true')
    ap.add_argument('--layout', choices=('vortex', 'creations', 'both'), default='vortex')
    a = ap.parse_args()

    files, ini = collect(not a.allow_untested, a.example_ini)
    assert b'\xef\xbb\xbf' not in files['Data/SFSE/Plugins/PlayerDiving.ini'], 'BOM in PlayerDiving.ini'
    commit = subprocess.run(['git', '-C', str(mod.ROOT), 'rev-parse', '--short', 'HEAD'],
                            capture_output=True, text=True).stdout.strip() or 'unknown'
    now = datetime.datetime.now()
    files['README_PlayerDiving.txt'] = README.format(
        version=a.version, date=now.strftime('%Y-%m-%d'), commit=commit).replace('\n', '\r\n').encode()

    stamp = now.strftime("%Y-%m-%d_%H%M%S")
    a.out.mkdir(parents=True, exist_ok=True)
    layouts = ('vortex', 'creations') if a.layout == 'both' else (a.layout,)
    for layout in layouts:
        if layout == 'creations':
            staged = {(p[len('Data/'):] if p.startswith('Data/') else p): b for p, b in files.items()}
            suffix = '_Creations_PC'
        else:
            staged = files
            suffix = '_Vortex' if a.layout == 'both' else ''
        write(a, f'PlayerDiving_{a.version}_{stamp}{suffix}', staged, commit, ini, layout)


def write(a, name, files, commit, ini, layout):
    archive = a.out / (name + '.zip')
    with zipfile.ZipFile(archive, 'w', zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        for path in sorted(files):
            z.writestr(path, files[path])
    data = archive.read_bytes()
    with zipfile.ZipFile(archive) as z:
        assert z.testzip() is None and sorted(z.namelist()) == sorted(files)
    (a.out / (name + '.zip.sha256')).write_text(f'{SHA(data)}  {archive.name}\n')
    report = {
        'archive': archive.name, 'version': a.version, 'commit': commit, 'sha256': SHA(data), 'bytes': len(data),
        'layout': layout, 'files': len(files), 'tested_build_matches_game': not a.allow_untested,
        'ini_from': str(ini), 'file_hashes': {p: SHA(files[p]) for p in sorted(files)},
    }
    (a.out / (name + '.validation.json')).write_text(json.dumps(report, indent=2) + '\n')
    print(archive)
    for path in sorted(files):
        print(f'  {len(files[path]):>9}  {path}')


if __name__ == '__main__':
    main()
