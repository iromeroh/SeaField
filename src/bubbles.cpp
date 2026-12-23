#include "bubbles.h"

#include "dry_volumes.h"
#include "life_common.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include <windows.h>

namespace
{
constexpr float kTwoPi = 2.0f * Life::kPi;

struct Bubble
{
    float p[3]{};        // world position (m)
    float v[3]{};        // world velocity (m/s)
    float radius = 0.01f;
    float riseSpeed = 0.45f;
    float age = 0.0f;
    float maxAge = 10.0f;
    float seed = 0.0f;
    float wobbleFreq = 3.0f;
    float wobbleAmp = 0.06f;
    float wobblePhase = 0.0f;
    bool fromBreath = false;
};

struct AmbientSpot
{
    float p[3]{};        // world origin (m)
    float life = 0.0f;
    float maxLife = 22.0f;
    float cooldown = 2.0f;      // time until next quiet trickle
    float burstLeft = 0.0f;     // > 0 while releasing a trickle
    float nextDrop = 0.0f;      // time until next bubble in the current trickle
    bool seabed = false;
};

struct SeabedHint
{
    float p[3]{};
    ULONGLONG at = 0;
};

Bubbles::Config g_cfg;
Life::Rng g_rng{ 0xB0BB1E55u };
std::vector<Bubble> g_bubbles;
std::vector<AmbientSpot> g_spots;
SeabedHint g_hints[24]{};
unsigned g_hintNext = 0;

// Breath burst state
float g_breathCooldown = 2.0f;
float g_breathBurstLeft = 0.0f;
float g_breathNextDrop = 0.0f;
float g_breathSide = 1.0f;

// Diver head velocity estimate (world m/s) + continuity tracking
float g_lastCam[3]{};
bool g_hasLastCam = false;
float g_lastHead[3]{};
bool g_hasLastHead = false;
float g_headVel[3]{};
std::uint32_t g_lastWorld = 0xFFFFFFFFu;
ULONGLONG g_lastUpdateTick = 0;

void resetAll()
{
    g_bubbles.clear();
    g_spots.clear();
    g_breathCooldown = g_rng.range(0.8f, 1.8f);
    g_breathBurstLeft = 0.0f;
    g_breathNextDrop = 0.0f;
    g_hasLastCam = false;
    g_hasLastHead = false;
    g_headVel[0] = g_headVel[1] = g_headVel[2] = 0.0f;
}

float distSq(const float a[3], const float b[3])
{
    const float dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
    return dx * dx + dy * dy + dz * dz;
}

bool nearPlayerBody(const float p[3], const float player[3], bool playerOk)
{
    if (!playerOk) return false;
    const float dx = p[0] - player[0], dy = p[1] - player[1];
    return dx * dx + dy * dy < 1.3f * 1.3f && p[2] > player[2] - 0.5f && p[2] < player[2] + 2.3f;
}

void spawnBubble(const float origin[3], const float initVel[3], float radius, bool fromBreath)
{
    if (static_cast<int>(g_bubbles.size()) >= Bubbles::kMax) {
        // Drop the oldest bubble so fresh breath bubbles always appear cleanly.
        g_bubbles.erase(g_bubbles.begin());
    }
    Bubble b;
    for (int c = 0; c < 3; ++c) {
        b.p[c] = origin[c];
        b.v[c] = initVel[c];
    }
    b.radius = std::clamp(radius * g_cfg.size, 0.0025f, 0.06f);
    // Larger bubbles are more buoyant and overtake smaller ones, naturally stretching a puff into a trail.
    b.riseSpeed = std::clamp(0.24f + 22.0f * b.radius, 0.24f, 0.88f) * g_rng.range(0.88f, 1.14f);
    b.age = 0.0f;
    b.maxAge = fromBreath ? g_rng.range(7.0f, 12.0f) : g_rng.range(9.0f, 16.0f);
    b.seed = g_rng.next();
    b.wobbleFreq = g_rng.range(2.2f, 4.6f);
    b.wobbleAmp = std::clamp(0.035f + 2.8f * b.radius, 0.035f, 0.12f) * g_rng.range(0.75f, 1.3f);
    b.wobblePhase = g_rng.range(0.0f, kTwoPi);
    b.fromBreath = fromBreath;
    g_bubbles.push_back(b);
}

bool pickSeabedSpot(const float camPos[3], float surfaceZ, float out[3])
{
    const ULONGLONG now = GetTickCount64();
    const int start = static_cast<int>(g_rng.next() * 24.0f);
    for (int k = 0; k < 24; ++k) {
        const SeabedHint& h = g_hints[(start + k) % 24];
        if (!h.at || now - h.at > 10000) continue;
        if (h.p[2] > surfaceZ - 0.55f) continue;
        const float d2 = distSq(h.p, camPos);
        if (d2 < 3.5f * 3.5f || d2 > 20.0f * 20.0f) continue;
        bool crowded = false;
        for (const AmbientSpot& s : g_spots) {
            if (distSq(s.p, h.p) < 4.5f * 4.5f) {
                crowded = true;
                break;
            }
        }
        if (crowded) continue;
        out[0] = h.p[0];
        out[1] = h.p[1];
        out[2] = h.p[2] + 0.04f;
        return true;
    }
    return false;
}

AmbientSpot makeAmbientSpot(const float camPos[3], const float camFwd[3], float surfaceZ, float hideDistance)
{
    AmbientSpot s;
    s.maxLife = g_rng.range(16.0f, 34.0f);
    s.cooldown = g_rng.range(0.5f, 4.2f) / (std::max)(0.25f, g_cfg.density);
    if (pickSeabedSpot(camPos, surfaceZ, s.p)) {
        s.seabed = true;
        return s;
    }
    // Deep open water or no seabed in sight: place a sparse spontaneous wisp in the water column around the diver.
    const float maxR = std::clamp(hideDistance * 0.65f, 7.0f, 16.0f);
    const float dist = g_rng.range(4.5f, maxR);
    // Favor the forward 220 degrees so subtle streams appear naturally where the diver is looking.
    const float baseAng = std::atan2(camFwd[1], camFwd[0]);
    const float ang = baseAng + g_rng.range(-1.9f, 1.9f);
    s.p[0] = camPos[0] + std::cos(ang) * dist;
    s.p[1] = camPos[1] + std::sin(ang) * dist;
    const float waterDepthAtCam = (std::max)(0.0f, surfaceZ - camPos[2]);
    const float targetDepth = waterDepthAtCam + g_rng.range(0.6f, 4.5f);
    s.p[2] = (std::min)(surfaceZ - 1.2f, surfaceZ - targetDepth);
    s.seabed = false;
    return s;
}
}

void Bubbles::configure(const Config& config)
{
    g_cfg = config;
    g_cfg.density = std::clamp(g_cfg.density, 0.1f, 3.0f);
    g_cfg.size = std::clamp(g_cfg.size, 0.2f, 3.0f);
    g_cfg.brightness = std::clamp(g_cfg.brightness, 0.1f, 3.0f);
    g_rng.s ^= static_cast<std::uint32_t>(GetTickCount64() * 2654435761u) | 1u;
}

const Bubbles::Config& Bubbles::config()
{
    return g_cfg;
}

void Bubbles::readSamples(const float* results4, int count, const float camAt[3], float surfaceZ, const float player[3],
                          bool playerOk)
{
    if (!g_cfg.enabled || !g_cfg.ambient || count <= 0) return;
    const ULONGLONG now = GetTickCount64();
    for (int k = 0; k < count; ++k) {
        const float* r = results4 + 4 * k;
        if (!(r[3] >= 0.0f) || !std::isfinite(r[0] + r[1] + r[2])) continue;
        const float packed = r[3];
        const float ix = std::floor(packed / 1024.0f), iy = packed - ix * 1024.0f;
        const float nx = ix / 1023.0f * 2.0f - 1.0f;
        const float ny = iy / 1023.0f * 2.0f - 1.0f;
        const float nz = std::sqrt((std::max)(0.0f, 1.0f - nx * nx - ny * ny));
        if (nz < 0.65f) continue;   // steep cliffs / walls aren't seabed vents
        const float at[3] = { camAt[0] + r[0], camAt[1] + r[1], camAt[2] + r[2] };
        if (at[2] > surfaceZ - 0.55f) continue;
        if (nearPlayerBody(at, player, playerOk)) continue;
        if (DryVolumes::contains(at, 1.8f, 1.2f, 0.4f)) continue;
        if (surfaceZ - at[2] < 3.0f && at[2] > camAt[2] - 0.25f) continue;   // rough-sea surface troughs
        const float cd = Life::len3(r);
        if (cd < 3.5f || cd > 22.0f) continue;
        g_hints[g_hintNext++ % 24] = { { at[0], at[1], at[2] }, now };
    }
}

int Bubbles::update(const float camPos[3], const float camRight[3], const float camUp[3], const float camFwd[3],
                    float surfaceZ, float hideDistance, float dt, const float headPos[3], bool headOk,
                    bool firstPerson, float wind, const float windDir[2], Instance* out, int max)
{
    if (!g_cfg.enabled || (!g_cfg.breath && !g_cfg.ambient)) {
        g_bubbles.clear();
        g_spots.clear();
        return 0;
    }

    // Reset cleanly on planet change, teleport, or after spending time above water.
    const ULONGLONG now = GetTickCount64();
    if (g_lastWorld != Life::worldSeed() || (g_lastUpdateTick && now - g_lastUpdateTick > 2500) ||
        (g_hasLastCam && distSq(camPos, g_lastCam) > 80.0f * 80.0f)) {
        resetAll();
        g_lastWorld = Life::worldSeed();
    }
    g_lastUpdateTick = now;
    dt = std::clamp(dt, 0.0f, 0.1f);

    for (int c = 0; c < 3; ++c) g_lastCam[c] = camPos[c];
    g_hasLastCam = true;

    // Estimate diver head velocity so breath bubbles carry a bit of swimming momentum before rising.
    const float* refHead = firstPerson ? camPos : (headOk ? headPos : nullptr);
    if (refHead && dt > 1e-4f) {
        if (g_hasLastHead) {
            const float dx = refHead[0] - g_lastHead[0];
            const float dy = refHead[1] - g_lastHead[1];
            const float dz = refHead[2] - g_lastHead[2];
            if (dx * dx + dy * dy + dz * dz < 9.0f) {
                const float inv = 1.0f / dt;
                const float alpha = (std::min)(1.0f, 8.0f * dt);
                g_headVel[0] += (dx * inv - g_headVel[0]) * alpha;
                g_headVel[1] += (dy * inv - g_headVel[1]) * alpha;
                g_headVel[2] += (dz * inv - g_headVel[2]) * alpha;
            }
        }
        for (int c = 0; c < 3; ++c) g_lastHead[c] = refHead[c];
        g_hasLastHead = true;
    } else {
        g_hasLastHead = false;
    }

    // 1. Diver head / breath bubble trail (periodic gentle exhalations).
    if (g_cfg.breath && refHead && !DryVolumes::contains(refHead, 0.0f)) {
        const float headDepth = surfaceZ - refHead[2];
        const bool headUnder = headDepth > (firstPerson ? 0.10f : 0.14f);
        if (headUnder) {
            if (g_breathBurstLeft > 0.0f) {
                g_breathBurstLeft -= dt;
                g_breathNextDrop -= dt;
                while (g_breathNextDrop <= 0.0f && g_breathBurstLeft > -0.05f) {
                    const float spacing = g_rng.range(0.045f, 0.095f) / std::sqrt(g_cfg.density);
                    g_breathNextDrop += spacing;

                    float origin[3]{};
                    float initV[3]{};
                    const float carry = 0.22f;
                    const float spd = Life::len3(g_headVel);
                    const float clampScale = spd > 4.0f ? 4.0f / spd : 1.0f;
                    for (int c = 0; c < 3; ++c) initV[c] = g_headVel[c] * clampScale * carry;

                    float radius;
                    if (firstPerson) {
                        // Slightly below and ahead of the eyes, offset gently to one side like a rebreather vent /
                        // exhaled plume drifting up past the edges of the mask.
                        const float side = g_breathSide * g_rng.range(0.09f, 0.20f) + g_rng.range(-0.03f, 0.03f);
                        const float ahead = g_rng.range(0.34f, 0.46f);
                        const float below = g_rng.range(0.19f, 0.28f);
                        for (int c = 0; c < 3; ++c) {
                            origin[c] = camPos[c] + camFwd[c] * ahead - camUp[c] * below + camRight[c] * side;
                        }
                        // Gentle forward puff so moving forward doesn't clip immediately into the camera.
                        initV[0] += camFwd[0] * 0.18f + g_rng.range(-0.07f, 0.07f);
                        initV[1] += camFwd[1] * 0.18f + g_rng.range(-0.07f, 0.07f);
                        initV[2] += g_rng.range(0.12f, 0.26f);
                        // Power-law biased toward tiny bubbles (4..14 mm radius at close range).
                        radius = 0.004f + std::pow(g_rng.next(), 1.9f) * 0.011f;
                    } else {
                        // Third person: right around the character's head bone (mouth / helmet exhaust).
                        origin[0] = headPos[0] + g_rng.range(-0.06f, 0.06f);
                        origin[1] = headPos[1] + g_rng.range(-0.06f, 0.06f);
                        origin[2] = headPos[2] + g_rng.range(-0.05f, 0.02f);
                        initV[0] += g_rng.range(-0.11f, 0.11f);
                        initV[1] += g_rng.range(-0.11f, 0.11f);
                        initV[2] += g_rng.range(0.15f, 0.30f);
                        // Slightly larger for clean readability from the 3rd-person camera (6..22 mm radius).
                        radius = 0.006f + std::pow(g_rng.next(), 1.7f) * 0.017f;
                    }
                    if (origin[2] < surfaceZ - 0.06f) {
                        spawnBubble(origin, initV, radius, true);
                        // Occasionally release a tiny companion micro-bubble right beside it.
                        if (g_rng.next() < 0.45f) {
                            origin[0] += g_rng.range(-0.03f, 0.03f);
                            origin[1] += g_rng.range(-0.03f, 0.03f);
                            origin[2] += g_rng.range(-0.02f, 0.02f);
                            spawnBubble(origin, initV, radius * g_rng.range(0.45f, 0.72f), true);
                        }
                    }
                }
            } else {
                const float moveBoost = 1.0f + std::clamp(Life::len3(g_headVel) * 0.14f, 0.0f, 0.35f);
                g_breathCooldown -= dt * moveBoost;
                if (g_breathCooldown <= 0.0f) {
                    g_breathBurstLeft = g_rng.range(0.50f, 0.90f);
                    g_breathNextDrop = 0.0f;
                    g_breathSide = (g_rng.next() < 0.5f) ? -1.0f : 1.0f;
                    g_breathCooldown = g_rng.range(2.8f, 5.2f) / g_cfg.density;
                }
            }
        } else {
            g_breathBurstLeft = 0.0f;
        }
    }

    // 2. Spontaneous underwater locations (sparse seabed vents / quiet mid-water seeps).
    if (g_cfg.ambient) {
        const int targetSpots = std::clamp(static_cast<int>(std::lround(7.0f * g_cfg.density)), 1, 14);
        const float maxSpotDist = std::clamp(hideDistance * 1.1f, 14.0f, 26.0f);
        g_spots.erase(std::remove_if(g_spots.begin(), g_spots.end(),
                                     [&](const AmbientSpot& s) {
                                         return s.life >= s.maxLife || s.p[2] > surfaceZ - 0.45f ||
                                                distSq(s.p, camPos) > maxSpotDist * maxSpotDist;
                                     }),
                      g_spots.end());
        while (static_cast<int>(g_spots.size()) < targetSpots) {
            g_spots.push_back(makeAmbientSpot(camPos, camFwd, surfaceZ, hideDistance));
        }
        for (AmbientSpot& s : g_spots) {
            s.life += dt;
            if (s.burstLeft > 0.0f) {
                s.burstLeft -= dt;
                s.nextDrop -= dt;
                if (s.nextDrop <= 0.0f) {
                    s.nextDrop = g_rng.range(0.13f, 0.28f);
                    float origin[3] = {
                        s.p[0] + g_rng.range(-0.07f, 0.07f),
                        s.p[1] + g_rng.range(-0.07f, 0.07f),
                        s.p[2] + g_rng.range(0.0f, 0.04f),
                    };
                    float initV[3] = {
                        g_rng.range(-0.05f, 0.05f),
                        g_rng.range(-0.05f, 0.05f),
                        g_rng.range(0.10f, 0.22f),
                    };
                    const float radius = 0.005f + std::pow(g_rng.next(), 1.7f) * 0.016f;
                    if (origin[2] < surfaceZ - 0.15f && !DryVolumes::contains(origin, 0.2f)) {
                        spawnBubble(origin, initV, radius, false);
                    }
                }
            } else {
                s.cooldown -= dt;
                if (s.cooldown <= 0.0f) {
                    s.burstLeft = g_rng.range(0.55f, 1.55f);
                    s.nextDrop = 0.0f;
                    s.cooldown = g_rng.range(2.6f, 6.8f) / g_cfg.density;
                }
            }
        }
    } else {
        g_spots.clear();
    }

    // 3. Advance all bubbles with drag, buoyancy, vortex wobble, and gentle water current drift.
    const float currentStrength = wind >= 0.0f ? (0.02f + 0.08f * wind) : 0.03f;
    const float driftX = windDir[0] * currentStrength;
    const float driftY = windDir[1] * currentStrength;
    const float drag = std::exp(-3.4f * dt);
    const float riseRelax = 1.0f - std::exp(-4.5f * dt);
    const float maxDist = std::clamp(hideDistance * 1.1f, 14.0f, 28.0f);

    int outCount = 0;
    std::size_t write = 0;
    for (std::size_t i = 0; i < g_bubbles.size(); ++i) {
        Bubble& b = g_bubbles[i];
        b.age += dt;
        b.wobblePhase += b.wobbleFreq * dt;

        // Horizontal momentum damps into the ambient water current; vertical velocity approaches buoyant rise speed.
        b.v[0] = driftX + (b.v[0] - driftX) * drag;
        b.v[1] = driftY + (b.v[1] - driftY) * drag;
        b.v[2] += (b.riseSpeed - b.v[2]) * riseRelax;

        // Subtle helical/sinusoidal wobble (vortex shedding on rising air bubbles).
        const float wx = std::sin(b.wobblePhase) * b.wobbleAmp;
        const float wy = std::cos(b.wobblePhase * 0.83f + b.seed * kTwoPi) * b.wobbleAmp;

        b.p[0] += (b.v[0] + wx) * dt;
        b.p[1] += (b.v[1] + wy) * dt;
        b.p[2] += b.v[2] * dt;

        const float belowSurface = surfaceZ - b.p[2];
        const float rel[3] = { b.p[0] - camPos[0], b.p[1] - camPos[1], b.p[2] - camPos[2] };
        const float dist = Life::len3(rel);

        if (b.age >= b.maxAge || belowSurface <= 0.015f || dist > maxDist || DryVolumes::contains(b.p, 0.05f)) {
            continue;
        }
        if (write != i) g_bubbles[write] = b;
        ++write;

        if (outCount >= max) continue;
        // Skip bubbles right inside the camera near clip to avoid harsh sudden popping in 1st person.
        if (dist < 0.14f) continue;

        float alpha = 1.0f;
        alpha *= std::clamp(b.age / 0.09f, 0.0f, 1.0f);
        alpha *= std::clamp((b.maxAge - b.age) / 1.0f, 0.0f, 1.0f);
        alpha *= std::clamp((belowSurface - 0.015f) / 0.12f, 0.0f, 1.0f);
        alpha *= std::clamp((dist - 0.14f) / 0.10f, 0.0f, 1.0f);
        const float farFadeStart = maxDist * 0.72f;
        if (dist > farFadeStart) {
            alpha *= std::clamp((maxDist - dist) / (std::max)(1.0f, maxDist - farFadeStart), 0.0f, 1.0f);
        }
        if (alpha <= 0.005f) continue;

        Instance& inst = out[outCount++];
        inst.pos[0] = rel[0];
        inst.pos[1] = rel[1];
        inst.pos[2] = rel[2];
        inst.pos[3] = b.radius;
        inst.vel[0] = b.v[0] + wx;
        inst.vel[1] = b.v[1] + wy;
        inst.vel[2] = b.v[2];
        inst.vel[3] = alpha;
        inst.misc[0] = b.seed;
        inst.misc[1] = b.age;
        inst.misc[2] = b.wobblePhase;
        inst.misc[3] = g_cfg.brightness;
    }
    g_bubbles.resize(write);
    return outCount;
}
