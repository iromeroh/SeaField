#pragma once

// Small helpers shared by the life simulations (fauna.cpp fish, drifters.cpp jellies, benthos.cpp polyps).
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace Life
{
constexpr float kPi = 3.14159265f;

struct Rng
{
    std::uint32_t s = 0x9E3779B9u;
    float next()   // 0..1
    {
        s ^= s << 13;
        s ^= s >> 17;
        s ^= s << 5;
        return static_cast<float>(s >> 8) * (1.0f / 16777216.0f);
    }
    float range(float a, float b) { return a + (b - a) * next(); }
    float logRange(float a, float b) { return std::exp(range(std::log(a), std::log(b))); }
};

inline void hsv(float h, float s, float v, float out[3])
{
    h = h - std::floor(h);
    for (int c = 0; c < 3; ++c) {
        const float k = std::fmod(5.0f - 2.0f * c + h * 6.0f, 6.0f);   // r: 5, g: 3, b: 1
        out[c] = v - v * s * (std::max)(0.0f, (std::min)({ k, 4.0f - k, 1.0f }));
    }
}

// --- endemic species ---
// Every planet has its own fixed catalogue of species per group (fish, jellies, each seabed kind): species i of a
// group on a planet is always built from the same random stream, so the same planet shows the same animals on every
// dive and every game. Encounters pick from the catalogue with weights 1, 1/2, 1/3...: a few common species, some
// rare. The world seed is the planet's form ID (0 when unknown). Render thread.
enum Group : std::uint32_t
{
    kFishGroup = 1,
    kJellyGroup = 2,
    kSeabedGroup = 3,   // + the seabed kind (0 polyp .. 3 sea cucumber)
};

inline std::uint32_t& worldSeed()
{
    static std::uint32_t seed = 0;
    return seed;
}

inline std::uint32_t mix(std::uint32_t h)   // murmur3 finaliser
{
    h ^= h >> 16;
    h *= 0x85EBCA6Bu;
    h ^= h >> 13;
    h *= 0xC2B2AE35u;
    h ^= h >> 16;
    return h;
}

// The random stream of species `index` of `group` on the current planet (index -1: the catalogue itself).
inline Rng speciesRng(std::uint32_t group, int index)
{
    Rng r;
    r.s = mix(mix(worldSeed() ^ 0x5BD1E995u) ^ mix(group * 0x9E3779B1u + static_cast<std::uint32_t>(index + 7))) | 1u;
    r.next();
    return r;
}

// How many species of the group the planet has: lo..hi, fixed per planet.
inline int catalogueSize(std::uint32_t group, int lo, int hi)
{
    Rng r = speciesRng(group, -1);
    return (std::min)(hi, lo + static_cast<int>(r.next() * static_cast<float>(hi - lo + 1)));
}

// A species index for an encounter: 0 the most common, the last the rarest.
inline int pickSpecies(Rng& r, int n)
{
    float total = 0.0f;
    for (int i = 0; i < n; ++i) total += 1.0f / static_cast<float>(i + 1);
    float x = r.next() * total;
    for (int i = 0; i < n; ++i) {
        x -= 1.0f / static_cast<float>(i + 1);
        if (x <= 0.0f) return i;
    }
    return n - 1;
}

inline float len3(const float v[3]) { return std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); }

// Distance at which the water hides things (transmittance ~5% in the clearest channel), for out-of-sight spawning.
inline float hidingDistance(const float c[3], float fallback)
{
    const float cmin = (std::min)({ c[0], c[1], c[2] });
    return cmin > 1e-4f ? 3.0f / cmin : fallback;
}
}
