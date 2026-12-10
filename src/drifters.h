#pragma once

// Jelly-like drifters (docs/DESIGN_PLAN.md "Fauna"): translucent pulsing bells trailing tentacles, glowing more at
// night and at depth, some with rainbow comb bands. Slow and unafraid: they drift with a weak current, pulse to keep
// their depth, and only nudge aside when the diver is right on them. Drawn blended by render_fx.cpp (kFishShader
// VSJelly/PSJelly). Render thread only.
#include <cstdint>

namespace Drifters
{
struct Config
{
    bool enabled{ true };
    int count{ 14 };               // jellies around the diver on the liveliest worlds (0..32)
    float size{ 1.0f };            // bell size multiplier
    float speed{ 1.0f };           // pulse rate multiplier
    float glow{ 1.0f };            // bioluminescence multiplier
    float brightness{ 1.0f };      // lighting multiplier
    float spawnDistance{ 22.0f };  // metres: where new jellies appear (they fade in)
    float minDepth{ 8.0f };        // metres: minimum water depth for jellies (0 in shallow pools; pelagic giants deeper)
};

// Body plans (each species has one; the shader builds the body from it):
enum Plan : int
{
    kBell = 0,          // classic bell with marginal tentacles
    kPhantom = 1,       // broad low bell, four wide oral-arm curtains (Stygiomedusa-like)
    kBag = 2,           // long near-clear sac, irregular cinching opening, canal network (Deepstaria-like)
    kCrown = 3,         // flat disc with a raised crown, scalloped rim, one very long filament (Atolla-like)
    kBox = 4,           // rounded cube, a cord bundle at each corner, lit ridges (box jellies)
    kCauliflower = 5,   // thick cap over a compact cluster of oral arms (blubber / spotted jellies)
    kSiphonophore = 6,  // a few small swimming bells leading a long stem with dangling clusters
    kComb = 7,          // clear oval with two lobes and eight comb rows, gliding (ctenophores)
    kPlans = 8,
};

// One jelly for the GPU (112 bytes; the shader's struct Jelly).
struct Instance
{
    float pos[4];    // xyz camera-relative bell top (m), w bell radius (m)
    float axis[4];   // xyz bell axis (up), w contraction 0..1 (pulse)
    float vel[4];    // xyz velocity (tentacles trail it), w fade-in 0..1
    float tint[4];   // rgb bell colour, w opacity 0..1
    float glow[4];   // rgb glow colour, w glow strength 0..1
    float shape[4];  // x bell height / radius, y tentacle count, z tentacle length / radius, w seed (+10: comb bands)
    float form[4];   // x body plan, y pulse phase 0..1, z pulse duty (contracting part of the cycle), w plan detail
};

constexpr int kMax = 32;

void configure(const Config& config);
const Config& config();

// camPos world, surfaceZ world water height, seabedDepth median floor depth (< 0 unknown), hideDistance metres at
// which the water hides things, life 0..1 (planet fauna). Returns the instance count.
int update(const float camPos[3], float surfaceZ, float seabedDepth, float hideDistance, float dt, float life,
           Instance* out, int max);

// One land probe per jelly (camera-relative xyz, w 0), results as Fauna::readProbes.
int buildProbes(float* out4, int max, std::uint32_t tag);
void readProbes(const float* results4, int count, std::uint32_t tag);
}
