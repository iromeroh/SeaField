#pragma once

#include "logger.h"

// How much animal life the player's current planet has, from its planet data (PNDT) keywords (Starfield.esm):
// PlanetFaunaAbundance00None (0x295EAF) .. 04Abundant (0x295EAC), PlanetFaunaExists (0x169593).
// The planet comes from Papyrus ObjectReference.GetCurrentPlanet's native (Address Library 118491,
// PlanetData* (vm, stackId, ref)); the keyword list is found inside the planet data at runtime by the
// BGSKeywordForm vtable (research/FINDINGS.md "Planet life"). Main thread only.
namespace PlanetLife
{
// 0 none, 0.25 primordial, 0.5 marginal, 0.75 moderate, 1 abundant; < 0 unknown (no planet / not readable).
float faunaLevel(Logger& logger);
}
