"""Build PlayerDiving's art assets into player_diving/stage/Data:

    textures/playerdiving/caustics_color.dds   tileable caustic gobo, 1024x1024 BC1_UNORM_SRGB + mips (as vanilla gobos)
    -> 'PlayerDiving - Textures.ba2'            (Archive2; loose DDS rendered black for other mods of the user)
    meshes/playerdiving/causticsaddon.nif      art object: root + BSValueNode 'AddOnNode<ADDON_INDEX>' (value = index),
                                               where the engine spawns ADDN PD_CausticsAddOn's light

Caustics are simulated, not drawn: light refracted by a periodic wavy water surface (height field from band-limited
noise on a torus) is splatted onto a floor plane; the photon density is the caustic network. Periodic everywhere,
so the texture tiles.

Run with the Dogs & Cats env (PyNifly + numpy + PIL):
  C:/shared/Starfield/dogs_n_cats/tools/_mocap_env/Scripts/python.exe player_diving/tools/build_assets.py
"""
import hashlib
import json
import shutil
import subprocess
import sys
from pathlib import Path

import numpy as np
from PIL import Image

ROOT = Path(__file__).resolve().parents[1]
GAME = Path(json.loads((ROOT / 'config' / 'paths.json').read_text(encoding='utf-8'))['game_root'])
BUILD = ROOT / 'build'
STAGE = ROOT / 'stage' / 'Data'
XTEXCONV = GAME / 'Tools/AssetWatcher/Plugins/Starfield/xtexconv.exe'
ARCHIVE2 = GAME / 'Tools/Archive2/Archive2.exe'
sys.path.insert(0, r'C:/shared/Starfield/dogs_n_cats/tools/vendor/addons/io_scene_nifly')
sys.path.insert(0, str(ROOT.parent / 'ScreenSFSEPlugin' / 'tools'))

LIGHT_HEIGHT = 5.0          # metres above the actor root
ADDON_INDEX = 9101          # must match ADDN PD_CausticsAddOn DATA (tools/build_plugin.py)
TEXTURE = 'textures/playerdiving/caustics_color.dds'
NIF = 'meshes/playerdiving/causticsaddon.nif'
ARCHIVE = 'PlayerDiving - Textures.ba2'
SIZE = 1024


def periodic_noise(n, kmin, kmax, slope, rng):
    """Band-limited random field on an n x n torus (periodic by construction)."""
    k = np.fft.fftfreq(n) * n
    kx, ky = np.meshgrid(k, k, indexing='xy')
    kk = np.hypot(kx, ky)
    amp = np.where((kk >= kmin) & (kk <= kmax), (kk + 1e-9) ** (-slope), 0.0)
    phase = rng.uniform(0, 2 * np.pi, (n, n))
    return np.real(np.fft.ifft2(amp * np.exp(1j * phase)))


def caustics(n=SIZE, seed=7, oversample=3, displacement=0.035, kmax=7):
    rng = np.random.default_rng(seed)
    h = periodic_noise(n, 2, kmax, 2.0, rng) + 0.15 * periodic_noise(n, kmax, 2 * kmax, 1.5, rng)
    h /= np.abs(h).max()
    gx = np.real(np.fft.ifft2(np.fft.fft2(h) * 1j * 2 * np.pi * np.fft.fftfreq(n)[None, :]))   # exact periodic gradient
    gy = np.real(np.fft.ifft2(np.fft.fft2(h) * 1j * 2 * np.pi * np.fft.fftfreq(n)[:, None]))
    # photons: oversampled source positions, displaced along the surface slope (thin-lens refraction to a floor)
    m = n * oversample
    sx, sy = np.meshgrid(np.arange(m) / oversample, np.arange(m) / oversample, indexing='xy')
    ix, iy = (sx.astype(int) % n), (sy.astype(int) % n)
    strength = displacement * n / max(np.abs(gx).max(), np.abs(gy).max())   # max displacement, share of tile
    px = (sx + strength * gx[iy, ix]) % n
    py = (sy + strength * gy[iy, ix]) % n
    acc = np.zeros((n, n))
    x0, y0 = np.floor(px).astype(int), np.floor(py).astype(int)
    fx, fy = px - x0, py - y0
    for dx, dy, w in ((0, 0, (1 - fx) * (1 - fy)), (1, 0, fx * (1 - fy)), (0, 1, (1 - fx) * fy), (1, 1, fx * fy)):
        np.add.at(acc, ((y0 + dy) % n, (x0 + dx) % n), w)
    # slight periodic blur (sun disc is not a point source), then a filmic curve: dim field, bright filaments
    k = np.fft.fftfreq(n)
    blur = np.exp(-(k[None, :] ** 2 + k[:, None] ** 2) * (2 * np.pi * 1.6) ** 2 / 2)
    acc = np.real(np.fft.ifft2(np.fft.fft2(acc) * blur))
    acc /= acc.mean()
    f = np.clip((acc - 0.7) / 1.8, 0, 1) ** 0.9
    return 0.18 + 0.82 * f


def build_texture():
    img = caustics()
    png = BUILD / 'caustics_color.png'
    png.parent.mkdir(parents=True, exist_ok=True)
    rgb = (np.stack([img] * 3, -1) * 255 + 0.5).astype(np.uint8)
    Image.fromarray(rgb).save(png)
    Image.fromarray(np.tile(rgb, (2, 2, 1))).resize((1024, 1024)).save(BUILD / 'caustics_tiled_preview.png')
    out = BUILD / 'textures' / Path(TEXTURE).parent
    out.mkdir(parents=True, exist_ok=True)
    r = subprocess.run([str(XTEXCONV), '-nologo', '-y', '-f', 'BC1_UNORM_SRGB', '-m', '0', '-srgb', '-o', str(out),
                        str(png)], capture_output=True, text=True)
    if r.returncode:
        raise RuntimeError(r.stdout + r.stderr)
    produced = out / 'caustics_color.dds'
    raw = produced.read_bytes()
    assert raw[84:88] == b'DX10' and int.from_bytes(raw[128:132], 'little') == 72, 'expected BC1_UNORM_SRGB (72)'
    return produced


def build_nif():
    from pyn.nifdefs import BSValueNodeBuf
    from pyn.pynifly import NifFile
    dest = STAGE / NIF
    dest.parent.mkdir(parents=True, exist_ok=True)
    nif = NifFile()
    nif.initialize('SF', str(dest), 'NiNode', 'PD_CausticsAddOn')
    from pyn.structs import MATRIX3, VECTOR3
    buf = BSValueNodeBuf()
    # The light's spot axis is the node's +X (first in-game test: it shone sideways along the ground at foot
    # height). Lift it LIGHT_HEIGHT above the actor and turn it 90 degrees about Y so +X points down (-Z).
    buf.transform.translation = VECTOR3(0, 0, LIGHT_HEIGHT)
    buf.transform.rotation = MATRIX3((0, 0, 1), (0, 1, 0), (-1, 0, 0))
    buf.value = ADDON_INDEX
    buf.valueNodeFlags = 0
    nif.add_block(f'AddOnNode{ADDON_INDEX}', buf, parent=nif.rootNode)
    nif.save()
    check = NifFile(str(dest))
    node = check.nodes.get(f'AddOnNode{ADDON_INDEX}')
    assert node is not None and node.blockname == 'BSValueNode' and node.properties.value == ADDON_INDEX
    return dest


def build_archive(dds):
    from ba2 import Archive
    work = BUILD / 'archive'
    shutil.rmtree(work, ignore_errors=True)
    inputs = work / 'input'
    (inputs / Path(TEXTURE).parent).mkdir(parents=True)
    shutil.copy2(dds, inputs / TEXTURE)
    output = work / ARCHIVE
    for cmd in ([str(ARCHIVE2), str(inputs), '-create=' + str(output), '-root=' + str(inputs), '-format=DDS',
                 '-compression=None'],):
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
        if r.returncode:
            raise RuntimeError(r.stdout + r.stderr)
    archive = Archive(output)
    assert archive.kind == b'DX10' and set(archive.members) == {TEXTURE}, archive.members
    assert archive.read(TEXTURE)[148:] == dds.read_bytes()[148:], 'archive round trip differs'
    STAGE.mkdir(parents=True, exist_ok=True)
    shutil.copy2(output, STAGE / ARCHIVE)
    return STAGE / ARCHIVE


def main():
    dds = build_texture()
    nif = build_nif()
    ba2 = build_archive(dds)
    for p in (dds, nif, ba2):
        print(f'{p}  {p.stat().st_size} bytes  sha256 {hashlib.sha256(p.read_bytes()).hexdigest()[:16]}')
    print('preview:', BUILD / 'caustics_tiled_preview.png')


if __name__ == '__main__':
    main()
