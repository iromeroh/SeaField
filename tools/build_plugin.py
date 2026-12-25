"""Build SeaField.esm (light master) with PyField:

    0x800  PD_UnderwaterImod (IMAD)     underwater optics modifier (REFL from Pitch_Black_Imod + sentinel DIFF)
    0x801..0x805  (retired/reserved)    removed sun-aimed caustic light (docs/CAUSTICS_LIGHT.md); never reused
    0x806  PD_HelmetAir (SPEL)          AbWaterbreathing (helmet OR breather) + fallback +40 Airborne resist for older breathers
    0x807  PD_BreatherKeyword (KYWD)    identifies aquatic rebreather headgear
    0x808  PD_Breather_AA (ARMA)        biped armor addon (slot 0x20000 Face/Mask, M & F NIFs)
    0x809  PD_Breather (ARMO)           "Aquatic Rebreather" wearable headgear (+40 Airborne resist via OBTS OMOD)
    0x80A  PD_co_Breather (COBJ)        Industrial Workbench recipe (3 Polymer, 2 Zero Wire, 2 Argon)
    0x80B  PD_BreatherEnvModKW (KYWD)   marker keyword stamped by PD_Breather_ENV (prevents fallback stacking)
    0x80C  PD_Breather_ENV (OMOD)       +40 ENV_Resist_Airborne (0 Thermal/Corrosive/Radiation) attached via OBTS
    0x80D  PD_CND_BreatherAtmo (CNDF)   wearing PD_Breather in a non-vacuum, non-corrosive atmosphere
    0x80E  PD_Outpost_BuildLimit_MusterMat (GLOB)  native 1-per-outpost build limit for Crew Muster Mat
    0x80F  PD_CrewMusterMat (ACTI)      buildable indoor floor mat that recalls swimming outpost crew
    0x810  PD_co_CrewMusterMat (COBJ)   Outpost Builder Miscellaneous recipe (2 Fiber, 1 Polymer, limit 1)
    Overrides                           adds PD_Breather to 9 major vendor lists; extends ENV_CND_CanBreathe_Completely
                                        (001BBAB4) and ENV_CND_BaseO2_Reduce (0023C7B6) for pressurized non-O2 breathing

Run: python player_diving/tools/build_plugin.py [--out PATH]  ->  player_diving/build/SeaField.esm
"""
import argparse
import json
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
sys.path.insert(0, str(ROOT.parent / 'PyField' / 'src'))

from pyfield import Plugin                         # noqa: E402
from pyfield.core.loadorder import LoadOrder       # noqa: E402
from pyfield.core.subrecords import Subrecord      # noqa: E402
from refl import Refl                              # noqa: E402

GAME = Path(json.loads((ROOT / 'config' / 'paths.json').read_text(encoding='utf-8'))['game_root'])
DATA = GAME / 'Data'
DEFAULT_OUT = ROOT / 'build' / 'SeaField.esm'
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
        'Fog': {'FogScaleValue': {'Op': 'Replace', 'Value': FOG_SENTINEL}},
        'VolumetricLighting': {'VolumetricLightingDirectionalLightScale': {'Op': 'Replace', 'Value': RAYS_SENTINEL}},
    },
    'PlayerHUDEffect': False,
}

# --- retired local IDs 0x801-0x805: removed caustic light. Reserved, never reused: PD_HelmetAir must stay 0x806.
RETIRED_IDS = 5

# --- Vanilla Starfield.esm form IDs ---
SRC_WATERBREATHING_SPELL = 0x000E36FB   # AbPerkAquaboy
MGEF_AIRBORNE_RESIST = 0x001CC00A       # EnvironmentalConditioning_AirboneResist (silent Constant ValueMod on ENV_Resist_Airborne)
HELMET_KEYWORD = 0x0023C7C1             # ArmorTypeSpacesuitHelmet
WORN_HAS_KEYWORD = 682
IS_CONDITION_FORM_TRUE = 837
IS_ON_PLANET_WITH_KEYWORD = 858

SRC_MASK_ARMA = 0x0024EF3E              # AA_Clothes_Fishworker_Mask_01
SRC_MASK_ARMO = 0x0024EF42              # Clothes_Fishworker_Mask_01
SRC_KEYWORD = 0x000E048B                # ArmorTypeApparelHead
SRC_COBJ = 0x002457BD                   # co_mfg_Tier01_ZeroWire (Industrial Workbench)
SRC_ENV_OMOD = 0x001C5AFA               # mod_Clothes_ENV_Hasmat_01 (clothes environmental resistance OMOD)

CNDF_CAN_BREATHE_COMPLETELY = 0x001BBAB4   # ENV_CND_CanBreathe_Completely (OR chain)
CNDF_BASE_O2_REDUCE = 0x0023C7B6           # ENV_CND_BaseO2_Reduce (Low-O2 penalty AND chain)

KW_PLANET_ATMO_NONE = 0x00295EAA        # PlanetAtmosphereType00None (Vacuum)
KW_PLANET_ATMO_CORROSIVE = 0x00279293   # PlanetAtmosphereToxicity00Corrosive

AV_ENV_RESIST_RADIATION = 0x00248D2F    # ENV_Resist_Radiation
AV_ENV_RESIST_CORROSIVE = 0x00248D30    # ENV_Resist_Corrosive
AV_ENV_RESIST_AIRBORNE = 0x00248D31     # ENV_Resist_Airborne
AV_ENV_RESIST_THERMAL = 0x00248D32      # ENV_Resist_Thermal

BREATHER_AIRBORNE_RESIST = 40.0

KW_INV_APPAREL = 0x001F0A14             # InventoryCategoryApparel
KW_APPAREL_HEAD = 0x000E048B            # ArmorTypeApparelHead
KW_WORKBENCH_IND = 0x000AA209           # WorkbenchIndustrialKeyword
KW_RECIPE_MFG = 0x002E2F2D              # RecipeManufactured

# Craft ingredients (IRES records used in Starfield COBJ FVPA)
IRES_POLYMER = 0x00077826               # ResOrgExoticPolymer
IRES_ZERO_WIRE = 0x0024576E             # ResMfg_Tier01_ZeroWire
IRES_ARGON = 0x000057EA                 # ResInorgCommonArgon_G
IRES_FIBER = 0x00077821                 # ResOrgCommonFiber

# Crew Muster Mat donor records & keywords
SRC_MUSTER_ACTI = 0x0002F8F5            # OutpostShipbuilderActivator (clean outpost ACTI layout)
SRC_MUSTER_MAT_STAT = 0x0025B053        # FloorMatMedium01 (1.31x1.31m flat sci-fi outpost floor mat)
SRC_RUG_COBJ = 0x0008066C               # co_Outpost_Decor_Rugs_Decor2_01 (PUSH/PDSH placement audio)
KW_WORKSHOP_CENTER_BOUNDS = 0x0031987B  # WorkshopItemCenterPlacementOnBounds
KW_OUTPOST_CAT_MISC_INT = 0x000E6A3E    # OutpostCategoryMiscInterior
KW_OUTPOST_CAT_MISC = 0x0006D72D        # OutpostCategoryMiscellaneous
QUST_SQ_CREW = 0x002A567D               # SQ_Crew

MUSTER_MAT_NAME = 'Crew Muster Mat'
MUSTER_MAT_PROMPT = 'Muster Crew'
MUSTER_MAT_MESH = r'SetDressing\FloorMats\FloorMatMedium01.nif'
MUSTER_MAT_DESC = (
    'Marks an indoor muster zone for underwater outpost crew. Automatically recalls swimming crew indoors '
    'on arrival, or activate to muster swimming crew on demand. Limit 1 per outpost.'
)

BREATHER_NAME = 'Aquatic Rebreather'
BREATHER_DESC = (
    'Compact closed-circuit rebreather mask. Enables underwater diving and breathing in non-corrosive '
    'pressurized atmospheres (CO2, N2, H2, M, Low O2) with +40 Airborne resistance. Does not protect '
    'against vacuum, corrosive atmospheres, extreme temperatures, or radiation.'
)
BREATHER_MESH_M = r'PlayerDiving\PD_Breather_M.nif'
BREATHER_MESH_F = r'PlayerDiving\PD_Breather_F.nif'
BREATHER_MESH_GO = r'PlayerDiving\PD_Breather_GO.nif'
BREATHER_VALUE = 450
BREATHER_WEIGHT = 0.4

# Major store vendor container leveled lists (all Use-All flags=0x04)
VENDOR_LISTS = [
    0x0008E0A5,  # LLC_Vendor_City_NA_OutlandContainer (Outland, New Atlantis)
    0x0008BFAF,  # LLC_Vendor_City_NA_JemisonMercantileContainer (Jemison Mercantile, New Atlantis)
    0x0008E215,  # LLC_Vendor_City_NA_UCDistributionContainer (UC Distribution, New Atlantis)
    0x0008E207,  # LLC_Vendor_Any_TradeAuthority (Trade Authority galaxy-wide)
    0x001C5BA9,  # LLC_Vendor_City_Neon_DietrichSieghartContainer (Sieghart's Outfitters, Neon)
    0x001C5BAB,  # LLC_Vendor_City_Neon_NewillsContainer (Newill's Goods, Neon)
    0x001C5BAC,  # LLC_Vendor_City_AC_EmersonShepherdContainer (Shepherd's General Store, Akila)
    0x001C84E4,  # LLC_Vendor_PD_GeneralGoodsContainer01 (Paradiso General Goods)
    0x001C8E62,  # LL_Vendor_Radiant_General (General stores / civilian outposts)
]


def vanilla(master, sig, form_id):
    return next(r for r in master.records(sig) if r.form_id & 0xFFFFFF == form_id)


def fields_except(record, drop):
    return [Subrecord(f.signature, f.data) for f in record.fields if f.signature not in drop]


def zstr(s: str) -> bytes:
    return s.encode('utf-8') + b'\x00'


def ctda_eq(fn_id: int, param1: int, value: float = 1.0, or_next: bool = False) -> bytes:
    flags = 0x01 if or_next else 0x00
    data = struct.pack('<B3xfHxxIIIII', flags, float(value), fn_id, param1, 0, 0, 0, 0xFFFFFFFF)
    assert len(data) == 32
    return data


def ctda_worn_kw(kw_form_id: int, value: float = 1.0, or_next: bool = False) -> bytes:
    return ctda_eq(WORN_HAS_KEYWORD, kw_form_id, value=value, or_next=or_next)


def build_env_omod_data(src_data: bytes, marker_kw_id: int, airborne: float) -> bytes:
    # Clone the 56-byte TESObjectARMOR_InstanceData header from mod_Clothes_ENV_Hasmat_01 (attachPoint=0)
    # and write 5 properties: AKEY (marker keyword) + 4 AACT environmental resistances.
    assert len(src_data) == 56 + 4 * 24, f'Unexpected OMOD DATA length: {len(src_data)}'
    header = bytearray(src_data[:56])
    struct.pack_into('<I', header, 4, 5)   # property count = 5
    props = [
        # value_type=4 (FormID), op=2 (ADD), prop="AKEY", form_id, 0, 0
        struct.pack('<II4sIII', 4, 2, b'AKEY', marker_kw_id, 0, 0),
        # value_type=6 (FormID+Float), op=2 (ADD), prop="AACT", av_id, float_val, 0
        struct.pack('<II4sIfI', 6, 2, b'AACT', AV_ENV_RESIST_AIRBORNE, float(airborne), 0),
        struct.pack('<II4sIfI', 6, 2, b'AACT', AV_ENV_RESIST_CORROSIVE, 0.0, 0),
        struct.pack('<II4sIfI', 6, 2, b'AACT', AV_ENV_RESIST_RADIATION, 0.0, 0),
        struct.pack('<II4sIfI', 6, 2, b'AACT', AV_ENV_RESIST_THERMAL, 0.0, 0),
    ]
    out = bytes(header) + b''.join(props)
    assert len(out) == 56 + 5 * 24
    return out


def add_helmet_air_and_breather(tx, master):
    # 0x806: PD_HelmetAir (MUST remain local ID 0x806 for PlayerDiving.dll!)
    spell = tx.new_record('SPEL', 'PD_HelmetAir')
    assert (spell.form_id & 0xFFF) == 0x806, f'PD_HelmetAir shifted to {spell.form_id:08X}!'

    # 0x807: PD_BreatherKeyword
    kw = tx.new_record('KYWD', 'PD_BreatherKeyword')
    kw_src = vanilla(master, 'KYWD', SRC_KEYWORD)
    for f in fields_except(kw_src, {'EDID'}):
        kw.node.fields.append(f)

    # Populate PD_HelmetAir with OR condition: spacesuit helmet OR Aquatic Rebreather
    src_spel = vanilla(master, 'SPEL', SRC_WATERBREATHING_SPELL)
    for f in fields_except(src_spel, {'EDID', 'FULL'}):
        spell.node.fields.append(f)
        if f.signature == 'EFIT':
            spell.node.fields.append(Subrecord('CTDA', ctda_worn_kw(HELMET_KEYWORD, or_next=True)))
            spell.node.fields.append(Subrecord('CTDA', ctda_worn_kw(kw.form_id, or_next=False)))

    # 0x808: PD_Breather_AA (ARMA) — Face/Mask slot 0x20000, custom M & F NIFs, no vanilla morph refs
    arma = tx.new_record('ARMA', 'PD_Breather_AA')
    arma_src = vanilla(master, 'ARMA', SRC_MASK_ARMA)
    # Drop donor morph refs (NAM4/NAM6) & morph flags (XFLG/MO2F/MO3F) so engine doesn't load Fishworker .morph
    for f in fields_except(arma_src, {'EDID', 'NAM4', 'NAM6', 'XFLG', 'MO2F', 'MO3F'}):
        if f.signature == 'MOD2':
            arma.node.fields.append(Subrecord('MOD2', zstr(BREATHER_MESH_M)))
        elif f.signature == 'MOD3':
            arma.node.fields.append(Subrecord('MOD3', zstr(BREATHER_MESH_F)))
        else:
            arma.node.fields.append(f)

    # 0x809: PD_Breather (ARMO) — "Aquatic Rebreather", slot 0x20000, craftable & buyable
    armo = tx.new_record('ARMO', 'PD_Breather')
    armo_src = vanilla(master, 'ARMO', SRC_MASK_ARMO)
    kw_list = [KW_INV_APPAREL, KW_APPAREL_HEAD, kw.form_id]
    # OBND for PD_Breather_GO (half extents ~0.095 x 0.13 x 0.08 m centered around z=0.07)
    obnd = struct.pack('<6f', -0.095, -0.125, 0.0, 0.095, 0.125, 0.160)
    data_bytes = struct.pack('<IfI', BREATHER_VALUE, BREATHER_WEIGHT, 0)
    for f in fields_except(armo_src, {'EDID', 'FULL', 'DESC', 'MOD2', 'MOD4', 'KSIZ', 'KWDA', 'MODL', 'DATA', 'OBND'}):
        armo.node.fields.append(f)
        if f.signature == 'PTT2':
            armo.node.fields.append(Subrecord('FULL', zstr(BREATHER_NAME)))
            armo.node.fields.append(Subrecord('MOD2', zstr(BREATHER_MESH_GO)))
        elif f.signature == 'RNAM':
            armo.node.fields.append(Subrecord('KSIZ', struct.pack('<I', len(kw_list))))
            armo.node.fields.append(Subrecord('KWDA', struct.pack(f'<{len(kw_list)}I', *kw_list)))
            armo.node.fields.append(Subrecord('DESC', zstr(BREATHER_DESC)))
        elif f.signature == 'INDX':
            armo.node.fields.append(Subrecord('MODL', struct.pack('<I', arma.form_id)))
            armo.node.fields.append(Subrecord('DATA', data_bytes))
    # Insert OBND right after EDID (canonical Starfield ARMO field order)
    armo.node.fields.insert(1, Subrecord('OBND', obnd))

    # 0x80A: PD_co_Breather (COBJ) — Industrial Workbench: 3 Polymer, 2 Zero Wire, 2 Argon
    cobj = tx.new_record('COBJ', 'PD_co_Breather')
    cobj_src = vanilla(master, 'COBJ', SRC_COBJ)
    fvpa = b''.join(
        struct.pack('<III', comp_id, qty, 0)
        for comp_id, qty in (
            (IRES_POLYMER, 3),
            (IRES_ZERO_WIRE, 2),
            (IRES_ARGON, 2),
        )
    )
    for f in fields_except(cobj_src, {'EDID', 'DESC', 'BNAM', 'CTDA', 'RQPK', 'FVPA', 'CNAM', 'NNAM', 'FNAM', 'DATA'}):
        cobj.node.fields.append(f)
    # Build canonical COBJ subrecord order matching vanilla co_mfg_Tier01_ZeroWire
    cobj.node.fields = [
        cobj.node.fields[0],                                         # EDID
        Subrecord('DESC', zstr(BREATHER_DESC)),
        Subrecord('BNAM', struct.pack('<I', KW_WORKBENCH_IND)),
        Subrecord('FVPA', fvpa),
        Subrecord('CNAM', struct.pack('<I', armo.form_id)),
        Subrecord('NNAM', struct.pack('<H', 1)),
        Subrecord('SNAM', struct.pack('<I', 0)),
        Subrecord('TNAM', b'\x00'),
        Subrecord('LRNM', b'\x03'),
        Subrecord('DATA', struct.pack('<I', 0)),
        Subrecord('FNAM', struct.pack('<I', KW_RECIPE_MFG)),
        Subrecord('RECF', b'\x00' * 8),
    ]

    # 0x80B: PD_BreatherEnvModKW (KYWD) — stamped by PD_Breather_ENV OMOD so PD_HelmetAir fallback doesn't stack
    env_kw = tx.new_record('KYWD', 'PD_BreatherEnvModKW')
    assert (env_kw.form_id & 0xFFF) == 0x80B
    for f in fields_except(kw_src, {'EDID'}):
        env_kw.node.fields.append(f)

    # 0x80C: PD_Breather_ENV (OMOD) — +40 Airborne resistance (0 Thermal/Corrosive/Radiation) shown on item card
    env_omod = tx.new_record('OMOD', 'PD_Breather_ENV')
    assert (env_omod.form_id & 0xFFF) == 0x80C
    omod_src = vanilla(master, 'OMOD', SRC_ENV_OMOD)
    for f in fields_except(omod_src, {'EDID', 'FULL', 'DATA'}):
        env_omod.node.fields.append(f)
    env_omod.node.fields.insert(1, Subrecord('FULL', zstr('Rebreather Filtration')))
    src_omod_data = next(f.data for f in omod_src.fields if f.signature == 'DATA')
    env_omod.node.fields.append(Subrecord('DATA', build_env_omod_data(src_omod_data, env_kw.form_id, BREATHER_AIRBORNE_RESIST)))

    # Attach PD_Breather_ENV to PD_Breather's OBTS (1 default OMOD entry, matching vanilla Clothes_Hazmat_Suit_01)
    obts_idx = next(i for i, f in enumerate(armo.node.fields) if f.signature == 'OBTS')
    armo.node.fields[obts_idx] = Subrecord(
        'OBTS',
        struct.pack('<IIIHHHIHB', 1, 0, 0, 0xFFFF, 1, 0, env_omod.form_id, 0, 1),
    )

    # Fallback +40 Airborne resist effect on PD_HelmetAir for breathers crafted before PD_Breather_ENV existed
    # (fires only when wearing PD_BreatherKeyword AND NOT wearing PD_BreatherEnvModKW -> never double-stacks)
    spell.node.fields.extend([
        Subrecord('EFID', struct.pack('<I', MGEF_AIRBORNE_RESIST)),
        Subrecord('EFIT', struct.pack('<fII', BREATHER_AIRBORNE_RESIST, 0, 0)),
        Subrecord('CTDA', ctda_worn_kw(kw.form_id, value=1.0, or_next=False)),
        Subrecord('CTDA', ctda_worn_kw(env_kw.form_id, value=0.0, or_next=False)),
        Subrecord('EFIF', struct.pack('<I', 0)),
        Subrecord('MUID', struct.pack('<I', 2)),
    ])

    # 0x80D: PD_CND_BreatherAtmo (CNDF) — wearing PD_Breather on a planet with a non-vacuum, non-corrosive atmosphere
    cndf_breather = tx.new_record('CNDF', 'PD_CND_BreatherAtmo')
    assert (cndf_breather.form_id & 0xFFF) == 0x80D
    cndf_breather.node.fields.extend([
        Subrecord('CTDA', ctda_worn_kw(kw.form_id, value=1.0, or_next=False)),
        Subrecord('CTDA', ctda_eq(IS_ON_PLANET_WITH_KEYWORD, KW_PLANET_ATMO_NONE, value=0.0, or_next=False)),
        Subrecord('CTDA', ctda_eq(IS_ON_PLANET_WITH_KEYWORD, KW_PLANET_ATMO_CORROSIVE, value=0.0, or_next=False)),
    ])

    # Override ENV_CND_CanBreathe_Completely (001BBAB4): add OR IsConditionFormTrue(PD_CND_BreatherAtmo) == 1
    # Allows breathing in CO2/N2/H2/M/Low O2 atmospheres without a spacesuit, while vacuum & corrosive still suffocate
    src_can_breathe = master.get(master.form_key(CNDF_CAN_BREATHE_COMPLETELY))
    ov_can_breathe = tx.override(master.typed(src_can_breathe))
    ov_can_breathe.node.fields.append(
        Subrecord('CTDA', ctda_eq(IS_CONDITION_FORM_TRUE, cndf_breather.form_id, value=1.0, or_next=True))
    )

    # Override ENV_CND_BaseO2_Reduce (0023C7B6): add AND IsConditionFormTrue(PD_CND_BreatherAtmo) == 0
    # Prevents the Low-O2 stamina bar reduction while wearing the Aquatic Rebreather
    src_o2_reduce = master.get(master.form_key(CNDF_BASE_O2_REDUCE))
    ov_o2_reduce = tx.override(master.typed(src_o2_reduce))
    ov_o2_reduce.node.fields.append(
        Subrecord('CTDA', ctda_eq(IS_CONDITION_FORM_TRUE, cndf_breather.form_id, value=0.0, or_next=False))
    )

    # Store vendor availability: override major Use-All vendor containers with 1x PD_Breather (100% chance)
    lvlo_entry = struct.pack('<IIHH', 1, armo.form_id, 1, 0)
    for vl_id in VENDOR_LISTS:
        src_vl = master.get(master.form_key(vl_id))
        ov = tx.override(master.typed(src_vl))
        fields = ov.node.fields
        lvlo_indices = [i for i, f in enumerate(fields) if f.signature == 'LVLO']
        assert lvlo_indices, f'Vendor LVLI {vl_id:08X} has no LVLO entries'
        # Update LLCT count
        new_count = len(lvlo_indices) + 1
        assert new_count <= 255
        llct_idx = next(i for i, f in enumerate(fields) if f.signature == 'LLCT')
        fields[llct_idx] = Subrecord('LLCT', bytes([new_count]))
        # Insert right after LLCT (before first LVLO) so we never split an existing LVLO + CTDA/COED pair!
        fields.insert(llct_idx + 1, Subrecord('LVLO', lvlo_entry))

    return kw, arma, armo, cobj, env_kw, env_omod, cndf_breather


def build_vmad_single_script(script_name: str, obj_props: list[tuple[str, int]]) -> bytes:
    """Build a Starfield VMAD v6/objFormat=2 subrecord with one script and FormID object properties."""
    sname = script_name.encode('utf-8')
    parts = [
        struct.pack('<HHH', 6, 2, 1),                 # version=6, objFormat=2, scriptCount=1
        struct.pack('<H', len(sname)), sname,         # script name (uint16 len, no NUL)
        struct.pack('<BH', 0, len(obj_props)),        # status=0, propertyCount
    ]
    for pname, form_id in obj_props:
        pb = pname.encode('utf-8')
        parts.extend([
            struct.pack('<H', len(pb)), pb,           # property name
            struct.pack('<BBHHI', 1, 1, 0, 0xFFFF, form_id),  # type=1 (Object), status=1, pad=0, alias=FFFF, formID
        ])
    return b''.join(parts)


def add_crew_muster_mat(tx, master):
    # 0x80E: PD_Outpost_BuildLimit_MusterMat (GLOB = 1.0) — native 1-per-outpost build limit
    limit_glob = tx.new_record('GLOB', 'PD_Outpost_BuildLimit_MusterMat')
    assert (limit_glob.form_id & 0xFFF) == 0x80E, f'Limit GLOB shifted to {limit_glob.form_id:08X}!'
    limit_glob.node.fields.append(Subrecord('FLTV', struct.pack('<f', 1.0)))

    # 0x80F: PD_CrewMusterMat (ACTI) — flat sci-fi floor mat with PD_CrewMusterMatScript
    acti = tx.new_record('ACTI', 'PD_CrewMusterMat')
    assert (acti.form_id & 0xFFF) == 0x80F, f'Muster ACTI shifted to {acti.form_id:08X}!'
    acti_src = vanilla(master, 'ACTI', SRC_MUSTER_ACTI)
    mat_stat = vanilla(master, 'STAT', SRC_MUSTER_MAT_STAT)
    mat_obnd = next(f.data for f in mat_stat.fields if f.signature == 'OBND')
    vmad = build_vmad_single_script('PD_CrewMusterMatScript', [('SQ_Crew', QUST_SQ_CREW)])

    for f in fields_except(acti_src, {'EDID', 'VMAD', 'OBND', 'FULL', 'MODL', 'KSIZ', 'KWDA', 'ATTX'}):
        if f.signature == 'ODTY':
            acti.node.fields.append(Subrecord('VMAD', vmad))
            acti.node.fields.append(Subrecord('OBND', mat_obnd))
            acti.node.fields.append(f)
            acti.node.fields.append(Subrecord('FULL', zstr(MUSTER_MAT_NAME)))
            acti.node.fields.append(Subrecord('MODL', zstr(MUSTER_MAT_MESH)))
        elif f.signature == 'FLLD':
            acti.node.fields.append(f)
            acti.node.fields.append(Subrecord('KSIZ', struct.pack('<I', 1)))
            acti.node.fields.append(Subrecord('KWDA', struct.pack('<I', KW_WORKSHOP_CENTER_BOUNDS)))
        elif f.signature == 'PNAM':
            acti.node.fields.append(f)
            acti.node.fields.append(Subrecord('ATTX', zstr(MUSTER_MAT_PROMPT)))
        else:
            acti.node.fields.append(f)

    # 0x810: PD_co_CrewMusterMat (COBJ) — Outpost Builder -> Miscellaneous, limit 1 per outpost
    cobj = tx.new_record('COBJ', 'PD_co_CrewMusterMat')
    assert (cobj.form_id & 0xFFF) == 0x810, f'Muster COBJ shifted to {cobj.form_id:08X}!'
    rug_cobj = vanilla(master, 'COBJ', SRC_RUG_COBJ)
    push_data = next(f.data for f in rug_cobj.fields if f.signature == 'PUSH')
    pdsh_data = next(f.data for f in rug_cobj.fields if f.signature == 'PDSH')
    fvpa = b''.join(
        struct.pack('<III', comp_id, qty, 0)
        for comp_id, qty in (
            (IRES_FIBER, 2),
            (IRES_POLYMER, 1),
        )
    )
    cobj.node.fields = [
        cobj.node.fields[0],                                         # EDID
        Subrecord('DESC', zstr(MUSTER_MAT_DESC)),
        Subrecord('BNAM', struct.pack('<I', KW_OUTPOST_CAT_MISC_INT)),
        Subrecord('FVPA', fvpa),
        Subrecord('CNAM', struct.pack('<I', acti.form_id)),
        Subrecord('NNAM', struct.pack('<H', 1)),
        Subrecord('SNAM', struct.pack('<f', 1.6)),
        Subrecord('TNAM', b'\x00'),
        Subrecord('PUSH', push_data),
        Subrecord('PDSH', pdsh_data),
        Subrecord('LRNM', b'\x03'),
        Subrecord('DATA', struct.pack('<I', 0)),
        Subrecord('JNAM', struct.pack('<I', limit_glob.form_id)),
        Subrecord('FNAM', struct.pack('<I', KW_OUTPOST_CAT_MISC)),
        Subrecord('RECF', b'\x00' * 8),
    ]

    return limit_glob, acti, cobj


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', type=Path, default=DEFAULT_OUT)
    args = ap.parse_args()
    out = args.out
    out.parent.mkdir(parents=True, exist_ok=True)

    with LoadOrder.open(str(DATA), ['Starfield.esm']) as lo:
        sf = lo.plugins[0]
        src = next(r for r in sf.records('IMAD') if r.form_id & 0xFFFFFF == PITCH_BLACK)
        blob = Refl(src.get('REFL').data).with_diff('TESImageSpaceModifier', DIFF)
        check = Refl(blob).decode_diff()
        assert any(p.endswith('TintColorValue.Value.x') and abs(v - 0.1234567) < 1e-6 for p, _, v, _ in check)

        plugin = Plugin.create(out.name, 'starfield', ['Starfield.esm'], flags=0x1 | 0x100, author='comespm',
                               description='SeaField: underwater diving, optics, marine life, and aquatic rebreather')
        plugin.set_master_kinds({'Starfield.esm': 'full'})
        with plugin.transaction() as tx:
            imad = tx.new_record('IMAD', 'PD_UnderwaterImod')
            imad.node.fields.append(Subrecord('REFL', blob))
            for _ in range(RETIRED_IDS):   # keep 0x801-0x805 unused
                tx.allocator.allocate()
            kw, arma, armo, cobj, env_kw, env_omod, cndf_breather = add_helmet_air_and_breather(tx, sf)
            limit_glob, muster_acti, muster_cobj = add_crew_muster_mat(tx, sf)
            tx.commit(str(out), load_order=LoadOrder(lo.plugins + [plugin]))

    print(f'wrote {out} ({out.stat().st_size} bytes)')
    print(f'  PD_BreatherKeyword : {kw.form_id:08X}')
    print(f'  PD_Breather_AA     : {arma.form_id:08X}')
    print(f'  PD_Breather        : {armo.form_id:08X} ("{BREATHER_NAME}", {BREATHER_VALUE} cr, {BREATHER_WEIGHT} kg, +{BREATHER_AIRBORNE_RESIST:g} Airborne)')
    print(f'  PD_co_Breather     : {cobj.form_id:08X} (3 Polymer, 2 Zero Wire, 2 Argon @ Industrial Workbench)')
    print(f'  PD_BreatherEnvModKW: {env_kw.form_id:08X}')
    print(f'  PD_Breather_ENV    : {env_omod.form_id:08X} (+{BREATHER_AIRBORNE_RESIST:g} ENV_Resist_Airborne)')
    print(f'  PD_CND_BreatherAtmo: {cndf_breather.form_id:08X} (non-vacuum, non-corrosive pressurized atmo)')
    print(f'  PD_Outpost_BuildLimit_MusterMat: {limit_glob.form_id:08X} (limit = 1 per outpost)')
    print(f'  PD_CrewMusterMat   : {muster_acti.form_id:08X} ("{MUSTER_MAT_NAME}", {MUSTER_MAT_MESH})')
    print(f'  PD_co_CrewMusterMat: {muster_cobj.form_id:08X} (2 Fiber, 1 Polymer @ Outpost Miscellaneous)')
    print(f'  Overrides          : ENV_CND_CanBreathe_Completely (001BBAB4), ENV_CND_BaseO2_Reduce (0023C7B6), {len(VENDOR_LISTS)} vendor LVLIs')


if __name__ == '__main__':
    main()
