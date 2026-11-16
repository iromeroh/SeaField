"""Build PlayerDiving.esm (light master) with PyField:

    PD_UnderwaterImod (IMAD)  the underwater optics modifier. Its REFL blob is vanilla Pitch_Black_Imod's schema
                              with our own DIFF: Cinematic Tint and Fade colours, Op Replace. The DLL rewrites the
                              colour values in memory every frame; the sentinel values below let it find their
                              offsets in the loaded form (logged as "[fx] imod layout").

Run: <python with PyField> player_diving/tools/build_plugin.py   ->  player_diving/build/PlayerDiving.esm
"""
import json
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'research'))
sys.path.insert(0, str(ROOT.parent / 'PyField' / 'src'))

from pyfield import Plugin                         # noqa: E402
from pyfield.core.loadorder import LoadOrder       # noqa: E402
from pyfield.core.subrecords import Subrecord      # noqa: E402
from refl import Refl                              # noqa: E402

GAME = Path(json.loads((ROOT / 'config' / 'paths.json').read_text(encoding='utf-8'))['game_root'])
DATA = GAME / 'Data'
OUT = ROOT / 'build' / 'PlayerDiving.esm'
PITCH_BLACK = 0x194259

# Sentinels: must match kTintSentinel / kFadeSentinel in src/underwater_fx.cpp.
TINT_SENTINEL = {'x': 0.1234567, 'y': 0.2345678, 'z': 0.3456789, 'w': 0.0}
FADE_SENTINEL = {'x': 0.4567891, 'y': 0.5678912, 'z': 0.6789123, 'w': 0.0}
FOG_SENTINEL = 0.7654321    # kFogSentinel in src/underwater_fx.cpp
RAYS_SENTINEL = 0.8765432   # kRaysSentinel

DIFF = {
    'Settings': {
        'Cinematic': {
            'TintColorValue': {'Op': 'Replace', 'Value': TINT_SENTINEL},
            'FadeColorValue': {'Op': 'Replace', 'Value': FADE_SENTINEL},
        },
        # distance fog and sun volumetrics (god rays): the DLL finds these by their sentinels and drives them
        'Fog': {'FogScaleValue': {'Op': 'Replace', 'Value': FOG_SENTINEL}},
        'VolumetricLighting': {'VolumetricLightingDirectionalLightScale': {'Op': 'Replace', 'Value': RAYS_SENTINEL}},
    },
    'PlayerHUDEffect': False,
}


def vanilla(master, sig, form_id):
    return next(r for r in master.records(sig) if r.form_id & 0xFFFFFF == form_id)

def fields_except(record, drop):
    return [Subrecord(f.signature, f.data) for f in record.fields if f.signature not in drop]

def u32(v):
    return struct.pack('<I', v)


# --- retired local IDs 0x801-0x805: the sun-aimed caustic light (LIGH, ADDN, ARTO, MGEF, SPEL), removed 2026-11-16
# (docs/CAUSTICS_LIGHT.md, git tag caustics-light). Reserved, never reused: saves may still reference them, and
# PD_HelmetAir must stay 0x806.
RETIRED_IDS = 5


# --- air: a spacesuit helmet lets you breathe underwater ---
# The engine skips the drowning countdown for actors whose WaterBreathing actor value is non-zero (0x1418DB780 reads
# ActorValues+0x2B8). PD_HelmetAir (local 0x806) = vanilla AbPerkAquaboy's effect AbWaterbreathing (0x0E36FA,
# magnitude 1) with the condition WornHasKeyword(ArmorTypeSpacesuitHelmet 0x23C7C1) == 1 on the subject (function 682,
# encoding as vanilla INFO conditions). The DLL adds it to the player once.
SRC_WATERBREATHING_SPELL = 0xE36FB   # AbPerkAquaboy
HELMET_KEYWORD = 0x23C7C1            # ArmorTypeSpacesuitHelmet
WORN_HAS_KEYWORD = 682


def add_helmet_air(tx, master):
    spell = tx.new_record('SPEL', 'PD_HelmetAir')
    src = vanilla(master, 'SPEL', SRC_WATERBREATHING_SPELL)
    ctda = struct.pack('<B3xfHxxIIIII', 0x00, 1.0, WORN_HAS_KEYWORD, HELMET_KEYWORD, 0, 0, 0, 0xFFFFFFFF)
    for f in fields_except(src, {'EDID', 'FULL'}):
        spell.node.fields.append(f)
        if f.signature == 'EFIT':
            spell.node.fields.append(Subrecord('CTDA', ctda))
    assert len(ctda) == 32


def main():
    OUT.parent.mkdir(parents=True, exist_ok=True)
    with LoadOrder.open(str(DATA), ['Starfield.esm']) as lo:
        src = next(r for r in lo.plugins[0].records('IMAD') if r.form_id & 0xFFFFFF == PITCH_BLACK)
        blob = Refl(src.get('REFL').data).with_diff('TESImageSpaceModifier', DIFF)
        check = Refl(blob).decode_diff()
        assert any(p.endswith('TintColorValue.Value.x') and abs(v - 0.1234567) < 1e-6 for p, _, v, _ in check)

        plugin = Plugin.create(OUT.name, 'starfield', ['Starfield.esm'], flags=0x1 | 0x100, author='comespm',
                               description='Player Diving: underwater optics')
        plugin.set_master_kinds({'Starfield.esm': 'full'})
        with plugin.transaction() as tx:
            imad = tx.new_record('IMAD', 'PD_UnderwaterImod')
            imad.node.fields.append(Subrecord('REFL', blob))
            for _ in range(RETIRED_IDS):   # keep 0x801-0x805 unused
                tx.allocator.allocate()
            add_helmet_air(tx, lo.plugins[0])
            tx.commit(str(OUT), load_order=LoadOrder(lo.plugins + [plugin]))
    print(f'wrote {OUT} ({OUT.stat().st_size} bytes)')
    for p, t, v, _ in check:
        print('  ', p, '=', v)


if __name__ == '__main__':
    main()
