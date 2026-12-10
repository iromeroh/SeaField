"""Build the PlayerDiving Futuristic Closed-Circuit Aquatic Rebreather in Blender 4.5.

Run:
  "C:/Program Files/Blender Foundation/Blender 4.5/blender.exe" -b --factory-startup -P player_diving/tools/build_breather_blender.py [-- --render]

Outputs under player_diving/build/breather/:
  PD_Breather.blend      master Blender file (Male, Female, Ground collections)
  breather_M.npz         mesh arrays per material part (apparel C_Head space, metres)
  breather_F.npz         female-fitted mesh arrays
  breather_GO.npz        ground/inventory display mesh arrays (resting on z=0)
  preview_*.png          (with --render) Cycles renders on MaleHead, FemaleHead, and GO
"""
import math
import sys
from pathlib import Path

import bpy
import bmesh
import numpy as np
from mathutils import Matrix, Vector, Euler

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build' / 'breather'
if '--out' in sys.argv:
    OUT = Path(sys.argv[sys.argv.index('--out') + 1])
OUT.mkdir(parents=True, exist_ok=True)

# Material slot names -> Starfield CDB .mat paths (used by export_breather_nif.py)
MATERIALS = {
    'Frame': r'Materials\Architecture\City\NewAtlantis\NAChromePattern01_Dark.mat',
    'Tanks': r'Materials\Ships\DefensiveBattery\DefensiveBattery01_SteelBrushed02.mat',
    'Seal':  r'Materials\Common\Rubber\RubberPatternDots01.mat',
    'Visor': r'Materials\Common\Glass\GlassHelmets01.mat',
    'Glow':  r'Materials\Common\Glow\GlowBright01Teal.mat',
}

# Blender preview material appearances (matching the Starfield CDB materials)
PREVIEW_MATS = {
    'Frame': dict(color=(0.11, 0.13, 0.16, 1.0), metallic=0.68, roughness=0.34),
    'Tanks': dict(color=(0.56, 0.60, 0.64, 1.0), metallic=0.88, roughness=0.26),
    'Seal':  dict(color=(0.05, 0.055, 0.06, 1.0), metallic=0.05, roughness=0.72),
    'Visor': dict(color=(0.14, 0.34, 0.44, 1.0), metallic=0.15, roughness=0.06, alpha=0.42, ior=1.48),
    'Glow':  dict(color=(0.05, 0.85, 0.92, 1.0), metallic=0.0, roughness=0.2, emission=(0.08, 0.92, 1.0, 1.0), emission_strength=4.5),
}


def make_blender_materials():
    mats = {}
    for name, spec in PREVIEW_MATS.items():
        m = bpy.data.materials.new(name)
        m.use_nodes = True
        bsdf = m.node_tree.nodes['Principled BSDF']
        bsdf.inputs['Base Color'].default_value = spec['color']
        bsdf.inputs['Metallic'].default_value = spec['metallic']
        bsdf.inputs['Roughness'].default_value = spec['roughness']
        if 'alpha' in spec:
            bsdf.inputs['Alpha'].default_value = spec['alpha']
            bsdf.inputs['IOR'].default_value = spec['ior']
            if 'Coat Weight' in bsdf.inputs:
                bsdf.inputs['Coat Weight'].default_value = 0.8
                bsdf.inputs['Coat Roughness'].default_value = 0.04
        if 'emission' in spec:
            bsdf.inputs['Emission Color'].default_value = spec['emission']
            bsdf.inputs['Emission Strength'].default_value = spec['emission_strength']
        mats[name] = m
    return mats


def add_surface_grid(bm, grid, closed_u=False, closed_v=False, uv_scale=(1.0, 1.0), uv_offset=(0.0, 0.0)):
    """Create a quad mesh from a 2D list of Vector positions grid[iv][iu] with smooth UVs."""
    nv = len(grid)
    nu = len(grid[0])
    verts = [[bm.verts.new(p) for p in row] for row in grid]
    uv_layer = bm.loops.layers.uv.verify()
    v_end = nv if closed_v else nv - 1
    u_end = nu if closed_u else nu - 1
    for iv in range(v_end):
        iv2 = (iv + 1) % nv
        v0 = iv / max(1, nv - 1 if not closed_v else nv)
        v1 = (iv + 1) / max(1, nv - 1 if not closed_v else nv)
        for iu in range(u_end):
            iu2 = (iu + 1) % nu
            u0 = iu / max(1, nu - 1 if not closed_u else nu)
            u1 = (iu + 1) / max(1, nu - 1 if not closed_u else nu)
            try:
                f = bm.faces.new((verts[iv][iu], verts[iv][iu2], verts[iv2][iu2], verts[iv2][iu]))
                f.smooth = True
                uvs = [(u0, v0), (u1, v0), (u1, v1), (u0, v1)]
                for loop, (uu, vv) in zip(f.loops, uvs):
                    loop[uv_layer].uv = (uu * uv_scale[0] + uv_offset[0], vv * uv_scale[1] + uv_offset[1])
            except ValueError:
                pass
    return verts


def add_thick_shell(bm, outer_grid, inner_grid, closed_u=False, uv_scale=(1.0, 1.0), uv_offset=(0.0, 0.0), cap_edges=True):
    """Build a solid closed shell between outer_grid and inner_grid."""
    nv, nu = len(outer_grid), len(outer_grid[0])
    vo = [[bm.verts.new(p) for p in row] for row in outer_grid]
    vi = [[bm.verts.new(p) for p in row] for row in inner_grid]
    uv_layer = bm.loops.layers.uv.verify()
    u_end = nu if closed_u else nu - 1

    def make_quad(a, b, c, d, u0, u1, v0, v1):
        try:
            f = bm.faces.new((a, b, c, d))
            f.smooth = True
            for loop, (uu, vv) in zip(f.loops, ((u0, v0), (u1, v0), (u1, v1), (u0, v1))):
                loop[uv_layer].uv = (uu * uv_scale[0] + uv_offset[0], vv * uv_scale[1] + uv_offset[1])
        except ValueError:
            pass

    for iv in range(nv - 1):
        v0 = iv / max(1, nv - 1)
        v1 = (iv + 1) / max(1, nv - 1)
        for iu in range(u_end):
            iu2 = (iu + 1) % nu
            u0 = iu / max(1, nu - 1 if not closed_u else nu)
            u1 = (iu + 1) / max(1, nu - 1 if not closed_u else nu)
            make_quad(vo[iv][iu], vo[iv][iu2], vo[iv + 1][iu2], vo[iv + 1][iu], u0, u1, v0, v1)
            make_quad(vi[iv][iu2], vi[iv][iu], vi[iv + 1][iu], vi[iv + 1][iu2], u1, u0, v0, v1)

    if cap_edges:
        # Bottom and top edges
        for iu in range(u_end):
            iu2 = (iu + 1) % nu
            u0 = iu / max(1, nu - 1 if not closed_u else nu)
            u1 = (iu + 1) / max(1, nu - 1 if not closed_u else nu)
            make_quad(vi[0][iu], vi[0][iu2], vo[0][iu2], vo[0][iu], u0, u1, 0.0, 0.05)
            make_quad(vo[-1][iu], vo[-1][iu2], vi[-1][iu2], vi[-1][iu], u0, u1, 0.95, 1.0)
        # Left and right edges
        if not closed_u:
            for iv in range(nv - 1):
                v0 = iv / max(1, nv - 1)
                v1 = (iv + 1) / max(1, nv - 1)
                make_quad(vi[iv][0], vo[iv][0], vo[iv + 1][0], vi[iv + 1][0], 0.0, 0.05, v0, v1)
                make_quad(vo[iv][-1], vi[iv][-1], vi[iv + 1][-1], vo[iv + 1][-1], 0.95, 1.0, v0, v1)


def add_lathe(bm, profile_rz, xform: Matrix, n_seg=32, uv_scale=(1.0, 1.0)):
    """Revolve a 2D profile [(r, z_local), ...] around local Z, transformed by xform."""
    uv_layer = bm.loops.layers.uv.verify()
    rings = []
    # Compute arc length along profile for clean V coordinates
    ds = [0.0]
    for i in range(1, len(profile_rz)):
        dr = profile_rz[i][0] - profile_rz[i - 1][0]
        dz = profile_rz[i][1] - profile_rz[i - 1][1]
        ds.append(ds[-1] + math.hypot(dr, dz))
    total_s = max(ds[-1], 1e-6)

    for (r, z) in profile_rz:
        if r <= 1e-6:
            v = bm.verts.new(xform @ Vector((0.0, 0.0, z)))
            rings.append([v])
        else:
            ring = []
            for k in range(n_seg):
                a = 2.0 * math.pi * k / n_seg
                p = xform @ Vector((r * math.cos(a), r * math.sin(a), z))
                ring.append(bm.verts.new(p))
            rings.append(ring)

    for i in range(len(rings) - 1):
        r0, r1 = rings[i], rings[i + 1]
        v0, v1 = ds[i] / total_s, ds[i + 1] / total_s
        if len(r0) == 1 and len(r1) == 1:
            continue
        elif len(r0) == 1:
            for k in range(n_seg):
                k2 = (k + 1) % n_seg
                try:
                    f = bm.faces.new((r0[0], r1[k2], r1[k]))
                    f.smooth = True
                    for loop, uv in zip(f.loops, ((k / n_seg, v0), ((k + 1) / n_seg, v1), (k / n_seg, v1))):
                        loop[uv_layer].uv = (uv[0] * uv_scale[0], uv[1] * uv_scale[1])
                except ValueError:
                    pass
        elif len(r1) == 1:
            for k in range(n_seg):
                k2 = (k + 1) % n_seg
                try:
                    f = bm.faces.new((r0[k], r0[k2], r1[0]))
                    f.smooth = True
                    for loop, uv in zip(f.loops, ((k / n_seg, v0), ((k + 1) / n_seg, v0), (k / n_seg, v1))):
                        loop[uv_layer].uv = (uv[0] * uv_scale[0], uv[1] * uv_scale[1])
                except ValueError:
                    pass
        else:
            for k in range(n_seg):
                k2 = (k + 1) % n_seg
                try:
                    f = bm.faces.new((r0[k], r0[k2], r1[k2], r1[k]))
                    f.smooth = True
                    for loop, uv in zip(f.loops, ((k / n_seg, v0), ((k + 1) / n_seg, v0), ((k + 1) / n_seg, v1), (k / n_seg, v1))):
                        loop[uv_layer].uv = (uv[0] * uv_scale[0], uv[1] * uv_scale[1])
                except ValueError:
                    pass


def eval_catmull_rom(pts, n_samples):
    """Smooth open Catmull-Rom curve through 3D Vector control points."""
    pts = [Vector(p) for p in pts]
    ext = [pts[0] + (pts[0] - pts[1])] + pts + [pts[-1] + (pts[-1] - pts[-2])]
    out = []
    segs = len(pts) - 1
    for i in range(n_samples):
        t_all = i / max(1, n_samples - 1) * segs
        s = min(segs - 1, int(t_all))
        t = t_all - s
        p0, p1, p2, p3 = ext[s], ext[s + 1], ext[s + 2], ext[s + 3]
        t2, t3 = t * t, t * t * t
        pos = 0.5 * ((2 * p1) + (-p0 + p2) * t + (2 * p0 - 5 * p1 + 4 * p2 - p3) * t2 + (-p0 + 3 * p1 - 3 * p2 + p3) * t3)
        out.append(pos)
    return out


def add_swept_tube(bm, spine_pts, rx, rz, n_ring=14, cap_ends=True, rib_amp=0.0, rib_freq=0.0, up_hint=Vector((0, 0, 1)), uv_scale=(1.0, 2.0)):
    """Sweep an elliptical cross-section (rx = sideways/normal, rz = binormal/up) along spine_pts."""
    n = len(spine_pts)
    frames = []
    prev_n = None
    for i in range(n):
        if i == 0:
            t = (spine_pts[1] - spine_pts[0]).normalized()
        elif i == n - 1:
            t = (spine_pts[-1] - spine_pts[-2]).normalized()
        else:
            t = (spine_pts[i + 1] - spine_pts[i - 1]).normalized()
        if prev_n is None:
            b = up_hint - t * up_hint.dot(t)
            if b.length < 1e-4:
                b = Vector((1, 0, 0)) - t * t.x
            b.normalize()
            nrm = b.cross(t).normalized()
        else:
            nrm = prev_n - t * prev_n.dot(t)
            if nrm.length < 1e-4:
                nrm = Vector((1, 0, 0)) - t * t.x
            nrm.normalize()
            b = t.cross(nrm).normalized()
        prev_n = nrm
        frames.append((spine_pts[i], t, nrm, b))

    grid = []
    for i, (p, t, nrm, b) in enumerate(frames):
        u = i / max(1, n - 1)
        scale = 1.0 + (rib_amp * math.sin(2.0 * math.pi * rib_freq * u) if rib_freq > 0 else 0.0)
        rx_i = (rx(u) if callable(rx) else rx) * scale
        rz_i = (rz(u) if callable(rz) else rz) * scale
        row = []
        for k in range(n_ring):
            a = 2.0 * math.pi * k / n_ring
            row.append(p + nrm * (rx_i * math.cos(a)) + b * (rz_i * math.sin(a)))
        grid.append(row)

    verts = add_surface_grid(bm, grid, closed_u=True, closed_v=False, uv_scale=uv_scale)
    if cap_ends:
        uv_layer = bm.loops.layers.uv.verify()
        for end_ring, rev in ((verts[0], True), (verts[-1], False)):
            c = bm.verts.new(sum((v.co for v in end_ring), Vector()) / len(end_ring))
            for k in range(n_ring):
                k2 = (k + 1) % n_ring
                tri = (c, end_ring[k2], end_ring[k]) if rev else (c, end_ring[k], end_ring[k2])
                try:
                    f = bm.faces.new(tri)
                    f.smooth = True
                    for loop in f.loops:
                        loop[uv_layer].uv = (0.5, 0.5)
                except ValueError:
                    pass


def add_rounded_box(bm, center, half_size, rot_euler=(0, 0, 0), bevel_w=0.002, segs=2):
    """Add a clean beveled box into bm."""
    tmp = bmesh.new()
    bmesh.ops.create_cube(tmp, size=2.0)
    for v in tmp.verts:
        v.co.x *= half_size[0]
        v.co.y *= half_size[1]
        v.co.z *= half_size[2]
    if bevel_w > 0:
        bmesh.ops.bevel(tmp, geom=list(tmp.edges), offset=bevel_w, segments=segs, affect='EDGES', clamp_overlap=True)
    M = Matrix.Translation(center) @ Euler(rot_euler, 'XYZ').to_matrix().to_4x4()
    bmesh.ops.transform(tmp, matrix=M, verts=tmp.verts)
    uv_layer = bm.loops.layers.uv.verify()
    vmap = {v: bm.verts.new(v.co) for v in tmp.verts}
    for f in tmp.faces:
        try:
            nf = bm.faces.new([vmap[v] for v in f.verts])
            nf.smooth = True
            for loop in nf.loops:
                p = loop.vert.co
                loop[uv_layer].uv = (p.x * 8.0 + 0.5, p.z * 8.0 + 0.5)
        except ValueError:
            pass
    tmp.free()


def build_breather_variant(name, variant='M', mats=None):
    """Build all 5 material parts for variant 'M' (male), 'F' (female), or 'GO' (ground object)."""
    # Fit offsets: female face is ~3.5 mm shallower in +Y and back of skull is ~8 mm deeper in -Y
    face_dy = -0.0035 if variant == 'F' else 0.0
    back_dy = -0.0080 if variant == 'F' else 0.0
    head_sx = 0.985 if variant == 'F' else 1.0

    bms = {k: bmesh.new() for k in MATERIALS}

    # =========================================================================
    # 1. PANORAMIC CURVED VISOR LENS + SCULPTED BEZEL + BROW/CHEEK SEAL
    # =========================================================================
    # Visor wraps sleekly around the eyes: u in [-1, 1] left-to-right, v in [-1, 1] bottom-to-top
    # Use a smooth superellipse boundary so outer temple corners are clean aerodynamic arcs!
    def visor_contour(u, v):
        # Smoothly round the outer corners of (u, v) using superellipse mapping
        # Keep top/bottom flat across the eyes and gently curve the outer 22% into a rounded temple tip
        ang = u * math.radians(70.0)
        rx = 0.078 * head_sx
        ry = 0.056
        x = rx * math.sin(ang)
        y_arc = (0.083 + ry * math.cos(ang)) + face_dy
        # Sleek Star-Trek goggle silhouette: slightly taller over eye centers (|u|~0.42),
        # gently dipped at nose bridge (u=0) and smoothly rounded at outer temples (|u|->1)
        eye_bump = math.exp(-((abs(u) - 0.44) / 0.36) ** 2)
        nose_notch = 0.0070 * math.exp(-(u / 0.18) ** 2)
        temple_round = math.sqrt(max(0.08, 1.0 - 0.88 * (u ** 4)))
        z_top = 0.0675 + 0.0040 * eye_bump - 0.0040 * (u ** 2)
        z_bot = 0.0255 - 0.0035 * eye_bump + nose_notch + 0.0110 * (u ** 2)
        z_mid = 0.5 * (z_top + z_bot)
        z_half = 0.5 * (z_top - z_bot) * temple_round
        z = z_mid + z_half * v
        # Subtle spherical dome curvature in Y
        y = y_arc + 0.0045 * (1.0 - v * v) * (1.0 - 0.45 * u * u) - 0.0025 * max(0.0, v)
        return Vector((x, y, z))

    # Build the Visor glass lens (thin double-walled curved glass, ~2.2 mm thick)
    nu_v, nv_v = 41, 15
    vo_grid, vi_grid = [], []
    for iv in range(nv_v):
        v = -1.0 + 2.0 * iv / (nv_v - 1)
        ro, ri = [], []
        for iu in range(nu_v):
            u = -1.0 + 2.0 * iu / (nu_v - 1)
            p = visor_contour(u, v)
            ang = u * math.radians(70.0)
            nrm = Vector((math.sin(ang), math.cos(ang), 0.12 * v)).normalized()
            ro.append(p)
            ri.append(p - nrm * 0.0022)
        vo_grid.append(ro)
        vi_grid.append(ri)
    add_thick_shell(bms['Visor'], vo_grid, vi_grid, closed_u=False, uv_scale=(0.60, 0.60), uv_offset=(0.20, 0.20))

    # Sculpted chamfered visor bezel frame wrapping around the smooth perimeter of the visor
    perim_u, perim_v = [], []
    n_tb, n_lr = 36, 10
    for i in range(n_tb):
        perim_u.append(-1.0 + 2.0 * i / n_tb)
        perim_v.append(1.0)
    for i in range(n_lr):
        perim_u.append(1.0)
        perim_v.append(1.0 - 2.0 * i / n_lr)
    for i in range(n_tb):
        perim_u.append(1.0 - 2.0 * i / n_tb)
        perim_v.append(-1.0)
    for i in range(n_lr):
        perim_u.append(-1.0)
        perim_v.append(-1.0 + 2.0 * i / n_lr)

    bezel_pts = [visor_contour(u, v) for u, v in zip(perim_u, perim_v)]
    for _ in range(3):
        n_p = len(bezel_pts)
        bezel_pts = [0.22 * bezel_pts[(i - 1) % n_p] + 0.56 * bezel_pts[i] + 0.22 * bezel_pts[(i + 1) % n_p] for i in range(n_p)]

    bezel_prof = [
        (0.0040,  0.0032),   # front outer chamfer
        (0.0054,  0.0004),   # outer ridge
        (0.0046, -0.0070),   # outer rear edge
        (-0.0012, -0.0080),  # inner rear lip
        (-0.0020,  0.0015),  # inner glass seat
        (0.0012,  0.0036),   # front inner lip
    ]
    n_p = len(bezel_pts)
    bezel_grid = []
    seal_grid = []
    # Generous contoured rubber gasket extending smoothly back to hug brow, temples, and cheekbones watertight
    seal_prof = [
        (0.0036, -0.0055),
        (0.0024, -0.0175),
        (-0.0028, -0.0200),
        (-0.0032, -0.0065),
    ]
    for i in range(n_p):
        p = bezel_pts[i]
        u, v = perim_u[i], perim_v[i]
        tang = (bezel_pts[(i + 1) % n_p] - bezel_pts[(i - 1) % n_p]).normalized()
        ang = u * math.radians(70.0)
        fwd = Vector((math.sin(ang), math.cos(ang), 0.08 * v)).normalized()
        out = tang.cross(fwd).normalized()
        if out.dot(p - Vector((0.0, 0.10, 0.046))) < 0:
            out = -out
        bezel_grid.append([p + out * a + fwd * b for a, b in bezel_prof])
        # Deeper seal at outer temples & upper cheeks so zero light leaks behind visor in side view
        seal_depth = 1.0 + 0.35 * max(0.0, v) + 0.55 * (abs(u) ** 1.5)
        seal_grid.append([p + out * a + fwd * (b * seal_depth) for a, b in seal_prof])

    add_surface_grid(bms['Frame'], bezel_grid, closed_u=True, closed_v=True, uv_scale=(2.0, 6.0))
    add_surface_grid(bms['Seal'], seal_grid, closed_u=True, closed_v=True, uv_scale=(2.0, 6.0))

    # =========================================================================
    # 2. SCULPTED AERODYNAMIC NOSE & MOUTH RESPIRATOR COWLING
    # =========================================================================
    # Smoothly merges under the visor bridge, clears nose tip (+0.136) and mouth (+0.123),
    # tucks neatly at upper chin (z=-0.062) without looking bulky.
    # Parameterize: s in [0, 1] top (z=+0.032) to bottom (z=-0.062); t in [-1, 1] left-to-right.
    # Station table: (z, front_y, half_width_x, back_y, ridge_sharpness)
    stations = [
        ( 0.031, 0.142, 0.044, 0.108, 0.45),  # meets visor nose bridge
        ( 0.020, 0.149, 0.050, 0.100, 0.55),  # upper nose
        ( 0.008, 0.153, 0.056, 0.092, 0.50),  # nose tip peak (+17mm clearance over male nose!)
        (-0.008, 0.153, 0.060, 0.088, 0.40),  # philtrum / cheek flare
        (-0.026, 0.149, 0.058, 0.088, 0.32),  # mouth / manifold zone
        (-0.044, 0.142, 0.050, 0.092, 0.25),  # lower lip
        (-0.058, 0.132, 0.040, 0.098, 0.18),  # chin taper
        (-0.067, 0.118, 0.030, 0.104, 0.10),  # under-chin tuck
    ]
    # Interpolate stations smoothly
    n_sv = 22
    n_su = 29
    cowl_out, cowl_in = [], []
    seal_cowl_out, seal_cowl_in = [], []

    def interp_station(s):
        idx_f = s * (len(stations) - 1)
        i0 = min(len(stations) - 2, int(idx_f))
        f = idx_f - i0
        # smoothstep blend
        f2 = f * f * (3.0 - 2.0 * f)
        a, b = stations[i0], stations[i0 + 1]
        return tuple(a[k] * (1.0 - f2) + b[k] * f2 for k in range(5))

    for iv in range(n_sv):
        s = iv / (n_sv - 1)
        z_st, fy, hw, by, sharp = interp_station(s)
        fy += face_dy
        by += face_dy
        hw *= head_sx
        row_o, row_i = [], []
        for iu in range(n_su):
            u = -1.0 + 2.0 * iu / (n_su - 1)
            au = abs(u)
            ang = u * (math.pi * 0.50)
            x = hw * math.sin(ang)
            # Sleek faceted-yet-smooth aero nose ridge
            c = math.cos(ang)
            ridge = (1.0 - sharp) * (c ** 1.15) + sharp * (c ** 1.8)
            y = by + (fy - by) * ridge
            # Slight downward droop on the sides where cowling meets cheeks
            z = z_st - 0.004 * (au ** 2) * (1.0 - s)
            p = Vector((x, y, z))
            # Outward normal approximation
            nrm = Vector((math.sin(ang) * 0.85, max(0.25, math.cos(ang)), -0.25 * (s - 0.35))).normalized()
            row_o.append(p)
            row_i.append(p - nrm * 0.0032)
        cowl_out.append(row_o)
        cowl_in.append(row_i)

    add_thick_shell(bms['Frame'], cowl_out, cowl_in, closed_u=False, uv_scale=(1.5, 1.5))

    # Soft rubber cheek/chin face-seal skirt extending inward from the rear edge of the cowling (iu=0 and iu=-1)
    for side_idx, sign in ((0, -1.0), (-1, 1.0)):
        g_o, g_i = [], []
        for iv in range(n_sv):
            p_edge = cowl_out[iv][side_idx]
            p_in = cowl_in[iv][side_idx]
            back_dir = Vector((-sign * 0.35, -0.92, 0.0)).normalized()
            g_o.append([p_edge, p_edge + back_dir * 0.009, p_edge + back_dir * 0.015 - Vector((sign * 0.004, 0, 0))])
            g_i.append([p_in, p_in + back_dir * 0.008, p_in + back_dir * 0.013 - Vector((sign * 0.004, 0, 0))])
        add_thick_shell(bms['Seal'], g_o, g_i, closed_u=False, uv_scale=(0.5, 1.5))

    # Central brushed-titanium intake/recirculation front grille plate & vertical spine accent
    grille_z = -0.025
    grille_y = 0.150 + face_dy
    # Sculpted vertical bridge trim over nose: terminates cleanly at top of circular valve!
    bridge_pts = eval_catmull_rom([
        Vector((0.0, 0.143 + face_dy, 0.032)),
        Vector((0.0, 0.1532 + face_dy, 0.012)),
        Vector((0.0, 0.1532 + face_dy, -0.002)),
        Vector((0.0, 0.1512 + face_dy, -0.011)),
    ], 16)
    add_swept_tube(bms['Tanks'], bridge_pts, rx=0.0048, rz=0.0026, n_ring=10, cap_ends=True, up_hint=Vector((0, 1, 0)))

    # Circular brushed-metal central rebreather manifold valve ring + 3 centered louver slats
    valve_xf = Matrix.Translation(Vector((0.0, grille_y - 0.001, grille_z))) @ Euler((math.radians(-78.0), 0.0, 0.0), 'XYZ').to_matrix().to_4x4()
    valve_prof = [
        (0.000, -0.002),
        (0.0155, -0.002),
        (0.0165,  0.0025),
        (0.0145,  0.0055),
        (0.0115,  0.0058),
        (0.0108,  0.0028),
        (0.000,   0.0028),
    ]
    add_lathe(bms['Tanks'], valve_prof, valve_xf, n_seg=28)
    # Inner dark core inside valve
    core_prof = [(0.000, 0.0026), (0.0108, 0.0026), (0.0105, 0.0042), (0.000, 0.0042)]
    add_lathe(bms['Frame'], core_prof, valve_xf, n_seg=24)
    # 3 crisp horizontal titanium vent bars placed in exact valve_xf local space (dead-center!)
    for ly in (-0.0050, 0.0, 0.0050):
        bw = math.sqrt(max(0.00001, 0.0106 ** 2 - ly ** 2))
        bar_c = valve_xf @ Vector((0.0, ly, 0.0044))
        add_rounded_box(bms['Tanks'], bar_c, (bw, 0.0012, 0.0011),
                        rot_euler=(math.radians(12.0), 0.0, 0.0), bevel_w=0.00035, segs=1)

    # =========================================================================
    # 3. TWIN COMPACT SIDE O2 RECYCLING MICRO-TANKS (STAR TREK SIGNATURE LOOK)
    # =========================================================================
    for sign in (-1.0, 1.0):
        p_front = Vector((sign * 0.056 * head_sx, 0.118 + face_dy, -0.036))
        p_rear  = Vector((sign * 0.082 * head_sx, 0.056 + face_dy, -0.016))
        axis = (p_rear - p_front)
        L = axis.length
        z_dir = axis.normalized()
        x_dir = Vector((0, 0, 1)).cross(z_dir).normalized()
        y_dir = z_dir.cross(x_dir).normalized()
        R_tank = Matrix((
            (x_dir.x, y_dir.x, z_dir.x, 0.0),
            (x_dir.y, y_dir.y, z_dir.y, 0.0),
            (x_dir.z, y_dir.z, z_dir.z, 0.0),
            (0.0,     0.0,     0.0,     1.0),
        ))
        tank_xf = Matrix.Translation(p_front) @ R_tank

        # Brushed titanium pressure cylinder with hemispherical domes & fine scrubber cooling grooves
        R_cyl = 0.0122
        prof = []
        for k in range(7):
            a = k / 6.0 * (math.pi * 0.5)
            prof.append((R_cyl * math.sin(a), -0.008 + 0.008 * (1.0 - math.cos(a))))
        # Front glowing status groove (z=0.006..0.0105) cleanly visible ahead of front clamp!
        prof.extend([
            (R_cyl, 0.0055),
            (R_cyl * 0.89, 0.0065),
            (R_cyl * 0.89, 0.0108),
            (R_cyl, 0.0118),
        ])
        # Mid-body with 4 subtle machined scrubber/heat-exchanger ribs
        z_cur = 0.022
        for _ in range(4):
            prof.extend([
                (R_cyl, z_cur),
                (R_cyl * 0.93, z_cur + 0.0012),
                (R_cyl * 0.93, z_cur + 0.0032),
                (R_cyl, z_cur + 0.0044),
            ])
            z_cur += 0.0066
        # Rear body to dome
        prof.append((R_cyl, L - 0.006))
        for k in range(1, 7):
            a = k / 6.0 * (math.pi * 0.5)
            prof.append((R_cyl * math.cos(a), (L - 0.006) + 0.009 * math.sin(a)))
        add_lathe(bms['Tanks'], prof, tank_xf, n_seg=28, uv_scale=(2.0, 2.0))

        # Two machined dark anodized clamp rings hugging the micro-tank (clear of front LED ring!)
        for z_ring in (0.0165, L - 0.0145):
            r_in = R_cyl * 0.97
            r_out = R_cyl + 0.0024
            ring_prof = [
                (r_in,  z_ring - 0.0038),
                (r_out, z_ring - 0.0030),
                (r_out, z_ring + 0.0030),
                (r_in,  z_ring + 0.0038),
            ]
            add_lathe(bms['Frame'], ring_prof, tank_xf, n_seg=24)

        # Sleek dark composite mounting strut bridging the front clamp ring cleanly into the cowling cheek
        p_clamp_f = tank_xf @ Vector((0.0, 0.0, 0.0165))
        p_cheek_f = Vector((sign * 0.044 * head_sx, 0.114 + face_dy, -0.030))
        strut_pts = eval_catmull_rom([p_cheek_f, 0.5 * (p_cheek_f + p_clamp_f) + Vector((0, 0.003, 0.001)), p_clamp_f], 8)
        add_swept_tube(bms['Frame'], strut_pts, rx=0.0045, rz=0.0065, n_ring=10, cap_ends=True)

        # Curved corrugated dark-rubber O2 recirculation micro-hose from front tank nozzle into central chin manifold!
        p_noz = tank_xf @ Vector((0.0, 0.0, -0.005))
        hose_pts = eval_catmull_rom([
            p_noz,
            Vector((sign * 0.044 * head_sx, 0.136 + face_dy, -0.040)),
            Vector((sign * 0.026 * head_sx, 0.145 + face_dy, -0.036)),
            Vector((sign * 0.012 * head_sx, 0.147 + face_dy, -0.027)),
        ], 18)
        add_swept_tube(bms['Seal'], hose_pts, rx=0.0044, rz=0.0044, n_ring=12, cap_ends=True, rib_amp=0.12, rib_freq=9.0)

        # Subtle futuristic cyan/teal O2 status glow ring nestled cleanly in the visible front groove!
        glow_prof = [
            (R_cyl * 0.90, 0.0068),
            (R_cyl * 1.01, 0.0072),
            (R_cyl * 1.01, 0.0102),
            (R_cyl * 0.90, 0.0106),
        ]
        add_lathe(bms['Glow'], glow_prof, tank_xf, n_seg=24)

    # Tiny recessed cyan/teal brow telemetry micro-bar at top center of visor bezel
    add_rounded_box(bms['Glow'],
                    Vector((0.0, 0.1385 + face_dy, 0.0705)),
                    (0.0075, 0.0018, 0.0013), rot_euler=(math.radians(-10.0), 0, 0), bevel_w=0.0004, segs=1)

    # =========================================================================
    # 4. SLIM ERGONOMIC TEMPLE ARMS & SPLIT REAR HEAD STRAP (CONNECTED & SNUG!)
    # =========================================================================
    rear_y = -0.085 + back_dy
    occ_grid_o, occ_grid_i = [], []
    for iv in range(7):
        v = -1.0 + 2.0 * iv / 6.0
        ro, ri = [], []
        for iu in range(13):
            u = -1.0 + 2.0 * iu / 12.0
            ang = u * math.radians(30.0)
            x = 0.058 * head_sx * math.sin(ang)
            y = rear_y + 0.022 * (1.0 - math.cos(ang)) + 0.004 * (v * v)
            z = 0.036 + 0.024 * v * (1.0 - 0.22 * u * u)
            p = Vector((x, y, z))
            nrm = Vector((math.sin(ang) * 0.6, -math.cos(ang), 0.15 * v)).normalized()
            ro.append(p + nrm * 0.0035)
            ri.append(p - nrm * 0.0015)
        occ_grid_o.append(ro)
        occ_grid_i.append(ri)
    add_thick_shell(bms['Frame'], occ_grid_o, occ_grid_i, closed_u=False, uv_scale=(1.0, 1.0))

    for sign in (-1.0, 1.0):
        # Anchor directly INTO the outer temple corner of the visor bezel (ZERO GAP!)
        p_visor_corner = visor_contour(sign * 0.96, 0.08)
        p_hinge = p_visor_corner + Vector((sign * 0.003, -0.007, 0.001))

        # Sculpted metallic temple hinge buckle seated directly on the outer visor edge
        add_rounded_box(bms['Frame'],
                        p_hinge,
                        (0.0048, 0.0115, 0.0092),
                        rot_euler=(math.radians(8.0), 0.0, sign * math.radians(-24.0)),
                        bevel_w=0.0018, segs=2)
        add_rounded_box(bms['Tanks'],
                        p_hinge + Vector((sign * 0.0036, -0.001, 0.0)),
                        (0.0016, 0.0072, 0.0030),
                        rot_euler=(math.radians(8.0), 0.0, sign * math.radians(-24.0)),
                        bevel_w=0.0005, segs=1)

        # Upper temple strap: starts inside the hinge, hugs temple cleanly ABOVE ear, hugs skull to rear pad!
        up_strap = eval_catmull_rom([
            p_visor_corner + Vector((0.0, -0.002, 0.0)),
            p_hinge + Vector((sign * 0.002, -0.012, 0.004)),
            Vector((sign * 0.079 * head_sx,  0.048 + face_dy * 0.4, 0.059)),
            Vector((sign * 0.080 * head_sx,  0.008, 0.064)),                  # hugs skull above ear
            Vector((sign * 0.072 * head_sx, -0.036 + back_dy * 0.5, 0.058)),
            Vector((sign * 0.049 * head_sx, -0.072 + back_dy, 0.050)),
            Vector((sign * 0.022 * head_sx,  rear_y + 0.003, 0.047)),
        ], 28)
        add_swept_tube(bms['Seal'], up_strap, rx=0.0025, rz=0.0070, n_ring=12, cap_ends=True)

        # Lower cheek retention strap: from rear canister dome, hugs snugly below ear up into rear occiput pad!
        lo_strap = eval_catmull_rom([
            Vector((sign * 0.080 * head_sx,  0.056 + face_dy, -0.016)),
            Vector((sign * 0.075 * head_sx,  0.020 + face_dy * 0.3, -0.023)),
            Vector((sign * 0.067 * head_sx, -0.018 + back_dy * 0.3, -0.020)),  # snug under earlobe
            Vector((sign * 0.054 * head_sx, -0.058 + back_dy * 0.8,  0.004)),
            Vector((sign * 0.024 * head_sx,  rear_y + 0.004, 0.024)),
        ], 26)
        add_swept_tube(bms['Seal'], lo_strap, rx=0.0024, rz=0.0054, n_ring=10, cap_ends=True)

    # Recalculate outward normals cleanly for every bmesh
    for k, bm in bms.items():
        bmesh.ops.recalc_face_normals(bm, faces=bm.faces)

    # For Ground Object ('GO'), recenter and orient upright/slightly tilted on z=0 facing -Y (inventory preview)
    if variant == 'GO':
        # Rotate 180 deg around Z so face points toward -Y (Starfield inventory camera faces +Y -> sees front!),
        # and pitch back ~18 deg so it rests naturally on the rear straps and lower chin/tanks.
        R_go = Euler((math.radians(-14.0), 0.0, math.radians(180.0)), 'XYZ').to_matrix().to_4x4()
        all_pts = []
        for bm in bms.values():
            bmesh.ops.transform(bm, matrix=R_go, verts=bm.verts)
            for v in bm.verts:
                all_pts.append(v.co.copy())
        pts_arr = np.array([[p.x, p.y, p.z] for p in all_pts])
        cx = 0.5 * (pts_arr[:, 0].min() + pts_arr[:, 0].max())
        cy = 0.5 * (pts_arr[:, 1].min() + pts_arr[:, 1].max())
        zmin = pts_arr[:, 2].min()
        T_go = Matrix.Translation(Vector((-cx, -cy, -zmin)))
        for bm in bms.values():
            bmesh.ops.transform(bm, matrix=T_go, verts=bm.verts)

    # Convert bmeshes into Blender objects in a dedicated collection, and extract arrays for Starfield .mesh export
    col = bpy.data.collections.new(name)
    bpy.context.scene.collection.children.link(col)
    objs = {}
    exported = {}
    for part_name, bm in bms.items():
        me = bpy.data.meshes.new(f'{name}_{part_name}')
        bm.to_mesh(me)
        bm.free()
        me.update()
        # Smooth shading
        for p in me.polygons:
            p.use_smooth = True
        obj = bpy.data.objects.new(f'{name}_{part_name}', me)
        if mats and part_name in mats:
            obj.data.materials.append(mats[part_name])
        col.objects.link(obj)
        objs[part_name] = obj

        # Extract triangulated vertex/uv/normal arrays (splitting verts at UV seams)
        me.calc_loop_triangles()
        uv_data = me.uv_layers[0].data if me.uv_layers else None
        verts, uvs, norms, tris = [], [], [], []
        vcache = {}
        for lt in me.loop_triangles:
            tri = []
            for li in lt.loops:
                vi = me.loops[li].vertex_index
                uv = (float(uv_data[li].uv[0]), float(1.0 - uv_data[li].uv[1])) if uv_data else (0.0, 0.0)
                key = (vi, round(uv[0], 5), round(uv[1], 5))
                idx = vcache.get(key)
                if idx is None:
                    idx = len(verts)
                    vcache[key] = idx
                    co = me.vertices[vi].co
                    no = me.vertices[vi].normal
                    verts.append((float(co.x), float(co.y), float(co.z)))
                    uvs.append(uv)
                    norms.append((float(no.x), float(no.y), float(no.z)))
                tri.append(idx)
            tris.append(tri)
        exported[f'{part_name}_pos'] = np.array(verts, dtype=np.float32)
        exported[f'{part_name}_uv'] = np.array(uvs, dtype=np.float32)
        exported[f'{part_name}_nor'] = np.array(norms, dtype=np.float32)
        exported[f'{part_name}_tris'] = np.array(tris, dtype=np.int32)
        print(f'  [{variant}] {part_name:6s}: {len(verts):5d} verts, {len(tris):5d} tris')

    np.savez(OUT / f'breather_{variant}.npz', **exported)
    return col, objs


def load_obj_mesh(path, name, color=(0.74, 0.58, 0.48, 1.0)):
    verts, faces = [], []
    with open(path, 'r') as f:
        for line in f:
            if line.startswith('v '):
                _, x, y, z = line.split()[:4]
                verts.append((float(x), float(y), float(z)))
            elif line.startswith('f '):
                idx = [int(tok.split('/')[0]) - 1 for tok in line.split()[1:]]
                faces.append(tuple(idx))
    me = bpy.data.meshes.new(name)
    me.from_pydata(verts, [], faces)
    for p in me.polygons:
        p.use_smooth = True
    me.update()
    obj = bpy.data.objects.new(name, me)
    m = bpy.data.materials.new(name + '_mat')
    m.use_nodes = True
    bsdf = m.node_tree.nodes['Principled BSDF']
    bsdf.inputs['Base Color'].default_value = color
    bsdf.inputs['Roughness'].default_value = 0.55
    obj.data.materials.append(m)
    return obj


def render_previews(col_m, col_f, col_go):
    scratch = Path(r'C:\Users\ivanr\.gemini\antigravity-cli\brain\29da298d-e354-448d-8bac-378fcd218e00\scratch')
    ref = scratch / 'vanilla_ref'
    scene = bpy.context.scene
    scene.render.engine = 'CYCLES'
    scene.cycles.samples = 48
    scene.cycles.use_denoising = True
    scene.render.resolution_x, scene.render.resolution_y = 768, 768

    world = bpy.data.worlds.new('studio')
    scene.world = world
    world.use_nodes = True
    bg = world.node_tree.nodes['Background']
    bg.inputs[0].default_value = (0.16, 0.20, 0.26, 1.0)
    bg.inputs[1].default_value = 0.85

    # Studio 3-point lighting
    for lname, loc, energy, size, col in [
        ('Key',  (0.6, 0.9, 0.6), 45.0, 0.5, (1.0, 0.98, 0.95)),
        ('Fill', (-0.7, 0.7, 0.2), 18.0, 0.7, (0.75, 0.88, 1.0)),
        ('Rim',  (-0.3, -0.8, 0.5), 25.0, 0.4, (0.85, 0.95, 1.0)),
    ]:
        ld = bpy.data.lights.new(lname, 'AREA')
        ld.energy = energy; ld.size = size; ld.color = col
        lo = bpy.data.objects.new(lname, ld)
        lo.location = loc
        lo.rotation_euler = (Vector((0, 0.04, 0.01)) - Vector(loc)).to_track_quat('-Z', 'Y').to_euler()
        scene.collection.objects.link(lo)

    cam_d = bpy.data.cameras.new('cam'); cam_d.lens = 65.0
    cam = bpy.data.objects.new('cam', cam_d)
    scene.collection.objects.link(cam)
    scene.camera = cam

    def set_vis(active_cols):
        for c in (col_m, col_f, col_go):
            hide = c not in active_cols
            c.hide_render = hide
            c.hide_viewport = hide

    def snap(out_png, eye, tgt):
        cam.location = eye
        cam.rotation_euler = (Vector(tgt) - Vector(eye)).to_track_quat('-Z', 'Y').to_euler()
        scene.render.filepath = str(out_png)
        bpy.ops.render.render(write_still=True)

    # Render Male on MaleHead
    mh = load_obj_mesh(ref / 'male_head_apparel.obj', 'RefMaleHead')
    scene.collection.objects.link(mh)
    set_vis({col_m})
    snap(scratch / 'preview_male_34.png',    (0.32, 0.42, 0.12), (0.0, 0.05, 0.01))
    snap(scratch / 'preview_male_front.png', (0.00, 0.52, 0.03), (0.0, 0.05, 0.01))
    snap(scratch / 'preview_male_side.png',  (0.50, 0.04, 0.03), (0.0, 0.03, 0.01))
    snap(scratch / 'preview_male_back.png',  (-0.28, -0.44, 0.14), (0.0, 0.00, 0.02))
    mh.hide_render = True; mh.hide_viewport = True

    # Render Female on FemaleHead
    fh = load_obj_mesh(ref / 'female_head_apparel.obj', 'RefFemaleHead', color=(0.76, 0.60, 0.51, 1.0))
    scene.collection.objects.link(fh)
    set_vis({col_f})
    snap(scratch / 'preview_female_34.png',   (0.32, 0.42, 0.12), (0.0, 0.05, 0.01))
    snap(scratch / 'preview_female_side.png', (0.50, 0.04, 0.03), (0.0, 0.03, 0.01))
    fh.hide_render = True; fh.hide_viewport = True

    # Render Ground Object (inventory preview angle: camera looking from -Y toward +Y!)
    set_vis({col_go})
    snap(scratch / 'preview_go.png', (0.28, -0.38, 0.22), (0.0, 0.0, 0.07))


def main():
    do_render = '--render' in sys.argv
    bpy.ops.wm.read_factory_settings(use_empty=True)
    mats = make_blender_materials()
    col_m, _ = build_breather_variant('PD_Breather_M', 'M', mats)
    col_f, _ = build_breather_variant('PD_Breather_F', 'F', mats)
    col_go, _ = build_breather_variant('PD_Breather_GO', 'GO', mats)
    bpy.ops.wm.save_as_mainfile(filepath=str(OUT / 'PD_Breather.blend'))
    print(f'Saved {OUT / "PD_Breather.blend"}')
    if do_render:
        render_previews(col_m, col_f, col_go)


if __name__ == '__main__':
    main()
