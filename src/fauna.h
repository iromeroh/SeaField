#pragma once

// Ambient underwater life drawn by our own render pass (docs/DESIGN_PLAN.md "Fauna"). This part is the CPU side:
// shoals of parametric fish (each shoal a randomly generated species: size, body shape, tail, stripes, colours,
// shimmer), flocking around a wandering anchor near the camera and fleeing from it. Shoals that drift too far away
// are respawned out of sight. Positions are world coordinates; update() hands the GPU camera-relative instances.
#include <cstdint>

namespace Fauna
{
// Evolutionary body plans (each endemic species has one; packed into floor(colBelly[3]) for the shader):
enum Plan : int
{
    kTeleost = 0,       // refined modern schooling fish (pectorals, anal, forked/lunate tail)
    kPlacoderm = 1,     // Devonian/Mesozoic armored "plaque" fish (rigid head shield, sutures, pectoral spines, heterocercal tail)
    kAnomalocaris = 2,  // Burgess Shale radiodont (metachronal lateral flaps, stalked eyes, frontal appendages, tail fan)
    kPikaia = 3,        // Burgess Shale ribbon-fin swimmer (translucent undulating fin-fold, myomere chevrons, antennae)
    kMarella = 4,       // Burgess Shale spined arthropod (arched segmented shield, swept cephalic spines, split telson)
    kPlans = 5,
};

struct Config
{
    bool enabled{ true };
    int shoals{ 4 };              // shoals alive around the diver
    float density{ 1.0f };        // fish per shoal multiplier
    float size{ 1.0f };           // fish length multiplier
    float speed{ 1.0f };          // swimming speed multiplier
    float fleeDistance{ 4.0f };   // metres: fish closer than this to the camera flee
    float spawnDistance{ 26.0f }; // metres from the camera where new shoals appear
    float shimmer{ 1.0f };        // iridescent flash strength
    float brightness{ 1.0f };     // fish lighting multiplier
    bool livingPlanetsOnly{ true };   // scale the shoals by the planet's fauna abundance (none = no fish)
    bool unknownPlanets{ true };      // when the planet's fauna cannot be read: show fish anyway
};

// One fish for the GPU (80 bytes; matches the shader's struct Fish).
struct Instance
{
    float pos[4];     // xyz camera-relative position (m), w body length (m)
    float dir[4];     // xyz unit heading, w tail-beat phase (radians)
    float colBack[4]; // rgb back colour, w species shimmer 0..1
    float colBelly[4];// rgb belly colour, w pattern seed 0..1
    float shape[4];   // x body height / length, y width / height, z tail size / length, w stripe count
};

constexpr int kMaxFish = 512;
constexpr int kMaxShoal = 256;   // largest single shoal (flocking cost grows with its square)
constexpr int kProbesPerShoal = 9;   // the shoal's centre + 8 directions around it
constexpr int kMaxProbes = 16 * kProbesPerShoal;

void configure(const Config& config);
const Config& config();

// How far the water lets one see (m), every frame before update(): in murky water shoals keep closer to the diver
// (their spawn distance shrinks to about half the visibility, never below 10 m or above spawn_distance).
void setVisibility(float hideDistance);

// Render thread, once per underwater frame. camPos world (m), surfaceZ world water height, forward the camera's view
// direction (world, unit), dt seconds, life the planet's fauna level (0..1, < 0 unknown). Writes up to max
// instances, returns the count.
int update(const float camPos[3], float surfaceZ, const float forward[3], float dt, float life, Instance* out, int max);

// Land avoidance through the scene depth (render_fx.cpp tests each probe on the GPU): probe points around every
// shoal (camera-relative xyz, w unused), tagged with the frame; results come back a few frames later as
// float4(status 0 unknown / 1 open water / 2 behind a surface, scene distance, probe distance, tag).
int buildProbes(float* out4, int max, std::uint32_t tag);
void readProbes(const float* results4, int count, std::uint32_t tag);
}
