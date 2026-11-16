#pragma once

#include "logger.h"

#include "sfse/PluginAPI.h"

// Third-person camera underwater. Vanilla (1.16.244, research/FINDINGS.md) clamps the third-person camera height in
// FUN_141E964B0 (Address Library ID 113493):
//     GetWaterHeight(player->parentCell, &boundCenter, &waterZ, &waterForm, ...)   // call at +0x411, ID 62673
//     camZ = max(waterZ + 0.075, camZ)
// We redirect that one call: while the player is diving the water is reported 10 km down, so the max() keeps the
// camera's own height and it follows the diver below the surface. Surface swimming is untouched.
namespace CameraHook
{
bool install(const SFSEInterface* sfse, Logger& logger);
}
