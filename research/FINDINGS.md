# Engine findings: player swimming (Starfield 1.16.244)

Static analysis of `PyField/re/work/bin/Starfield-1.16.244.exe` (image base 0x140000000). Tools in this folder:
`xrefs.py` (string/address references + disassembly), `disasm_range.py` (function by .pdata), `bytesearch.py`
(byte patterns, pointers, vtable -> class), `run_ghidra.cmd` + `ghidra_scripts/DumpSwim.java`. Raw dumps in `out/`.
Run the Python tools with the scratch venv that has capstone + numpy.

## Why the player can't dive

`bhkCharacterStateSwimming` vfunc 8 (the state's physics step, `0x1423D1CF0`, vtable `0x144D67238` =
Address Library ID **471533**, verified) has a branch only for controllers with `[ctrl+0x3E8] == 1`, and it reads
five `[Havok]` INI settings, all registered at `0x1402092F0..0x1402093F0`:

| Setting | Default | Setting object | Use in the step |
|---|---|---|---|
| `fPlayerWaterSurface:Havok` | 1.2 | 0x145F88D08 | float line: `posZ + 1.2 > waterZ` means "above the line" |
| `bDownFloat:Havok` | true | 0x145F88D28 | above the line: vertical speed clamped to <= `-fDownFloatSpeed` |
| `fDownFloatSpeed:Havok` | 0.1 | 0x145F88D48 | sink speed, m/s |
| `bUpFloat:Havok` | true | 0x145F88CC8 | flag bit 23 set (below the line): vertical speed raised to >= `fUpFloatSpeed` |
| `fUpFloatSpeed:Havok` | 1.0 | 0x145F88CE8 | rise speed, m/s |

(Setting value = object + 8.) So the player settles 1.2 m below the surface, and anything deeper is pushed up at
1 m/s. NPCs skip this branch, which is why they can dip lower.

With `bUpFloat`/`bDownFloat` false the step applies gravity instead (`vz += ±dt * [ctrl+0x350] * gravity[0x380]`).
The sign for the "up" case is flipped (buoyancy).

## bhkCharacterController fields (inferred, check against the P0 log)

| Offset | Type | Meaning (guess) |
|---|---|---|
| 0x0C8 | float | step delta time |
| 0x0D0 | float[4] | velocity the step edits (z = lane 2) |
| 0x138 | float | subtracted from position z in the depth tests |
| 0x320 | uint32 | flags: bit 8 (alt velocity source), bit 10 (0x400, leave-swim request -> `0x1423AD7B0`), bits 8-9 (0x300), bit 23 (below the float line), bit 31 |
| 0x328 | int32 | state id; `== 1` gates the leave-swim calls |
| 0x340 | float | water surface z |
| 0x350 | float | gravity scale |
| 0x364 / 0x368 | float | submerged amount (compared with 0.5) / span |
| 0x380 | float[4] | gravity vector |
| 0x3E8 | int32 | 1 = player float rules |
| vfunc 0x238 | | `GetPosition(float out[4], int 0)` |

Other thresholds in the same step: `waterZ - 5` and `waterZ - 10` (deeper bodies get bit 10 / extra gravity).

## Other engine pieces found

- States: `bhkCharacterStateSwimming`, `bhkCharacterStateFloating` (vtable ID 471817), `...OnGround`, `...InAir`,
  `...Jumping`, `...Flying`, `...Climbing`, `...Spaceship`. P0 counts the player's Floating steps to see if it's used.
- Breath/drowning exists for actors: `fActorSwimBreathTime`, `fActorSwimBreathDamage`, `fActorLeaveWaterBreathTimer`,
  `fOutOfBreathOxygenRegenDelay`; underwater thresholds `fNeckUnderwaterThreshold`, `fShouldersUnderwaterThreshold`,
  `fShouldersUnderwaterExitThreshold`, `fFeetUnderwaterThreshold`; actor bits `kInWater`, `kSwimming`,
  `kUnderwater` (CommonLibSF Actor.h); actor values `WaterBreathing`, `WaterWalking`; MGEF `AbWaterbreathing`
  (0x000E36FA).
- Rendering: conditions `IsCameraUnderWater`, `IsUnderWater`; WATR forms carry `underwaterFogColor/Amount/Near/Far`
  and an `imageSpace` (CommonLibSF TESWaterForm.h); sound `UnderwaterReverb_DO`, `WEvent_Underwater_Loop_Sound_DO`.
  No "caustic" string anywhere in the exe.
- Vanilla WATR: WaterOceanClear 0x560CF, WaterOceanDark 0x560D0, WaterOceanAlgae 0x560D1, WaterClearLake 0x1C0CC, ...
- Outposts: `sWorkshopPlacement_IN_WATER` / `_NOT_IN_WATER` (placement rule to bypass for underwater habs).

## Open questions

1. Is `[ctrl+0x340]` in the same space as the controller position (Havok vs world origin shift)? P0 logs both the
   controller position and the reference z.
2. Does the game force the player out of the swim state when deep (bit 10, `waterZ - 5/-10` tests)? P0 logs flags
   and the state counters.
3. What sets bit 23? Not a plain immediate write; needs the Ghidra project (`analyze_exe.cmd`, our own copy:
   PyField's project DB is unreadable, header zeroed since 2026-10-17).
4. Does the camera already switch to underwater fog when it goes below the surface?

## In-game results (2026-11-14, P0)

- Diving works: the body reached 5.4 m below the surface and returned to the float line (depth 1.20) cleanly.
  Controller z and reference z agree within 0.05 m; `[ctrl+0x340]` is the water surface in the same space.
  `[ctrl+0x3E8] == 1` for the player; state id `0x328 = 11` while swimming. The Floating state runs for the player
  only for a moment on entering water.
- The player reference's `angle.x` is always 0; pitch comes from the camera root's world rotation, column Y
  (`rot[r][1]`, z component = -sin(pitch)). Row Y carries a constant ~11 degree offset, so it's wrong.
- First person: the camera follows the head (1.67 m above the body reference) and goes underwater; the game's own
  underwater look applies.
- **Third person: the camera is clamped to `waterZ + 0.07`** whatever the body depth. Not the collision rig
  (`fCameraCollisionRigSphereRadius:Camera` = 0.171, `...CastLength` = 2.143, `...Spring` = 30). The constant 0.07 is
  used only at 0x141884A04, 0x14191EAC9, 0x142A39FCB (none in camera code). Next: decompile ThirdPersonState vf12
  (0x141E954A0, the 4 KB update) and its callees with Ghidra (`DumpFunctions.java`).

## Image space modifiers (for the underwater darkening)

- Papyrus `ImageSpaceModifier.Apply(strength)` thunk 0x142050AA0 (ID 118017) calls
  `ImageSpaceModifierInstanceForm::Trigger` **0x140ADE0C0 = ID 62480**:
  `(imad, float strength, target, unk, const NiPoint3* point, float, uint32) -> instance`. Every call allocates a
  new 0x68-byte instance and appends it to the manager's list (global +0x148, locked); Apply then ORs flags 0x200.
- Instance (ctor 0x140ADDB70): +0x08 refcount, +0x10 **strength**, +0x18 target, +0x20 point, +0x2C age,
  +0x30 flags, +0x38 IMAD form, +0x58/+0x5C floats. Release = decrement, at 0 call vfunc 1.
- `0x140ADDC50`: `duration = [imad+0x560]; duration > 0 && age < duration`.
- `Remove`/`PopTo` are registered as bound native objects (no simple thunk); find with Ghidra.
- IMAD records are a `REFL` reflection blob (BETH header, STRT strings, TYPE/CLAS schema, DIFF values). Fields
  include Cinematic (Saturation, Brightness, Contrast, TintColorValue, FadeColorValue), Fog (FogScaleValue),
  DepthOfField, Blur, Exposure. Authoring our own tinted IMADs needs a REFL writer (next step for colour per water).
- Starfield WATR is physically based: DNAM (152 bytes) + curves ENAM/HNAM/JNAM/LNAM/MNAM/QNAM/UNAM (absorption,
  scattering, phytoplankton, sediment, yellow matter). CommonLibSF's WaterShaderData is the old layout.

## REFL format decoded (2026-11-15) and our own IMAD

`research/refl.py` parses the schema and decodes/encodes DIFFs (re-encoding Pitch_Black's diff is byte-identical).
Strings in DIFF: u16 length incl. null + bytes. Blend `Op` values seen: Replace, Add, Multiply, Greater.
Schema offsets are C++ member offsets: TESImageSpaceModifier.Settings +0x230; Cinematic +0x3E0
(Saturation/Brightness/Contrast FloatValue {Op,Value,BlendAmount}, TintColorValue +0x404, FadeColorValue +0x41C,
ColorValue {Op +0, Value float4 +4, BlendAmount +0x14}) -> tint rgba +0x408, fade rgba +0x420.
`tools/build_plugin.py` builds PlayerDiving.esm (light) with IMAD PD_UnderwaterImod = Pitch_Black's schema + a DIFF
setting Tint/Fade Op Replace with sentinel floats; the DLL scans the loaded form for the sentinels and logs
`[fx] imod layout` (confirms the offsets) before writing per-frame colours.
Note: the `imad+0x560` "duration" read by 0x140ADDC50 lies inside Settings.VolumetricLighting by this schema, so that
earlier label is doubtful.

## Water volume experiment: negative (2026-11-15)

Loaded TESWaterForm: DNAM block at form +0xB8 (CommonLibSF's `data` offset), reordered vs. the file (file 4-6 ->
memory 34-36). Scaling in memory index 0, 34-36 (A) or 19-21 + 28-30 (B), with `needUpdate` (+0x40) set, gave **no
visible change** underwater. So the vanilla underwater view isn't driven live by these values (or caches them
elsewhere). Distance-based absorption needs the D3D12 depth-buffer pass. Sun probe (End key) not run yet; the earlier
F12 version crashed (ucrtbase fail-fast 0xC0000409, no dump; cause unproven: our probe or Steam's screenshot).

## Sky singleton (2026-11-15)

CommonLibSF `ID::TES::Singleton` is 0 (unmapped): resolving it aborts the game (0xC0000409 in ucrtbase; the F12 and
End probe crashes). Old ID 881024 resolves, but no Sky pointer was found in TES's first 0x200 bytes. Sky's
constructor 0x140D663C0 stores `this` in the global RVA 0x61DF6F0 = **ID 938081** (81 readers). Sky object: vtable
ID 421769 at +0x00, 421771 at +0x10. The probe now reads ID 938081 and checks both vtables.

## Caustics chain (2026-11-15)

- Spell editor IDs are not kept at runtime (IMAD's is): resolve our forms from PD_UnderwaterImod's runtime ID
  (light plugin FExxx800 -> FExxx000 | local). Engine `Actor::AddSpell` = 0x141999830 = ID 101874 (from Papyrus
  ObjectReference.AddSpell thunk 0x1420672C0); returned 1, the ability was added, but **nothing visible**: vanilla
  ability 0x16A7C pairs its hit art with script FXScripts:MagicPlayFXOnLoad (VisualEffectToApply = its ARTO), so
  ability hit art alone probably doesn't play.
- In Starfield ARTO *is* Papyrus VisualEffect (no RFCT records). VisualEffect.Play native 0x141EEAB80 ->
  `ApplyArtObject` 0x140359390 = **ID 38092** `(ref, art, float duration (-1 = until stopped), facingRef, bool, bool)`;
  then, if art+0x148 (effect shader) is set, 0x140B78980 = ID 63754. VisualEffect.Stop native 0x141EEAD60.
- NiNode children: CommonLibSF's +0x130 is wrong on 1.16.244 (nothing found in +0x100..+0x1C0 either); the probe
  dumps the root node to find the real layout.
- ApplyArtObject (ID 38092) writes its 7th argument's home slot ([rsp+0xD0]); called with 6 declared args it
  clobbered the caller's locals. Declare 8. Both of its paths build a temp effect, attach it (0x14176D930) and
  start it with the duration (0x141778E70); returns the effect or null.
- NiNode children on 1.16.244: BSTArray {u32 size, u32 cap, ptr} at **+0x168** (root BSFadeNode: size 16, cap 16),
  with null slots. NiAVObject: local transform +0x40, world +0x80, previous world +0xC0, bound +0x100.

## Drowning and water breathing (2026-11-15)

- Breath defaults: fActorSwimBreathTime 35 s, fActorSwimBreathDamage 0.2, fActorLeaveWaterBreathTimer 4 s
  (registered at 0x14011B224..). Read in the actor update 0x1418F2F40 (8 KB): remaining breath is a float at
  `actor->currentProcess (+0x228) -> +0x10 -> +0x3E0`; refilled out of water, counts down underwater, and below 0
  health is damaged (x fActorSwimBreathDamage) via 0x141905D30. Before that, 0x140C94060(0, actor, &breathTime)
  (perk-entry-like; entry point 0 unused by vanilla perks).
- Exemption: 0x1418DB780 returns ActorValue[ActorValues+0x2B8 = waterBreathing] != 0; true skips the countdown.
  Vanilla AbPerkAquaboy (SPEL 0xE36FB) = AbWaterbreathing (MGEF 0xE36FA) magnitude 1.
- Condition function 682 = WornHasKeyword (as FO4); ArmorTypeSpacesuitHelmet = KYWD 0x23C7C1 (vanilla even has
  ma_Spacesuit_Diver_01_Helmet). PD_HelmetAir = Aquaboy's effect + CTDA WornHasKeyword(helmet) == 1 on the subject.
- Oxygen bar (2026-11-27): AVIF Oxygen 0x2D5. CommonLibSF's ActorValueOwner virtual calls on the player faulted
  (caught by SEH) in 1.16.244. Papyrus natives instead (registration sites found by the name strings):
  ObjectReference.GetValue 0x142073730 = ID 118329 `float (vm, stack, ref, av)`, GetBaseValue 0x142070770 =
  ID 118296, DamageValue 0x14206B300 = ID 118265 `void (vm, stack, ref, av, float amount)` (5th argument on the
  stack, |amount| taken), all callable with vm = null, stack = 0.

## Third-person camera water clamp (2026-11-15)

FUN_141E964B0 (ID 113493, third-person camera height update): `GetWaterHeight(player->parentCell (+0xB0),
&boundCenter, &waterZ, &waterForm, float, bool, bool)` = FUN_140AEEAB0 (ID 62673; also used by the drowning code),
then `camZ(+0x198) = max(waterZ + 0.075 (DAT_144F04074), camZ)`. src/camera_hook.cpp repoints that call (+0x411,
E8 rel32, verified before patching) through an SFSE branch-pool stub; while SwimHook::isDiving() the reported water
height is -10000, so the max() keeps the camera height. IMAD Fog.FogScaleValue (x1..256) and
VolumetricLightingDirectionalLightScale (x1..64) underwater: no visible change (2026-11-15).

## Floating camera (2026-11-15)

- Input: Starfield imports only GetRawInputData/RegisterRawInputDevices/PeekMessageA/GetAsyncKeyState for input (no
  DirectInput/XInput imports). An IAT hook that zeroes mouse motion/buttons and turns key events into releases keeps
  the player still and seated (CONFIRMED in game); menus need the input passed through (cursor shown).
- Writing the player camera's root (and its one child, NiNode children data pointer at +0x138) local+world
  transforms has NO effect on the view: the renderer follows the active camera state.
- Console ToggleFlyCam (short tfc, opcode 0x18D, registered at 0x140093030, handler 0x1409FA920 -> 0x1409FA6A0
  = ID 59400) switches with PlayerCamera::SetCameraState 0x141E8D7B0 = ID 113409 (camera, state, flag): 13 FreeWalk
  on foot, 0xE/0xF/0x10 for vehicle/flight states; and pushes input context 0x13 (0x1422F2630), which routes movement
  (and exits furniture). Camera flag bytes at PlayerCamera +0x2DD/+0x2DE/+0x2E5.
- PyField labels: 0x141E8D7B0 = PlayerCamera::ToggleFreeCameraMode (a toggle: call again to leave);
  FreeCameraInputContext::PushContext 0x1422F2630 / PopContext 0x1422F2480 (Manager RVA 0x61DE668, Descriptor
  0x5EA8190). Vtables FreeWalkCameraState ID 459737, FreeFlyCameraState ID 459741.
- FreeWalk state (PlayerCamera +0x188 + 8*13): position float3 at +0x70, pitch at +0x7C (radians, positive = down,
  stored wrapped 0..2pi), heading at +0x80 (Bethesda heading). Writing position each frame moves the rendered view
  (CONFIRMED). Leaving with ForceThirdPerson instead of toggling back left the player unable to move.
- The camera root's world rotation, read as columns, gave the negated angles: the stored matrix is the transpose of
  what I assumed (rows are the axes). Earlier "column" reads (pitch probe, caustics aiming) worked because they
  were symmetric or self-consistent; re-check if anything else uses root rotations.
- ToggleFreeCameraMode(camera, state, freezeTime) decompiled: entering = SetCameraState(state) and +0x2E5 = 1;
  **state 0x18 = leave** (+0x2E5 = 0, FUN_140C5EFA0 restores the previous camera); any other state while free
  re-enters free camera. freezeTime sets Main+0x2B. Floating camera position + angles CONFIRMED in game 2026-11-16.

## Render graph (water shader S0, 2026-11-16, probe src/render_probe.cpp)

Starfield 1.16.244, 2560x1600, no upscaler (TAA), DLSS Streamline loaded (command lists are sl.interposer proxies).
- Every `CreationRendererPrivate::*RenderPass` vtable slot 7 = execute(pass, ctx, res). ctx+0x138 -> +0x120 = command
  context; its +0x60 = the ID3D12GraphicsCommandList (Streamline proxy, vtable sl.interposer.dll+0x57cc8).
- res[0] -> small vector of 0x20-byte resource handles (int at +8 >= 0: heap pointer at +0x10, else inline at +0x10);
  res[1] = frame registry: u32 count +8, array +0x10 stride 0xd8, key u64 +0xb8 / u32 +0xc0, object +0xc8.
  Object +0x14 width, +0x18 height; ID3D12Resource = *(*(object + 0x58) + 0x38). Debug names are empty.
- HDRComposite (vtable ID 483884) = fullscreen triangle DrawInstanced(3,1,0,0): reads 6e (post-TAA HDR, R11G11B10F),
  bc (R8), b9 (bloom 640x400 mips 5), 143 (16^3 LUT), writes 142 (R8G8B8A8). It does not read depth.
- Data flow (keys stable across frames): DepthPrepass writes depth **29** (R32G8X24 = D32S8) -> lighting ->
  DeferredComposite -> VolumetricLightingApply -> water/OIT/distortion write scene **1f** (R11G11B10F) ->
  DepthOfFieldComposite (reads 6e, UAV-writes 1f) -> **TemporalAA_idTech7** (497712, compute: reads 1f + depth 29,
  writes 6e) -> MotionBlur -> HDRComposite.
- Barriers are all issued by the graph between passes (never inside execute). At TemporalAA execute: 1f = 0xC0,
  depth 29 = 0xC0 (subresources 0 and 1), 6e = 0x8 (UAV).
- Descriptor heaps: one global shader-visible pair, CBV_SRV_UAV 98304 + sampler 1152 (two copies alternate), set at
  command-list start, outside passes.
- Water shader injection point chosen: TemporalAA_idTech7 execute, before the original (scene final in linear HDR,
  depth valid, TAA smooths us). With an upscaler the equivalent is DLSS/FSR2/XeSS ProduceInputs (not yet probed).
- Dynamic resolution / upscalers (2026-11-26, user test, effect unaffected): TemporalAA_idTech7 execute still runs
  and the game recreates scene 1f + depth 29 at the render size (log: 2560x1600, 2560x1440, 1920x1200, 1704x1064,
  1704x960, 1588x992), so drawing over the whole texture stays aligned. Two scene buffers alternate per frame.
  Modes tried (user recollection): DLSS and FSR2, plus dynamic resolution; frame generation also fine (user,
  2026-11-26); XeSS fine too. Jitter not examined (no visible artefact reported).
- Saving and loading a game while underwater works (user, 2026-11-26).

## Camera and planet time for the water shader (2026-11-16)

- World NiCamera: found by searching PlayerCamera::cameraRoot's children for vtable ID 498033 (Address Library
  887308, CommonLib's commented Main::WorldRoot, is a static registration object, not the scene graph). NiCamera
  +0xB0 world position, +0x180 worldToCam rows (screen x = row0.p / row3.p, y = row1.p / row3.p), +0x1C0 frustum:
  in game l -0.9 r 0.9 t 0.5625 b -0.5625 near 0.05 far 6000. Depth is reverse-Z: viewZ = near / depth. CONFIRMED.
- Planet local hour: Papyrus Game.GetLocalTime() native = 0x14200FDD0, Address Library 117451, `float ()`,
  no VM arguments (reads a calendar/planet value, 12 without a planet). It dereferences a global without a null
  check: calling it at the main menu crashed the game on start. Call it in a loaded game only, under SEH. Form 0x38 is not GameHour in Starfield.

## Weather and wind (2026-11-16)

- Sky (ID 938081) +0x118 = current TESWeather* (Papyrus Weather.GetCurrentWeather native 0x141F31BC0), +0x120 =
  outgoing weather, +0xF00 = transition fraction (float).
- CommonLib's Sky::windSpeed (+0xEC4) reads a constant 0.000 in 1.16.244: not the wind.
- Starfield.esm holds only 3 WTHR records; planet weathers are **WTHS** (BGSWeatherSettingsForm), stored as REFL/RDIF
  reflection blobs (a child RDIF diff over its pParent; templates carry a full OBJT object, dense, fields in order).
  REFL `Ref` values = u32 tag 0xFFFFFF0D + u32 form ID (research/refl.py decodes them now).
- Live offsets = REFL schema offset - 0xE0 (schemas count from +0x118; TESForm is 0x38). WTHS: +0x270 pLensFlare,
  +0x278 flare occlusion, **+0x280 pWindForce**, +0x288 Foliage wind variation (5 floats), +0x29C WindDirectionRange,
  +0x2A8 WindTurbulence (BSBlendable::FloatValue = {Op, Value, BlendAmount}).
- Wind force = FORC (BGSForceData): Type DIRECTIONAL, Channel CHANNEL_WIND, HorizontalAngle, VerticalAngle, Speed,
  Strength, turbulence. Live (same shift): +0x40 horizontal angle, +0x48 speed. Vanilla wind FORCs: None 0,
  Light01 0.25, Medium01 0.5, Heavy01 0.7, VeryHeavy01 0.8; all at 90 degrees, strength 1.
  Example: Weather_PartlyCloudy_C5_Clear (0C3044) -> WeatherPartlyCloudyTemplate (0E838C) -> ForceDataWindLight01.
  CONFIRMED in game 2026-11-16: live read `weather 000C3044 force 0013094E speed 0.25 angle 90` (WTHS +0x280 ->
  FORC +0x40 angle, +0x48 speed).

## Helmet light (2026-12-04, updated 2026-12-08)
- Authoritative player headlamp/flashlight toggle state: global `bool` at **Address Library ID 897022** (`0x145ED40C7` on 1.16.244). Toggled by `PlayerCharacter::ToggleHelmetLight` (`0x141A65C50`, ID `102919`), applied by `PlayerCharacter::SetHelmetLight` (`0x141A65FE0`, ID `102922`), saved/restored across loads, cleared on unload, and read by AI detection. Works regardless of whether the player wears a spacesuit helmet, wears the Aquatic Rebreather, is bare-headed, or swims in 1st or 3rd person.
- When `bHelmetLightIsOn` is absent from the active animation graph (e.g. wearing apparel / Aquatic Rebreather / hidden helmet / 1st person), `SetHelmetLight` spawns a fallback `TESObjectLIGH` (`NiAVObject*`) stored at `PlayerCharacter + 0xEB0` and skips the graph variable.
- Fallback / spacesuit helmet animation graph variable: `bHelmetLightIsOn` (`BSFixedString` global, Address Library ID `889180`, `0x145E8A528`), read via `actor + 0x60` vfunc `+0xA0` (`GetGraphVariableBool`). Strings nearby: `HelmetLightOn` / `HelmetLightOff` (`0x145EAE150` / `158`), `fHelmetLightRadiusThreshold:Shadows`.
