# Caustic light (removed 2026-11-16): how to rebuild it

A moving caustic pattern projected by a real engine light that the DLL attaches to the player. It worked (confirmed in
game 2026-11-15/16), but as an underwater effect it read as "a lit spot that follows you", below the quality of the
water shader, so it was removed. As a **power/ability effect** (a Starborn-style glow, a magic aura, a "water
blessing") it looks good, which is why this recipe is kept.

**Exact code:** git tag `caustics-light` (commit `ae93ed9`) in this repo: `src/underwater_fx.cpp` (attach, find,
aim, animate), `tools/build_plugin.py` (`add_caustics`), `tools/build_assets.py` (texture + NIF + BA2),
`tools/mod.py` (installs the BA2 and the loose NIF). `git show caustics-light:tools/build_assets.py` and so on.

## The chain

```
SPEL ability (optional)            not needed when the DLL applies the art itself
  MGEF  hit art = ARTO             (clone of 0x16A7C without VMAD/FULL/CTDA; DATA+36 = the ARTO)
ARTO PD_CausticsArt                MODL PlayerDiving\CausticsAddOn.nif
  NIF root NiNode 'PD_CausticsAddOn'
    BSValueNode 'AddOnNode9101'    value 9101 = the ADDN index; translation (0,0,5); rotation turns +X to -Z
ADDN PD_CausticsAddOn              index 9101, LNAM = the LIGH
LIGH PD_CausticsLight              clone of vanilla 0x472D4; NAM0 = the gobo texture; DAT2 patched:
                                   radius 20 m, colour 0xFFFFFF, falloff 1, spot cone 120 degrees, DAT2+44 = 20
Texture  Textures\PlayerDiving\Caustics_color.dds   1024x1024 BC1_UNORM_SRGB + mips, tileable, in
                                   "PlayerDiving - Textures.ba2" (Archive2, general archive)
```

The engine spawns the ADDN's light at any `AddOnNode<index>` BSValueNode in a loaded NIF, so an art object whose
NIF carries that node becomes a light with a projected gobo.

## Attaching it (DLL, main thread)

- `ApplyArtObject` = Address Library **38092** (0x140359390; what Papyrus `VisualEffect.Play` calls; in Starfield
  ARTO *is* Papyrus VisualEffect). Declare **8 arguments**: `(ref, art, -1.0f /*until stopped*/, nullptr /*facing*/,
  false, false, nullptr, nullptr)`. It writes its 7th argument's home slot; with 6 declared it trampled the caller.
  Returns the temp effect (or null).
- The art's 3D loads asynchronously: ~1.5 s later, find the NIF root from the effect: effect+0x80 is the
  `PD_CausticsAddOn` BSFadeNode (a bounded pointer search by node name also works). Node names: NiObjectNET +0x10 is
  a BSStringPool entry; chars at entry+0x18 (follow `_left` when flag 0x02 kExternal is set).
- Re-validate every frame before writing (effect+0x80 still the root, root still named): temp effects die on loads
  and cell changes; reset on SFSE PreLoadGame/PostLoadGame and re-attach on the next swim.
- Forms of a light plugin by local ID: SPEL/ARTO editor IDs are not kept at runtime; take PD_UnderwaterImod's runtime
  ID (IMAD keeps it) and swap the low 12 bits.
- An ability's hit art alone did **not** play (vanilla pairs it with script FXScripts:MagicPlayFXOnLoad); applying
  the art directly did.

## Aiming and animating (per frame)

NiAVObject: local rotation rows +0x40 (3 x float4), local translate +0x70, world rotation +0x80, world translate
+0xB0, parent +0x38; NiNode children BSTArray {u32 size, u32 cap, ptr} at +0x168 on 1.16.244.

- Sun: Sky (ID 938081, vtables 421769 / 421771) +0x680 = direction the light travels (unit; z < 0 while the sun is
  up). At night it can be the moon's: also require the planet's hour (Game.GetLocalTime native, ID 117451, only in a
  loaded game, SEH-guarded).
- Root frame: local Z = -(sun direction in parent space) so the child's spot axis (+X turned to -Z by the NIF)
  shines along the sunlight; spin the frame around that axis (0.08 rad/s) so the network morphs.
- Position: the surface point above the player along the sun ray (water z from the swim step), plus
  `height` (5 m) back along the ray, plus a slow drift circle (0.6 m). Park at z -100000 when not wanted.
- Note (2026-11-16): the stored rotation matrices turned out to be transposed (rows are axes); the column reads used
  here were consistent within themselves, so the aim worked, but re-check if the light points wrong.

## The texture

`build_assets.py` simulates the pattern: a periodic random height field (noise on a torus, wavenumbers up to 7),
refracted rays (displacement 0.035) splatted onto a floor plane at 3x oversampling; the photon density is the
caustic network, tileable everywhere. Converted with `xtexconv -f BC1_UNORM_SRGB -m 0 -w 1024 -h 1024` and packed
with Archive2.

## Using it as a power

Apply the ARTO from Papyrus (`VisualEffect.Play(target, -1)`) or the DLL (ApplyArtObject), keep the light at the
caster (no sun aiming: point it down, or spin it slowly on the spot) and tint LIGH DAT2's colour. Radius 20 m and
cone 120 degrees lit the seabed well; for a personal aura use 4-6 m. To restore it in this mod: check out the tag's
files, build the assets and the plugin, and give `tools/mod.py` back the BA2 and NIF entries.
