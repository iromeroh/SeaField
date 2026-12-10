"""Export Blender-built breather arrays (.npz) to Starfield .nif and .mesh files.

Run with mocap env (has PyNifly, numpy):
  C:/shared/Starfield/dogs_n_cats/tools/_mocap_env/Scripts/python.exe player_diving/tools/export_breather_nif.py \
      [--in-dir DIR] [--out-dir DIR]

Reads breather_M.npz, breather_F.npz, breather_GO.npz (from build_breather_blender.py) and writes:
  <out-dir>/Meshes/PlayerDiving/PD_Breather_M.nif
  <out-dir>/Meshes/PlayerDiving/PD_Breather_F.nif
  <out-dir>/Meshes/PlayerDiving/PD_Breather_GO.nif
  <out-dir>/Geometries/PlayerDiving/Breather_{M,F,GO}_{Frame,Tanks,Seal,Visor,Glow}.mesh

Skinned NIFs (_M, _F) follow vanilla spacesuit_constellation_helmet_m.nif / outfit_neuroamp_01_m.nif:
  BSXFlags(0x10000), and per shape: BSGeometry(flags=14), NiIntegersExtraData(AnimationFlagExtra=[201]),
  NiIntegerExtraData(MaterialID), SkinAttach(SkinBMP=['C_Head']), BSSkin::Instance, BSSkin::BoneData
  (exact C_Head bind transform + updated bounding sphere), BSLightingShaderProperty.

Ground/Inventory NIF (_GO) keeps the dynamic Havok collision from vanilla Outfit_FishWorker_01_Mask_GO.nif
so dropped breathers physically rest on surfaces and can be picked up cleanly.
"""
import argparse
import math
import struct
import sys
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, r'C:\shared\Starfield\PyField\src')
sys.path.insert(0, r'C:\shared\Starfield\dogs_n_cats\tools\vendor\addons\io_scene_nifly')
sys.path.insert(0, r'C:\shared\Starfield\dogs_n_cats\tools')
sys.path.insert(0, r'C:\shared\Starfield\live_off_the_land\tools')

from pyfield.assets.ba2 import Archive
import nif_blocks
import sf_mesh
from rebuild_meshlets import rebuild as rebuild_meshlets
from nif_template import UNITS, tangents, vertex_normals, mesh_bounds, BOUNDS
from pyn import pynifly
from pyn.pynifly import NifFile
from pyn.sf_materials import material_id

MATERIALS = [
    ('Frame', r'Materials\Architecture\City\NewAtlantis\NAChromePattern01_Dark.mat'),
    ('Tanks', r'Materials\Ships\DefensiveBattery\DefensiveBattery01_SteelBrushed02.mat'),
    ('Seal',  r'Materials\Common\Rubber\RubberPatternDots01.mat'),
    ('Visor', r'Materials\Common\Glass\GlassHelmets01.mat'),
    ('Glow',  r'Materials\Common\Glow\GlowBright01Teal.mat'),
]

GAME_DATA = Path(r'C:\Program Files (x86)\Steam\steamapps\common\Starfield\Data')


def extract_vanilla_nif(rel_path: str, dest: Path) -> Path:
    if dest.exists():
        return dest
    dest.parent.mkdir(parents=True, exist_ok=True)
    key = rel_path.replace('\\', '/').lower()
    raw = None
    for name in ('Starfield - Meshes01.ba2', 'Starfield - Meshes02.ba2', 'Starfield - MeshesPatch.ba2'):
        p = GAME_DATA / name
        if p.exists():
            arc = Archive(p)
            if key in arc.members:
                raw = arc.read(key)
    assert raw is not None, f'Vanilla NIF not found in BA2: {rel_path}'
    dest.write_bytes(raw)
    return dest


def get_neuroamp_chead_bind(donor_nif_path: Path):
    """Return (TransformBuf for PyNifly, raw 52-byte rot+trans+scale from BSSkin::BoneData)."""
    nif = NifFile(str(donor_nif_path))
    sh = nif.shapes[0]
    assert sh.bone_names == ['C_Head'], sh.bone_names
    xform = sh.get_shape_skin_to_bone_by_index(0)
    raw = donor_nif_path.read_bytes()
    info = nif_blocks.inspect(raw, (173, 175))
    bd = next(b for b in info['blocks'] if b['type'] == 'BSSkin::BoneData')
    # Bone 0: [0..4)=nb, [4..20)=sphere, [20..72)=rot(36)+trans(12)+scale(4)
    bind_bytes = bd['data'][20:72]
    rot = np.array(struct.unpack_from('<9f', bind_bytes, 0), dtype=np.float64).reshape(3, 3)
    trans = np.array(struct.unpack_from('<3f', bind_bytes, 36), dtype=np.float64)
    return xform, bind_bytes, rot, trans


def make_skinned_mesh(scratch_dir: Path, name: str, mesh_name: str, pos, tris, uv, nor, chead_xform):
    """Build a 1-bone (C_Head, wpv=1) Starfield .mesh with validated/repaired meshlets."""
    pos = np.asarray(pos, float)
    tris = np.asarray(tris, int)
    uv = np.asarray(uv, float)
    nor = vertex_normals(pos, tris) if nor is None else np.asarray(nor, float)
    assert len(pos) < 65535, (name, len(pos))

    scratch_dir.mkdir(parents=True, exist_ok=True)
    tmp = NifFile()
    tmp.initialize('SF', str(scratch_dir / (name + '_tmp.nif')))
    sh = tmp.createShapeFromData(
        name,
        [tuple(v * UNITS) for v in pos],
        [tuple(map(int, t)) for t in tris],
        [tuple(u) for u in uv],
        [tuple(n) for n in nor],
    )
    sh.skin_bones(['C_Head'], 1)
    sh.set_bone_bind(0, chead_xform)
    for i in range(len(pos)):
        sh.set_vert_weights(i, [0], [1.0])
    sh.set_mesh_name(mesh_name, 0)
    sh.set_mesh_colors([(1.0, 1.0, 1.0, 1.0)] * len(pos), 0)
    t, w = tangents(pos, nor, uv, tris)
    sh.set_mesh_tangents([tuple(x) for x in t], [int(x) for x in w], 0)
    raw = sh.save_mesh(0)
    assert raw, name
    repaired, changes = rebuild_meshlets(raw)
    checked, rem = sf_mesh.check_meshlets(repaired, repair=False)
    assert not rem, f'meshlet check failed after rebuild for {name}: {rem}'
    info = sf_mesh.inspect(repaired)
    assert info['weights_per_vertex'] == 1, info['weights_per_vertex']
    return repaired, info


def make_static_mesh(scratch_dir: Path, name: str, mesh_name: str, pos, tris, uv, nor):
    """Build an unskinned (wpv=0) Starfield .mesh for _GO.nif with validated/repaired meshlets."""
    pos = np.asarray(pos, float)
    tris = np.asarray(tris, int)
    uv = np.asarray(uv, float)
    nor = vertex_normals(pos, tris) if nor is None else np.asarray(nor, float)
    assert len(pos) < 65535, (name, len(pos))

    scratch_dir.mkdir(parents=True, exist_ok=True)
    tmp = NifFile()
    tmp.initialize('SF', str(scratch_dir / (name + '_tmp.nif')))
    sh = tmp.createShapeFromData(
        name,
        [tuple(v * UNITS) for v in pos],
        [tuple(map(int, t)) for t in tris],
        [tuple(u) for u in uv],
        [tuple(n) for n in nor],
    )
    sh.set_mesh_name(mesh_name, 0)
    sh.set_mesh_colors([(1.0, 1.0, 1.0, 1.0)] * len(pos), 0)
    t, w = tangents(pos, nor, uv, tris)
    sh.set_mesh_tangents([tuple(x) for x in t], [int(x) for x in w], 0)
    raw = sh.save_mesh(0)
    assert raw, name
    repaired, _ = rebuild_meshlets(raw)
    _, rem = sf_mesh.check_meshlets(repaired, repair=False)
    assert not rem, rem
    info = sf_mesh.inspect(repaired)
    assert info['weights_per_vertex'] == 0
    return repaired, info


def build_skinned_nif(variant: str, npz_path: Path, donor_neuroamp: Path, out_data: Path, scratch_dir: Path):
    """Create a multi-shape C_Head-skinned headgear NIF matching vanilla Starfield helmet layout."""
    chead_xform, bind_bytes, R_bind, t_bind = get_neuroamp_chead_bind(donor_neuroamp)
    arrs = np.load(npz_path)

    nif_rel = Path('Meshes') / 'PlayerDiving' / f'PD_Breather_{variant}.nif'
    nif_path = out_data / nif_rel
    nif_path.parent.mkdir(parents=True, exist_ok=True)

    nif = NifFile()
    nif.initialize('SF', str(nif_path))
    nif.rootNode.name = 'ExportScene'
    # BSXFlags 0x00010000 = skinned (matches outfit_neuroamp_01_m.nif & spacesuit_constellation_helmet_m.nif)
    pynifly.BSXFlags.New(nif, flags=0x00010000, parent=nif.rootNode)

    mesh_records = []
    for part_name, mat_path in MATERIALS:
        pos = arrs[f'{part_name}_pos']
        tris = arrs[f'{part_name}_tris']
        uv = arrs[f'{part_name}_uv']
        nor = arrs[f'{part_name}_nor']
        mesh_name = f'PlayerDiving\\Breather_{variant}_{part_name}'
        shape_name = f'PD_Breather_{variant}_{part_name}:0'

        mesh_raw, minfo = make_skinned_mesh(scratch_dir, shape_name.replace(':', '_'), mesh_name, pos, tris, uv, nor, chead_xform)
        mesh_dest = out_data / 'Geometries' / 'PlayerDiving' / f'Breather_{variant}_{part_name}.mesh'
        mesh_dest.parent.mkdir(parents=True, exist_ok=True)
        mesh_dest.write_bytes(mesh_raw)

        # Create shape inside the final NIF and bind identically to C_Head
        sh = nif.createShapeFromData(
            shape_name,
            [tuple(v * UNITS) for v in pos],
            [tuple(map(int, t)) for t in tris],
            [tuple(u) for u in uv],
            [tuple(n) for n in nor],
            parent=nif.rootNode,
        )
        sh.flags = 14
        sh.skin_bones(['C_Head'], 1)
        sh.set_bone_bind(0, chead_xform)
        for i in range(len(pos)):
            sh.set_vert_weights(i, [0], [1.0])
        assert sh.load_mesh(mesh_raw, 0)
        sh.set_mesh_name(mesh_name, 0)
        sh.shader.name = mat_path
        sh.save_shader_attributes()
        pynifly.NiIntegersExtraData.New(nif, name='AnimationFlagExtra', values=[201], parent=sh)
        pynifly.NiIntegerExtraData.New(nif, name='MaterialID', integer_value=material_id(mat_path), parent=sh)
        mesh_records.append((part_name, mat_path, mesh_raw, minfo, pos))

    nif.save()

    # Patch exact C_Head bind transform + exact bone-space bounding sphere + BSGeometry bounds
    raw = bytearray(nif_path.read_bytes())
    info = nif_blocks.inspect(bytes(raw), (173, 175))
    bsgs = [b for b in info['blocks'] if b['type'] == 'BSGeometry']
    bds = [b for b in info['blocks'] if b['type'] == 'BSSkin::BoneData']
    assert len(bsgs) == len(MATERIALS), f'Expected {len(MATERIALS)} BSGeometry, got {len(bsgs)}'
    assert len(bds) == len(MATERIALS), f'Expected {len(MATERIALS)} BSSkin::BoneData, got {len(bds)}'

    for (part_name, mat_path, mesh_raw, minfo, pos), bsg, bd in zip(mesh_records, bsgs, bds):
        # 1. Exact BSGeometry bounds from quantized .mesh vertices (after scale=1.0 and collisionObject=-1)
        nex, = struct.unpack_from('<I', bsg['data'], 4)
        bounds_off = 72 + 4 * nex
        sc_chk, col_chk = struct.unpack_from('<fi', bsg['data'], bounds_off - 8)
        assert abs(sc_chk - 1.0) < 1e-6 and col_chk == -1, (sc_chk, col_chk)
        struct.pack_into('<10f', raw, bsg['offset'] + bounds_off, *mesh_bounds(mesh_raw))
        # 2. Exact C_Head bind rotation/translation/scale from vanilla outfit_neuroamp_01_m.nif
        assert struct.unpack_from('<I', bd['data'], 0)[0] == 1
        raw[bd['offset'] + 20 : bd['offset'] + 72] = bind_bytes
        # 3. Exact C_Head bone-space bounding sphere (p_bone = R_bind @ p_mesh + t_bind)
        p_mesh = np.frombuffer(mesh_raw, np.int16, minfo['vertices'] * 3, minfo['positions_start']).reshape(-1, 3).astype(np.float64) / 32767.0 * minfo['scale']
        p_bone = (p_mesh @ R_bind.T) + t_bind
        lo, hi = p_bone.min(0), p_bone.max(0)
        c = 0.5 * (lo + hi)
        r = float(np.linalg.norm(p_bone - c, axis=1).max()) + math.sqrt(3.0) * minfo['scale'] / 32767.0 * 2.0 + 1e-5
        struct.pack_into('<4f', raw, bd['offset'] + 4, float(c[0]), float(c[1]), float(c[2]), r)

    nif_path.write_bytes(bytes(raw))

    # Validate structure and PyNifly round-trip reload!
    final_info = nif_blocks.inspect(nif_path.read_bytes(), (173, 175))
    btypes = [b['type'] for b in final_info['blocks']]
    print(f'\n[OK] {nif_rel} ({nif_path.stat().st_size} bytes, {len(btypes)} blocks)')
    print('     block types (first shape):', btypes[:10])
    reloaded = NifFile(str(nif_path))
    assert len(reloaded.shapes) == len(MATERIALS)
    for sh, (part_name, mat_path, mesh_raw, minfo, _) in zip(reloaded.shapes, mesh_records):
        assert sh.bone_names == ['C_Head'], (sh.name, sh.bone_names)
        assert sh.shader.name == mat_path, (sh.name, sh.shader.name, mat_path)
        mid = sh.get_extra_data('NiIntegerExtraData', 'MaterialID')
        assert mid and mid.integer_data == material_id(mat_path), (sh.name, mid)
        assert sh.load_mesh(mesh_raw, 0)
        assert len(sh.verts) == minfo['vertices']
        print(f'     shape {sh.name:28s}: {minfo["vertices"]:4d}v {minfo["triangles"]:4d}t bone={sh.bone_names} mat={mat_path.split(chr(92))[-1]}')


def build_go_nif(npz_path: Path, donor_go: Path, out_data: Path, scratch_dir: Path):
    """Create the static/ground/inventory display NIF (_GO.nif), preserving vanilla mask Havok physics."""
    arrs = np.load(npz_path)
    nif_rel = Path('Meshes') / 'PlayerDiving' / 'PD_Breather_GO.nif'
    nif_path = out_data / nif_rel
    nif_path.parent.mkdir(parents=True, exist_ok=True)

    # Start from vanilla Outfit_FishWorker_01_Mask_GO.nif to inherit its dynamic mask bhkNPCollisionObject + BSXFlags(0x42)
    nif = NifFile(str(donor_go))
    nif.rootNode.name = 'PD_Breather_GO'
    nif.filepath = str(nif_path)
    old_sh0 = nif.shapes[0]
    old_mat0 = old_sh0.shader.name

    mesh_records = []
    for idx, (part_name, mat_path) in enumerate(MATERIALS):
        pos = arrs[f'{part_name}_pos']
        tris = arrs[f'{part_name}_tris']
        uv = arrs[f'{part_name}_uv']
        nor = arrs[f'{part_name}_nor']
        mesh_name = f'PlayerDiving\\Breather_GO_{part_name}'
        shape_name = f'PD_Breather_GO_{part_name}:0'

        mesh_raw, minfo = make_static_mesh(scratch_dir, shape_name.replace(':', '_'), mesh_name, pos, tris, uv, nor)
        mesh_dest = out_data / 'Geometries' / 'PlayerDiving' / f'Breather_GO_{part_name}.mesh'
        mesh_dest.parent.mkdir(parents=True, exist_ok=True)
        mesh_dest.write_bytes(mesh_raw)

        if idx == 0:
            # Reuse donor shape 0 cleanly so we don't leave an orphan shape
            sh = old_sh0
            sh.name = shape_name
            for slot in range(sh.mesh_count):
                assert sh.load_mesh(mesh_raw, slot)
                sh.set_mesh_name(mesh_name, slot)
            sh.shader.name = mat_path
            sh.save_shader_attributes()
        else:
            sh = nif.createShapeFromData(
                shape_name,
                [tuple(v * UNITS) for v in pos],
                [tuple(map(int, t)) for t in tris],
                [tuple(u) for u in uv],
                [tuple(n) for n in nor],
                parent=nif.rootNode,
            )
            sh.flags = 14
            assert sh.load_mesh(mesh_raw, 0)
            sh.set_mesh_name(mesh_name, 0)
            sh.shader.name = mat_path
            sh.save_shader_attributes()
            pynifly.NiIntegerExtraData.New(nif, name='MaterialID', integer_value=material_id(mat_path), parent=sh)
        mesh_records.append((part_name, mat_path, mesh_raw, minfo))

    nif.save()

    # Patch exact BSGeometry bounds (and ensure shape 0's MaterialID extra data matches)
    raw = bytearray(nif_path.read_bytes())
    info = nif_blocks.inspect(bytes(raw), (173, 175))
    bsgs = [b for b in info['blocks'] if b['type'] == 'BSGeometry']
    mids = [b for b in info['blocks'] if b['type'] == 'NiIntegerExtraData']
    assert len(bsgs) == len(MATERIALS) and len(mids) == len(MATERIALS)
    for (_, mat_path, mesh_raw, _), bsg, mid_b in zip(mesh_records, bsgs, mids):
        nex, = struct.unpack_from('<I', bsg['data'], 4)
        bounds_off = 72 + 4 * nex
        sc_chk, col_chk = struct.unpack_from('<fi', bsg['data'], bounds_off - 8)
        assert abs(sc_chk - 1.0) < 1e-6 and col_chk == -1, (sc_chk, col_chk)
        struct.pack_into('<10f', raw, bsg['offset'] + bounds_off, *mesh_bounds(mesh_raw))
        struct.pack_into('<I', raw, mid_b['offset'] + 4, material_id(mat_path))
    nif_path.write_bytes(bytes(raw))

    final_info = nif_blocks.inspect(nif_path.read_bytes(), (173, 175))
    btypes = [b['type'] for b in final_info['blocks']]
    assert 'bhkNPCollisionObject' in btypes and 'bhkPhysicsSystem' in btypes, btypes
    reloaded = NifFile(str(nif_path))
    assert len(reloaded.shapes) == len(MATERIALS)
    print(f'\n[OK] {nif_rel} ({nif_path.stat().st_size} bytes, {len(btypes)} blocks, dynamic Havok preserved)')
    for sh, (_, mat_path, mesh_raw, minfo) in zip(reloaded.shapes, mesh_records):
        assert sh.shader.name == mat_path
        assert sh.load_mesh(mesh_raw, 0)
        print(f'     shape {sh.name:28s}: {minfo["vertices"]:4d}v {minfo["triangles"]:4d}t mat={mat_path.split(chr(92))[-1]}')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--in-dir', type=Path, default=ROOT / 'build' / 'breather')
    ap.add_argument('--out-dir', type=Path, default=ROOT / 'build' / 'breather' / 'Data')
    args = ap.parse_args()

    scratch = args.out_dir.parent / 'nif_scratch'
    donor_neuro_m = extract_vanilla_nif('meshes/clothes/outfit_neuroamp_01/outfit_neuroamp_01_m.nif', scratch / 'donor_neuroamp_m.nif')
    donor_neuro_f = extract_vanilla_nif('meshes/clothes/outfit_neuroamp_01/outfit_neuroamp_01_f.nif', scratch / 'donor_neuroamp_f.nif')
    donor_go = extract_vanilla_nif('meshes/clothes/outfit_fishworker_01/outfit_fishworker_01_mask_go.nif', scratch / 'donor_mask_go.nif')

    build_skinned_nif('M', args.in_dir / 'breather_M.npz', donor_neuro_m, args.out_dir, scratch)
    build_skinned_nif('F', args.in_dir / 'breather_F.npz', donor_neuro_f, args.out_dir, scratch)
    build_go_nif(args.in_dir / 'breather_GO.npz', donor_go, args.out_dir, scratch)
    print('\nAll breather NIFs and .mesh geometries exported and validated successfully!')


if __name__ == '__main__':
    main()
