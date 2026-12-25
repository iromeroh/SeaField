"""Compile SeaField Papyrus scripts (scripts/Source/*.psc -> build/scripts/*.pex).

Extracts only the required vanilla Starfield .psc headers (plus Starfield_Papyrus_Flags.flg)
from Starfield/Tools/ContentResources.zip into build/papyrus_imports and runs Bethesda's
PapyrusCompiler.exe.

Run: python player_diving/tools/build_scripts.py
"""
import json
import re
import subprocess
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
GAME = Path(json.loads((ROOT / 'config' / 'paths.json').read_text(encoding='utf-8'))['game_root'])
COMPILER = GAME / 'Tools' / 'Papyrus Compiler' / 'PapyrusCompiler.exe'
CONTENT_ZIP = GAME / 'Tools' / 'ContentResources.zip'
SRC_DIR = ROOT / 'scripts' / 'Source'
IMP_DIR = ROOT / 'build' / 'papyrus_imports'
OUT_DIR = ROOT / 'build' / 'scripts'

SCRIPTS = [
    'PD_SeaFieldNative.psc',
    'PD_CrewMusterMatScript.psc',
]

# Base core Papyrus types always needed by the compiler + transitive closure from our scripts.
SEED_TYPES = {
    'scriptobject', 'form', 'objectreference', 'actor', 'actorbase', 'actorvalue',
    'alias', 'referencealias', 'refcollectionalias', 'locationalias', 'quest', 'keyword',
    'faction', 'location', 'cell', 'worldspace', 'miscobject', 'globalvariable',
    'message', 'package', 'scene', 'topic', 'topicinfo', 'spell', 'perk', 'race',
    'weapon', 'armor', 'activator', 'container', 'furniture', 'terminal', 'spaceshipreference',
    'game', 'debug', 'utility', 'math', 'inputenablelayer', 'sq_crewscript',
}

IDENT_RE = re.compile(r'\b([A-Za-z_][A-Za-z0-9_]*)\b')


def extract_needed_headers() -> Path:
    IMP_DIR.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(CONTENT_ZIP) as z:
        zip_map = {}
        flags_entry = None
        for name in z.namelist():
            if not name.startswith('Scripts/Source/'):
                continue
            rel = name[len('Scripts/Source/'):]
            if '/' in rel or not rel:
                continue
            low = rel.lower()
            if low == 'starfield_papyrus_flags.flg':
                flags_entry = (rel, name)
            elif low.endswith('.psc'):
                zip_map[low[:-4]] = (rel, name)

        if not flags_entry:
            sys.exit('Starfield_Papyrus_Flags.flg missing from ContentResources.zip')
        flags_path = IMP_DIR / flags_entry[0]
        if not flags_path.is_file():
            flags_path.write_bytes(z.read(flags_entry[1]))

        queue = list(SEED_TYPES)
        seen = set(queue)
        extracted = 0
        while queue:
            key = queue.pop()
            entry = zip_map.get(key)
            if not entry:
                continue
            rel, zname = entry
            dst = IMP_DIR / rel
            if dst.is_file():
                text = dst.read_text(encoding='utf-8', errors='replace')
            else:
                raw = z.read(zname)
                dst.write_bytes(raw)
                text = raw.decode('utf-8', errors='replace')
                extracted += 1
            for tok in IDENT_RE.findall(text):
                tlow = tok.lower()
                if tlow in zip_map and tlow not in seen:
                    seen.add(tlow)
                    queue.append(tlow)

    print(f'headers ready in {IMP_DIR} ({len(seen)} types resolved, {extracted} newly extracted)', flush=True)
    return flags_path


def main():
    if not COMPILER.is_file():
        sys.exit(f'PapyrusCompiler.exe not found at {COMPILER}')
    if not CONTENT_ZIP.is_file():
        sys.exit(f'ContentResources.zip not found at {CONTENT_ZIP}')

    OUT_DIR.mkdir(parents=True, exist_ok=True)
    flags = extract_needed_headers()

    for script in SCRIPTS:
        src = SRC_DIR / script
        if not src.is_file():
            sys.exit(f'Missing script source: {src}')
        cmd = [
            str(COMPILER),
            str(src),
            f'-f={flags}',
            f'-i={SRC_DIR};{IMP_DIR}',
            f'-o={OUT_DIR}',
        ]
        res = subprocess.run(cmd, cwd=OUT_DIR, capture_output=True, text=True, timeout=60)
        if res.returncode != 0:
            sys.exit(f'Papyrus compile failed for {script} ({res.returncode}):\n{res.stdout}\n{res.stderr}')
        pex = OUT_DIR / (src.stem + '.pex')
        if not pex.is_file():
            sys.exit(f'Expected compiled script missing: {pex}')
        print(f'compiled {pex} ({pex.stat().st_size} bytes)', flush=True)


if __name__ == '__main__':
    main()
