#include "benthos.h"

#include <cstdio>

#include "life_common.h"

#include <vector>

#include <windows.h>

namespace
{
using Life::kPi;

Benthos::Config g_cfg;
Life::Rng g_rng;

struct Species
{
    int kind = Benthos::kPolyp;
    float size = 0.15f;
    float thickness = 0.3f;
    float count = 12.0f;
    float length = 1.0f;
    float colA[3]{};
    float colB[3]{};
    float glow = 0.5f;
    float speed = 0.0f;   // m/s for crawlers
};

struct Being
{
    Species sp;
    int species = 0;        // index in the planet's catalogue of this kind
    float p[3]{};
    float up[3]{ 0, 0, 1 };
    float normal[3]{ 0, 0, 1 };
    float fwd[3]{ 1, 0, 0 };
    float home[3]{};
    float ext = 0.0f;
    bool hidden = true;
    float hideTimer = 1.0f;
    float alarm = -1.0f;
    float retract = 3.0f;   // per second
    float emerge = 0.4f;
    float phase = 0.0f;
    float seed = 0.0f;
    float turn = 0.0f;
    std::uint32_t id = 0;
    bool settled = false;   // fitted onto the visible seabed at least once
    bool confirmed = true;  // near the surface: shown only once its ground has been measured still (not waves)
    int stillChecks = 0;    // still measurements so far
    float checkTimer = 0.0f;   // seconds to the next stillness measurement
    float checkAge = 0.0f;     // seconds spent unconfirmed (given up after kConfirmTimeout)
    int snapTries = 0;
    float snapTimer = 0.0f; // crawlers: seconds to the next ground check
    float fitDistance = 0.0f;   // camera distance of the last fit (terrain gains detail as the diver approaches)
    float pending[3]{};         // position correction still to glide through
    float wantUp[3]{ 0, 0, 1 }; // up the last fit asked for (the being turns towards it)
};

struct SnapFrame
{
    std::uint32_t tag = 0;
    int count = 0;
    std::uint32_t id[Benthos::kSnaps]{};
    float rel[Benthos::kSnaps][3]{};
};
SnapFrame g_snapFrames[16];
std::uint32_t g_nextId = 0;
float g_camera[3]{};

std::vector<Being> g_beings;
float g_clock = 0.0f;
float g_lastSpawn = -10.0f;
int g_target = 0;
float g_surfaceZ = 0.0f;

// Rough seas draw the waves into the depth buffer, and a wave face can pass for seabed (Volii, 2026-11-28: placed
// 2.4..3.7 m deep with the camera above, then dragged along by refits). Real seabed does not move: in the top
// kWaveZone metres a new being stays hidden until kStillChecks measurements kStillGap seconds apart each found its
// ground within kStillTolerance; a being there whose ground moves by more than kMovedTolerance is removed.
constexpr float kWaveZone = 8.0f;
constexpr int kStillChecks = 3;
constexpr float kStillGap = 0.5f;
constexpr float kStillTolerance = 0.15f;
constexpr float kMovedTolerance = 0.25f;
constexpr float kConfirmTimeout = 8.0f;

int g_waveRejects = 0;   // beings dropped because their ground moved (log)

bool inWaveZone(const Being& b) { return g_surfaceZ - b.p[2] < kWaveZone; }

// Species `index` of the planet's seabed animals of `kind`: always the same (life_common.h "endemic species").
Species makeSpecies(int kind, int index)
{
    Life::Rng r = Life::speciesRng(Life::kSeabedGroup + static_cast<std::uint32_t>(kind), index);
    Species s;
    s.kind = kind;
    const float hue = r.next();
    switch (kind) {
    case Benthos::kPolyp:   // anemone-like: a column with a crown of tentacles
        s.size = r.logRange(0.05f, 0.3f);
        s.thickness = r.range(0.18f, 0.5f);
        s.count = std::floor(r.range(8.0f, 24.99f));
        s.length = r.range(0.6f, 1.6f);
        Life::hsv(hue, r.range(0.3f, 0.6f), r.range(0.25f, 0.55f), s.colA);
        Life::hsv(r.next() < 0.5f ? hue + 0.5f : r.next(), r.range(0.6f, 1.0f), r.range(0.5f, 0.95f), s.colB);
        s.glow = r.range(0.2f, 1.0f);
        break;
    case Benthos::kSeaPen:  // a tall stalk with paired feathery branches
        s.size = r.logRange(0.15f, 0.55f);
        s.thickness = r.range(0.05f, 0.09f);
        s.count = std::floor(r.range(10.0f, 24.99f));
        s.length = r.range(0.18f, 0.4f);
        Life::hsv(hue, r.range(0.15f, 0.4f), r.range(0.55f, 0.85f), s.colA);
        Life::hsv(hue + r.range(-0.15f, 0.15f), r.range(0.6f, 1.0f), r.range(0.6f, 0.95f), s.colB);
        s.glow = r.range(0.4f, 1.0f);
        break;
    case Benthos::kStarfish:  // five arms mostly, sometimes more: brilliant colours, dotted
        s.size = r.logRange(0.05f, 0.25f);
        s.thickness = r.range(0.25f, 0.45f);
        s.count = r.next() < 0.6f ? 5.0f : std::floor(r.range(6.0f, 11.99f));
        s.length = r.range(0.2f, 0.8f);
        Life::hsv(hue, r.range(0.7f, 1.0f), r.range(0.5f, 0.9f), s.colA);
        Life::hsv(hue + r.range(0.3f, 0.7f), r.range(0.3f, 0.9f), r.range(0.6f, 1.0f), s.colB);
        s.glow = r.range(0.0f, 0.3f);
        s.speed = r.range(0.01f, 0.03f);
        break;
    default:                 // sea-cucumber-like: a warty sausage inching along, sometimes feeding tentacles
        s.kind = Benthos::kCucumber;
        s.size = r.logRange(0.15f, 0.5f);
        s.thickness = r.range(0.15f, 0.3f);
        s.count = r.next() < 0.5f ? 0.0f : std::floor(r.range(8.0f, 12.99f));
        s.length = r.range(0.3f, 1.0f);
        Life::hsv(hue, r.range(0.4f, 0.85f), r.range(0.35f, 0.7f), s.colA);
        Life::hsv(hue + r.range(-0.1f, 0.1f), r.range(0.2f, 0.6f), r.range(0.6f, 0.95f), s.colB);
        s.glow = r.range(0.0f, 0.2f);
        s.speed = r.range(0.005f, 0.02f);
        break;
    }
    s.size *= g_cfg.size;
    return s;
}

bool sessile(const Being& b)
{
    return b.sp.kind == Benthos::kPolyp || b.sp.kind == Benthos::kSeaPen;
}

void normalize3(float v[3])
{
    const float l = Life::len3(v);
    if (l > 1e-6f) {
        for (int c = 0; c < 3; ++c) v[c] /= l;
    }
}

// a unit vector in the plane perpendicular to n, at angle a
void tangent(const float n[3], float a, float out[3])
{
    float t1[3] = { -n[1], n[0], 0.0f };
    if (Life::len3(t1) < 1e-3f) t1[0] = 1.0f, t1[1] = 0.0f;
    normalize3(t1);
    const float t2[3] = { n[1] * t1[2] - n[2] * t1[1], n[2] * t1[0] - n[0] * t1[2], n[0] * t1[1] - n[1] * t1[0] };
    for (int c = 0; c < 3; ++c) out[c] = t1[c] * std::cos(a) + t2[c] * std::sin(a);
}

void spawnColony(const float at[3], const float n[3], float camDist)
{
    Life::Rng& r = g_rng;
    // kind weights: polyp 35, sea pen 15, starfish 25, sea cucumber 25; crawlers only farther out (no pop-in)
    float pick = r.next() * 100.0f;
    int kind = pick < 35.0f ? Benthos::kPolyp : pick < 50.0f ? Benthos::kSeaPen : pick < 75.0f ? Benthos::kStarfish
                                                                                                 : Benthos::kCucumber;
    if (!(kind == Benthos::kPolyp || kind == Benthos::kSeaPen) && camDist < 10.0f) kind = Benthos::kPolyp;
    static const int fewest[4] = { 2, 1, 2, 1 }, richest[4] = { 4, 3, 4, 3 };
    const int species = Life::pickSpecies(
        r, Life::catalogueSize(Life::kSeabedGroup + static_cast<std::uint32_t>(kind), fewest[kind], richest[kind]));
    const Species sp = makeSpecies(kind, species);
    static const float most[4] = { 12.0f, 6.0f, 3.0f, 4.0f };
    static const float reach[4] = { 1.0f, 1.0f, 2.5f, 2.0f };
    const int members = 1 + static_cast<int>(std::pow(r.next(), 1.5f) * most[kind]);
    for (int m = 0; m < members && static_cast<int>(g_beings.size()) < (std::min)(g_target, Benthos::kMax); ++m) {
        Being b;
        b.sp = sp;
        b.species = species;
        b.sp.size *= r.range(0.75f, 1.25f);
        float off[3];
        tangent(n, r.range(0.0f, 2.0f * kPi), off);
        const float d = m == 0 ? 0.0f : std::sqrt(r.next()) * reach[kind];
        for (int c = 0; c < 3; ++c) {
            b.p[c] = at[c] + off[c] * d;
            b.normal[c] = n[c];
            b.home[c] = b.p[c];
        }
        const bool still = sessile(b);
        const float worldUp[3] = { 0.0f, 0.0f, 1.0f };
        for (int c = 0; c < 3; ++c) b.up[c] = still ? n[c] * 0.6f + worldUp[c] * 0.4f : n[c];
        normalize3(b.up);
        tangent(b.up, r.range(0.0f, 2.0f * kPi), b.fwd);
        for (int c = 0; c < 3; ++c) b.wantUp[c] = b.up[c];
        b.seed = r.next();
        b.phase = r.range(0.0f, 100.0f);
        b.turn = r.range(0.0f, 2.0f * kPi);
        b.retract = 1.0f / r.range(0.2f, 0.5f);
        b.id = ++g_nextId;
        b.confirmed = !inWaveZone(b);
        b.emerge = 1.0f / r.range(2.0f, 4.0f);
        if (still) {   // appear tucked into the sand and come out
            b.ext = 0.0f;
            b.hidden = true;
            b.hideTimer = r.range(0.3f, 2.5f);
        } else {
            b.ext = 1.0f;
            b.hidden = false;
        }
        g_beings.push_back(b);
    }
}

float distTo(const Being& b, const float cam[3])
{
    const float d[3] = { b.p[0] - cam[0], b.p[1] - cam[1], b.p[2] - cam[2] };
    return Life::len3(d);
}

void step(Being& b, const float cam[3], float dt)
{
    b.phase += dt;
    const float d = distTo(b, cam);
    if (sessile(b)) {
        if (!b.hidden && (d < g_cfg.hideDistance || (b.alarm >= 0.0f && (b.alarm -= dt) <= 0.0f))) {
            b.hidden = true;
            b.alarm = -1.0f;
            b.hideTimer = g_rng.range(4.0f, 8.0f);
            for (Being& o : g_beings) {   // the neighbours follow, nearest first
                if (&o == &b || !sessile(o) || o.hidden || o.alarm >= 0.0f) continue;
                const float dd[3] = { o.p[0] - b.p[0], o.p[1] - b.p[1], o.p[2] - b.p[2] };
                const float l = Life::len3(dd);
                if (l < 1.2f) o.alarm = 0.05f + l * 0.35f;
            }
        } else if (b.hidden) {
            b.hideTimer -= dt;
            if (b.hideTimer <= 0.0f && d > g_cfg.hideDistance * 1.6f) b.hidden = false;
        }
        b.ext = b.hidden ? (std::max)(0.0f, b.ext - b.retract * dt) : (std::min)(1.0f, b.ext + b.emerge * dt);
        return;
    }
    // crawlers: a slow wandering course along the seabed plane, staying near where they were found
    const float wantExt = b.sp.kind == Benthos::kCucumber && d < 1.5f ? 0.6f : 1.0f;   // cucumbers shrink a little
    b.ext += (wantExt - b.ext) * (std::min)(1.0f, 2.0f * dt);
    b.turn += std::sin(b.phase * 0.07f + b.seed * 20.0f) * 0.3f * dt;
    float off[3] = { b.p[0] - b.home[0], b.p[1] - b.home[1], b.p[2] - b.home[2] };
    float heading[3];
    tangent(b.normal, b.turn, heading);
    if (Life::len3(off) > 2.5f) {   // turn back towards home
        for (int c = 0; c < 3; ++c) heading[c] = heading[c] * 0.3f - off[c];
        const float dn = heading[0] * b.normal[0] + heading[1] * b.normal[1] + heading[2] * b.normal[2];
        for (int c = 0; c < 3; ++c) heading[c] -= b.normal[c] * dn;
        normalize3(heading);
    }
    for (int c = 0; c < 3; ++c) b.fwd[c] += (heading[c] - b.fwd[c]) * (std::min)(1.0f, 0.5f * dt);
    normalize3(b.fwd);
    // starfish glide evenly; cucumbers inch forward on each contraction
    const float pace = b.sp.kind == Benthos::kCucumber ? (std::max)(0.0f, std::sin(b.phase * 1.2f)) * 2.0f : 1.0f;
    for (int c = 0; c < 3; ++c) b.p[c] += b.fwd[c] * b.sp.speed * pace * b.ext * dt;
}
}

void Benthos::configure(const Config& config)
{
    g_cfg = config;
    g_cfg.count = std::clamp(g_cfg.count, 0, kMax);
    g_cfg.hideDistance = (std::max)(0.5f, g_cfg.hideDistance);
    g_rng.s ^= static_cast<std::uint32_t>(GetTickCount64() * 3266489917u) | 1u;
}

const Benthos::Config& Benthos::config()
{
    return g_cfg;
}

int Benthos::update(const float camPos[3], float surfaceZ, float dt, float life, float hideDistance, Instance* out,
                    int max)
{
    g_target = g_cfg.enabled && life > 0.0f ? (std::max)(1, static_cast<int>(std::lround(g_cfg.count * life))) : 0;
    if (std::find(g_cfg.skipPlanets.begin(), g_cfg.skipPlanets.end(), Life::worldSeed()) != g_cfg.skipPlanets.end()) {
        g_target = 0;   // [Seabed] skip_planets
    }
    g_surfaceZ = surfaceZ;
    if (g_target <= 0) {
        g_beings.clear();
        return 0;
    }
    static std::uint32_t world = 0xFFFFFFFFu;
    if (world != Life::worldSeed()) g_beings.clear();   // another planet: its own animals
    world = Life::worldSeed();
    dt = std::clamp(dt, 0.0f, 0.1f);
    g_clock += dt;
    for (int c = 0; c < 3; ++c) g_camera[c] = camPos[c];
    // only far away (or another planet) ends a being; over the target, the farthest go first. Far = 120 m, or
    // twice the water's visibility in murky water (Volii: 72 m), so diving deep frees room for the deep seabed
    const float keep = std::clamp(2.0f * hideDistance, 40.0f, 120.0f);
    g_beings.erase(std::remove_if(g_beings.begin(), g_beings.end(),
                                  [&](const Being& b) { return distTo(b, camPos) > keep; }),
                   g_beings.end());
    g_beings.erase(std::remove_if(g_beings.begin(), g_beings.end(),
                                  [](const Being& b) { return b.stillChecks < 0 || (!b.confirmed && b.checkAge > kConfirmTimeout); }),
                   g_beings.end());
    while (static_cast<int>(g_beings.size()) > g_target) {
        auto farthest = std::max_element(g_beings.begin(), g_beings.end(), [&](const Being& a, const Being& b) {
            return distTo(a, camPos) < distTo(b, camPos);
        });
        g_beings.erase(farthest);
    }
    int n = 0;
    for (Being& b : g_beings) {
        step(b, camPos, dt);
        if (b.snapTimer > 0.0f) b.snapTimer -= dt;
        const float k = (std::min)(1.0f, 4.0f * dt);   // corrections glide in over ~0.5 s
        for (int c = 0; c < 3; ++c) {
            const float move = b.pending[c] * k;
            b.p[c] += move;
            b.home[c] += move;
            b.pending[c] -= move;
            b.up[c] += (b.wantUp[c] - b.up[c]) * k;
        }
        normalize3(b.up);
        if (!b.confirmed) {
            b.checkAge += dt;
            if (b.checkTimer > 0.0f) b.checkTimer -= dt;
            continue;   // not drawn until its ground is known to be still
        }
        if (n >= max) continue;
        Instance& o = out[n++];
        for (int c = 0; c < 3; ++c) {
            o.pos[c] = b.p[c] - camPos[c];
            o.up[c] = b.up[c];
            o.fwd[c] = b.fwd[c];
            o.colA[c] = b.sp.colA[c];
            o.colB[c] = b.sp.colB[c];
        }
        o.pos[3] = b.sp.size;
        o.up[3] = b.ext;
        o.fwd[3] = static_cast<float>(b.sp.kind);
        o.colA[3] = b.sp.glow;
        o.colB[3] = b.seed;
        o.shape[0] = b.sp.thickness;
        o.shape[1] = b.sp.count;
        o.shape[2] = b.sp.length;
        o.shape[3] = b.phase;
    }
    (void)surfaceZ;
    return n;
}

int Benthos::buildSamples(float* out4, int max, std::uint32_t)
{
    if (static_cast<int>(g_beings.size()) >= g_target) return 0;   // enough life here: no sampling
    const int n = (std::min)(max, kSamples);
    for (int i = 0; i < n; ++i) {
        float* o = out4 + 4 * i;
        o[0] = g_rng.range(-0.95f, 0.95f);
        o[1] = g_rng.range(-0.95f, 0.7f);
        o[2] = 0.0f;
        o[3] = 1.0f;
    }
    return n;
}

int Benthos::buildSnaps(float* out4, int max, std::uint32_t tag)
{
    SnapFrame& sf = g_snapFrames[tag % 16];
    sf = SnapFrame{};
    sf.tag = tag;
    const int limit = (std::min)(max, kSnaps);
    // new beings first, then refits as the diver approaches (the terrain gains detail), then crawlers that are due
    for (int pass = 0; pass < 4 && sf.count < limit; ++pass) {
        for (Being& b : g_beings) {
            if (sf.count >= limit) break;
            const float d = distTo(b, g_camera);
            bool want = false;
            if (pass == 0) want = !b.settled;
            else if (pass == 1) want = b.settled && !b.confirmed && b.checkTimer <= 0.0f;
            else if (pass == 2) want = b.settled && b.confirmed && d > 1.0f && d < 0.6f * b.fitDistance;
            else want = b.settled && b.confirmed && !sessile(b) && b.snapTimer <= 0.0f;
            if (!want) continue;
            float* o = out4 + 4 * sf.count;
            for (int c = 0; c < 3; ++c) {
                o[c] = b.p[c] + b.pending[c] - g_camera[c];
                sf.rel[sf.count][c] = o[c];
            }
            o[3] = 2.0f;   // a land probe that also returns the seabed's normal
            sf.id[sf.count++] = b.id;
            if (pass == 1) b.checkTimer = kStillGap;
            if (pass == 2) b.fitDistance = d;   // don't ask again until much closer
            if (pass == 3) b.snapTimer = 2.0f;
        }
    }
    return sf.count;
}

void Benthos::readSnaps(const float* results4, int count, const float camAt[3], std::uint32_t tag)
{
    const SnapFrame& sf = g_snapFrames[tag % 16];
    if (sf.tag != tag) return;
    for (int i = 0; i < sf.count && i < count; ++i) {
        const float* r = results4 + 4 * i;
        if (!(r[0] >= 0.0f && r[0] <= 2.0f) || static_cast<std::uint32_t>(r[3]) != (tag & 0xFFFFFF)) continue;
        for (Being& b : g_beings) {
            if (b.id != sf.id[i]) continue;
            if (r[0] == 0.0f) break;   // not on screen: try again later
            const float scene = r[1], dist = Life::len3(sf.rel[i]);
            const float off = std::fabs(scene - dist);
            if (b.settled && inWaveZone(b)) {   // the stillness test (waves move, seabed doesn't)
                if (!b.confirmed) {
                    if (off > kStillTolerance) {
                        b.stillChecks = -1;   // its ground moved: a wave; removed in update
                        ++g_waveRejects;
                        break;
                    }
                    if (++b.stillChecks >= kStillChecks) b.confirmed = true;
                } else if (off > kMovedTolerance) {
                    b.stillChecks = -1;
                    ++g_waveRejects;
                    break;
                }
            }
            if (dist > 1e-3f && off < 0.6f) {
                const float k = scene / dist - 1.0f;   // onto the seabed along the camera ray, gliding
                for (int c = 0; c < 3; ++c) b.pending[c] += sf.rel[i][c] * k;
                if (r[2] >= 0.0f) {   // the seabed's tilt there
                    const float ix = std::floor(r[2] / 1024.0f), iy = r[2] - ix * 1024.0f;
                    float n[3] = { ix / 1023.0f * 2.0f - 1.0f, iy / 1023.0f * 2.0f - 1.0f, 0.0f };
                    n[2] = std::sqrt((std::max)(0.0f, 1.0f - n[0] * n[0] - n[1] * n[1]));
                    for (int c = 0; c < 3; ++c) {
                        b.normal[c] = n[c];
                        b.wantUp[c] = sessile(b) ? n[c] * 0.6f + (c == 2 ? 0.4f : 0.0f) : n[c];
                    }
                    normalize3(b.wantUp);
                }
                b.settled = true;
                b.fitDistance = dist;
            } else if (++b.snapTries >= 5) {
                b.settled = true;   // something else in front of it every time: leave it where it is
                b.fitDistance = dist;
            }
            break;
        }
    }
}

namespace
{
struct Placements
{
    int n = 0;
    float shallow = 1e9f, deep = -1e9f;   // below the surface (m)
    float camShallow = 1e9f, camDeep = -1e9f;
    float closest = 1e9f, farthest = 0.0f;       // from the camera (m)
    float flattest = 0.0f, steepest = 1.0f;   // normal z
};
Placements g_placed;
}

void Benthos::placementReport(float surfaceZ, char* out, int size)
{
    float lo = 1e9f, hi = -1e9f;
    for (const Being& b : g_beings) {
        lo = (std::min)(lo, surfaceZ - b.p[2]);
        hi = (std::max)(hi, surfaceZ - b.p[2]);
    }
    const Placements& pl = g_placed;
    if (pl.n > 0) {
        std::snprintf(out, size,
                      "[seabed] %d colonies placed: %.1f..%.1f m below the surface (camera %.1f..%.1f m), %.0f..%.0f m "
                      "away, normal z %.2f..%.2f; beings now %.1f..%.1f m below the surface; %d dropped as waves",
                      pl.n, pl.shallow, pl.deep, pl.camShallow, pl.camDeep, pl.closest, pl.farthest, pl.steepest, pl.flattest,
                      g_beings.empty() ? 0.0f : lo, g_beings.empty() ? 0.0f : hi, g_waveRejects);
    } else {
        std::snprintf(out, size, "[seabed] no colonies placed; beings now %.1f..%.1f m below the surface; %d dropped as waves",
                      g_beings.empty() ? 0.0f : lo, g_beings.empty() ? 0.0f : hi, g_waveRejects);
    }
    g_placed = Placements{};
    g_waveRejects = 0;
}

void Benthos::kindCounts(int out[4])
{
    for (int k = 0; k < 4; ++k) out[k] = 0;
    for (const Being& b : g_beings) ++out[b.sp.kind & 3];
}

void Benthos::readSamples(const float* results4, int count, const float camAt[3], float surfaceZ)
{
    if (count <= 0 || static_cast<int>(g_beings.size()) >= g_target || g_clock - g_lastSpawn < 0.25f) return;
    const int start = static_cast<int>(g_rng.next() * count);
    for (int k = 0; k < count; ++k) {
        const float* r = results4 + 4 * ((start + k) % count);
        if (!(r[3] >= 0.0f) || !std::isfinite(r[0] + r[1] + r[2])) continue;
        const float packed = r[3];
        const float ix = std::floor(packed / 1024.0f), iy = packed - ix * 1024.0f;
        float n[3] = { ix / 1023.0f * 2.0f - 1.0f, iy / 1023.0f * 2.0f - 1.0f, 0.0f };
        n[2] = std::sqrt((std::max)(0.0f, 1.0f - n[0] * n[0] - n[1] * n[1]));
        if (n[2] < 0.7f) continue;   // too steep
        const float at[3] = { camAt[0] + r[0], camAt[1] + r[1], camAt[2] + r[2] };
        if (at[2] > surfaceZ - 0.4f) continue;   // not under water
        // rough seas draw the waves into the depth buffer: seen from below, a wave face can pass for a seabed slope
        // (Volii, 2026-11-28: troughs to 2.7 m, normal z 0.7..0.9). Near the surface, only what is below the camera
        if (surfaceZ - at[2] < 3.0f && at[2] > camAt[2] - 0.3f) continue;
        const float cd = Life::len3(r);
        if (cd < 5.0f || cd > 30.0f) continue;
        bool crowded = false;
        for (const Being& b : g_beings) {
            const float d[3] = { b.p[0] - at[0], b.p[1] - at[1], b.p[2] - at[2] };
            if (Life::len3(d) < 1.5f) {
                crowded = true;
                break;
            }
        }
        if (crowded) continue;
        spawnColony(at, n, cd);
        g_lastSpawn = g_clock;
        Placements& pl = g_placed;
        ++pl.n;
        pl.shallow = (std::min)(pl.shallow, surfaceZ - at[2]);
        pl.deep = (std::max)(pl.deep, surfaceZ - at[2]);
        pl.camShallow = (std::min)(pl.camShallow, surfaceZ - camAt[2]);
        pl.camDeep = (std::max)(pl.camDeep, surfaceZ - camAt[2]);
        pl.closest = (std::min)(pl.closest, cd);
        pl.farthest = (std::max)(pl.farthest, cd);
        pl.flattest = (std::max)(pl.flattest, n[2]);
        pl.steepest = (std::min)(pl.steepest, n[2]);
        return;   // one colony per readback
    }
}
