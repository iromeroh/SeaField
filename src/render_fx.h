#pragma once

#include "logger.h"

// Underwater distance absorption drawn into the frame (docs/DESIGN_PLAN.md "water shader", research/FINDINGS.md
// "Render graph"). Hooks CreationRendererPrivate::TemporalAA_idTech7RenderPass execute; before the original it draws
// one fullscreen triangle on the engine's own command list into the scene colour (render-graph key 0x1f,
// R11G11B10F), reading the depth buffer (key 0x29, D32S8):
//
//     scene = scene * T + inscatter * (1 - T),   T = exp(-Kd * distance) per colour channel   (dual-source blend)
//
// then restores every piece of graphics state it touched (tracked through the command list's vtable), so the
// engine's state caches stay valid.
namespace RenderFx
{
struct Config
{
    bool enabled{ true };
    float nearPlane{ 0.1f };      // metres; depth is assumed reverse-Z, viewZ = near / depth (calibration pending)
    float maxDistance{ 400.0f };  // metres; farther pixels (sky) are treated as this far
    float inscatterScale{ 4.0f }; // brightness of the water colour that replaces lost light
    float distanceScale{ 0.5f };  // view-distance absorption = Kd * this (gameplay visibility; 1 = Kd as is)
};

bool install(Logger& logger, const Config& config);

// Main thread, every frame: the underwater state from UnderwaterFx. strength 0 = off.
void publish(float strength, const float kd[3], const float inscatter[3]);
}
