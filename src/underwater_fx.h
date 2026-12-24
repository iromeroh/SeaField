#pragma once

#include "logger.h"

#include "sfse/PluginAPI.h"

#include <cstdint>
#include <vector>

// Underwater optics. Our image space modifier PD_UnderwaterImod (SeaField.esm) is triggered once while the
// first-person camera is underwater; every frame the DLL rewrites its Cinematic tint and fade colours from a
// physical model of the water the player is in:
//
//   transmittance   T(c) = exp(-Kd(c) * depth)            per colour channel c (Beer-Lambert, diffuse attenuation)
//   tint colour     = T / max(T) * lum(T)^(1 - adaptation) hue of the surviving light; the eye adapts to most of
//                                                         the brightness loss, so only part of it shows
//   tint amount     = tintAmount * (1 - lum(T))           grows as light is lost
//   haze (fade)     = hazeColour * T, alpha = haze * (1 - exp(-depth / 2))   suspended particles (veiling light)
//
// Kd values are measured diffuse attenuation coefficients (1/m; Jerlov water types for oceans, turbid coastal and
// lake values for algae, silt and mud) mapped to the vanilla water forms, overridable per water form in the INI.
// Without SeaField.esm it falls back to plain darkening with vanilla Pitch_Black_Imod.
namespace UnderwaterFx
{
struct WaterProfile
{
    std::uint32_t waterFormId{ 0 };
    float kd[3]{ 0.35f, 0.08f, 0.045f };     // diffuse attenuation R, G, B (1/m)
    float haze{ 0.10f };                     // 0..1 particle haze at full development
    float hazeColour[3]{ 0.05f, 0.20f, 0.30f };
};

struct Experiment
{
    int index{ -1 };     // DNAM float index
    float scale{ 1.0f };
};

enum class MenuStyle
{
    kDefault,   // vanilla Starfield menus (no underwater tint or watery background)
    kDark,      // deep, dark aquatic backdrop; 3D items, ships, and planets stay sharp and readable
    kFull,      // full underwater effect in menus (vibrant watery background)
};

struct Config
{
    bool enabled{ true };
    bool diagnostics{ true };
    float startDepth{ 0.05f };       // camera metres below the surface before the optics start
    float adaptation{ 0.75f };      // 0 = full brightness loss shows, 1 = only the colour shift
    float tintAmount{ 0.5f };       // tint blend at total light loss
    float brightnessFloor{ 0.04f }; // never darker than this (keeps abyssal dives playable)
    float fadePerSecond{ 20.0f };    // how fast the effect fades in/out when the camera crosses the surface
    bool oxygenBar{ true };          // the HUD oxygen bar shows the breath left underwater (no helmet)
    MenuStyle menuStyle{ MenuStyle::kDefault };   // how fullscreen 3D menus look while underwater
    std::uint32_t fallbackImod{ 0x00194259 };   // Pitch_Black_Imod, used only without SeaField.esm
    WaterProfile fallback{};        // unknown water forms (Jerlov type II ocean)
    std::vector<WaterProfile> profiles;   // INI overrides
    // Research: log the water form's DNAM block and toggle in-memory scalings with two keys while underwater.
    bool waterProbe{ true };
    int experimentKeyA{ 0x6D };   // Numpad -: shader water colour brightness x0.5 (F10/F11 belong to Star Radio)
    int experimentKeyB{ 0x6B };   // Numpad +: x2
    int surfaceKeyDown{ 0x6F };   // Numpad /: surface (sky window) brightness x0.5
    int surfaceKeyUp{ 0x6A };     // Numpad *: x2
    int causticsKey{ 0x6E };      // Numpad .: seabed caustics on -> without shadows -> off (FPS comparison)
    int sunProbeKey{ 0x23 };      // End: log Sky unit vectors (find the sun direction)
    std::vector<Experiment> experiments[2]{
        // in-memory indices (the loaded block is reordered vs. the DNAM file): 34-36 = file 4-6 per-channel triple
        { { 0, 0.15f }, { 34, 0.15f }, { 35, 0.15f }, { 36, 0.15f } },
        { { 19, 0.1f }, { 20, 0.1f }, { 21, 0.1f }, { 28, 0.1f }, { 29, 0.1f }, { 30, 0.1f } },
    };
};

bool install(const SFSEInterface* sfse, Logger& logger, const Config& config);

// From the swim step (physics thread): the water surface height (world z).
void reportWaterSurface(float waterZ);

// SFSE load messages: reset per-session state (PD_HelmetAir is re-checked on the next swim).
void onGameLoad();

// From the swim step (physics thread): metres the camera is below the water surface (negative = above).
void reportCameraDepth(float depth);
}
