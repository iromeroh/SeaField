#pragma once

#include "logger.h"

#include <cstdint>

// How much animal life the player's current planet has. The planet comes from Papyrus
// ObjectReference.GetCurrentPlanet's native (Address Library 118491, PlanetData* (vm, stackId, ref)), asked again
// only when the player's cell changes; its form ID is looked up in a table generated from Starfield.esm's planet
// keywords (tools/gen_planet_fauna.py -> planet_fauna_table.inc: PlanetFaunaAbundance00None..04Abundant,
// PlanetFaunaExists). Planets from other plugins are unknown. Main thread only.
namespace PlanetLife
{
// 0 none, 0.25 primordial, 0.5 marginal, 0.75 moderate, 1 abundant (0.2: fauna exists, rated none);
// < 0 unknown (no planet, or not a Starfield.esm planet).
float faunaLevel(Logger& logger);
// Form ID of the planet faunaLevel() last found (0: none yet); seeds the planet's endemic species.
std::uint32_t planetId();
}
