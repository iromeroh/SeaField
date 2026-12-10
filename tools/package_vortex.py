"""Build Vortex / manual-install (Creations PC layout) ZIP packages of PlayerDiving from the deployed build.

Layout (Data/ at the ZIP root, as Vortex expects):
  Data/PlayerDiving.esm
  Data/PlayerDiving - Main.ba2
  Data/SFSE/Plugins/PlayerDiving.dll
  Data/SFSE/Plugins/PlayerDiving.ini           the game's INI as tested (--example-ini: the repo example instead)
  Data/SFSE/Plugins/PlayerDiving.ini.example
  README_player_diving.txt
  LICENSE.txt

--layout creations writes the same files with the game's Data folder as the ZIP root (no Data/ prefix), named
..._Creations_PC.zip. --layout both writes both ZIPs.

Every file in mod.BUILT must equal the game's copy (the tested build); --allow-untested skips that check.
Writes <out>/PlayerDiving_<version>_<date>[_Vortex|_Creations_PC].zip plus .zip.sha256 and .validation.json.

Usage: python tools/package_vortex.py --version 1.0 [--layout vortex|creations|both] [--out DIR] [--example-ini]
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
README_PATH = mod.ROOT / 'README_player_diving.txt'
LICENSE_PATH = mod.ROOT / 'LICENSE.txt'
SHA = lambda b: hashlib.sha256(b).hexdigest()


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
    assert README_PATH.exists(), f'Missing {README_PATH}'
    assert LICENSE_PATH.exists(), f'Missing {LICENSE_PATH}'
    readme_text = README_PATH.read_text(encoding='utf-8').replace('\r\n', '\n').replace('\n', '\r\n')
    license_text = LICENSE_PATH.read_text(encoding='utf-8').replace('\r\n', '\n').replace('\n', '\r\n')
    files['README_player_diving.txt'] = readme_text.encode('utf-8')
    files['LICENSE.txt'] = license_text.encode('utf-8')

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
