#pragma once

#include "logger.h"

// Underwater light drawn into the frame (docs/DESIGN_PLAN.md "water shader", research/FINDINGS.md "Render graph").
// Hooks CreationRendererPrivate::TemporalAA_idTech7RenderPass execute; before the original it draws one fullscreen
// triangle on the engine's own command list into the scene colour (render-graph key 0x1f, R11G11B10F), reading the
// depth buffer (key 0x29, D32S8). Per pixel, along the view ray (world rays from NiCamera::worldToCam):
//
//   - absorption:  T = exp(-c * underwater path)                         c = Kd * distance_scale, per channel
//   - in-scatter:  water colour lit by the sunlight reaching each point of the ray (brighter towards the surface)
//   - surface from below: Snell's window (sky + sun glint) within 48.6 degrees of straight up, the darker
//     reflected deep water outside it
//   - light shafts: the in-scatter modulated by a world-fixed wave-focus pattern, along the refracted sun direction
//
// scene = scene * T + light (dual-source blend). Afterwards every piece of graphics state it touched is restored
// (tracked through the command list's vtable), so the engine's state caches stay valid.
namespace RenderFx
{
struct Config
{
    bool enabled{ true };
    float nearPlane{ 0.1f };          // metres; fallback when the camera's own near plane cannot be read
    float maxDistance{ 400.0f };      // metres; farther pixels (sky) are treated as this far
    float inscatterScale{ 4.0f };     // brightness of the water colour that replaces lost light
    float distanceScale{ 0.5f };      // view-distance absorption = Kd * this (gameplay visibility; 1 = Kd as is)
    float surfaceBrightness{ 3.0f };  // sky brightness seen through the surface from just below it
    float surfaceBlend{ 0.85f };      // 0..1: how much of the engine's own underside of the surface we replace
    float shafts{ 0.8f };             // 0..1: light shaft contrast
    float shaftScale{ 0.15f };        // pattern frequency (1/m): higher = thinner, more numerous shafts
    float shaftShadows{ 1.0f };       // structures above the water block the shafts (screen-space; 0 = off)
    float glint{ 20.0f };             // sun glint brightness through the window
    float waveSize{ 1.0f };           // surface wave size multiplier (bigger = longer waves)
    float waveSpeed{ 1.0f };          // surface wave speed multiplier
    float waveChop{ 0.35f };          // how steeply the waves tilt the surface in calm weather
    float windEffect{ 1.0f };         // 0..1: how much the weather's wind grows, speeds and steepens the waves
    float refraction{ 1.0f };         // what is above the surface, seen from below, wavers with the waves (0 = off)
    float lamp{ 1.0f };               // the helmet light's strength on our creatures (0 = off)
    float lampBeam{ 1.0f };           // volumetric scatter plume of the diver's lamp beam in water (0 = off)
    float caustics{ 1.0f };           // seabed caustics: wave-focused sunlight on the ground (0 = off)
    float causticsScale{ 1.2f };      // caustic pattern frequency (1/m): higher = smaller cells
    float causticsBlur{ 0.12f };      // how fast the pattern blurs with depth (per metre)
    float causticsShadows{ 1.0f };    // structures above the water shade the caustics (screen-space; 0 = off)
};

// Main thread, every frame: the water state from UnderwaterFx.
struct WaterView
{
    float strength{ 0.0f };      // 0 = off
    float kd[3]{};               // diffuse attenuation (1/m)
    float inscatter[3]{};        // water colour at the camera depth, lit (already scaled by the live gain)
    float cameraDepth{ 0.0f };   // metres below the surface
    float toSun[3]{ 0.0f, 0.0f, 1.0f };   // underwater (refracted) direction towards the sun, world, z up
    float daylight{ 0.0f };      // 0 night .. 1 day
    float surfaceGain{ 1.0f };   // live multiplier of surface brightness
    float wind{ -1.0f };         // 0..1 weather wind strength, < 0 unknown
    float windDir[2]{ 1.0f, 0.0f };   // world xy direction the wind blows towards
    float fauna{ -1.0f };        // the planet's fauna level 0..1 (planet_life.h), < 0 unknown
    std::uint32_t planet{ 0 };   // the planet's form ID: seeds its endemic species (life_common.h)
    float player[3]{};           // the player character's position (feet), world
    bool playerOk{ false };
    float playerHead[3]{};       // the player character's head (C_Head bone or fallback), world
    bool playerHeadOk{ false };
    bool firstPerson{ false };   // camera is in first person
    bool dryInterior{ false };   // camera is inside a submerged dry hab (mask interior, show water beyond glass)
    float menuDark{ 0.0f };      // 0..1 smooth blend into dark aquatic menu theme (real darker water, crisp 3D items)
    bool helmetLight{ false };   // the player's helmet light is on (lights our creatures, render_fx.cpp)
    int causticsMode{ 0 };       // live (Numpad .): 0 as configured, 1 without shadows, 2 off
};

bool install(Logger& logger, const Config& config);
void publish(const WaterView& view);
}
