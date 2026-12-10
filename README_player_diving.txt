========================================================================
 PlayerDiving - Version 1.0
 Underwater Diving, Optics, Marine Life & Aquatic Rebreather for Starfield
========================================================================

DESCRIPTION
-----------
PlayerDiving adds full underwater exploration to Starfield. Dive freely beneath
the surface in first or third person, explore oceans and lakes lit by
physically inspired water absorption, wind-driven surface waves, sunlight
shafts, and volumetric diver-lamp beams, encounter endemic procedural marine
life unique to each living world, and gear up with a wearable Aquatic
Rebreather.


FEATURES
--------
Diving & Swimming
  - Dive and rise freely underwater using dedicated keys or by looking up/down
    while swimming forward.
  - Smooth underwater buoyancy, acceleration, and surface transitions.
  - Full third-person camera support underwater (removes the vanilla surface
    clamp while diving).
  - Breath tracking via the HUD oxygen bar when diving without a helmet or
    rebreather, using the game's native drowning mechanics.

Aquatic Rebreather
  - Custom futuristic closed-circuit rebreather mask (apparel Face/Mask slot,
    wearable with regular clothes without a spacesuit or helmet).
  - Enables indefinite underwater breathing without a spacesuit helmet.
  - Grants +40 Airborne resistance (0 Thermal / Corrosive / Radiation).
  - Allows breathing in non-corrosive pressurized atmospheres (CO2, N2, H2,
    Methane) and removes the Low O2 stamina penalty when worn without a
    spacesuit. Vacuum (None), corrosive atmospheres, extreme heat/cold, and
    solar radiation still require a spacesuit.
  - Craftable at any Industrial Workbench and stocked at major stores across
    the Settled Systems.

Underwater Optics & Lighting
  - Real-time D3D12 underwater shader integrated directly into the scene with
    full support for TAA, DLSS, FSR2, XeSS, dynamic resolution, and frame
    generation.
  - Per-water-type spectral absorption and visibility (clear oceans, dark
    oceans, lakes, algae blooms, silt, mud, sulfuric water).
  - Underside of the water surface with Snell's window, animated waves driven
    by each planet's live weather wind, sun glint, and wave refraction of
    structures above the surface.
  - Underwater sunlight shafts and animated seabed/creature caustics modulated
    by surface waves, day/night cycles, planet local time, depth blur, and
    screen-space shadow occlusion from piers, hulls, cliffs, and islands.
  - Diver's lamp support (helmet light / flashlight): reveals the vivid true
    colors of deep-water creatures and casts a volumetric underwater beam
    scatter plume with drifting particles.

Endemic Marine Life
  - Procedurally generated, planet-endemic marine ecosystems scaled to each
    planet's fauna abundance (lifeless worlds remain barren).
  - Five evolutionary swimmer clades: reef teleosts, armored placoderms,
    Anomalocaris, Pikaia ribbon-fins, and Marella spined arthropods.
  - Translucent, bioluminescent jellies in deeper water (classic bells,
    phantoms, sacs, crowns, box jellies, cauliflowers, siphonophores, and
    rainbow comb jellies) that drift calmly and slowly evade an approaching
    diver.
  - Seven seabed life forms: retreating polyps and sea pens, starfish,
    deep-sea cucumbers, Hallucigenia, iridescent Wiwaxia, and five-eyed
    Opabinia, complete with seabed sunlight shadows and bioluminescence.


REQUIREMENTS
------------
- Starfield (Steam PC, 1.16.244 or compatible Address Library version)
- Starfield Script Extender (SFSE)
- Address Library for SFSE Plugins (All in One)


INSTALLATION
------------
Vortex / Mod Organizer 2 (Recommended):
  1. Install the *_Vortex.zip archive with your mod manager.
  2. Enable the mod and make sure PlayerDiving.esm is enabled in your load
     order.
  3. Launch Starfield through SFSE.

Manual Installation (PC):
  - From *_Vortex.zip: extract the Data folder into your Starfield game
    directory (next to Starfield.exe) and merge when prompted.
  - From *_Creations_PC.zip: extract the contents directly into your
    Starfield\Data folder.
  - Enable *PlayerDiving.esm in:
      %LOCALAPPDATA%\Starfield\Plugins.txt
  - Launch Starfield through SFSE.

Updating:
  - Overwrite all files except Data\SFSE\Plugins\PlayerDiving.ini if you have
    customized your settings. Compare your INI with PlayerDiving.ini.example
    to see any newly added options.

Uninstalling:
  - Disable/remove the mod in your mod manager, or delete:
      Data\PlayerDiving.esm
      Data\PlayerDiving - Main.ba2
      Data\SFSE\Plugins\PlayerDiving.dll
      Data\SFSE\Plugins\PlayerDiving.ini
      Data\SFSE\Plugins\PlayerDiving.ini.example
  - Remove *PlayerDiving.esm from Plugins.txt if installed manually.


CONTROLS
--------
  C                  Hold to dive down
  Space              Hold to rise up
  Look + Move Fwd    Pitch steering: looking down/up while swimming forward
                     dives or rises automatically
  F                  Toggle flashlight / headlamp (illuminates deep-water
                     creatures and projects the volumetric underwater beam)

Live Underwater Tuning Keys (optional, active only while submerged):
  Numpad - / +       Halve / double underwater in-scatter brightness
  Numpad / / *       Halve / double underwater surface sky brightness
  Numpad .           Cycle seabed caustics (on -> no shadows -> off)
  (Values are logged so you can copy preferred numbers into PlayerDiving.ini.)


AQUATIC REBREATHER - WHERE TO GET IT
------------------------------------
Crafting (Industrial Workbench):
  - 3 Polymer
  - 2 Zero Wire
  - 2 Argon

Vendors (Apparel section):
  - New Atlantis: Outland, Jemison Mercantile, UC Distribution
  - Neon: Sieghart's Outfitters, Newill's Goods
  - Akila City: Shepherd's General Store
  - Paradiso: Paradiso General Goods
  - Galaxy-wide: Trade Authority kiosks/stores & civilian outpost general goods

Tip: On non-O2 planets (such as CO2, N2, H2, or Methane worlds), Starfield
automatically displays an equipped spacesuit over apparel. Unequip your
spacesuit while wearing regular clothes and the Aquatic Rebreather to walk
around visibly wearing the mask.


CONFIGURATION
-------------
All settings live in:
  Data\SFSE\Plugins\PlayerDiving.ini

Every option is documented in Data\SFSE\Plugins\PlayerDiving.ini.example:
  [General]     Log verbosity (loglevel)
  [Dive]        Dive/rise keys, speeds, buoyancy, pitch steering
  [Underwater]  Depth tint, adaptation, oxygen bar, custom water profiles,
                live tuning hotkeys
  [Shader]      Visibility distance scale, surface brightness & refraction,
                wave scale/speed/wind response, seabed & creature caustics
                (caustics, caustics_scale, caustics_blur, caustics_shadows),
                light shafts & shaft shadows, diver lamp intensity (lamp) and
                volumetric beam (lamp_beam)
  [Fauna]       Swimmer shoal count, density, size, speed, shimmer, planet
                fauna filtering
  [Jellies]     Jelly count, size, speed, bioluminescence, minimum water depth
  [Seabed]      Seabed creature count, size, hide distance, glow, shadows,
                skipped planet list (defaults to Volii Alpha)


COMPATIBILITY & LOAD ORDER
--------------------------
- PlayerDiving.esm is a light master (ESL-flagged ESM) and uses a minimal
  footprint.
- To support non-O2 pressurized atmosphere breathing with the Aquatic
  Rebreather, PlayerDiving.esm edits two vanilla condition forms:
    ENV_CND_CanBreathe_Completely (001BBAB4)
    ENV_CND_BaseO2_Reduce         (0023C7B6)
  If you use another survival or environmental overhaul that edits those same
  records, load PlayerDiving.esm after it (or create a simple compatibility
  patch) to keep pressurized-atmosphere rebreather support active.
- Store availability adds the Aquatic Rebreather to 9 vanilla vendor container
  leveled lists. If another mod overwrites the same vendor lists, the
  rebreather remains craftable at any Industrial Workbench.
- Underwater optics and marine life are rendered via a lightweight D3D12 hook
  before TemporalAA and are compatible with DLSS, FSR2, XeSS, dynamic
  resolution, and frame generation.


TROUBLESHOOTING
---------------
- Log file:
    Documents\My Games\Starfield\SFSE\Logs\PlayerDiving.log
- If underwater visuals or the Aquatic Rebreather do not appear, confirm that
  PlayerDiving.esm is enabled in your load order and that you launched via
  sfse_loader.exe.
- If you want detailed per-second swim/underwater status entries for tuning,
  set diagnostics = true under [Dive] and/or [Underwater] in PlayerDiving.ini.


LICENSE & CREDITS
-----------------
Author: comespm
License: GNU General Public License v3.0 (GPL-3.0). See LICENSE.txt for the
full license text.
