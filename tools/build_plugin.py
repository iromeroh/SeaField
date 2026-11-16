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


# --- caustics: LIGH (gobo) <- ADDN (addon index) <- ARTO (NIF with BSValueNode AddOnNode<index>) <- MGEF <- SPEL ---
# The DLL adds PD_CausticsAbility to the player (engine Actor::AddSpell, Address Library ID 101874); the effect's
# hit art attaches causticsaddon.nif, whose addon node makes the engine spawn PD_CausticsLight.
ADDON_INDEX = 9101                                  # = build_assets.ADDON_INDEX
CAUSTIC_TEXTURE = 'Data\\Textures\\PlayerDiving\\Caustics_color.dds'
CAUSTIC_NIF = 'PlayerDiving\\CausticsAddOn.nif'      # under Meshes\
LIGHT_RADIUS, LIGHT_FALLOFF, LIGHT_CONE, LIGHT_BOOST = 20.0, 1.0, 120.0, 20.0   # vanilla: 8, 2, 150, 0
SRC_LIGHT = 0x472D4       # LGT_Interior_Spot_NS_Gobo_Grid_Cool_002_8k (no-shadow gobo spot)
SRC_ADDON = 0x16A7F       # LightNodeHeadLamp
SRC_EFFECT = 0x16A7C      # abVFX_SpaceShipNPCGravJump (ability whose job is showing hit art, DATA+36)
SRC_SPELL = 0x1D5CF7      # ENV_DMG_Water_Ability_Cold (ability SPEL layout)


def vanilla(master, sig, form_id):
    return next(r for r in master.records(sig) if r.form_id & 0xFFFFFF == form_id)


def fields_except(record, drop):
    return [Subrecord(f.signature, f.data) for f in record.fields if f.signature not in drop]


def u32(v):
    return struct.pack('<I', v)


def add_caustics(tx, master):
    light = tx.new_record('LIGH', 'PD_CausticsLight')
    addon = tx.new_record('ADDN', 'PD_CausticsAddOn')
    art = tx.new_record('ARTO', 'PD_CausticsArt')
    effect = tx.new_record('MGEF', 'PD_CausticsEffect')
    spell = tx.new_record('SPEL', 'PD_CausticsAbility')

    for f in fields_except(vanilla(master, 'LIGH', SRC_LIGHT), {'EDID'}):
        if f.signature == 'NAM0':
            f = Subrecord('NAM0', CAUSTIC_TEXTURE.encode() + b'\0')
        elif f.signature == 'DAT2':
            # DAT2 (decoded from vanilla spots): +4 radius m, +8 colour 0x00BBGGRR, +16 falloff exponent,
            # +20 cone degrees, +24 near; +44 is 40 only on ShipLandingLight_BrightSpot (intensity? experiment).
            d = bytearray(f.data)
            struct.pack_into('<f', d, 4, LIGHT_RADIUS)
            struct.pack_into('<I', d, 8, 0x00FFFFFF)
            struct.pack_into('<f', d, 16, LIGHT_FALLOFF)
            struct.pack_into('<f', d, 20, LIGHT_CONE)
            struct.pack_into('<f', d, 44, LIGHT_BOOST)
            f = Subrecord('DAT2', bytes(d))
        light.node.fields.append(f)

    for f in fields_except(vanilla(master, 'ADDN', SRC_ADDON), {'EDID'}):
        if f.signature == 'DATA':
            f = Subrecord('DATA', u32(ADDON_INDEX))
        elif f.signature == 'LNAM':
            f = Subrecord('LNAM', u32(light.node.form_id))
        addon.node.fields.append(f)

    art.node.fields += [Subrecord('OBND', bytes(24)), Subrecord('ODTY', bytes(4)),
                        Subrecord('MODL', CAUSTIC_NIF.encode() + b'\0'), Subrecord('FLLD', u32(1)),
                        Subrecord('DNAM', bytes.fromhex('0100000000000000'))]

    for f in fields_except(vanilla(master, 'MGEF', SRC_EFFECT), {'EDID', 'VMAD', 'FULL', 'CTDA'}):
        if f.signature == 'DATA':
            data = bytearray(f.data)
            data[36:40] = u32(art.node.form_id)
            f = Subrecord('DATA', bytes(data))
        effect.node.fields.append(f)

    src_spell = vanilla(master, 'SPEL', SRC_SPELL)
    spit = src_spell.get('SPIT').data
    spell.node.fields += [Subrecord('OBND', bytes(24)), Subrecord('ODTY', bytes(4)),
                          Subrecord('ETYP', src_spell.get('ETYP').data), Subrecord('DESC', bytes(4)),
                          Subrecord('SPIT', spit), Subrecord('EFID', u32(effect.node.form_id)),
                          Subrecord('EFIT', bytes(12)), Subrecord('EFIF', bytes(4)), Subrecord('MUID', bytes(4))]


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
            add_caustics(tx, lo.plugins[0])
            add_helmet_air(tx, lo.plugins[0])
            tx.commit(str(OUT), load_order=LoadOrder(lo.plugins + [plugin]))
    print(f'wrote {OUT} ({OUT.stat().st_size} bytes)')
    for p, t, v, _ in check:
        print('  ', p, '=', v)


if __name__ == '__main__':
    main()
