#include "planet_life.h"

#include "RE/P/PlayerCharacter.h"

#include <cstdint>
#include <cstdio>

#include <windows.h>

namespace
{
using GetCurrentPlanet = void* (*)(void* vm, std::uint32_t stackId, void* ref);

constexpr std::uint64_t kGetCurrentPlanetId = 118491;   // Papyrus ObjectReference.GetCurrentPlanet native

struct PlanetFauna
{
    std::uint32_t id;   // PNDT form ID in Starfield.esm (load index 00)
    float level;
};

// Planets with animal life, generated from Starfield.esm by tools/gen_planet_fauna.py (sorted by form ID).
// Reading the keywords from the live planet data failed: the planet data holds per-category default keywords
// (fauna None for every planet), and searching deeper for the record's own list stalled the game (2026-11-27).
constexpr PlanetFauna kPlanets[] = {
#include "planet_fauna_table.inc"
};

std::uint64_t q(std::uint64_t a)
{
    __try {
        return *reinterpret_cast<const volatile std::uint64_t*>(a);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

std::uint32_t d(std::uint64_t a)
{
    __try {
        return *reinterpret_cast<const volatile std::uint32_t*>(a);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

void* callPlanet(GetCurrentPlanet fn, void* ref)
{
    __try {
        return fn(nullptr, 0, ref);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

// < 0: not a Starfield.esm planet (unknown); 0: no fauna
float tableLevel(std::uint32_t formId)
{
    if ((formId >> 24) != 0x00) return -1.0f;
    int lo = 0, hi = static_cast<int>(sizeof(kPlanets) / sizeof(kPlanets[0])) - 1;
    while (lo <= hi) {
        const int mid = (lo + hi) / 2;
        if (kPlanets[mid].id == formId) return kPlanets[mid].level;
        if (kPlanets[mid].id < formId) lo = mid + 1;
        else hi = mid - 1;
    }
    return 0.0f;
}

std::uint32_t g_planetId = 0;
}

std::uint32_t PlanetLife::planetId()
{
    return g_planetId;
}

float PlanetLife::faunaLevel(Logger& logger)
{
    static GetCurrentPlanet fn = nullptr;
    static bool failed = false;
    static std::uint64_t lastCell = 0;
    static std::uint64_t lastPlanet = 0;
    static float lastLevel = -1.0f;
    if (failed) return -1.0f;
    if (!fn) {
        try {
            fn = reinterpret_cast<GetCurrentPlanet>(REL::Relocation<std::uintptr_t>{ REL::ID(kGetCurrentPlanetId) }.address());
        } catch (...) {
            failed = true;
            logger.warn("[life] planet lookup unavailable (Address Library)");
            return -1.0f;
        }
    }
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player) return -1.0f;
    // the planet can only change with the player's cell: ask the game again only then
    const std::uint64_t cell = q(reinterpret_cast<std::uint64_t>(player) + 0xB0);   // TESObjectREFR::parentCell
    if (cell && cell == lastCell && lastPlanet) return lastLevel;
    const auto planet = reinterpret_cast<std::uint64_t>(callPlanet(fn, player));
    if (!planet) return -1.0f;
    lastCell = cell;
    if (planet == lastPlanet) return lastLevel;
    lastPlanet = planet;
    const std::uint32_t id = d(planet + 0x28);   // TESForm::formID
    g_planetId = id;
    lastLevel = tableLevel(id);
    char line[160];
    std::snprintf(line, sizeof(line), "[life] planet %08X: fauna level %.2f%s", id, lastLevel,
                  lastLevel < 0.0f ? " (not a Starfield.esm planet: unknown)" : "");
    logger.info(line);
    return lastLevel;
}
