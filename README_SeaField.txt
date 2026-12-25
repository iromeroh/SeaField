========================================================================
 SeaField - Version 1.1
 Underwater Diving, Optics, Marine Life, Outposts & Rebreather for Starfield
========================================================================

DESCRIPTION
-----------
SeaField adds full underwater exploration and seabed outpost building to
Starfield. Dive freely beneath the surface in first or third person with
keyboard/mouse or controller, explore oceans and lakes lit by realistic
water absorption, wind-driven waves, sunlight shafts, seabed caustics,
drifting bubbles, and diver-lamp beams, encounter endemic marine life
unique to each living world, equip a wearable Aquatic Rebreather, and
build dry underwater outpost bases with glass domes overlooking the sea.


FEATURES
--------
Diving & Swimming
  - Dive and rise freely underwater using keyboard keys, controller buttons,
    or by looking up/down while swimming forward.
  - Plunge momentum: jumping or falling into water carries you beneath the
    surface in proportion to your entry speed.
  - Smooth underwater buoyancy, acceleration, and surface transitions.
  - Full third-person camera support underwater (removes the vanilla surface
    clamp while diving).
  - Breath tracking via the HUD oxygen bar when diving without a helmet or
    rebreather, using the game's native drowning mechanics.

Underwater Outposts & Dry Habs
  - Build outposts directly on the ocean floor: place Outpost Beacons,
    habs, glass domes, airlocks, and props underwater.
  - Fully submerged sealed habs stay dry inside: walk, craft, and breathe
    normally indoors while looking out through glass domes and windows at
    the underwater scenery and marine life outside.
  - Buildable Crew Muster Mat (Outpost Builder -> Miscellaneous, limit 1
    per outpost): automatically recalls swimming outpost crew indoors when
    you arrive at your base, or activate the mat to muster any swimming
    crew indoors on demand while leaving crew already inside untouched.
  - Marine seabed life and bubbles stay clear of submerged hab hulls and
    domes.
  - Note: A hab must be completely underwater (roof/dome fully below the
    waterline) to stay dry inside. Half-submerged habs that straddle the
    water surface remain flooded so movement and visuals match the water
    level.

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

Underwater Optics & Bubbles
  - Real-time underwater visuals integrated directly into the scene with
    full support for TAA, DLSS, FSR2, FSR3, XeSS, native rendering (even
    with TAA and Motion Blur disabled), dynamic resolution, and frame
    generation.
  - Per-water-type color and visibility (clear oceans, dark oceans, lakes,
    algae blooms, silt, mud, sulfuric water) — all customizable in the INI.
  - Underside of the water surface with Snell's window, animated waves driven
    by each planet's live weather wind, sun glint, and wave refraction of
    structures above the surface.
  - Underwater sunlight shafts and animated seabed/creature caustics shaped
    by surface waves, day/night cycles, planet local time, depth blur, and
    shadows cast by piers, hulls, cliffs, and islands.
  - Subtle underwater bubble trails rising periodically from the diver, plus
    sparse natural bubble streams rising from the seabed.
  - Diver's lamp support (helmet light / flashlight): reveals the vivid true
    colors of deep-water creatures and casts a volumetric underwater beam
    with drifting particles.
  - Configurable underwater menu theme: fullscreen menus (Inventory, Ship,
    Star Map, Skills, Powers, etc.) use a darker local-water backdrop by
    default so items, ships, and planets stay crisp and readable underwater,
    with vanilla (default) and full-water themes also available in
    SeaField.ini.

Endemic Marine Life
  - Procedurally generated, planet-endemic marine ecosystems scaled to each
    planet's fauna abundance (lifeless worlds remain barren).
  - Five swimmer groups: reef fish, armored fish, Anomalocaris, Pikaia
    ribbon-fins, and Marella spined arthropods.
  - Translucent, bioluminescent jellies in deeper water (classic bells,
    phantoms, sacs, crowns, box jellies, cauliflowers, siphonophores, and
    rainbow comb jellies) that drift calmly and slowly evade an approaching
    diver.
  - Seven seabed life forms: retreating polyps and sea pens, starfish,
    deep-sea cucumbers, Hallucigenia, iridescent Wiwaxia, and five-eyed
    Opabinia, complete with seabed sunlight shadows and bioluminescence.


WHAT'S NEW IN 1.1
-----------------
- Added full controller support for diving and rising (B/Circle to dive,
  Y/Triangle to rise, customizable for Xbox, PlayStation, Switch, and
  Steam Deck controllers).
- Added plunge momentum when jumping or falling into water.
- Added underwater outpost building (place beacons, habs, domes, and props
  on the seabed), dry interiors for fully submerged sealed habs with clear
  underwater views through glass domes and windows, and a buildable Crew
  Muster Mat (Outpost Builder -> Miscellaneous, limit 1 per outpost) that
  recalls swimming outpost crew indoors on arrival or on demand.
- Added subtle diver breath bubbles and ambient seabed bubble streams.
- Added [Underwater] menu_style setting (dark by default, or default /
  full) so Inventory, Ship, and Star Map menus stay clear and readable
  underwater.
- Improved rendering compatibility: underwater visuals and marine life now
  work automatically even when Temporal AA (bTemporalAA_idTech7=0) and
  Motion Blur are disabled, across DLSS, FSR2, FSR3, XeSS, and native
  rendering.
- Improved underwater NPC handling so crew members who spawn outside on
  the seabed transition into swimming instead of getting stuck walking on
  the ocean floor.


REQUIREMENTS
------------
- Starfield (Steam PC, 1.16.244 or compatible Address Library version)
- Starfield Script Extender (SFSE)
- Address Library for SFSE Plugins (All in One)


INSTALLATION
------------
Vortex / Mod Organizer 2 (Recommended):
  1. Install the *_Vortex.zip archive with your mod manager.
  2. Enable the mod and make sure SeaField.esm is enabled in your load
     order.
  3. Launch Starfield through SFSE.

Manual Installation (PC):
  - From *_Vortex.zip: extract the Data folder into your Starfield game
    directory (next to Starfield.exe) and merge when prompted.
  - From *_Creations_PC.zip: extract the contents directly into your
    Starfield\Data folder.
  - Enable *SeaField.esm in:
      %LOCALAPPDATA%\Starfield\Plugins.txt
  - Launch Starfield through SFSE.

Updating from 1.0:
  - Overwrite all files except Data\SFSE\Plugins\SeaField.ini if you have
    customized your settings. Compare your INI with SeaField.ini.example
    to see the new options (controller buttons, plunge, menu_style,
    [Bubbles], [DryHabs], and [Outpost]).

Uninstalling:
  - Disable/remove the mod in your mod manager, or delete:
      Data\SeaField.esm
      Data\SeaField - Main.ba2
      Data\SFSE\Plugins\SeaField.dll
      Data\SFSE\Plugins\SeaField.ini
      Data\SFSE\Plugins\SeaField.ini.example
  - Remove *SeaField.esm from Plugins.txt if installed manually.


CONTROLS
--------
Keyboard & Mouse:
  C                  Hold to dive down
  Space              Hold to rise up
  Look + Move Fwd    Pitch steering: looking down/up while swimming forward
                     dives or rises automatically
  F                  Toggle flashlight / headlamp (illuminates deep-water
                     creatures and projects the volumetric underwater beam)

Controller (Xbox / PlayStation / Switch / Steam Deck):
  B / Circle         Hold to dive down
  Y / Triangle       Hold to rise up
  Look + Move Fwd    Pitch steering works with thumbsticks as well
  (Both buttons can be remapped in SeaField.ini under [Dive].)

Live Underwater Tuning Keys (optional, active only while submerged):
  Numpad - / +       Halve / double underwater water brightness
  Numpad / / *       Halve / double underwater surface sky brightness
  Numpad .           Cycle seabed caustics (on -> no shadows -> off)
  (Values are written to the log so you can copy them into SeaField.ini.)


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
  Data\SFSE\Plugins\SeaField.ini

Every option is documented in Data\SFSE\Plugins\SeaField.ini.example:
  [General]     Log verbosity (loglevel)
  [Dive]        Dive/rise keys and controller buttons, speeds, buoyancy,
                pitch steering, plunge momentum
  [Underwater]  Depth tint, adaptation, oxygen bar, fullscreen menu style
                (menu_style = dark | default | full), custom water color
                overrides, live tuning hotkeys
  [Shader]      Visibility distance scale, surface brightness & refraction,
                wave scale/speed/wind response, seabed & creature caustics,
                light shafts & shadows, diver lamp & volumetric beam
  [Fauna]       Swimmer shoal count, density, size, speed, shimmer, planet
                fauna filtering
  [Jellies]     Jelly count, size, speed, bioluminescence, minimum depth
  [Seabed]      Seabed creature count, size, hide distance, glow, shadows,
                skipped planet list (defaults to Volii Alpha)
  [Bubbles]     Diver breath bubbles and ambient seabed bubbles (toggle,
                density, size, brightness)
  [DryHabs]     Dry interiors for fully submerged sealed outpost habs
  [Outpost]     Underwater outpost beacon and module placement


COMPATIBILITY & LOAD ORDER
--------------------------
- SeaField.esm is a light master (ESL-flagged ESM) and uses a minimal
  footprint.
- To support non-O2 pressurized atmosphere breathing with the Aquatic
  Rebreather, SeaField.esm edits two vanilla condition forms:
    ENV_CND_CanBreathe_Completely (001BBAB4)
    ENV_CND_BaseO2_Reduce         (0023C7B6)
  If you use another survival or environmental overhaul that edits those
  same records, load SeaField.esm after it (or create a simple patch) to
  keep pressurized-atmosphere rebreather support active.
- Store availability adds the Aquatic Rebreather to 9 vanilla vendor
  leveled lists. If another mod overwrites the same vendor lists, the
  rebreather remains craftable at any Industrial Workbench.
- Underwater optics and marine life are compatible with TAA, DLSS, FSR2,
  FSR3, XeSS, native rendering (including with bTemporalAA_idTech7=0 and
  Motion Blur off), dynamic resolution, and frame generation.


KNOWN QUIRKS & TROUBLESHOOTING
------------------------------
- Underwater outpost roof depth:
    Make sure submerged habs and domes sit completely below the water
    surface to stay dry inside. Habs whose roofs or upper walls touch or
    poke above the waterline intentionally stay flooded.
- Outpost crew after fast travel:
    When fast-traveling back to an underwater outpost, Starfield may spawn
    assigned crew outside near the outpost beacon on the seabed. SeaField
    nudges submerged NPCs into swimming, and placing a Crew Muster Mat
    (Outpost Builder -> Miscellaneous, 2 Fiber + 1 Polymer, limit 1 per
    outpost) inside a dry hab automatically brings swimming crew indoors
    shortly after you arrive (or whenever you activate the mat). Assigning
    crew to Crew Stations inside dry habs also helps keep them occupied
    indoors.
- Missing underwater visuals or marine life:
    Verify that SeaField.esm is enabled in your load order, that you
    launched Starfield through sfse_loader.exe, and that Address Library
    for SFSE Plugins is installed. Check the log file below for details.
- Customizing a specific location's water color:
    If a water retexture mod makes a lake or ocean look different from
    above than it does underwater, you can override any water type in
    SeaField.ini under [Underwater] using a "water = ..." line (examples
    and form IDs are listed in SeaField.ini.example).
- Log file:
    Documents\My Games\Starfield\SFSE\Logs\SeaField.log


LICENSE & CREDITS
-----------------
Author: comespm
License: GNU General Public License v3.0 (GPL-3.0). See LICENSE.txt for the
full license text.
