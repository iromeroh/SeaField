#include "planet_life.h"

#include "RE/P/PlayerCharacter.h"

#include <cstdint>
#include <cstdio>

#include <windows.h>

namespace
{
using GetCurrentPlanet = void* (*)(void* vm, std::uint32_t stackId, void* ref);

constexpr std::uint64_t kGetCurrentPlanetId = 118491;   // Papyrus ObjectReference.GetCurrentPlanet native
constexpr std::uint64_t kKeywordFormVtableId = 399850;  // BGSKeywordForm (BaseFormComponent part)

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

// Where the keyword component sits relative to the planet data: embedded (kind 1), behind a pointer (2), or in a
// pointer array of components (3, index in slot). Found once, then reused.
struct Locator
{
    int kind = 0;
    std::uint64_t offset = 0;
    int slot = 0;
};

bool plausible(std::uint64_t p)
{
    return p > 0x10000 && p < 0x00007FFFFFFFFFFFull;
}

std::uint64_t keywordForm(std::uint64_t planet, const Locator& at)
{
    switch (at.kind) {
    case 1: return planet + at.offset;
    case 2: return q(planet + at.offset);
    case 3: return q(q(planet + at.offset) + 8ull * at.slot);
    default: return 0;
    }
}

Locator locate(std::uint64_t planet, std::uint64_t vt)
{
    Locator at;
    for (std::uint64_t off = 0x30; off < 0x400; off += 8) {
        const std::uint64_t v = q(planet + off);
        if (v == vt) return { 1, off, 0 };
        if (!plausible(v)) continue;
        if (q(v) == vt) return { 2, off, 0 };
        for (int k = 0; k < 32; ++k) {
            const std::uint64_t e = q(v + 8ull * k);
            if (plausible(e) && q(e) == vt) return { 3, off, k };
        }
    }
    return at;
}
}

float PlanetLife::faunaLevel(Logger& logger)
{
    static GetCurrentPlanet fn = nullptr;
    static std::uint64_t vt = 0;
    static bool failed = false;
    static std::uint64_t lastPlanet = 0;
    static float lastLevel = -1.0f;
    static Locator at;
    static int locateLogs = 0;
    if (failed) return -1.0f;
    if (!fn) {
        try {
            fn = reinterpret_cast<GetCurrentPlanet>(REL::Relocation<std::uintptr_t>{ REL::ID(kGetCurrentPlanetId) }.address());
            vt = REL::Relocation<std::uintptr_t>{ REL::ID(kKeywordFormVtableId) }.address();
        } catch (...) {
            failed = true;
            logger.warn("[life] planet lookup unavailable (Address Library)");
            return -1.0f;
        }
    }
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player) return -1.0f;
    const auto planet = reinterpret_cast<std::uint64_t>(callPlanet(fn, player));
    if (!planet) return -1.0f;
    if (planet == lastPlanet) return lastLevel;

    if (!at.kind) {
        at = locate(planet, vt);
        if (locateLogs++ < 3) {
            char line[160];
            std::snprintf(line, sizeof(line), "[life] planet data %llx: keyword list %s (kind %d, offset 0x%llx, slot %d)",
                          static_cast<unsigned long long>(planet), at.kind ? "found" : "NOT found", at.kind,
                          static_cast<unsigned long long>(at.offset), at.slot);
            logger.info(line);
        }
        if (!at.kind) return -1.0f;   // try again on the next planet
    }
    const std::uint64_t kf = keywordForm(planet, at);
    const std::uint32_t count = kf ? d(kf + 0x20) : 0;
    const std::uint64_t data = kf ? q(kf + 0x28) : 0;
    float level = -1.0f;
    bool exists = false;
    if (count > 0 && count < 256 && plausible(data)) {
        for (std::uint32_t i = 0; i < count; ++i) {
            const std::uint64_t kw = q(data + 8ull * i);
            const std::uint32_t id = plausible(kw) ? d(kw + 0x28) : 0;
            switch (id) {
            case 0x295EAF: level = 0.0f; break;    // PlanetFaunaAbundance00None
            case 0x295EAE: level = 0.25f; break;   // 01Primordial
            case 0x295EAD: level = 0.5f; break;    // 02Marginal
            case 0x295EAB: level = 0.75f; break;   // 03Moderate
            case 0x295EAC: level = 1.0f; break;    // 04Abundant
            case 0x169593: exists = true; break;   // PlanetFaunaExists
            default: break;
            }
        }
        if (exists && level <= 0.0f) level = 0.2f;   // fauna present but rated none (14 planets)
    }
    lastPlanet = planet;
    lastLevel = level;
    char line[160];
    std::snprintf(line, sizeof(line), "[life] planet %08X: %u keywords, fauna level %.2f%s", d(planet + 0x28), count,
                  level, exists ? " (fauna exists)" : "");
    logger.info(line);
    return level;
}
