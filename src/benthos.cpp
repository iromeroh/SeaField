#include "benthos.h"

#include <cstdio>

#include "dry_volumes.h"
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

// How deep the seabed is around the diver, from the seabed samples (median of the recent hits; also sampled, a few
// at a time, while the population is complete): jellies keep away from shallow water (render_fx.cpp).
struct FloorHit
{
    float depth = 0.0f;   // below the surface (m)
    ULONGLONG at = 0;
};
FloorHit g_floor[32];
float g_player[3]{};
bool g_playerKnown = false;

// on or around the diver's body: within 2.5 m sideways, from 1 m below the feet to 3 m above them
bool nearPlayer(const float at[3])
{
    if (!g_playerKnown) return false;
    const float dx = at[0] - g_player[0], dy = at[1] - g_player[1], dz = at[2] - g_player[2];
    return dx * dx + dy * dy < 2.5f * 2.5f && dz > -1.0f && dz < 3.0f;
}
int g_floorNext = 0;
ULONGLONG g_lastFloorSample = 0;

// Species `index` of the planet's seabed animals of `kind`: always the same (life_common.h "endemic species").
// Coherent, rich biological palettes designed to pop under the diver's helmet lamp at any depth.
Species makeSpecies(int kind, int index)
{
    Life::Rng r = Life::speciesRng(Life::kSeabedGroup + static_cast<std::uint32_t>(kind), index);
    Species s;
    s.kind = kind;
    struct Pair { float hA, sA, vA, hB, sB, vB; };
    switch (kind) {
    case Benthos::kPolyp: {   // anemone-like: rich coral / abyssal pairings
        static const Pair kP[] = {
            { 0.96f, 0.62f, 0.45f, 0.48f, 0.85f, 0.92f },   // burgundy column + mint tips
            { 0.76f, 0.58f, 0.42f, 0.05f, 0.88f, 0.94f },   // royal violet + bright coral
            { 0.58f, 0.55f, 0.44f, 0.12f, 0.90f, 0.96f },   // deep cobalt + saffron gold
            { 0.42f, 0.52f, 0.38f, 0.91f, 0.82f, 0.92f },   // kelp-emerald + rose-magenta
            { 0.07f, 0.60f, 0.46f, 0.52f, 0.88f, 0.95f },   // rust-ochre + glowing cyan
        };
        const Pair& p = kP[static_cast<int>(r.next() * 5.0f) % 5];
        s.size = r.logRange(0.06f, 0.30f);
        s.thickness = r.range(0.18f, 0.48f);
        s.count = std::floor(r.range(10.0f, 24.99f));
        s.length = r.range(0.65f, 1.55f);
        Life::hsv(p.hA + r.range(-0.04f, 0.04f), p.sA, p.vA + r.range(-0.08f, 0.12f), s.colA);
        Life::hsv(p.hB + r.range(-0.04f, 0.04f), p.sB, p.vB, s.colB);
        s.glow = r.range(0.3f, 1.0f);
        break;
    }
    case Benthos::kSeaPen: {  // tall stalk with paired luminous plumes
        static const Pair kP[] = {
            { 0.04f, 0.35f, 0.78f, 0.02f, 0.85f, 0.96f },   // coral-vermilion
            { 0.78f, 0.32f, 0.72f, 0.84f, 0.82f, 0.95f },   // amethyst-orchid
            { 0.12f, 0.30f, 0.82f, 0.10f, 0.88f, 0.96f },   // warm sea-gold
            { 0.52f, 0.25f, 0.80f, 0.50f, 0.85f, 0.96f },   // bioluminescent ice-cyan
        };
        const Pair& p = kP[static_cast<int>(r.next() * 4.0f) % 4];
        s.size = r.logRange(0.16f, 0.55f);
        s.thickness = r.range(0.05f, 0.09f);
        s.count = std::floor(r.range(10.0f, 24.99f));
        s.length = r.range(0.18f, 0.40f);
        Life::hsv(p.hA + r.range(-0.04f, 0.04f), p.sA, p.vA, s.colA);
        Life::hsv(p.hB + r.range(-0.04f, 0.04f), p.sB, p.vB, s.colB);
        s.glow = r.range(0.45f, 1.0f);
        break;
    }
    case Benthos::kStarfish: {  // vivid reef & abyssal sea stars
        static const Pair kP[] = {
            { 0.02f, 0.88f, 0.82f, 0.12f, 0.35f, 0.96f },   // scarlet + warm cream dots
            { 0.60f, 0.85f, 0.76f, 0.13f, 0.78f, 0.96f },   // Linckia cobalt + gold
            { 0.82f, 0.80f, 0.72f, 0.95f, 0.65f, 0.95f },   // magenta-violet + rose
            { 0.09f, 0.86f, 0.86f, 0.02f, 0.85f, 0.55f },   // saffron-orange + crimson
            { 0.48f, 0.78f, 0.72f, 0.04f, 0.85f, 0.92f },   // turquoise + coral
        };
        const Pair& p = kP[static_cast<int>(r.next() * 5.0f) % 5];
        s.size = r.logRange(0.07f, 0.28f);
        s.thickness = r.range(0.25f, 0.45f);
        s.count = r.next() < 0.6f ? 5.0f : std::floor(r.range(6.0f, 11.99f));
        s.length = r.range(0.2f, 0.8f);
        Life::hsv(p.hA + r.range(-0.03f, 0.03f), p.sA, p.vA, s.colA);
        Life::hsv(p.hB + r.range(-0.04f, 0.04f), p.sB, p.vB, s.colB);
        s.glow = r.range(0.0f, 0.35f);
        s.speed = r.range(0.01f, 0.03f);
        break;
    }
    case Benthos::kHallucigenia: {  // Burgess Shale spined lobopodian: bold body + contrasting ivory/gold dorsal spines
        static const Pair kP[] = {
            { 0.95f, 0.76f, 0.58f, 0.12f, 0.32f, 0.94f },   // velvet crimson + warm ivory spines
            { 0.68f, 0.72f, 0.52f, 0.13f, 0.78f, 0.96f },   // deep indigo + golden spines
            { 0.06f, 0.78f, 0.62f, 0.48f, 0.55f, 0.92f },   // terracotta-rust + pale turquoise spines
            { 0.44f, 0.68f, 0.46f, 0.09f, 0.75f, 0.94f },   // deep emerald + amber spines
            { 0.84f, 0.70f, 0.54f, 0.54f, 0.45f, 0.96f },   // plum-magenta + icy pearl spines
        };
        const Pair& p = kP[static_cast<int>(r.next() * 5.0f) % 5];
        s.size = r.logRange(0.18f, 0.44f);
        s.thickness = r.range(0.06f, 0.09f);
        s.count = std::floor(r.range(7.0f, 8.99f));         // 7..8 pairs of spines & walking legs
        s.length = r.range(0.85f, 1.25f);                   // spine height factor
        Life::hsv(p.hA + r.range(-0.03f, 0.03f), p.sA, p.vA, s.colA);
        Life::hsv(p.hB + r.range(-0.03f, 0.03f), p.sB, p.vB, s.colB);
        s.glow = r.range(0.25f, 0.75f);
        s.speed = r.range(0.02f, 0.045f);
        break;
    }
    case Benthos::kWiwaxia: {       // Burgess Shale armored scale-slug: structural diffraction iridescence + saber spines
        static const Pair kP[] = {
            { 0.47f, 0.72f, 0.52f, 0.11f, 0.75f, 0.82f },   // peacock-teal scales + bronze-gold blades
            { 0.76f, 0.68f, 0.50f, 0.06f, 0.76f, 0.84f },   // royal-violet scales + copper blades
            { 0.58f, 0.74f, 0.46f, 0.46f, 0.68f, 0.86f },   // sapphire scales + emerald-jade blades
            { 0.96f, 0.68f, 0.48f, 0.13f, 0.72f, 0.88f },   // ruby-obsidian scales + gilded blades
            { 0.36f, 0.65f, 0.44f, 0.82f, 0.62f, 0.84f },   // beetle-green scales + amethyst blades
        };
        const Pair& p = kP[static_cast<int>(r.next() * 5.0f) % 5];
        s.size = r.logRange(0.14f, 0.34f);
        s.thickness = r.range(0.26f, 0.36f);                // dome width / length
        s.count = std::floor(r.range(6.0f, 7.99f));         // 6..7 pairs of curved saber blades
        s.length = r.range(0.9f, 1.35f);                    // blade sweep length
        Life::hsv(p.hA + r.range(-0.03f, 0.03f), p.sA, p.vA, s.colA);
        Life::hsv(p.hB + r.range(-0.03f, 0.03f), p.sB, p.vB, s.colB);
        s.glow = r.range(0.15f, 0.55f);
        s.speed = r.range(0.01f, 0.025f);
        break;
    }
    case Benthos::kOpabinia: {      // Burgess Shale five-eyed bottom-skimmer with curved frontal proboscis
        static const Pair kP[] = {
            { 0.07f, 0.74f, 0.68f, 0.11f, 0.58f, 0.92f },   // amber-rust trunk + warm cream lobes
            { 0.96f, 0.72f, 0.64f, 0.09f, 0.65f, 0.94f },   // coral-rose trunk + saffron lobes
            { 0.51f, 0.68f, 0.54f, 0.46f, 0.42f, 0.90f },   // deep teal trunk + silver-jade lobes
            { 0.77f, 0.65f, 0.56f, 0.13f, 0.68f, 0.92f },   // plum-violet trunk + gold lobes
        };
        const Pair& p = kP[static_cast<int>(r.next() * 4.0f) % 4];
        s.size = r.logRange(0.18f, 0.42f);
        s.thickness = r.range(0.10f, 0.14f);
        s.count = std::floor(r.range(10.0f, 11.99f));       // 10..11 pairs of lateral swimming lobes
        s.length = r.range(0.85f, 1.25f);                   // proboscis reach
        Life::hsv(p.hA + r.range(-0.03f, 0.03f), p.sA, p.vA, s.colA);
        Life::hsv(p.hB + r.range(-0.03f, 0.03f), p.sB, p.vB, s.colB);
        s.glow = r.range(0.2f, 0.65f);
        s.speed = r.range(0.035f, 0.075f);
        break;
    }
    default: {   // kCucumber: enriched deep-sea cucumber (Pseudocolochirus / Enypniastes palettes!)
        static const Pair kP[] = {
            { 0.77f, 0.78f, 0.56f, 0.12f, 0.88f, 0.96f },   // royal violet + saffron gold papillae
            { 0.98f, 0.82f, 0.60f, 0.11f, 0.30f, 0.95f },   // deep crimson + cream papillae
            { 0.50f, 0.76f, 0.54f, 0.13f, 0.85f, 0.96f },   // reef turquoise + gold bands
            { 0.62f, 0.65f, 0.32f, 0.02f, 0.90f, 0.94f },   // abyssal obsidian-blue + scarlet fringe
            { 0.38f, 0.72f, 0.48f, 0.09f, 0.86f, 0.95f },   // emerald + warm amber spots
        };
        const Pair& p = kP[static_cast<int>(r.next() * 5.0f) % 5];
        s.kind = Benthos::kCucumber;
        s.size = r.logRange(0.16f, 0.48f);
        s.thickness = r.range(0.16f, 0.28f);
        s.count = r.next() < 0.35f ? 0.0f : std::floor(r.range(8.0f, 12.99f));
        s.length = r.range(0.35f, 1.0f);
        Life::hsv(p.hA + r.range(-0.03f, 0.03f), p.sA, p.vA, s.colA);
        Life::hsv(p.hB + r.range(-0.03f, 0.03f), p.sB, p.vB, s.colB);
        s.glow = r.range(0.15f, 0.55f);
        s.speed = r.range(0.006f, 0.022f);
        break;
    }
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

void spawnColony(const float at[3], const float n[3], float camDist, float depth)
{
    Life::Rng& r = g_rng;
    // Per-planet benthic flavor: some planets lean Burgess Shale (Hallucigenia, Wiwaxia, Opabinia), others classic reef.
    Life::Rng pr = Life::speciesRng(Life::kSeabedGroup, -2);
    const bool cambrianRich = pr.next() < 0.55f;
    const float shallow = 1.0f - std::clamp((depth - 4.0f) / 16.0f, 0.0f, 1.0f);   // 1 at <= 4 m, 0 at >= 20 m
    const float star = 12.0f + 18.0f * shallow;
    const float polyp = 42.0f - 12.0f * shallow;
    const float pen = 13.0f;
    const float rem = (std::max)(10.0f, 100.0f - star - polyp - pen);   // crawler pool (~33..45%)
    const float wCuc = rem * (cambrianRich ? 0.20f : 0.34f);
    const float wHall = rem * (cambrianRich ? 0.28f : 0.22f);
    const float wWiw = rem * (cambrianRich ? 0.28f : 0.24f);
    const float wOpa = rem - wCuc - wHall - wWiw;
    const float weights[Benthos::kKinds] = { polyp, pen, star, wCuc, wHall, wWiw, wOpa };
    float pick = r.next() * 100.0f;
    int kind = Benthos::kOpabinia;
    for (int k = 0; k < Benthos::kKinds; ++k) {
        pick -= weights[k];
        if (pick <= 0.0f) {
            kind = k;
            break;
        }
    }
    if (!(kind == Benthos::kPolyp || kind == Benthos::kSeaPen) && camDist < 10.0f) kind = Benthos::kPolyp;
    static const int fewest[Benthos::kKinds] = { 2, 1, 2, 1, 1, 1, 1 };
    static const int richest[Benthos::kKinds] = { 4, 3, 4, 3, 3, 3, 3 };
    const int species = Life::pickSpecies(
        r, Life::catalogueSize(Life::kSeabedGroup + static_cast<std::uint32_t>(kind), fewest[kind], richest[kind]));
    const Species sp = makeSpecies(kind, species);
    static const float most[Benthos::kKinds] = { 12.0f, 6.0f, 3.0f, 3.0f, 3.0f, 4.0f, 3.0f };
    static const float reach[Benthos::kKinds] = { 1.0f, 1.0f, 2.5f, 2.0f, 2.2f, 1.8f, 2.8f };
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
        // Keep scattered colony members off sloped/flared hab walls (e.g. truncated-pyramid Hydroponic A / Science Small) and roofs.
        if (DryVolumes::contains(b.p, 1.8f, 1.2f, 0.4f)) continue;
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
                                  [&](const Being& b) {
                                      return distTo(b, camPos) > keep || DryVolumes::contains(b.p, 1.5f, 1.2f, 0.4f);
                                  }),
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
    int n = (std::min)(max, kSamples);
    if (static_cast<int>(g_beings.size()) >= g_target) {   // enough life here: a few, for the seabed depth only
        const ULONGLONG now = GetTickCount64();
        if (now - g_lastFloorSample < 500) return 0;
        g_lastFloorSample = now;
        n = (std::min)(n, 8);
    }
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
    for (int pass = 0; pass < 3 && sf.count < limit; ++pass) {
        for (Being& b : g_beings) {
            if (sf.count >= limit) break;
            const float d = distTo(b, g_camera);
            bool want = false;
            if (pass == 0) want = !b.settled;
            else if (pass == 1) want = b.settled && d > 1.0f && d < 0.6f * b.fitDistance;
            else want = b.settled && !sessile(b) && b.snapTimer <= 0.0f;
            if (!want) continue;
            float* o = out4 + 4 * sf.count;
            for (int c = 0; c < 3; ++c) {
                o[c] = b.p[c] + b.pending[c] - g_camera[c];
                sf.rel[sf.count][c] = o[c];
            }
            o[3] = 2.0f;   // a land probe that also returns the seabed's normal
            sf.id[sf.count++] = b.id;
            if (pass == 1) b.fitDistance = d;   // don't ask again until much closer
            if (pass == 2) b.snapTimer = 2.0f;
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
            const float k0 = dist > 1e-3f ? scene / dist : 1.0f;
            const float onRay[3] = { camAt[0] + sf.rel[i][0] * k0, camAt[1] + sf.rel[i][1] * k0, camAt[2] + sf.rel[i][2] * k0 };
            if (nearPlayer(onRay) || DryVolumes::contains(onRay, 1.8f, 1.2f, 0.4f)) break;   // diver or hab hull is in the way
            if (dist > 1e-3f && std::fabs(scene - dist) < 0.6f) {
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
                      "away, normal z %.2f..%.2f; beings now %.1f..%.1f m below the surface; seabed ~%.1f m",
                      pl.n, pl.shallow, pl.deep, pl.camShallow, pl.camDeep, pl.closest, pl.farthest, pl.steepest, pl.flattest,
                      g_beings.empty() ? 0.0f : lo, g_beings.empty() ? 0.0f : hi, Benthos::floorDepth());
    } else {
        std::snprintf(out, size, "[seabed] no colonies placed; beings now %.1f..%.1f m below the surface; seabed ~%.1f m",
                      g_beings.empty() ? 0.0f : lo, g_beings.empty() ? 0.0f : hi, Benthos::floorDepth());
    }
    g_placed = Placements{};
}

void Benthos::kindCounts(int out[kKinds])
{
    for (int k = 0; k < kKinds; ++k) out[k] = 0;
    for (const Being& b : g_beings) {
        if (b.sp.kind >= 0 && b.sp.kind < kKinds) ++out[b.sp.kind];
    }
}

void Benthos::setPlayer(const float pos[3], bool known)
{
    for (int c = 0; c < 3; ++c) g_player[c] = pos[c];
    g_playerKnown = known;
}

float Benthos::floorDepth()
{
    const ULONGLONG now = GetTickCount64();
    float depths[32];
    int n = 0;
    for (const FloorHit& h : g_floor) {
        if (h.at && now - h.at < 8000) depths[n++] = h.depth;
    }
    if (n < 3) return -1.0f;
    std::nth_element(depths, depths + n / 2, depths + n);
    return depths[n / 2];
}

void Benthos::readSamples(const float* results4, int count, const float camAt[3], float surfaceZ)
{
    // every seabed hit within 40 m tells how deep the seabed is around the diver
    for (int k = 0; k < count; ++k) {
        const float* r = results4 + 4 * k;
        if (!(r[3] >= 0.0f) || !std::isfinite(r[0] + r[1] + r[2])) continue;
        const float z = camAt[2] + r[2];
        const float hit[3] = { camAt[0] + r[0], camAt[1] + r[1], z };
        if (nearPlayer(hit) || DryVolumes::contains(hit, 1.8f, 1.2f, 0.4f)) continue;
        if (z > surfaceZ - 0.35f || (surfaceZ - z < 3.0f && z > camAt[2] - 0.15f) || Life::len3(r) > 40.0f) continue;
        g_floor[g_floorNext++ % 32] = { surfaceZ - z, GetTickCount64() };
    }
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
        if (nearPlayer(at)) continue;            // the diver's own body
        // Generous hull margin keeps benthics off sloped/flared exterior hab walls (truncated pyramids) and roofs.
        if (DryVolumes::contains(at, 2.0f, 1.5f, 0.5f)) continue;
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
        spawnColony(at, n, cd, surfaceZ - at[2]);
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
