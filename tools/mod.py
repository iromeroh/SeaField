"""Install / retire SeaField in the game folder. Run with the game closed.

    python player_diving/tools/mod.py install [--check]   copy DLL + ESM + BA2 + INI example, enable the ESM
    python player_diving/tools/mod.py retire  [--check]   back up INI + log, remove everything, disable the ESM
    python player_diving/tools/mod.py status              what is in the game now

Shortcuts: player_diving/install.cmd, player_diving/retire.cmd.

- The game's SeaField.ini may carry the player's edits: install never overwrites it. When the game has none,
  install restores the INI from the newest retire backup (else the example).
- retire writes backups/retired_<date>_<time>/ (INI, log), deletes exactly the files in GAME_FILES and removes only
  the `*SeaField.esm` line from Plugins.txt.
- Both refuse to run while Starfield.exe is running.
"""
import argparse
import filecmp
import json
import shutil
import subprocess
import sys
from datetime import datetime
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
GAME = Path(json.loads((ROOT / 'config' / 'paths.json').read_text(encoding='utf-8'))['game_root'])
DATA = GAME / 'Data'
PLUGINS = DATA / 'SFSE' / 'Plugins'
PLUGINS_TXT = Path.home() / 'AppData' / 'Local' / 'Starfield' / 'Plugins.txt'
LOG = Path.home() / 'OneDrive' / 'Documentos' / 'My Games' / 'Starfield' / 'SFSE' / 'Logs' / 'SeaField.log'
BACKUPS = ROOT / 'backups'
ESM = 'SeaField.esm'
OLD_ESM = 'PlayerDiving.esm'
MAIN_BA2 = 'SeaField - Main.ba2'
INI = PLUGINS / 'SeaField.ini'
EXAMPLE = ROOT / 'config' / 'SeaField.ini.example'

# Everything this mod puts in the game folder (retire removes exactly these).
BUILT = [  # (source, destination)
    (ROOT / 'build-vs' / 'Release' / 'SeaField.dll', PLUGINS / 'SeaField.dll'),
    (ROOT / 'build' / ESM, DATA / ESM),
    (ROOT / 'build' / MAIN_BA2, DATA / MAIN_BA2),
    (EXAMPLE, PLUGINS / 'SeaField.ini.example'),
]
# Files earlier builds put in the game folder (old PlayerDiving name, caustic light, loose breather meshes):
# install and retire delete them cleanly (backing up any old PlayerDiving.ini first).
OLD_INI = PLUGINS / 'PlayerDiving.ini'
OBSOLETE = (
    [
        DATA / 'PlayerDiving.esm',
        DATA / 'PlayerDiving - Main.ba2',
        DATA / 'PlayerDiving - Textures.ba2',
        PLUGINS / 'PlayerDiving.dll',
        PLUGINS / 'PlayerDiving.ini',
        PLUGINS / 'PlayerDiving.ini.example',
        DATA / 'Meshes' / 'PlayerDiving' / 'CausticsAddOn.nif',
    ]
    + [DATA / 'Meshes' / 'PlayerDiving' / f'PD_Breather_{v}.nif' for v in ('M', 'F', 'GO')]
    + [DATA / 'Geometries' / 'PlayerDiving' / f'Breather_{v}_{p}.mesh'
       for v in ('M', 'F', 'GO')
       for p in ('Frame', 'Tanks', 'Seal', 'Visor', 'Glow')]
)
OWN_DIRS = [DATA / 'Meshes' / 'PlayerDiving', DATA / 'Geometries' / 'PlayerDiving']   # removed when empty
GAME_FILES = [dst for _, dst in BUILT] + [INI]


def game_running():
    out = subprocess.run(['tasklist', '/FI', 'IMAGENAME eq Starfield.exe', '/NH'], capture_output=True, text=True)
    return 'starfield.exe' in out.stdout.lower()


def plugins_lines():
    raw = PLUGINS_TXT.read_bytes()
    newline = b'\r\n' if b'\r\n' in raw else b'\n'
    return raw.split(newline), newline


def is_esm_line(line: bytes, name: str):
    return line.strip().lstrip(b'*').strip().lower() == name.lower().encode()


def is_our_line(line: bytes):
    return is_esm_line(line, ESM)


def esm_enabled(name: str = ESM):
    if not PLUGINS_TXT.exists():
        return None
    lines, _ = plugins_lines()
    return any(is_esm_line(l, name) for l in lines)


def newest_backup_ini():
    candidates = sorted(BACKUPS.glob('retired_*/SeaField.ini'), key=lambda p: p.stat().st_mtime)
    return candidates[-1] if candidates else None


def remove_obsolete(check):
    """Delete files only earlier builds installed (old PlayerDiving files, caustic light, loose meshes)."""
    if OLD_INI.exists():
        keep = BACKUPS / 'migrated_from_PlayerDiving'
        print(f'{"would back up" if check else "back up "} {OLD_INI.name} -> backups/{keep.name}/')
        if not check:
            keep.mkdir(parents=True, exist_ok=True)
            shutil.copy2(OLD_INI, keep / OLD_INI.name)
    for f in OBSOLETE:
        if f.exists():
            print(f'{"would remove" if check else "remove  "} {f.relative_to(GAME)} (no longer used)')
            if not check:
                f.unlink()
    for d in OWN_DIRS:
        if d.is_dir() and not any(d.iterdir()):
            print(f'{"would remove" if check else "remove  "} {d.relative_to(GAME)} (empty folder)')
            if not check:
                d.rmdir()


def install(check):
    for src, _ in BUILT:
        if not src.exists():
            sys.exit(f'missing build output: {src}  (build_windows.cmd, tools/build_plugin.py)')
    if not PLUGINS.is_dir():
        sys.exit(f'SFSE plugin folder not found: {PLUGINS}')
    verb = 'would copy' if check else 'copy    '
    for src, dst in BUILT:
        if dst.exists() and filecmp.cmp(src, dst, shallow=False):
            print(f'same     {dst.name}')
        else:
            print(f'{verb} {dst.name}')
            if not check:
                dst.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(src, dst)
    remove_obsolete(check)
    if INI.exists():
        print(f'kept     {INI.name} (existing, may carry your edits)')
    else:
        src = newest_backup_ini() or EXAMPLE
        print(f'{verb} {INI.name} from {src.relative_to(ROOT)}')
        if not check:
            shutil.copy2(src, INI)
    if not PLUGINS_TXT.exists():
        print(f'note     {PLUGINS_TXT} not found: enable {ESM} in your mod manager')
    else:
        if esm_enabled(OLD_ESM):
            print(f'{"would remove" if check else "remove  "} *{OLD_ESM} line from Plugins.txt')
            if not check:
                lines, newline = plugins_lines()
                PLUGINS_TXT.write_bytes(newline.join(l for l in lines if not is_esm_line(l, OLD_ESM)))
        if esm_enabled(ESM):
            print(f'same     Plugins.txt lists {ESM}')
        else:
            print(f'{"would add" if check else "add     "} *{ESM} to Plugins.txt')
            if not check:
                lines, newline = plugins_lines()
                while lines and not lines[-1].strip():
                    lines.pop()
                PLUGINS_TXT.write_bytes(newline.join(lines + [b'*' + ESM.encode(), b'']))


def retire(check):
    present = [f for f in GAME_FILES if f.exists()]
    stamp = datetime.now().strftime('%Y-%m-%d_%H%M%S')
    keep = BACKUPS / f'retired_{stamp}'
    for src in (INI, LOG):
        if src.exists():
            print(f'{"would back up" if check else "back up "} {src.name} -> backups/{keep.name}/')
            if not check:
                keep.mkdir(parents=True, exist_ok=True)
                shutil.copy2(src, keep / src.name)
    for f in present:
        print(f'{"would remove" if check else "remove  "} {f.relative_to(GAME)}')
        if not check:
            f.unlink()
    if not present:
        print('nothing  no SeaField files in the game folder')
    remove_obsolete(check)
    if esm_enabled():
        print(f'{"would remove" if check else "remove  "} *{ESM} line from Plugins.txt')
        if not check:
            lines, newline = plugins_lines()
            PLUGINS_TXT.write_bytes(newline.join(l for l in lines if not is_our_line(l)))


def status():
    for f in GAME_FILES:
        print(f'{"present" if f.exists() else "absent "}  {f.relative_to(GAME)}')
    enabled = esm_enabled()
    print(f'{"enabled" if enabled else "absent " if enabled is False else "unknown"}  {ESM} in Plugins.txt')
    newest = newest_backup_ini()
    print(f'backup   {newest.relative_to(ROOT) if newest else "none"}')


def main():
    ap = argparse.ArgumentParser(description='Install / retire SeaField in the game folder.')
    ap.add_argument('command', choices=['install', 'retire', 'status'])
    ap.add_argument('--check', action='store_true', help='show what would change, write nothing')
    a = ap.parse_args()
    if a.command == 'status':
        return status()
    if game_running() and not a.check:
        sys.exit('Starfield is running: close the game first.')
    install(a.check) if a.command == 'install' else retire(a.check)


if __name__ == '__main__':
    main()
