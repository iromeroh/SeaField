# Player Diving: design plan

Goal: let the player dive in planetary water. Without a spacesuit helmet or breathing gear they run out of air.
Cheap visuals: caustics in shallow water, darker water with depth. Final goal: underwater habs (decorative, or
separate interior cells like ships) that keep the view of the outside.

Base: an SFSE DLL built like ScreenSFSEPlugin (same CommonLibSF/SFSE vendored in RadioSFSEPlugin, same logger, the
same D3D12 know-how if a render hook is needed). Engine evidence: [research/FINDINGS.md](../research/FINDINGS.md).

## Core idea (from the exe)

The player isn't blocked by collision or animation. The swim state's physics step
(`bhkCharacterStateSwimming` vfunc 8) holds the player at a float line 1.2 m under the surface
(`fPlayerWaterSurface:Havok`) and pushes anything deeper up at 1 m/s (`bUpFloat`/`fUpFloatSpeed`). NPCs skip that
branch. PlayerDiving hooks the step through the vtable (Address Library ID 471533: no code patching), lets vanilla
run, then, while the player is diving, replaces only the vertical velocity.

## Phases

### P0: dive prototype + diagnostics (built, in-game test pending)
- Hook: swim step (control + log), floating step (count only).
- Controls (INI): hold `C` to dive, `Space` to rise, or swim forward while looking down/up (25 degree dead zone).
  No input underwater = slow drift up (`idle_rise_speed` 0.15 m/s, 0 = hover). Back near the float line ->
  vanilla surface swimming.
- One log line per second while swimming: controller position vs reference z, water z, depth, velocities,
  flags, state id, the `0x3E8` gate, and how many steps ran in the swim / floating states.
- Exit: the player reaches the bottom of a lake/sea and comes back up, with no rubber-banding and no state flicker.
- Test: [P0_TEST.md](P0_TEST.md).

### P1: air and drowning
- **CONFIRMED 2026-11-15: vanilla drowning already applies to the diving player** (engine actor breath timer, the
  NPC mechanism: fActorSwimBreathTime / fActorSwimBreathDamage). Remaining: exempt spacesuit + helmet / breathing
  gear (e.g. grant WaterBreathing while the helmet is up), show the air left, gasp on surfacing.
- Also seen 2026-11-15: an aquatic predator attacked the player underwater (fauna AI copes with a submerged target).
- Head depth = water z - (body z + eye height). Measure the eye offset from P0 logs (dive until the camera dips).
- Air source, in order: spacesuit **with helmet visible/equipped** (vanilla shows the helmet in non-breathable
  air, see memory "breathable air condition" CNDF 000B1205); a new **breathing gear** apparel item (rebreather,
  crafted at a workbench); `WaterBreathing` actor value > 0 (vanilla `AbWaterbreathing`).
- Without air: drain an air meter (`fActorSwimBreathTime`-style, INI seconds), then periodic damage
  (`fActorSwimBreathDamage`-style). Show it through the vanilla O2 bar if the actor value can be driven safely,
  else a HUD message/sound. To research: is the O2 bar an actor value we can damage, and does the engine's own
  actor breath timer start running for the player once `kUnderwater` is set?
- Gasp sound and surfacing breath; stop the drain in sealed habs (P3).

### P2: underwater visuals (optics built 2026-11-15, in-game test pending)
- **Physically based optics** (`src/underwater_fx.*`): our IMAD PD_UnderwaterImod (PlayerDiving.esm) triggered
  once while the first-person camera is underwater; per frame the DLL writes its Cinematic tint and fade colours.
  Beer-Lambert per channel `T = exp(-Kd * depth)`, eye adaptation (`adaptation` 0.75), haze = scattered light
  colour x T with turbidity alpha. Kd per vanilla water form (Jerlov ocean types, turbid coastal/lake, algae,
  silt, mud, sulfuric, cryogenic N2/CH4), INI-overridable: pollutants/sediment make water muddy and gloomy.
  Cost out of water: two atomic loads per frame.
- Vanilla already applies its underwater look once the camera is under (first person only; third person is
  clamped to the surface, being fixed).
- **Caustics + god rays, sun-driven** (user request 2026-11-15): a cloned vanilla gobo spot light (LIGH NAM0 =
  gobo texture, e.g. LGT_Exterior_Spot_SS_Gobo_*) with a generated caustic texture, aimed along the sun direction
  (not straight down): low sun = stretched, slanted pattern; night = off; intensity from the sun's illuminance and
  depth (Beer-Lambert again). Volumetric lighting has a gobo path (USE_LIGHT_GOBOS, bVolumetricLigthingUseLightGobos),
  so the same light should give caustic-broken light shafts. Sun direction: F12 probe logs Sky's unit vectors.
- Caustics chain (built 2026-11-15; **light CONFIRMED in game 2026-11-15**: ApplyArtObject (ID 38092) attaches
  PD_CausticsArt and the engine spawns PD_CausticsLight from AddOnNode9101; the spot axis is the node's +X, it shone
  sideways at foot height, so the NIF now lifts the node 5 m and turns +X down; **sun-aimed, spinning, drifting caustics CONFIRMED in game 2026-11-15** (root-mode animation; slightly affected by
  the player's stance): tools/build_assets.py simulates a tileable caustic
  gobo (refraction of a periodic wave field, 1024 BC1 sRGB like vanilla gobos) -> 'PlayerDiving - Textures.ba2', and
  Meshes/PlayerDiving/CausticsAddOn.nif (BSValueNode AddOnNode9101, value 9101). PlayerDiving.esm: LIGH
  PD_CausticsLight (clone of NS gobo spot 0x472D4, NAM0 = our texture) <- ADDN PD_CausticsAddOn (index 9101) <- ARTO
  PD_CausticsArt <- MGEF PD_CausticsEffect (clone of ability 0x16A7C, hit art at DATA+36) <- SPEL PD_CausticsAbility.
  Debug: Home = engine Actor::AddSpell (ID 101874) on the player + dump of the 3D nodes around AddOnNode9101.
  Next: DLL aims the light node along Sky+0x680 (sun), fades it with depth, adds/removes the ability with water.
  Same chain can attach Starborn-style particle FX (bubbles, marine snow) later (user suggestion).
- Distance-based absorption/fog: test whether the vanilla underwater volume follows the water form's DNAM values
  (F10/F11 live experiments); else a D3D12 depth-buffer pass.
- Next: caustics in shallow water (projected light or D3D12 pass), underwater ambience, calibrate Kd against the
  water forms' own DNAM/curve data so modded and alien waters follow their record.

### P3: underwater habs (final goal)
Two paths, picked after research. Both need the outpost placement rule `sWorkshopPlacement_IN_WATER` bypassed.
- **A. Exterior habs (decorative / walk-in)**: outpost habs are sealed exterior objects. Placed underwater, the
  open questions are water rendered inside the room and the swim state inside. Possibly a water-exclusion volume
  or the DLL forcing "not in water" inside hab bounds.
- **B. Interior cells like ships**: an airlock (load door) to an interior cell. Outside view: research how a landed
  ship's cabin shows the exterior through its windows (ScreenSFSE found a landed cabin still counts the surface
  world; the view is real). If that mechanism can't be reused, use window planes with the water fog colour and
  animated caustics.
- Habs give breathable air (P1) and switch the underwater visuals off.

## Constraints
- Lean runtime: the hook does a few pointer reads per swim step and returns at once for non-player controllers.
  No Papyrus polling while out of water.
- Everything INI-tunable. `enabled = false` restores vanilla while keeping the diagnostics.
- PC/SFSE only (unlike Dogs & Cats).

## Status 2026-11-15: retired from the game folder

At the user's request every deployed file was removed from the game (DLL, INI, INI example, PlayerDiving.esm) and
the `*PlayerDiving.esm` line from Plugins.txt; the INI and the last log are in `backups/retired_2026-11-15/`.
Reinstalled 2026-11-15. Install/retire cycles: `install.cmd` / `retire.cmd` (tools/mod.py install|retire|status;
retire keeps INI + log in backups/retired_<date>_<time>/, install restores the newest INI). Working: diving (C/Space), first-person underwater camera, colour optics.
Open: third-person camera clamp (waterZ + 0.07), distance fog (needs D3D12 pass: vanilla water ignored DNAM edits),
caustics/god rays (gobo light aimed along the sun; sun direction probe pending), breath (P1), habs (P3).

## 2026-11-16: floating camera moved out

The floating camera is now its own SFSE plugin, `FreeCameraSFSEPlugin/` (FreeCameraSFSE.dll, own INI, own
install/retire). PlayerDiving keeps the third-person underwater camera hook (src/camera_hook.cpp); its dive keys
stand down while the game's in-free-camera flag (PlayerCamera +0x2E5) is set, so it works with FreeCameraSFSE,
vanilla tfc, or neither, without knowing about either.

## Next: the water shader (distance absorption and fog), plan 2026-11-16

Why: underwater the scene keeps land visibility and brightness (IMAD fog/volumetric scales and in-memory WATR
edits did nothing), so water doesn't read as water and the caustics drown in sunlight. Needs a per-pixel pass,
OBGE-style: colour = scene * exp(-c * d) + L_inf * (1 - exp(-c * d)) per channel, d = view distance from depth.

Injection point: Starfield's renderer is a render graph of named passes (485 classes in CommonLibSF RTTI). Hook
**before HDRCompositeRenderPass** (vtable ID 483884): scene still linear HDR (physically right for extinction),
depth available, HUD not drawn yet (UIRenderPass 497421 / Scaleform come later). Alternatives:
VolumetricLightingApplyRenderPass (484526, where vanilla applies its fog), PostEffectPreUpscaleRenderPass (497507).

Steps:
- S0 (static RE, no game): decompile HDRCompositeRenderPass's vfuncs to find the execute call, how it gets its
  ID3D12GraphicsCommandList, how render-graph resource handles map to ID3D12Resource (HDR colour, depth), and where
  view/projection constants live (reversed-Z? jitter from TAA/DLSS/FSR).
- S1 (first in-game test): hook the pass, and on underwater frames record our own full-screen draw on its command
  list: own root signature, PSO and descriptor heap (ScreenSFSE's D3D12 experience). Proof = a visible test tint
  under the HUD, no flicker, upscalers on and off.
- S2: the physics: depth -> linear distance, per-water absorption/scattering (reuse the Kd/haze profiles, later
  calibrated), in-scatter colour lit by the sun at depth (Sky +0x680), smooth fade across the surface.
- S3: screen-space caustics on the seabed from the reconstructed world position (sun-aligned, animated), possibly
  replacing the gobo light; light shafts as a cheap radial blur toward the sun's screen position.
Risks: DLSS/FSR/XeSS change resolutions and jitter; frame generation; render-graph internals unknown until S0.

## 2026-11-16: caustic light removed

The sun-aimed caustic light (ApplyArtObject + LIGH gobo, P1) read as a lit spot following the player and fell below
the water shader's quality; the shader's surface, shafts and in-scatter replace it. Removed from the DLL, the ESM
(local IDs 0x801-0x805 stay reserved; PD_HelmetAir remains 0x806) and the game folder (texture BA2, NIF). Rebuild
recipe, also for a power/ability effect: docs/CAUSTICS_LIGHT.md; exact code at git tag `caustics-light`.

## Fauna (plan 2026-11-27)

Goal (user): alive but not crowded waters; familiar and weird forms; shimmering fish shoals fleeing the diver,
star-shaped and worm-like creatures creeping on the bottom, brightly coloured crab-like critters; parametrizable.

Two layers:
1. Ambient life drawn by our own render pass (this mod): many cheap animals, no game records, no AI. Fogged and lit
   by the water model, depth-tested against the scene. Not scannable, no collision (fleeing hides that), visible only
   underwater (the pass runs only then).
2. Large peaceful creatures (next, user 2026-11-27): the game has one swimmer body plan (SwimmerARace,
   CreatureSwimmer_Default_MT, LvlSwimmerA, EncSwimmerA01Template, CCT_Instance_Name_Swimmer001-015), a predator.
   Real actors: fightable/scannable; check spawn frequency and whether a peaceful variant is possible.

Why not moving NIFs/actors for layer 1: script-moved PlaceAtMe refs don't move, attached refs vanish outside their
cell (memory), new animation graphs are heavy, and per-animal AI rules out shoals of hundreds.

Layer 1 steps: F0 PoC shoals (built 2026-11-27, below); F1 tuning + per-water density; F2 seabed creatures (crabs,
stars, worms) placed from the depth buffer; F3 per-planet species from the planet seed, night glow; F4 optional
motion vectors if TAA/DLSS ghosting shows.

F0 (src/fauna.cpp CPU, src/render_fx.cpp kFishShader): after the water pass, one instanced draw of up to 512 fish
(489 vertices each, body generated in the vertex shader: 10x8 lofted ellipse, forked tail, dorsal fin; travelling
wave swim). Each shoal = a random species (length 7-45 cm, body height/width, tail, bars, countershaded colours, 25%
brilliant, 15% disc-shaped, thin-film iridescence). Boids around a wandering anchor; shoal panics and turns away
near the diver, single fish flee within flee_distance; shoals beyond 2x spawn_distance respawn behind the camera.
Own D32 depth (reverse-Z, GREATER) for fish vs fish, manual test against scene depth 0x29. INI [Fauna].
Offline sim check (scratch harness): 60 s, 167-236 fish, no NaN, none above the surface.
Open questions for the in-game test: camera offsets ~0 (log [fauna]), orientation/scale right, ghosting, cost.

F0 in game 2026-11-27: shoals show up and look fine (user). Asked: fish only on living planets; in shallow water
fish could be chased into the land, they should return to deeper water. Built (untested in game):
- Planet life (src/planet_life.cpp): ObjectReference.GetCurrentPlanet native (ID 118491, `PlanetData* (vm, stack,
  ref)`, returns form type 0xBA PNDT) on the main thread; PNDT keywords PlanetFaunaAbundance00None..04Abundant
  (0x295EAF/AE/AD/AB/AC) + PlanetFaunaExists (0x169593). PlanetData has no BGSKeywordForm base (RTTI), so the
  keyword component is located at runtime by the BGSKeywordForm vtable (ID 399850): embedded, behind a pointer or
  in a pointer array (log [life]). Shoals = ceil(shoals * level); unknown planet -> INI unknown_planets.
- Land avoidance: 9 probes per shoal (centre + 8 directions at the shoal's reach), drawn as points after the fish;
  each reads the scene depth where it projects (behind a surface = land) into a UAV, copied to a readback ring and
  read 4 frames later. Ahead blocked -> turn to the clear probe with the most open water; centre inside land ->
  rise; stuck 2 s -> respawn out of sight. Offline: shoreline test 0% fish beyond it (38.8% without probes).

2026-11-27 (user: living-planet + shoreline work well; shoals look scripted, too line-like; the water look should
start as soon as the camera is under water). Built, untested in game:
- Shoal behaviour modes (fauna.cpp pickMode): Cruise (smooth meander from two slow turning waves, speed and depth
  swells, rare sudden darts), Mill (ring around a drifting centre), Ball (spinning ball, 12+ fish), Split (halves
  part and merge, 8+ fish), Hover (nearly still, loose). Fleeing/avoiding land forces Cruise (balls burst). Fish
  align with neighbours' mean velocity instead of the anchor's, plus individual wobble and speed. Offline: a
  100-fish shoal was parallel (>0.9) 41% of 4 min, below 0.5 32%.
- Water look onset: the camera depth was only measured inside the swim step (player in the swimming state). Now
  the main-thread task also calls GetWaterHeight (ID 62673; returns bool water found) at the camera position with
  the player's parent cell every frame; its water form stands in until the player's own water type is set.
  start_depth stays 0.05 m.

2026-11-27: fish confirmed (user: "looks wonderful", Earth-like is fine), committed 61cb1ac. Next asked: jelly-like
floaters (slow, approachable) and seabed life (polyps, starfish, sea cucumbers) hiding in the sand on approach;
sessile beings must not be volatile (stay while the diver is around). Built, untested in game:
- Jellies (src/drifters.cpp, VSJelly/PSJelly): random species per jelly or bloom (bell 6-50 cm, flat to tall,
  4-24 tentacles 1.5-10x the radius, pale tint, glow colour, 30% comb bands); jet pulses along a wandering axis,
  drag, slight sink, weak turning current; nudged aside only when the diver is on them; one land probe each.
  Premultiplied blend after the opaque life, depth-tested without writes; glow brighter at night/depth and on each
  contraction. Respawn at max(spawn_distance, hiding distance from the water's attenuation) with a 3 s fade-in.
- Seabed (src/benthos.cpp, VSBeing/PSBeing): the probe pass also samples 48 screen points per frame (only while the
  population is short): world position + normal from three depth taps; flat (nz > 0.7), under water, 5-30 m ->
  one colony per 0.25 s (polyps 1-12, sea pens 1-6, starfish 1-3, cucumbers 1-4; crawlers only beyond 10 m).
  Persistent: removed only beyond 120 m or when over the count (farthest first). Polyps/sea pens retract on
  approach (neighbours follow by distance), emerge 4-8 s later when the diver is 1.6x hide_distance away; new ones
  start tucked in and come out. Starfish glide, cucumbers inch (peristalsis), both within 2.5 m of home.
- INI [Jellies], [Seabed]; shader source split into literals (MSVC 16 KB limit per literal).
Offline: seabed filled to 120 in 20 s, 5/5 sessile beings within 2 m of the diver hidden, all out again 15 s
after leaving, none removed; 11 jellies at life 0.75, none above the surface.

2026-11-27 feedback on jellies/seabed (jellies fine): seabed beings lacked the distance haze and stood out; jaggy
animation; sea pens above the floor; no sea cucumber seen. Fixes, untested in game:
- All life shaders add the water pass's light shafts along their own view ray (shaftsTo, same pattern/constants):
  the haze over the seabed around them came mostly from the shafts.
- Shader clock from QueryPerformanceCounter (GetTickCount64 steps ~16 ms); ribbons at least ~2 px wide.
- Ground snapping: up to 24 land probes per frame for new beings (once) and crawlers (every 2 s); a being within
  0.6 m in front of/behind the visible seabed moves onto it along the camera ray. Polyps/pens set 3% into the
  seabed; sea pen colonies spread 1 m (was 1.5). Offline on bumpy seabed: mean 3 mm off the ground, worst 0.21 m.
- Sea cucumbers brighter, a bit bigger, weight 25%; the [fauna] log line counts each seabed kind.

2026-11-27 feedback: polyps and sea cucumbers not good (jittery, flat, often above the ground; many and
approachable makes it worse); jellies fine. Also found: the planet lookup NEVER worked ([life] keyword list NOT
found, 18 times; life fell back to 1.0 through unknown_planets = true). Changes, untested in game:
- Planet keywords: breadth-first search from the PlanetData pointer, up to 4 pointers deep (20000 nodes, 0x200
  bytes each, VirtualQuery-checked: never touches guard pages), for a pointer to a BGSKeyword (vtable ID 420386)
  with a fauna keyword ID; the offset chain is reused, the block's keyword pointers read for each planet.
- Seabed beings now draw into the game's depth buffer (transition 0xC0 -> DEPTH_WRITE, DSV D32_FLOAT_S8X24_UINT,
  hardware GREATER test) instead of the manual depth comparison: no edge flicker against the jittered depth, TAA
  reprojects them as scene geometry, fish/jellies are hidden behind them. Probes/samples run first (they must not
  see the beings).
- Ground fit: land probes with w = 2 also return the seabed normal at the hit; fits on spawn, again whenever the
  diver is closer than 60% of the last fit distance (terrain LOD gains detail), crawlers every 2 s; corrections and
  the being's up glide in over ~0.5 s (were instant jumps).
- Shading: contact darkening (column base, arm edges, cucumber underside), round normals across tentacle ribbons,
  wet sheen, backlit tentacles, wart bumps tilting the normal on sea cucumbers.
Offline: bumpy seabed mean 4 mm off the ground, worst 0.16 m; persistence/hiding unchanged.

2026-11-27 planet lookup, final: reading keywords from the live PlanetData failed. The planet data holds 11
per-category default keywords (fauna/flora None, probability None: the same for Strix I, whose record says
Abundant), and a 4-deep pointer search for the record's own list hung the game (a 2-deep, 25 ms one found only
that block). Replaced by a table generated from Starfield.esm (tools/gen_planet_fauna.py ->
src/planet_fauna_table.inc, 184 planets with fauna; Strix I 1.00); runtime = GetCurrentPlanet + form ID lookup,
asked again only when the player's cell changes. Non-Starfield.esm planets are unknown (INI unknown_planets).

2026-11-27: oxygen bar (user asked: diving without a helmet should drain the HUD O2 bar, then hurt). Built, untested:
underwater_fx.cpp syncOxygenBar holds the Oxygen actor value (ActorValue singleton ID 43134, +0x008) at the
fraction of the game's hidden breath timer (currentProcess +0x228 -> +0x10 -> +0x3E0; full value learned out of
water) while it counts down, via ActorValueOwner::ModActorValue(kDamage). The bar empties exactly when the game's
own drowning damage starts; helmets (WaterBreathing) keep the timer full so the bar is untouched. INI
[Underwater] oxygen_bar. Unknown: whether the HUD shows the bar when not sprinting; whether the game's CO2 build-up
adds its own damage on top at O2 0.
Confirmed in game 2026-11-27 through the Papyrus natives (GetValue 118329 / DamageValue 118265): the bar follows
the breath. Creature lighting: light reaching life is white daylight filtered by the water above it (was tinted
by the water/sky colours: everything blue-violet even in the shallows); confirmed "more varied".

## Endemic species and marine survey (plan 2026-11-27)

User: some endemic species per planet, scannable with the hand scanner; scans grow a file per species until it is
complete, which gives a detailed species slate for the inventory, sellable; a secondary activity / quest.

### Step 1: endemic species (built 2026-11-27, untested in game)
life_common.h: species i of a group (fish, jellies, each seabed kind) on a planet is built from a random stream
seeded by (planet form ID, group, i): the same animals on every dive and every game. Catalogue sizes fixed per
planet: fish 4-10, jellies 2-5, polyps 2-4, sea pens 1-3, starfish 2-4, sea cucumbers 1-3 (so 12-29 species per
living planet). Encounters pick species with weights 1, 1/2, 1/3...: a few common, the last ones rare. Individuals
still vary (fish length +-12%, seabed size +-25%, jelly blooms +-30%), shoal sizes are rolled per encounter.
Every shoal / jelly / being knows its species index (for scanning). The planet is now looked up even with
living_planets_only = false.

### Step 2: scanning (open)
- Scanner state: find how the game knows the hand scanner is up (a UI/HUD mode flag or a menu); research.
- Aim: the camera ray against our creatures (positions are ours, CPU side): the nearest within ~12 m and a few
  degrees of the crosshair. Holding the aim fills the species file (rarer = more needed, e.g. 3 scans common,
  up to 8 rare); several individuals required, not the same one twice.
- Feedback: HUD notifications ("Unknown pisciform, Strix I: 2/5 scans"); maybe an outline/highlight drawn by our
  own pass on the targeted animal.
- Names: procedural binomial names per species from its seed ("Ichthyomorpha strixensis"), shown once complete.
- Progress persistence: Starfield SFSE has no co-save; options: a quest script's array/globals in the ESM (saved
  with the game, set through Papyrus), or our own file keyed by character + save (breaks on reverted saves).
- Reward: slate items from PlayerDiving.esm. Item names are fixed per form, so per-species slates would be
  generic forms by group/rarity ("Marine survey: rare pisciform"), value by rarity; or one item per group with an
  instance name if extra text data can be set from SFSE (research).
- Quest: an optional survey contract (e.g. a xenobiology buyer) listing living ocean planets; completing a
  planet's catalogue as a goal; game XP like the fauna survey.

### Jelly body plans (built 2026-11-27, untested in game)
User asked for more varied jellies (a list of Earth-inspired variants). Each jelly species now has a body plan
(drifters.h Plan; weights bell 22, phantom 6, bag 8, crown 12, box 12, cauliflower 16, siphonophore 10, comb 14),
built in VSJelly from a per-plan bell surface (bellAt, normals by finite differences) and per-plan tentacles:
phantom curtains (4 wide twisted ribbons, a delayed wave after each pulse, rare giants), bag (clear sac past the
equator, shifting folds, cinching irregular mouth, canal network in the PS), crown (raised centre, scalloped rim,
one 12x filament, a light ring running round after each pulse), box (square section, 4 corner cord bundles, lit
ridges, sharp turns after glides), cauliflower (thick cap, lagging frilled arms opening on the pulse, spotted
half the time), siphonophore (3-4 swimming bells with a contraction wave, 1-5 m stem bending with travel,
dangling glowing clusters), comb (closed oval, two lobes, view-dependent running comb glints, steady glide, 30%
with two long tentacles). Pulse duty and drag per species (short pulses + long glides for crowns). Jelly
catalogue per planet 3-7 species. Not done: the upside-down rosette jelly lives on the seabed: belongs to the
seabed layer (ground fit), later.

2026-11-28 Volii (Neon): seabed creatures floating near the surface. Placement log ([seabed] line, every 10 s):
colonies 0.6..2.7 m below the surface with the camera 0.8..4.3 m deep, 5..27 m away, normal z 0.71..0.90: rough seas
draw the waves into the depth buffer and a wave face seen from below passes the seabed test (the old filter only
rejected hits within 0.4 m of the mean level). Fix: within 3 m of the surface, a sample must also be below the
camera (-0.3 m). Untested in game.
Same day, "life only near the surface": the log had fish (95-124) and jellies (11) around the camera at 11-44 m and
seabed colonies at 22-64 m, so life was there but unlit (Volii Kd 0.40/0.12/0.11: ~1% of green daylight at 40 m)
and the seabed budget was filled by the wave-placed colonies, kept within 120 m. Changes, untested: bioluminescence
follows depth as well as night (glowLevel: 0.25 by day above 8 m .. 1 at 38 m) for jellies and seabed tentacles;
deep fish (65% of species) show a row of photophores on the lower flank; seabed beings are let go beyond
2x the water's visibility (40..120 m; Volii 72 m), freeing room for the deep seabed.
Follow-up: still floating and moving near the surface: colonies 2.4..3.7 m deep with the camera 0.2..1.9 m (below
the camera, so the first filter passed them) and refits dragged them along with the waves (shallowest being 3.2 ->
1.5 m). Stillness test (untested): in the top 8 m a new being stays hidden until 3 ground measurements 0.5 s apart
each found its ground within 0.15 m; a shown being there whose ground moves > 0.25 m is removed; unconfirmed ones
time out after 8 s. The [seabed] line counts "dropped as waves".
Also: an invisible floor at Neon: the diver stopped at world z -101.0 (86 m deep, swim flags 0x...0308) while
colonies were placed down to 110 m deep: game collision, not the plugin's. Not investigated.
Decision (user, 2026-11-28): no seabed life on Volii Alpha; fish and jellies stay. [Seabed] skip_planets (planet
form IDs, hex, comma-separated), default 0005E3A5. The stillness test stays in for other rough seas.

### Refraction through the surface (built 2026-11-28, CONFIRMED in game 2026-11-29: "it works nicely")
User asked: can things above the surface be distorted as by refraction, seen from below. The water pass now copies
the scene first (CopyResource into a same-size texture, recreated with the render size, old ones retired like the
fish depth) and, where the view ray meets the surface from below, reads that copy at an offset along the animated
wave patch's tilt (screen axes from the camera rows), with a small colour split. Inside Snell's window, geometry
above the water (finite depth at the refracted point) replaces the flat sky colour; the rest of the surface shows
the displaced scene at (1 - surface_blend) as before (dest factor 0 there). Root signature: 2 SRVs (depth, copy) +
a static linear-clamp sampler; water descriptor tables moved to kRing * (1 + kFishTable) + 2 * slot. INI [Shader]
refraction (0 off, 1 normal, 2 strong). Limits: only what is on screen can be shown (no true Snell's-window
squeeze of the whole sky); samples clamp at the screen edges.

2026-12-04: no starfish seen; jellies too common in shallow water (user: waves wash them ashore IRL). The stillness
test hid every new being in the top 8 m until 3 measurements confirmed it, and they timed out instead (log: colony
at 5.4 m never drawn, gone 8 s later, 0 dropped as waves); starfish/cucumbers spawn 10+ m out, mostly in that band.
Removed (Volii is skipped; the below-the-camera filter stays). New: Benthos::floorDepth, the median seabed depth of
the last 8 s of seabed samples within 40 m (8 samples every 0.5 s while the population is complete or the seabed
is off); jellies scale 0.25 (seabed <= 4 m) .. 1 (>= 20 m or not seen), added one at a time out of sight and
removed only beyond 0.7x the water's visibility. [seabed] log shows "seabed ~N m". Untested in game.
Same day, Altair II (fauna 0.50, murky: 36 m): "no fish nor starfish". Log: 20-37 fish in 2 shoals, 1 starfish of
60 beings. Changes (untested): shoals spawn within 0.55x the visibility (10 m .. spawn_distance; Fauna::
setVisibility); crawlers may appear close, rising out of the sand (ext 0 -> 1, the shader sinks the unextended
part; the 10 m rule is gone); kind weights polyp 30, sea pen 15, starfish 30, sea cucumber 25 (user: raise starfish
very slightly).
Reverted the same day (user: seabed life floating over the bottom and rocks, and too frequent): the 10 m rule for
crawlers, their ext 1 at spawn, no sinking in the shader, kind weights back to 35/15/25/25. The fish spawn distance
by visibility stays.
Then "still no starfish": the log has 2..11 starfish of 120 on Strix I: few (colonies of 1..4 vs up to 13 polyps),
10+ m away and 5..25 cm across. Now (untested): crawlers from 7 m, starfish 8..30 cm, and no being is drawn before
its first ground fit (the earlier floating came from close crawlers shown before the fit).
User said no to that: reverted the same minute (crawlers 10 m, starfish 5..25 cm, beings drawn before their fit).
User: let starfish appear in shallower water, where their colours show. Kind weights now depend on the colony's
depth: starfish 40 at <= 4 m .. 15 at >= 20 m (25 at 12 m), polyps take the difference (20 .. 45); sea pens 15
and sea cucumbers 25 unchanged; distance rule (crawlers 10+ m) and sizes unchanged. Untested.
Starfish in the shallows confirmed seen (user: easy to miss, they can sink into the ground; that's OK).
Next (untested): sea cucumber skin had square patches (grid cells switched on/off): now a species pattern picked
from its colours (irregular round spots / wavy lengthwise stripes / rings), round bump-mapped warts paler at the
tip, a paler underside. Polyps sat on plant tips (a seaweed tip seen face-on passes as a flat patch): seabed
samples and ground fits now also require the depth 8 px around the point to stay near its plane (groundLike).
Deep dive (camera 39 -> 115 m), polyps floating again: every colony was placed 5 m from the camera and ~5 m below
it, following the diver down: the samples hit the diver's own body (third-person camera above and behind; the
back looks like a flat patch). Fix (untested): WaterView carries the player position; seabed samples, the seabed
depth estimate and ground fits ignore points within 2.5 m sideways and -1..+3 m of the player's feet.

### Light: seabed shadows, diver's lamp, shaft occlusion (user order, 2026-12-04)
1. Seabed shadows (CONFIRMED 2026-12-04: "look good", also make the critters easier to spot): a pass before the beings draws one ground-aligned quad per being over its
   shadow; each pixel takes the seabed point from the scene depth and tests the ray towards the refracted sun
   against the being's capsule (polyp/sea pen upright, starfish flat disc, cucumber lying); soft with distance,
   weighted by direct sunlight at that depth, faded by the water in front; contact darkening at the base;
   multiplicative blend. [Seabed] shadows (0 off). fishParams.w carries the strength.
2. Diver's lamp (CONFIRMED 2026-12-05: "it reveals that you aren't alone at all"): the game's helmet light state is the player's animation graph bool
   bHelmetLightIsOn (actor +0x60 graph holder, vfunc +0xA0 GetGraphVariableBool(name, &out); the name is the
   game's BSFixedString at ID 889180; the game's setter is ID 101156). While it is on, fish, jellies and seabed
   beings get a white spot light from the diver's head (player feet + 1.6 m) along the view: cone ~20..39 deg plus
   spill, 1/(1 + 0.035 d^2), exp(-c d) on the way out. [Shader] lamp (0 off). Constants: lamp strength in
   camOffset.w, position float3 after lifeParams (63 constants + 1 table = the 64-DWORD root signature limit).
3. Shafts cut by structures above the water (CONFIRMED 2026-12-05: "it works"; stabilized 2026-12-06, untested):
   screen-space. Sampled denser near the eye (steps 0, 1, 2, 4, 7, 11 of 16) with decorrelated golden-ratio jitter;
   from the point where that step's sun ray enters the water, 5 overlapping geometric bands (0.58..24.5 m, no dead
   zones, early-skipped once blocked) step along the sun in air (refracted direction backed out: xy * 1.333) and
   project into the depth buffer. Smooth fades on wave-crest height (h0 + 0.25..0.85 m so animated water waves never
   cast phantom shadows), tighter depth thickness (1.0 + 0.30 * len, faded at both edges), and viewport borders
   (ndc 0.82..1.0) eliminate popping and foreground false-shadow snaps. Same test in the creatures' shaftsTo.
   Off screen nothing is known (light passes). [Shader] shaft_shadows (0 off), packed as misc2.y = 1 + strength.

### Aquatic Rebreather headgear (built 2026-12-06, untested in game)
- Wearable futuristic closed-circuit breather mask covering eyes, nose, and mouth with twin compact cheek-mounted
  brushed-titanium O2 recycling micro-tanks, corrugated recirculation hoses, tinted panoramic visor (`GlassHelmets01.mat`),
  subtle cyan/teal status accents (`GlowBright01Teal.mat`), and slim over/under-ear straps hugging the head.
- Blender source & exporter: `tools/build_breather_blender.py` (Blender 5.2 -> `build/breather/PD_Breather.blend` +
  Male/Female/GO arrays fitted to vanilla `MaleHead`/`FemaleHead` in `C_Head` apparel space) ->
  `tools/export_breather_nif.py` (PyNifly + `rebuild_meshlets` -> 5-shape `C_Head`-skinned `PD_Breather_M.nif`,
  `PD_Breather_F.nif`, and dynamic-Havok `PD_Breather_GO.nif` + 15 `.mesh` files using vanilla Starfield CDB materials).
- `PlayerDiving.esm` (`tools/build_plugin.py`, append-only local IDs): `PD_BreatherKeyword` (`0x807`),
  `PD_Breather_AA` (`0x808`, Face/Mask slot `0x20000`, morph refs stripped), `PD_Breather` (`0x809`, "Aquatic Rebreather",
  450 cr, 0.4 kg), `PD_HelmetAir` (`0x806`) updated to OR spacesuit helmet (`0x23C7C1`) with `PD_BreatherKeyword`,
  `PD_co_Breather` (`0x80A`, Industrial Workbench: 3 Polymer `00077826`, 2 Zero Wire `0024576E`, 2 Argon `000057EA`),
  plus 9 major general/outfitter/Trade Authority vendor `LVLI` overrides (Outland, Jemison Mercantile, UC Distribution,
  Trade Authority, Sieghart's Outfitters, Newill's Goods, Shepherd's General Store, Paradiso General Goods, Radiant General).
- `tools/mod.py` updated to deploy/retire the 3 NIFs and 15 `.mesh` files alongside `PlayerDiving.esm`.

### Fauna overhaul: deeper-water jellies, organic tentacles, Placoderm & Burgess Shale clades (built 2026-12-08, confirmed in game)
- **Jellies (`drifters.*`, `VSJelly`/`PSJelly`)**:
  - Depth gate (`[Jellies] min_depth`, default `8.0` m): 0 jellies in shallow pools (waits up to 1.5 s on fresh dive
    for floor samples before spawning so shallow pools like Porrima II's never burst-spawn); ramps smoothly to full
    count at `min_depth + 16 m`; pelagic giants (`kPhantom`, `kBag`, `kCrown`, `kSiphonophore`) require `min_depth + 10 m`
    and size/altitude stay clear of the floor; excess jellies in shallow water fade out smoothly.
  - Smoother bells (`10x24`, siphonophore `5x12`) and tentacles (`JT_M = 20`, `kJellyVerts = 4320`), multi-harmonic
    trailing waves, and across-ribbon coordinate (`o.ao` = `-1..+1`) in `PSJelly` for Gaussian-soft cylindrical
    filaments, ruffled translucent oral curtains (Phantom & Cauliflower), and beaded zooid strands (Siphonophore),
    plus coherent marine bell+glow palettes.
- **Swimmers (`fauna.*`, `VS`/`PS`, `kFishVerts = 768`)**:
  - 5 evolutionary clades packed into `floor(colBelly.w)` (`0` refined Teleost with pectorals/anal/lunate tail, `1`
    armored Placoderm plaque fish with rigid horseshoe head shield, polygonal bony sutures, pectoral spines, and
    heterocercal tail, `2` Cambrian *Anomalocaris* with 9 pairs of metachronal lateral flaps, stalked eyes, curved
    frontal appendages, and trilobed tail fan, `3` Cambrian *Pikaia* ribbon-fin with continuous undulating fin-fold,
    chevron myomeres, and antennae, `4` Cambrian *Marella* spined arthropod with swept cephalic spines and split telson).
  - Per-planet evolutionary bias (from `worldSeed`) + coherent natural palettes per clade.
- **Benthos (`benthos.*`, `VSBeing`/`PSBeing`/`beingCapsule`, `kBeingVerts = 1056`)**:
  - Added 3 Burgess Shale benthic crawler kinds (`kHallucigenia = 4`, `kWiwaxia = 5` with thin-film diffraction
    iridescence and saber dorsal blades, `kOpabinia = 6` with 5 eyes, 11 lateral lobe pairs, and frontal grasping
    proboscis) plus upgraded ridged deep-sea cucumbers, richer headlamp-reactive per-planet palettes across all 7
    kinds, and matching seabed shadow capsules.

### Lamp detection fix, volumetric beam plume, and jelly surface/evasion polish (built 2026-12-08, confirmed in game)
- **Authoritative lamp detection (`underwater_fx.cpp`)**: switched `helmetLightOn()` to read Starfield's global
  headlamp toggle `bool` (Address Library ID `897022`, `0x145ED40C7`), with `bHelmetLightIsOn` (ID `889180`) as
  fallback. Previously `GetGraphVariableBool("bHelmetLightIsOn")` returned `false` whenever the player wore the
  Aquatic Rebreather / hidden helmet / no spacesuit helmet, leaving deep-water creatures unlit even with the lamp on.
- **Stronger deep-water lamp reveal & volumetric beam plume (`render_fx.cpp`, `render_fx.h`, `plugin.cpp`)**:
  - Moved `float4 lampBeam` (`xyz` camera-relative lamp position, `w` creature lamp strength) into the shared water
    cbuffer (`kNumConstants = 52`, `kFishConstants = 63` with `float3 camOffset` -> 64 DWORDs exact with descriptor
    table) and packed `[Shader] lamp_beam` (default `1.0`) into unused `row0.w`.
  - Tuned `lampLight()` (wider spill cone, stronger peak `4.8`, gentler outbound water absorption `0.72 * c`) so deep
    fish, jellies, and Burgess Shale benthic critters vividly show their true colours inside the lamp cone.
  - Added a render-cheap 8-step jittered volumetric scatter plume in `kShader::PS` (0 cost when lamp is off, occluded
    by scene depth and water surface, 1st-person parallax offset so the beam projects with 3D perspective, drifting
    suspended-mote noise, water-turbidity-aware scatter tint), matched by a 4-step `lampPlumeTo()` on creatures.
- **Jelly surface clearance & slow evasion (`drifters.cpp`, `render_fx.cpp`)**:
  - Jellies near the surface ceiling relax thrust and settle back down without flipping upside down; `tentacleAt()`
    blends trailing direction smoothly toward gravity `(0, 0, -1)`; `VSJelly` hard-clamps `wr.z <= inscDepth.w - 0.08`
    so no bell or tentacle vertex can ever poke above the water surface.
  - Added calm diver awareness (`sp.radius * 3.0 + 5.5` m): jellies gently increase pulse rate and lean/drift slowly
    away from an approaching diver while staying upright and majestic.

### Aquatic Rebreather: Airborne resistance & pressurized non-O2 breathing (built 2026-12-08, confirmed in game 2026-12-09: Porrima III & Mars)
- `tools/build_plugin.py` (`PlayerDiving.esm`, append-only local IDs preserving `0x800..0x80A`):
  - `0x80B` `PD_BreatherEnvModKW` (`KYWD`): marker keyword stamped by `PD_Breather_ENV`.
  - `0x80C` `PD_Breather_ENV` (`OMOD`, cloned from `mod_Clothes_ENV_Hasmat_01`): adds `PD_BreatherEnvModKW` +
    `+40 ENV_Resist_Airborne` (`0` Thermal / Corrosive / Radiation), attached to `PD_Breather`'s `OBTS` so newly
    crafted or store-bought breathers show **Airborne 40** on the inventory card.
  - `PD_HelmetAir` (`0x806`, `SPEL`): added a second effect (`EnvironmentalConditioning_AirboneResist` `0x001CC00A`,
    mag `40`, `MUID = 2`) gated on `WornHasKeyword(PD_BreatherKeyword) == 1 AND WornHasKeyword(PD_BreatherEnvModKW) == 0`,
    so existing breathers crafted before this update also receive `+40` Airborne resistance without ever double-stacking.
  - `0x80D` `PD_CND_BreatherAtmo` (`CNDF`): `WornHasKeyword(PD_BreatherKeyword) == 1` AND
    `PlanetAtmosphereType00None == 0` (not vacuum) AND `PlanetAtmosphereToxicity00Corrosive == 0` (not corrosive).
  - Overrides `ENV_CND_CanBreathe_Completely` (`001BBAB4`, appends `OR PD_CND_BreatherAtmo == 1`) and
    `ENV_CND_BaseO2_Reduce` (`0023C7B6`, appends `AND PD_CND_BreatherAtmo == 0`): enables breathing in temperate
    pressurized non-O2 atmospheres (`CO2`, `N2`, `H2`, `M`) and removes the `Low O2` stamina penalty while wearing
    the rebreather, while vacuum, corrosive atmospheres, extreme heat/cold, and solar radiation still require a spacesuit.

## 2026-12-09: seabed caustics in the water shader (S3), CONFIRMED in game 2026-12-09

User: "it looks pretty amazing ... with no noticeable frame rate drop (outside vs underwater)".

User: "can [caustics] work with the shaders now?" / "want to test the fps impact". In the water PS (render_fx.cpp):
each scene point P (camera-relative, from depth) traces the refracted sun back to its surface entry and samples the
shafts' focus() pattern there (own frequency, [Shader] caustics_scale 1.2/m); the dual-source transmit factor is
multiplied by 1 + g (f - 0.15) (scene is R11G11B10_FLOAT, not clamped). g: strength (caustics), facing = N.sun with
N from ddx/ddy of P (taken outside branches), daylight, sunBlocked() shade (caustics_shadows), blur 1/(1 + depth *
caustics_blur), Kd fade with depth, footprint anti-alias. Constants: water pass now 56 (kWaterConstants, + caus);
creature passes still copy the first 52. Live key caustics_key (Numpad . 0x6E): on -> no shadows -> off, logged
"[fx] seabed caustics: ..." for FPS A/B.
Creatures (2026-12-09, untested): causticGain(wpos) in the creature shader multiplies the direct sunlight of fish
(PS) and of jellies / seabed life (litBy) by the same pattern. The creature root signature is full (63 + table), so
drawFish copies the caustic settings into water slots creature shaders never read: misc.x strength, misc2.x
frequency, misc2.z blur. No derivatives there (branches): footprint from distance. No shadowing on creatures.
