#include "drifters.h"

#include "life_common.h"

#include <algorithm>
#include <vector>

#include <windows.h>

namespace
{
using Life::kPi;

Drifters::Config g_cfg;
Life::Rng g_rng;

struct Species
{
    float radius = 0.15f;
    float height = 0.7f;
    float tentacles = 8.0f;
    float tentacleLength = 4.0f;
    float tint[3]{};
    float opacity = 0.5f;
    float glow[3]{};
    float glowStrength = 0.5f;
    bool comb = false;
    float rate = 0.6f;   // pulses per second
    int plan = Drifters::kBell;
    float duty = 0.3f;   // contracting part of a pulse cycle (0: no pulses, a steady glide)
    float detail = 0.0f; // plan detail (phantom: oversized; cauliflower: spotted; comb: long tentacles; box: turns)
    float drag = 1.5f;   // 1/s: low = long glides between pulses
};

struct Jelly
{
    Species sp;
    int species = 0;       // index in the planet's jelly catalogue
    float p[3]{};
    float v[3]{};
    float axis[3]{ 0, 0, 1 };
    float tilt[3]{};       // slowly wandering lean
    float pulse = 0.0f;    // 0..1 cycle
    float age = 0.0f;
    float fade = 0.0f;     // 0..1 visibility (fades in on spawn, out when water turns too shallow)
    float seed = 0.0f;
    float blocked = 0.0f;
    float heading = 0.0f;  // gliders (comb jellies, siphonophores): travel direction, radians
    bool respawn = false;
    bool retiring = false;
    std::uint32_t serial = 0;
};

std::vector<Jelly> g_jellies;
ULONGLONG g_lastTick = 0;
ULONGLONG g_diveStart = 0;
float g_camera[3]{};
float g_clock = 0.0f;
std::uint32_t g_serial = 0;

bool isPelagic(int plan)
{
    return plan == Drifters::kPhantom || plan == Drifters::kBag || plan == Drifters::kCrown ||
           plan == Drifters::kSiphonophore;
}

struct ProbeFrame
{
    std::uint32_t tag = 0;
    int count = 0;
    std::uint32_t serial[Drifters::kMax]{};
};
ProbeFrame g_frames[16];

float contractionAt(float phase, float duty)
{
    phase -= std::floor(phase);
    return duty > 0.0f && phase < duty ? std::sin(kPi * phase / duty) : 0.0f;
}

// Species `index` of the planet's jellies: always the same animal (life_common.h "endemic species").
Species makeSpecies(int index)
{
    Life::Rng r = Life::speciesRng(Life::kJellyGroup, index);
    Species s;
    // body plan weights: bell 22, phantom 6, bag 8, crown 12, box 12, cauliflower 16, siphonophore 10, comb 14
    static const float weights[Drifters::kPlans] = { 22, 6, 8, 12, 12, 16, 10, 14 };
    float pick = r.next() * 100.0f;
    s.plan = Drifters::kPlans - 1;
    for (int i = 0; i < Drifters::kPlans; ++i) {
        pick -= weights[i];
        if (pick <= 0.0f) {
            s.plan = i;
            break;
        }
    }
    // Coherent marine / exobiological bell + glow palette families (ghostly opal, moon-violet, amber-gold,
    // deep-sea crimson, sea-glass jade, indigo-rose) instead of arbitrary clashing HSV pairs.
    struct Palette { float h, sLo, sHi, vLo, vHi, gh; };
    static const Palette kPalettes[] = {
        { 0.56f, 0.12f, 0.34f, 0.72f, 0.96f, 0.53f },   // ghostly ice-blue / cyan glow
        { 0.78f, 0.20f, 0.48f, 0.65f, 0.92f, 0.57f },   // moon-violet / electric blue glow
        { 0.93f, 0.25f, 0.55f, 0.68f, 0.94f, 0.84f },   // rose-orchid / magenta-violet glow
        { 0.08f, 0.30f, 0.62f, 0.66f, 0.92f, 0.12f },   // warm ochre-amber / golden glow
        { 0.45f, 0.18f, 0.45f, 0.68f, 0.94f, 0.48f },   // sea-glass jade / mint-teal glow
        { 0.63f, 0.22f, 0.50f, 0.58f, 0.88f, 0.52f },   // pelagic cobalt / aquamarine glow
    };
    const Palette& pal = kPalettes[static_cast<int>(r.next() * 6.0f) % 6];
    float hue = pal.h + r.range(-0.04f, 0.04f);
    float sat = r.range(pal.sLo, pal.sHi), val = r.range(pal.vLo, pal.vHi);
    s.opacity = r.range(0.32f, 0.88f);   // per species: glassy to milky (never fully opaque: capped in the shader)
    s.glowStrength = r.range(0.25f, 1.0f);
    float glowHue = pal.gh + r.range(-0.04f, 0.04f);
    switch (s.plan) {
    case Drifters::kPhantom:
        s.detail = r.next() < 0.15f ? 1.0f : 0.0f;   // a rare giant
        s.radius = r.logRange(0.25f, 0.7f) * (s.detail > 0.0f ? 2.2f : 1.0f);
        s.height = r.range(0.25f, 0.4f);
        s.tentacles = 4.0f;
        s.tentacleLength = r.range(3.0f, 6.0f);
        hue = r.range(-0.06f, 0.04f);   // dark reds, rust, purple-brown
        sat = r.range(0.55f, 0.9f);
        val = r.range(0.3f, 0.55f);
        s.opacity = r.range(0.65f, 0.95f);
        s.rate = r.range(0.12f, 0.25f);
        s.duty = 0.35f;
        s.drag = 1.0f;
        break;
    case Drifters::kBag:
        s.radius = r.logRange(0.3f, 0.8f);
        s.height = r.range(1.5f, 2.3f);
        s.tentacles = 0.0f;
        s.tentacleLength = 1.0f;
        hue = r.next() < 0.6f ? r.range(0.05f, 0.12f) : hue;   // mostly amber
        sat = r.range(0.25f, 0.6f);
        s.opacity = r.range(0.25f, 0.6f);
        s.rate = r.range(0.08f, 0.16f);
        s.duty = 0.5f;
        s.drag = 1.2f;
        s.detail = r.next();   // fold pattern
        break;
    case Drifters::kCrown:
        s.radius = r.logRange(0.07f, 0.25f);
        s.height = r.range(0.3f, 0.45f);
        s.tentacles = std::floor(r.range(12.0f, 22.99f));
        s.tentacleLength = r.range(0.5f, 1.2f);   // the long filament: x12 (shader)
        hue = r.next() < 0.7f ? r.range(-0.03f, 0.02f) : hue;   // mostly deep red crowns
        sat = r.range(0.6f, 0.95f);
        val = r.range(0.35f, 0.6f);
        glowHue = r.range(0.55f, 0.68f);   // blue light rings
        s.glowStrength = r.range(0.6f, 1.0f);
        s.rate = r.range(0.3f, 0.55f);
        s.duty = 0.12f;   // short pulses, long glides
        s.drag = 0.6f;
        break;
    case Drifters::kBox:
        s.radius = r.logRange(0.05f, 0.18f);
        s.height = r.range(0.9f, 1.3f);
        s.tentacles = 4.0f * std::floor(r.range(1.0f, 4.99f));   // 1..4 cords per corner
        s.tentacleLength = r.logRange(2.0f, 7.0f);
        sat = r.range(0.05f, 0.3f);
        s.opacity = r.range(0.3f, 0.7f);
        s.rate = r.range(0.8f, 1.4f);
        s.duty = 0.15f;
        s.drag = 1.0f;
        s.detail = r.range(0.4f, 1.0f);   // how sharply it turns after a glide
        break;
    case Drifters::kCauliflower:
        s.radius = r.logRange(0.1f, 0.35f);
        s.height = r.range(0.7f, 1.0f);
        s.tentacles = std::floor(r.range(6.0f, 10.99f));   // oral arms
        s.tentacleLength = r.range(0.6f, 1.2f);
        sat = r.range(0.3f, 0.7f);
        s.opacity = r.range(0.6f, 0.95f);
        s.rate = r.range(0.4f, 0.8f);
        s.duty = 0.4f;
        s.detail = r.next() < 0.5f ? 1.0f : 0.0f;   // spotted
        break;
    case Drifters::kSiphonophore:
        s.radius = r.logRange(0.03f, 0.07f);   // one swimming bell
        s.height = r.range(0.9f, 1.3f);
        s.tentacles = std::floor(r.range(8.0f, 18.99f)) + 1.0f;   // the stem + its clusters
        s.tentacleLength = r.range(30.0f, 70.0f);   // stem length / bell radius
        sat = r.range(0.2f, 0.5f);
        s.opacity = r.range(0.5f, 0.9f);
        s.glowStrength = r.range(0.5f, 1.0f);
        s.rate = r.range(1.0f, 1.8f);
        s.duty = 0.4f;
        s.detail = std::floor(r.range(3.0f, 4.99f));   // swimming bells
        break;
    case Drifters::kComb:
        s.radius = r.logRange(0.03f, 0.12f);
        s.height = r.range(1.2f, 1.8f);
        s.detail = r.next() < 0.3f ? 1.0f : 0.0f;   // two long fishing tentacles
        s.tentacles = s.detail > 0.0f ? 2.0f : 0.0f;
        s.tentacleLength = r.range(6.0f, 12.0f);
        sat = r.range(0.0f, 0.2f);
        s.opacity = r.range(0.2f, 0.55f);
        s.comb = true;
        s.rate = r.range(0.4f, 0.8f);
        s.duty = 0.0f;   // no pulses: a steady glide on the comb rows
        break;
    default:   // the classic bell
        s.radius = r.logRange(0.06f, 0.5f);
        s.height = r.next() < 0.1f ? r.range(1.2f, 1.5f) : r.range(0.3f, 1.1f);   // flat discs to tall bells
        s.tentacles = std::floor(r.range(4.0f, 24.99f));
        s.tentacleLength = r.logRange(1.5f, 10.0f);
        s.comb = r.next() < 0.3f;
        s.rate = r.range(0.4f, 1.0f) / (1.0f + 2.0f * s.radius);   // big bells pulse slowly
        break;
    }
    s.radius *= g_cfg.size;
    s.rate *= g_cfg.speed;
    Life::hsv(hue, sat, val, s.tint);
    Life::hsv(glowHue, r.range(0.7f, 1.0f), 1.0f, s.glow);
    return s;
}

// A new jelly: at the spawn distance (a fresh dive: anywhere from 4 m), sometimes next to another one of its kind.
// In moderate depth (minDepth .. minDepth+10 m) only coastal/compact jellies spawn; pelagic giants require deeper water.
void spawn(Jelly& j, const float cam[3], float surfaceZ, float waterDepth, float hideDistance, bool fresh)
{
    Life::Rng& r = g_rng;
    const bool deepWater = waterDepth < 0.0f || waterDepth >= g_cfg.minDepth + 10.0f;
    const Jelly* mate = nullptr;
    if (r.next() < 0.3f) {
        for (const Jelly& o : g_jellies) {
            if (&o != &j && o.age > 1.0f && !o.retiring && (deepWater || !isPelagic(o.sp.plan))) {
                mate = &o;
                break;
            }
        }
    }
    const int cat = Life::catalogueSize(Life::kJellyGroup, 3, 7);
    int species = mate ? mate->species : Life::pickSpecies(r, cat);
    Species chosen = mate ? mate->sp : makeSpecies(species);
    if (!deepWater && isPelagic(chosen.plan)) {
        // Look for a coastal species in this planet's catalogue; if all rolled pelagic, fall back to a compact bell.
        bool found = false;
        for (int tries = 0; tries < cat * 2; ++tries) {
            const int alt = Life::pickSpecies(r, cat);
            const Species spAlt = makeSpecies(alt);
            if (!isPelagic(spAlt.plan)) {
                species = alt;
                chosen = spAlt;
                found = true;
                break;
            }
        }
        if (!found) {
            chosen.plan = Drifters::kBell;
            chosen.radius = (std::min)(chosen.radius, 0.22f * g_cfg.size);
            chosen.height = std::clamp(chosen.height, 0.4f, 0.9f);
            chosen.tentacles = std::clamp(chosen.tentacles, 6.0f, 16.0f);
            chosen.tentacleLength = std::clamp(chosen.tentacleLength, 2.0f, 5.0f);
        }
    }
    // Keep jellies proportional to the available water column so large bells/tentacles don't jam into shallow floors.
    if (waterDepth > 0.0f) {
        const float maxR = (std::max)(0.08f, (waterDepth - 4.0f) * 0.035f) * g_cfg.size;
        if (chosen.radius > maxR) chosen.radius = maxR;
    }
    j = Jelly{ chosen };
    j.species = species;
    if (mate) {   // a bloom: the same species close by, a little different in size
        j.sp.radius *= r.range(0.75f, 1.25f);
        const float a = r.range(0.0f, 2.0f * kPi), d = r.range(1.2f, 4.0f);
        j.p[0] = mate->p[0] + std::cos(a) * d;
        j.p[1] = mate->p[1] + std::sin(a) * d;
        j.p[2] = mate->p[2] + r.range(-1.5f, 1.5f);
    } else {
        const float a = r.range(0.0f, 2.0f * kPi);
        const float d = fresh ? r.range(4.0f, g_cfg.spawnDistance)
                              : std::clamp(hideDistance, g_cfg.spawnDistance, 45.0f) * r.range(0.85f, 1.05f);
        j.p[0] = cam[0] + std::cos(a) * d;
        j.p[1] = cam[1] + std::sin(a) * d;
        j.p[2] = cam[2] + r.range(-5.0f, 3.0f);
    }
    const float floorZ = waterDepth > 0.0f ? surfaceZ - waterDepth + (std::min)(waterDepth * 0.35f, 2.5f + j.sp.radius * 3.0f)
                                           : cam[2] - 10.0f;
    const float ceilZ = surfaceZ - 1.5f - j.sp.radius * (1.2f + j.sp.height);
    j.p[2] = std::clamp(j.p[2], (std::min)(floorZ, ceilZ - 0.5f), ceilZ);
    j.pulse = r.next();
    j.seed = r.next();
    j.tilt[0] = r.range(-0.3f, 0.3f);
    j.tilt[1] = r.range(-0.3f, 0.3f);
    j.heading = r.range(0.0f, 2.0f * kPi);
    if (j.sp.plan == Drifters::kComb || j.sp.plan == Drifters::kSiphonophore) {   // already gliding
        for (int c = 0; c < 2; ++c) j.axis[c] = 0.9f * (c == 0 ? std::cos(j.heading) : std::sin(j.heading));
        j.axis[2] = 0.43f;
    }
    j.serial = ++g_serial;
}

void step(Jelly& j, const float cam[3], float surfaceZ, float waterDepth, float hideDistance, float dt)
{
    const float tooFar = (std::max)(2.0f * g_cfg.spawnDistance, (std::min)(hideDistance, 45.0f) * 1.3f);
    const float rel[3] = { j.p[0] - cam[0], j.p[1] - cam[1], j.p[2] - cam[2] };
    const float dist = Life::len3(rel);
    if (!j.retiring && (dist > tooFar || j.respawn)) {
        spawn(j, cam, surfaceZ, waterDepth, hideDistance, false);
        return;
    }
    const Species& sp = j.sp;
    j.age += dt;
    j.fade = j.retiring ? (std::max)(0.0f, j.fade - dt * 0.45f) : (std::min)(1.0f, j.fade + dt / 3.0f);
    // Calm diver evasion: within awareness range, jellies gently accelerate their pulse and steer slowly away
    const float evadeDist = sp.radius * 3.0f + 5.5f;
    const float fearRaw = (dist < evadeDist && dist > 1e-3f) ? std::clamp(1.0f - dist / evadeDist, 0.0f, 1.0f) : 0.0f;
    const float fear = fearRaw * fearRaw * (3.0f - 2.0f * fearRaw);
    j.pulse += sp.rate * (1.0f + 0.45f * fear) * dt;
    const bool newPulse = j.pulse >= 1.0f;
    j.pulse -= std::floor(j.pulse);
    const float contraction = contractionAt(j.pulse, sp.duty);
    const bool glider = sp.plan == Drifters::kComb || sp.plan == Drifters::kSiphonophore;

    // The lean wanders; too high: relax thrust and settle back down without flipping upside down (so long tentacles
    // never poke out of the water); too deep: point up and pulse upwards. Gliders travel along a slowly wandering
    // heading, nearly level; box jellies turn sharply after each glide.
    for (int c = 0; c < 2; ++c) j.tilt[c] = std::clamp(j.tilt[c] + g_rng.range(-1.0f, 1.0f) * 0.15f * dt, -0.45f, 0.45f);
    if (sp.plan == Drifters::kBox && newPulse && g_rng.next() < 0.5f) {
        for (int c = 0; c < 2; ++c) j.tilt[c] = std::clamp(j.tilt[c] + g_rng.range(-1.0f, 1.0f) * sp.detail, -0.7f, 0.7f);
    }
    j.heading += g_rng.range(-1.0f, 1.0f) * 0.6f * dt + std::sin(g_clock * 0.05f + j.seed * 30.0f) * 0.08f * dt;
    float want[3] = { j.tilt[0], j.tilt[1], 1.0f };
    if (glider) {
        want[0] = std::cos(j.heading);
        want[1] = std::sin(j.heading);
        want[2] = sp.plan == Drifters::kSiphonophore ? 0.35f + j.tilt[0] : 0.15f + 0.5f * j.tilt[1];
    }
    const float top = surfaceZ - 1.3f - sp.radius * (1.4f + sp.height);
    const bool nearTop = j.p[2] > top;
    if (nearTop) {
        // Stay upright/level instead of inverting; relax pulsing and sink softly back below the surface ceiling
        want[2] = glider ? -0.15f : 0.55f;
    } else if (j.p[2] < cam[2] - 12.0f || j.blocked > 0.0f) {
        if (glider) want[2] = 0.8f;
        else {
            want[0] *= 0.2f;
            want[1] *= 0.2f;
        }
    }
    if (fear > 0.01f) {
        const float horiz = std::sqrt(rel[0] * rel[0] + rel[1] * rel[1]);
        const float ax = horiz > 1e-3f ? rel[0] / horiz : std::cos(j.heading);
        const float ay = horiz > 1e-3f ? rel[1] / horiz : std::sin(j.heading);
        if (glider) {
            want[0] = want[0] * (1.0f - 0.65f * fear) + ax * (0.95f * fear);
            want[1] = want[1] * (1.0f - 0.65f * fear) + ay * (0.95f * fear);
            want[2] += std::clamp(rel[2] / dist, -0.35f, nearTop ? 0.0f : 0.25f) * 0.4f * fear;
        } else {
            // Lean slowly away from the diver while keeping the bell mostly upright
            want[0] += ax * (0.75f * fear);
            want[1] += ay * (0.75f * fear);
            want[2] = (std::max)(want[2], 0.55f);
        }
    }
    const float wl = Life::len3(want);
    const float k = (std::min)(1.0f, (glider ? 0.6f : sp.plan == Drifters::kBox ? 1.2f : 0.45f) * dt);
    for (int c = 0; c < 3; ++c) j.axis[c] += (want[c] / wl - j.axis[c]) * k;
    const float al = Life::len3(j.axis);
    for (int c = 0; c < 3; ++c) j.axis[c] /= al;

    // jet pulses along the axis, water drag, a slight sink, a weak slowly turning current
    float thrust = sp.plan == Drifters::kComb ? sp.radius * 2.5f
                   : sp.radius * 6.0f * sp.rate * contraction * (sp.plan == Drifters::kSiphonophore ? 2.5f : 1.0f);
    if (nearTop && !glider) thrust *= 0.30f;
    const float current[2] = { std::cos(g_clock * 0.01f) * 0.05f, std::sin(g_clock * 0.01f) * 0.05f };
    for (int c = 0; c < 3; ++c) j.v[c] += (j.axis[c] * thrust - j.v[c] * sp.drag) * dt;
    j.v[0] += (current[0] - j.v[0]) * 0.3f * dt;
    j.v[1] += (current[1] - j.v[1]) * 0.3f * dt;
    j.v[2] -= (nearTop ? 0.24f : 0.03f) * dt;
    if (j.blocked > 0.0f) j.v[2] += 0.4f * dt;   // inside land: float up out of it
    // Slow, graceful evasion drift away from the diver (slower for giants so they stay majestic)
    if (fear > 0.01f) {
        const float horiz = std::sqrt(rel[0] * rel[0] + rel[1] * rel[1]);
        const float ax = horiz > 1e-3f ? rel[0] / horiz : std::cos(j.heading);
        const float ay = horiz > 1e-3f ? rel[1] / horiz : std::sin(j.heading);
        const float evadeSpeed = (0.30f + 0.24f * contraction) / (0.65f + sp.radius);
        j.v[0] += ax * evadeSpeed * fear * dt;
        j.v[1] += ay * evadeSpeed * fear * dt;
        if (nearTop || j.p[2] > top - 1.2f) {
            j.v[2] -= 0.14f * fear * dt;
        } else {
            j.v[2] += std::clamp(rel[2] / dist, -0.55f, 0.30f) * evadeSpeed * 0.45f * fear * dt;
        }
    }
    // Personal space: don't let the diver clip straight through a bell
    const float clear = sp.radius * 2.0f + 0.6f;
    if (dist < clear && dist > 1e-3f) {
        for (int c = 0; c < 3; ++c) j.v[c] += rel[c] / dist * 0.8f * dt;
    }
    for (int c = 0; c < 3; ++c) j.p[c] += j.v[c] * dt;
    j.p[2] = (std::min)(j.p[2], surfaceZ - 0.55f - sp.radius * (0.4f + sp.height));
}
}

void Drifters::configure(const Config& config)
{
    g_cfg = config;
    g_cfg.count = std::clamp(g_cfg.count, 0, kMax);
    g_cfg.spawnDistance = (std::max)(8.0f, g_cfg.spawnDistance);
    g_cfg.minDepth = std::clamp(g_cfg.minDepth, 0.0f, 60.0f);
    g_rng.s ^= static_cast<std::uint32_t>(GetTickCount64() * 2246822519u) | 1u;
}

const Drifters::Config& Drifters::config()
{
    return g_cfg;
}

int Drifters::update(const float camPos[3], float surfaceZ, float seabedDepth, float hideDistance, float dt, float life,
                     Instance* out, int max)
{
    if (!g_cfg.enabled || life <= 0.0f || g_cfg.count <= 0) {
        g_jellies.clear();
        return 0;
    }
    const ULONGLONG now = GetTickCount64();
    static std::uint32_t world = 0xFFFFFFFFu;
    const bool newDive = now - g_lastTick > 3000 || world != Life::worldSeed();
    g_lastTick = now;
    if (newDive) {
        g_jellies.clear();
        g_diveStart = now;
        world = Life::worldSeed();
    }
    const float camDepth = (std::max)(0.0f, surfaceZ - camPos[2]);
    // Effective water depth: wait briefly (~1.5 s) on a fresh shallow dive for seabed probes to report the floor,
    // so shallow pools (like Porrima II's) never burst-spawn jellies on frame 1. Over deep open ocean / skipped
    // seabed planets (Volii), no floor appears within 40 m so after 1.5 s we treat it as open water.
    const float waterDepth = seabedDepth >= 0.0f ? (std::max)(seabedDepth, camDepth + 1.0f) : -1.0f;
    const bool depthKnown = waterDepth >= 0.0f || camDepth >= g_cfg.minDepth || (now - g_diveStart > 1500);
    int target = 0;
    if (depthKnown) {
        float open = 1.0f;
        if (waterDepth >= 0.0f) {
            if (waterDepth < g_cfg.minDepth) open = 0.0f;
            else {
                const float t = std::clamp((waterDepth - g_cfg.minDepth) / 16.0f, 0.0f, 1.0f);
                open = t * t * (3.0f - 2.0f * t);
            }
        }
        target = open > 0.01f ? static_cast<int>(std::lround(g_cfg.count * life * open)) : 0;
    }
    if (g_jellies.empty() && target > 0) {
        const bool burst = (now - g_diveStart) < 2500;
        const int initial = burst ? target : 1;
        g_jellies.assign(initial, Jelly{});
        for (Jelly& j : g_jellies) {
            spawn(j, camPos, surfaceZ, waterDepth, hideDistance, burst);
            j.fade = burst ? 0.25f : 0.0f;
        }
        dt = 0.0f;
    } else {
        int active = 0;
        for (const Jelly& j : g_jellies) if (!j.retiring) ++active;
        if (active < target) {
            static ULONGLONG lastAdd = 0;
            if (now - lastAdd > 1200 && static_cast<int>(g_jellies.size()) < kMax) {
                lastAdd = now;
                g_jellies.emplace_back();
                spawn(g_jellies.back(), camPos, surfaceZ, waterDepth, hideDistance, false);
            }
        } else if (active > target) {
            // In shallow water (target == 0), retire excess jellies smoothly; otherwise retire farthest hidden ones first.
            const float hidden = target == 0 ? 0.0f : 0.7f * (std::min)(hideDistance, 45.0f);
            int pick = -1;
            float bestDist = hidden;
            for (int i = 0; i < static_cast<int>(g_jellies.size()); ++i) {
                if (g_jellies[i].retiring) continue;
                const float d[3] = { g_jellies[i].p[0] - camPos[0], g_jellies[i].p[1] - camPos[1],
                                     g_jellies[i].p[2] - camPos[2] };
                const float dist = Life::len3(d);
                if (dist >= bestDist) {
                    bestDist = dist;
                    pick = i;
                }
            }
            if (pick >= 0) g_jellies[pick].retiring = true;
        }
    }
    dt = std::clamp(dt, 0.0f, 0.1f);
    g_clock += dt;
    for (int c = 0; c < 3; ++c) g_camera[c] = camPos[c];
    for (size_t i = 0; i < g_jellies.size();) {
        if (dt > 0.0f) step(g_jellies[i], camPos, surfaceZ, waterDepth, hideDistance, dt);
        if (g_jellies[i].retiring && g_jellies[i].fade <= 0.005f) {
            g_jellies.erase(g_jellies.begin() + static_cast<ptrdiff_t>(i));
        } else {
            ++i;
        }
    }
    int n = 0;
    for (const Jelly& j : g_jellies) {
        if (n >= max) break;
        Instance& o = out[n++];
        const Species& sp = j.sp;
        const float contraction = contractionAt(j.pulse, sp.duty);
        for (int c = 0; c < 3; ++c) {
            o.pos[c] = j.p[c] - camPos[c];
            o.axis[c] = j.axis[c];
            o.vel[c] = j.v[c];
            o.tint[c] = sp.tint[c];
            o.glow[c] = sp.glow[c];
        }
        o.pos[3] = sp.radius;
        o.axis[3] = contraction;
        o.vel[3] = j.fade;   // smooth fade-in and shallow-water fade-out
        o.tint[3] = sp.opacity;
        o.glow[3] = sp.glowStrength;
        o.shape[0] = sp.height;
        o.shape[1] = sp.tentacles;
        o.shape[2] = sp.tentacleLength;
        o.shape[3] = j.seed + (sp.comb ? 10.0f : 0.0f);
        o.form[0] = static_cast<float>(sp.plan);
        o.form[1] = j.pulse;
        o.form[2] = sp.duty;
        o.form[3] = sp.detail;
    }
    return n;
}

int Drifters::buildProbes(float* out4, int max, std::uint32_t tag)
{
    ProbeFrame& pf = g_frames[tag % 16];
    pf = ProbeFrame{};
    pf.tag = tag;
    for (const Jelly& j : g_jellies) {
        if (pf.count >= max || pf.count >= kMax) break;
        float* o = out4 + 4 * pf.count;
        o[0] = j.p[0] - g_camera[0];
        o[1] = j.p[1] - g_camera[1];
        o[2] = j.p[2] - g_camera[2];
        o[3] = 0.0f;
        pf.serial[pf.count++] = j.serial;
    }
    return pf.count;
}

void Drifters::readProbes(const float* results4, int count, std::uint32_t tag)
{
    const ProbeFrame& pf = g_frames[tag % 16];
    if (pf.tag != tag) return;
    for (int i = 0; i < pf.count && i < count; ++i) {
        const float* r = results4 + 4 * i;
        if (!(r[0] >= 0.0f && r[0] <= 2.0f) || static_cast<std::uint32_t>(r[3]) != (tag & 0xFFFFFF)) continue;
        for (Jelly& j : g_jellies) {
            if (j.serial != pf.serial[i]) continue;
            j.blocked = r[0] == 2.0f ? j.blocked + 1.0f / 60.0f : 0.0f;
            if (j.blocked > 3.0f) j.respawn = true;
        }
    }
}
