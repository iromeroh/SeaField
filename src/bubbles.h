#pragma once

// Underwater bubbles: occasional small breath trails rising from the diver's head/rebreather, plus sparse
// spontaneous streams rising from seabed seeps and quiet mid-water locations. Drawn premultiplied-blended in one
// instanced draw call by render_fx.cpp (kFishShader VSBubble/PSBubble). Render thread only.
#include <cstdint>

namespace Bubbles
{
struct Config
{
    bool enabled{ true };
    bool breath{ true };          // small breath bubble trails from the diver's head from time to time
    bool ambient{ true };         // sparse spontaneous bubble streams from seabed / underwater locations
    float density{ 1.0f };        // overall frequency / spot count multiplier (0.1..3.0)
    float size{ 1.0f };           // bubble radius multiplier (0.2..3.0)
    float brightness{ 1.0f };     // specular / rim brightness multiplier (0.1..3.0)
};

// One bubble for the GPU (48 bytes; the shader's struct Bubble).
struct Instance
{
    float pos[4];    // xyz camera-relative position (m), w radius (m)
    float vel[4];    // xyz world velocity (m/s), w alpha scale 0..1 (fade-in, surface/distance fade)
    float misc[4];   // x seed 0..1, y age (s), z wobble phase (rad), w brightness multiplier
};

constexpr int kMax = 192;

void configure(const Config& config);
const Config& config();

// Feed seabed depth-buffer samples from render_fx.cpp (same format as Benthos::readSamples) so spontaneous
// bubble seeps anchor naturally onto real seabed rocks and sand when visible.
void readSamples(const float* results4, int count, const float camAt[3], float surfaceZ, const float player[3],
                 bool playerOk);

// Advance simulation and fill GPU instances (camera-relative). Returns the instance count.
int update(const float camPos[3], const float camRight[3], const float camUp[3], const float camFwd[3],
           float surfaceZ, float hideDistance, float dt, const float headPos[3], bool headOk, bool firstPerson,
           float wind, const float windDir[2], Instance* out, int max);
}
