#pragma once

#include "logger.h"

// Player diving: hooks the physics step of the swimming character state (bhkCharacterStateSwimming vfunc 8).
//
// Vanilla (Starfield 1.16.244, research/FINDINGS.md): for the player's controller the step keeps the body at the
// float line `waterZ - fPlayerWaterSurface:Havok` (1.2 m). Below it, `bUpFloat` raises the vertical speed to at
// least `fUpFloatSpeed` (1 m/s up); above it, `bDownFloat` sinks at `fDownFloatSpeed` (0.1 m/s). We run the vanilla
// step first, then, while the player is diving, replace only the vertical velocity with our own.
struct DiveConfig
{
    bool enabled{ true };          // false = diagnostics only, vanilla swimming untouched
    bool diagnostics{ true };      // once-per-second log of the player's swim controller
    int diveKey{ 'C' };            // hold to swim down (virtual-key code)
    int riseKey{ 0x20 };           // hold to swim up (VK_SPACE)
    int diveButton{ 0x2000 };      // gamepad button to dive (Starfield idCode; 0x2000 = B / Circle, 0 = off)
    int riseButton{ 0x8000 };      // gamepad button to rise (Starfield idCode; 0x8000 = Y / Triangle, 0 = off)
    bool pitchSteering{ true };    // moving while looking down/up also dives/rises
    float pitchDeadzoneDeg{ 15.0f };
    int pitchAxis{ 0 };            // camera matrix axis read as forward: 0 = column Y, 1 = row Y (see [cam] log)
    float diveSpeed{ 2.0f };       // m/s
    float riseSpeed{ 2.5f };       // m/s
    float idleRiseSpeed{ 0.15f };  // m/s drift up with no input underwater (0 = neutral buoyancy)
    float acceleration{ 4.0f };    // m/s^2 towards the wanted vertical speed
    float takeOverMargin{ 0.25f }; // m below the vanilla float line before diving mode starts/ends
    float plunge{ 1.0f };          // water-entry plunge depth multiplier when jumping/falling into water (0 = off)
};

namespace SwimHook
{
bool install(Logger& logger, const DiveConfig& config);

// True while the player is diving (below the vanilla float line under dive control), as of the last half second.
// Thread-safe: written by the physics-thread swim step, read by the camera hook on the main thread.
bool isDiving();
}
