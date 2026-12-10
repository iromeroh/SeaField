#pragma once

// Life on the seabed (docs/DESIGN_PLAN.md "Fauna"): anemone-like polyps, sea pens, starfish and sea cucumbers.
// They are placed where the GPU finds flat seabed in view (render_fx.cpp samples the scene depth), and then stay:
// a being is only removed when the diver is far away (or on another planet), never re-rolled around the diver.
// Polyps and sea pens pull back into the sand when the diver comes close (neighbours follow) and come out again
// later; starfish and sea cucumbers creep slowly around where they were found. Render thread only.
#include <cstdint>
#include <vector>

namespace Benthos
{
struct Config
{
    bool enabled{ true };
    int count{ 120 };              // beings kept around the diver on the liveliest worlds (0..192)
    float size{ 1.0f };            // size multiplier
    float hideDistance{ 3.0f };    // metres: polyps and sea pens closer than this pull into the sand
    float glow{ 1.0f };            // bioluminescence multiplier (tentacle tips, mostly at night and depth)
    float brightness{ 1.0f };      // lighting multiplier
    float shadows{ 1.0f };         // shadows they cast on the seabed (0 = none)
    // planets (form IDs) without seabed life: rough seas there draw their waves into the depth buffer, which
    // passes for seabed (Volii Alpha, Neon's planet)
    std::vector<std::uint32_t> skipPlanets{ 0x0005E3A5 };
};

enum Kind : int
{
    kPolyp = 0,
    kSeaPen = 1,
    kStarfish = 2,
    kCucumber = 3,
    kHallucigenia = 4,   // Burgess Shale spined lobopodian walking on stilt-legs
    kWiwaxia = 5,        // Burgess Shale iridescent armored scale-slug with saber spines
    kOpabinia = 6,       // Burgess Shale five-eyed bottom-skimmer with frontal proboscis
    kKinds = 7,
};

// One being for the GPU (96 bytes; the shader's struct Being).
struct Instance
{
    float pos[4];    // xyz camera-relative base on the seabed, w size (polyp/pen height, star radius, cucumber length)
    float up[4];     // xyz the being's up (seabed normal leaning to world up), w extension 0 hidden .. 1 out
    float fwd[4];    // xyz heading along the seabed, w kind
    float colA[4];   // rgb body colour, w glow strength
    float colB[4];   // rgb tentacle / arm / pattern colour, w seed
    float shape[4];  // x thickness ratio, y count (tentacles, arms), z length ratio, w animation phase
};

constexpr int kMax = 192;
constexpr int kSamples = 48;   // seabed samples per frame (only while the population is short)
constexpr int kSnaps = 24;     // ground checks per frame: new beings (once) and crawlers (every 2 s)

void configure(const Config& config);
const Config& config();

// camPos world, surfaceZ world water height, life 0..1 (resolved fauna level). Returns the instance count.
// hideDistance: metres at which the water hides things (beings much farther than that are let go).
int update(const float camPos[3], float surfaceZ, float dt, float life, float hideDistance, Instance* out, int max);

// Screen points where the GPU looks for seabed: (ndc x, ndc y, 0, 1). Results: (camera-relative xyz at the time
// of the frame, packed normal) or w < 0 for no usable seabed. camAt is the camera position of that frame.
int buildSamples(float* out4, int max, std::uint32_t tag);
void readSamples(const float* results4, int count, const float camAt[3], float surfaceZ);

// Ground snapping through the land probes (world points, w 0; results as Fauna::readProbes): a being whose point
// is in front of or behind the visible seabed by less than 0.6 m is moved onto it along the camera ray.
int buildSnaps(float* out4, int max, std::uint32_t tag);
void readSnaps(const float* results4, int count, const float camAt[3], std::uint32_t tag);

// The player character's position (feet, world), every frame before readSamples/readSnaps: the depth buffer holds
// the diver too, and in deep water (no seabed in range) the diver's back passed for seabed 5 m from the camera
// (2026-12-04, colonies following the diver down to 115 m). Samples and fits near the diver are ignored.
void setPlayer(const float pos[3], bool known);

// How deep the seabed is around the diver (median of the recent seabed samples, m below the surface); < 0: not
// seen lately (open water, or too deep to see).
float floorDepth();

// Beings of each kind (polyp, sea pen, starfish, cucumber, hallucigenia, wiwaxia, opabinia), for the log.
void kindCounts(int out[kKinds]);

// Diagnostics for the log: colonies placed since the last call (depth below the surface, camera depth, distance,
// seabed slope) and where the beings are now; resets the placement stats.
void placementReport(float surfaceZ, char* out, int size);
}
