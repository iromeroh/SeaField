#include "fauna.h"
#include "life_common.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include <windows.h>

namespace
{
Fauna::Config g_cfg;

constexpr float kPi = 3.14159265f;

using Life::Rng;
using Life::hsv;
Rng g_rng;
float g_spawnDistance = 26.0f;   // spawn_distance, closer in murky water (setVisibility)
std::uint32_t g_world = 0xFFFFFFFFu;   // planet the shoals were made for

struct Species
{
    int plan = Fauna::kTeleost;
    float length = 0.2f;   // m
    float height = 0.3f;   // body height / length
    float width = 0.5f;    // body width / height
    float tail = 0.25f;    // tail size / length
    float stripes = 0.0f;
    float shimmer = 0.7f;
    float cruise = 0.8f;   // m/s
    float back[3]{};
    float belly[3]{};
    float most = 20.0f;    // largest shoal this species forms
};

struct Fish
{
    float p[3]{};
    float v[3]{};
    float dir[3]{ 1, 0, 0 };
    float phase = 0.0f;
    float lenScale = 1.0f;
    float seed = 0.0f;      // 0..1: individual wobble and speed
    int group = 0;          // which half of a splitting shoal it follows
};

// What a shoal is doing (picked at random from time to time; fleeing or avoiding land forces Cruise):
//   Cruise  meandering travel on smooth curves, speed and depth swelling slowly, now and then a sudden dart
//   Mill    circling a slowly drifting centre (a ring, clockwise or not)
//   Ball    a tight rotating ball around a tilted axis (big shoals)
//   Split   two halves drift apart side by side and merge again
//   Hover   nearly still, loosely spaced, each fish facing its own way a little
enum class Mode { Cruise, Mill, Ball, Split, Hover };

struct Shoal
{
    Species sp;
    int species = 0;        // index in the planet's fish catalogue
    float anchor[3]{};
    float heading = 0.0f;   // radians, world xy
    float panic = 0.0f;     // seconds left
    float seed = 0.0f;
    std::uint32_t serial = 0;   // changes on every respawn (stale probe results are ignored)
    float avoid = 0.0f;         // seconds left on a heading chosen to avoid land
    float blocked = 0.0f;       // seconds the centre has been inside land
    bool respawn = false;
    Mode mode = Mode::Cruise;
    float modeTime = 0.0f;      // seconds left in this mode
    float modeLength = 1.0f;
    float clock = 0.0f;         // seconds since spawn (drives the smooth meander)
    float phase[4]{};           // random phases of the meander, speed and depth swells
    float turnRate[2]{};        // meander frequencies (rad/s)
    float spin = 1.0f;          // mill / ball direction
    float axis[3]{ 0, 0, 1 };   // ball rotation axis
    float burst = 0.0f;         // seconds left in a dart
    std::vector<Fish> fish;
};

struct ProbeFrame
{
    std::uint32_t tag = 0;
    int shoals = 0;
    std::uint32_t serial[16]{};
    float heading[16]{};
    ULONGLONG time = 0;
};
ProbeFrame g_probeFrames[16];
std::uint32_t g_serial = 0;

std::vector<Shoal> g_shoals;
ULONGLONG g_lastTick = 0;
float g_camera[3]{};   // camera position of the latest update (probes are camera-relative)

// Species `index` of the planet's fish: always the same animal (life_common.h "endemic species").
// Each living planet also rolls an evolutionary biosphere bias from its worldSeed so different oceans feel distinct
// (modern reef-rich, Devonian/Mesozoic armored seas, Burgess Shale Cambrian seas, or a rich mix).
Species makeSpecies(int index)
{
    Rng pr = Life::speciesRng(Life::kFishGroup, -2);
    const float era = pr.next();
    // clade weights: { Teleost, Placoderm, Anomalocaris, Pikaia, Marella }
    static const float kEraWeights[4][Fauna::kPlans] = {
        { 42, 22, 12, 12, 12 },   // balanced exo-ocean mix
        { 24, 46, 10, 10, 10 },   // Devonian / Mesozoic armored seas
        { 18, 17, 25, 20, 20 },   // Burgess Shale Cambrian explosion seas
        { 62, 16,  7,  8,  7 },   // modern reef-rich seas
    };
    const int eraIdx = era < 0.35f ? 0 : era < 0.60f ? 1 : era < 0.85f ? 2 : 3;
    const float* wts = kEraWeights[eraIdx];

    Rng r = Life::speciesRng(Life::kFishGroup, index);
    Species s;
    float pick = r.next() * 100.0f;
    s.plan = Fauna::kPlans - 1;
    for (int i = 0; i < Fauna::kPlans; ++i) {
        pick -= wts[i];
        if (pick <= 0.0f) {
            s.plan = i;
            break;
        }
    }

    switch (s.plan) {
    case Fauna::kPlacoderm: {
        // Armored "plaque" fish: broad flat head shield, bone/bronze/slate/olive plates, heavier cruisers in small groups
        s.length = r.logRange(0.24f, 0.78f) * g_cfg.size;
        s.height = r.range(0.18f, 0.27f);
        s.width = r.range(0.60f, 0.85f);
        s.tail = r.range(0.26f, 0.38f);
        s.stripes = r.range(6.0f, 11.0f);   // armor plate scale in PS
        s.shimmer = r.range(0.25f, 0.60f);
        static const float kHues[] = { 0.08f, 0.12f, 0.22f, 0.56f, 0.04f };   // ochre, bronze, olive, slate-blue, iron-rust
        const float hue = kHues[static_cast<int>(r.next() * 5.0f) % 5] + r.range(-0.03f, 0.03f);
        hsv(hue, r.range(0.22f, 0.52f), r.range(0.28f, 0.52f), s.back);
        hsv(hue + r.range(-0.04f, 0.04f), r.range(0.12f, 0.32f), r.range(0.55f, 0.78f), s.belly);
        s.most = r.range(2.0f, 8.0f);
        s.cruise = (0.30f + 1.35f * s.length) * g_cfg.speed;
        break;
    }
    case Fauna::kAnomalocaris: {
        // Burgess Shale radiodont: segmented oval trunk + metachronal lateral flaps + grasping arms; solitary/small groups
        s.length = r.logRange(0.26f, 0.72f) * g_cfg.size;
        s.height = r.range(0.10f, 0.15f);
        s.width = r.range(1.6f, 2.3f);      // flattened wide body
        s.tail = r.range(0.20f, 0.30f);
        s.stripes = r.range(8.0f, 13.0f);   // trunk segments
        s.shimmer = r.range(0.30f, 0.75f);
        static const float kHues[] = { 0.03f, 0.08f, 0.96f, 0.50f, 0.78f };   // terracotta, amber, crimson, bronze-teal, plum
        const float hue = kHues[static_cast<int>(r.next() * 5.0f) % 5] + r.range(-0.03f, 0.03f);
        hsv(hue, r.range(0.45f, 0.78f), r.range(0.32f, 0.58f), s.back);
        hsv(hue + 0.04f, r.range(0.30f, 0.58f), r.range(0.62f, 0.86f), s.belly);
        s.most = r.range(1.0f, 5.0f);
        s.cruise = (0.32f + 1.50f * s.length) * g_cfg.speed;
        break;
    }
    case Fauna::kPikaia: {
        // Burgess Shale ribbon-fin swimmer: slender undulating blade, translucent fin-fold, myomere chevrons, antennae
        s.length = r.logRange(0.14f, 0.48f) * g_cfg.size;
        s.height = r.range(0.11f, 0.18f);
        s.width = r.range(0.28f, 0.48f);
        s.tail = r.range(0.16f, 0.28f);
        s.stripes = r.range(10.0f, 16.0f);  // chevron myomere density
        s.shimmer = r.range(0.55f, 1.0f);
        static const float kHues[] = { 0.47f, 0.54f, 0.92f, 0.11f, 0.72f };   // jade, icy-cyan, rosy-pearl, amber, lavender
        const float hue = kHues[static_cast<int>(r.next() * 5.0f) % 5] + r.range(-0.04f, 0.04f);
        hsv(hue, r.range(0.30f, 0.62f), r.range(0.42f, 0.72f), s.back);
        hsv(hue + r.range(-0.05f, 0.05f), r.range(0.18f, 0.42f), r.range(0.75f, 0.96f), s.belly);
        s.most = r.range(4.0f, 28.0f);
        s.cruise = (0.35f + 1.85f * s.length) * g_cfg.speed;
        break;
    }
    case Fauna::kMarella: {
        // Burgess Shale spined arthropod: arched metallic-chitin carapace + dramatic swept spines + split telson
        s.length = r.logRange(0.10f, 0.36f) * g_cfg.size;
        s.height = r.range(0.12f, 0.18f);
        s.width = r.range(1.25f, 1.85f);
        s.tail = r.range(0.20f, 0.30f);
        s.stripes = r.range(8.0f, 14.0f);   // chitin segments
        s.shimmer = r.range(0.65f, 1.0f);
        static const float kHues[] = { 0.58f, 0.50f, 0.76f, 0.07f, 0.95f };   // cobalt, gunmetal-teal, bronze-violet, copper, ruby
        const float hue = kHues[static_cast<int>(r.next() * 5.0f) % 5] + r.range(-0.03f, 0.03f);
        hsv(hue, r.range(0.40f, 0.78f), r.range(0.28f, 0.55f), s.back);
        hsv(hue + 0.06f, r.range(0.28f, 0.55f), r.range(0.58f, 0.85f), s.belly);
        s.most = r.range(4.0f, 22.0f);
        s.cruise = (0.40f + 2.0f * s.length) * g_cfg.speed;
        break;
    }
    default: {   // kTeleost: refined familiar schooling fish with coherent natural reef/pelagic palettes
        s.length = r.logRange(0.07f, 0.44f) * g_cfg.size;
        s.height = r.next() < 0.18f ? r.range(0.48f, 0.68f) : r.range(0.17f, 0.40f);   // some deep-bodied reef discs
        s.width = r.range(0.30f, 0.60f);
        s.tail = r.range(0.16f, 0.36f);
        s.stripes = r.next() < 0.35f ? 0.0f : std::floor(r.range(3.0f, 8.99f));
        s.shimmer = r.range(0.45f, 1.0f);
        struct ReefPal { float bh, bs, bv, lh, ls, lv; };
        static const ReefPal kReef[] = {
            { 0.57f, 0.62f, 0.40f, 0.55f, 0.16f, 0.90f },   // mackerel silver-blue
            { 0.11f, 0.85f, 0.72f, 0.14f, 0.35f, 0.95f },   // butterflyfish gold
            { 0.03f, 0.82f, 0.62f, 0.08f, 0.28f, 0.92f },   // anthias coral-orange
            { 0.48f, 0.72f, 0.48f, 0.52f, 0.20f, 0.88f },   // chromis turquoise
            { 0.74f, 0.68f, 0.48f, 0.13f, 0.55f, 0.92f },   // royal gramma violet/gold
            { 0.34f, 0.52f, 0.36f, 0.36f, 0.18f, 0.84f },   // kelp sea-green
        };
        const ReefPal& p = kReef[static_cast<int>(r.next() * 6.0f) % 6];
        hsv(p.bh + r.range(-0.04f, 0.04f), std::clamp(p.bs + r.range(-0.12f, 0.12f), 0.15f, 0.95f),
            std::clamp(p.bv + r.range(-0.10f, 0.12f), 0.18f, 0.82f), s.back);
        hsv(p.lh + r.range(-0.04f, 0.04f), std::clamp(p.ls + r.range(-0.08f, 0.10f), 0.08f, 0.65f),
            std::clamp(p.lv + r.range(-0.08f, 0.05f), 0.65f, 0.96f), s.belly);
        const float base = s.length / (std::max)(0.05f, g_cfg.size);
        const float t = std::clamp((base - 0.07f) / 0.38f, 0.0f, 1.0f);
        s.most = std::exp(std::log(static_cast<float>(Fauna::kMaxShoal)) * (1.0f - t) + std::log(6.0f) * t);
        s.cruise = (0.35f + 2.2f * s.length) * g_cfg.speed;
        break;
    }
    }
    return s;
}

int totalFish()
{
    int n = 0;
    for (const Shoal& s : g_shoals) n += static_cast<int>(s.fish.size());
    return n;
}

// hidden: appear behind the camera at the spawn distance; otherwise anywhere between 6 m and the spawn distance.
void spawn(Shoal& shoal, const float cam[3], float surfaceZ, const float fwd[3], bool hidden)
{
    Rng& r = g_rng;
    shoal.species = Life::pickSpecies(r, Life::catalogueSize(Life::kFishGroup, 4, 10));
    shoal.sp = makeSpecies(shoal.species);
    const float shoalSize = std::floor(std::exp(r.next() * std::log(shoal.sp.most + 1.0f))) * g_cfg.density;
    const int wanted = std::clamp(static_cast<int>(shoalSize + 0.5f), 1, Fauna::kMaxShoal);
    shoal.seed = r.next();
    shoal.panic = 0.0f;
    shoal.avoid = 0.0f;
    shoal.blocked = 0.0f;
    shoal.respawn = false;
    shoal.serial = ++g_serial;
    shoal.mode = Mode::Cruise;
    shoal.modeTime = r.range(4.0f, 10.0f);
    shoal.modeLength = shoal.modeTime;
    shoal.clock = 0.0f;
    for (float& ph : shoal.phase) ph = r.range(0.0f, 2.0f * kPi);
    shoal.turnRate[0] = r.range(0.25f, 0.55f);
    shoal.turnRate[1] = r.range(0.8f, 1.4f);
    shoal.burst = 0.0f;
    float az = r.range(0.0f, 2.0f * kPi);
    if (hidden) {
        const float fl = std::sqrt(fwd[0] * fwd[0] + fwd[1] * fwd[1]);
        for (int tries = 0; tries < 8 && fl > 1e-3f; ++tries) {
            if ((std::cos(az) * fwd[0] + std::sin(az) * fwd[1]) / fl < -0.1f) break;
            az = r.range(0.0f, 2.0f * kPi);
        }
    }
    const float dist = hidden ? g_spawnDistance * r.range(0.9f, 1.1f) : r.range(6.0f, g_spawnDistance);
    const float top = surfaceZ - 1.0f - shoal.sp.length;
    shoal.anchor[0] = cam[0] + std::cos(az) * dist;
    shoal.anchor[1] = cam[1] + std::sin(az) * dist;
    shoal.anchor[2] = (std::min)(top, cam[2] + r.range(-4.0f, 3.0f));
    shoal.heading = r.range(0.0f, 2.0f * kPi);

    const int room = Fauna::kMaxFish - (totalFish() - static_cast<int>(shoal.fish.size()));
    const int count = (std::max)(0, (std::min)(wanted, room));
    shoal.fish.assign(count, Fish{});
    const float radius = 1.2f * shoal.sp.length * std::cbrt(static_cast<float>(count));
    for (Fish& f : shoal.fish) {
        for (int c = 0; c < 3; ++c) f.p[c] = shoal.anchor[c] + r.range(-radius, radius) * (c == 2 ? 0.5f : 1.0f);
        f.dir[0] = std::cos(shoal.heading);
        f.dir[1] = std::sin(shoal.heading);
        f.dir[2] = 0.0f;
        for (int c = 0; c < 3; ++c) f.v[c] = f.dir[c] * shoal.sp.cruise;
        f.phase = r.range(0.0f, 2.0f * kPi);
        f.lenScale = r.range(0.88f, 1.12f);
        f.seed = r.next();
        f.group = r.next() < 0.5f ? 0 : 1;
    }
}

void pickMode(Shoal& shoal)
{
    Rng& r = g_rng;
    const size_t n = shoal.fish.size();
    // weights: cruise 45, hover 20, mill 15, split 10 (8+ fish), ball 10 (12+ fish); loners cruise or hover
    float w[5] = { 45.0f, n >= 5 ? 15.0f : 0.0f, n >= 12 ? 10.0f : 0.0f, n >= 8 ? 10.0f : 0.0f, 20.0f };
    if (shoal.mode != Mode::Cruise) w[static_cast<int>(shoal.mode)] = 0.0f;   // no mode twice in a row, but cruise
    float total = 0.0f;
    for (float x : w) total += x;
    float pick = r.next() * total;
    int m = 0;
    while (m < 4 && pick >= w[m]) pick -= w[m++];
    shoal.mode = static_cast<Mode>(m);
    static const float lo[5] = { 6.0f, 6.0f, 5.0f, 5.0f, 3.0f };
    static const float hi[5] = { 14.0f, 12.0f, 10.0f, 9.0f, 7.0f };
    shoal.modeTime = r.range(lo[m], hi[m]);
    shoal.modeLength = shoal.modeTime;
    shoal.spin = r.next() < 0.5f ? -1.0f : 1.0f;
    const float tilt = r.range(-0.6f, 0.6f), yaw = r.range(0.0f, 2.0f * kPi);
    shoal.axis[0] = std::sin(tilt) * std::cos(yaw);
    shoal.axis[1] = std::sin(tilt) * std::sin(yaw);
    shoal.axis[2] = std::cos(tilt);
}

void step(Shoal& shoal, const float cam[3], float surfaceZ, const float fwd[3], float dt)
{
    const Species& sp = shoal.sp;
    float toCam[3] = { shoal.anchor[0] - cam[0], shoal.anchor[1] - cam[1], shoal.anchor[2] - cam[2] };
    const float dist = std::sqrt(toCam[0] * toCam[0] + toCam[1] * toCam[1] + toCam[2] * toCam[2]);
    if (dist > g_spawnDistance * 2.0f || shoal.respawn) {
        spawn(shoal, cam, surfaceZ, fwd, true);
        return;
    }
    const size_t n = shoal.fish.size();
    const float L = sp.length;
    const float spread = 1.2f * L * std::cbrt(static_cast<float>(n > 0 ? n : 1));
    shoal.clock += dt;
    const float t = shoal.clock;

    // the whole shoal turns away when the diver comes neighbours (a ball or ring bursts into flight)
    if (dist < g_cfg.fleeDistance * 1.5f + spread) {
        const float away = std::atan2(toCam[1], toCam[0]);
        if (shoal.avoid > 0.0f) {
            // keep the land-avoiding heading; flee at panic speed
        } else if (shoal.panic <= 0.0f) {
            shoal.heading = away + g_rng.range(-0.4f, 0.4f);   // a sudden turn as the panic starts
        } else {
            const float d = std::remainder(away - shoal.heading, 2.0f * kPi);
            shoal.heading += std::clamp(d, -2.0f * dt, 2.0f * dt);
        }
        shoal.panic = 2.5f;
        shoal.mode = Mode::Cruise;
        shoal.modeTime = (std::max)(shoal.modeTime, 4.0f);
    } else if (shoal.panic > 0.0f) {
        shoal.panic -= dt;
    } else if (shoal.avoid > 0.0f) {
        // heading chosen by readProbes: towards open water
        shoal.mode = Mode::Cruise;
    } else {
        shoal.modeTime -= dt;
        if (shoal.modeTime <= 0.0f) pickMode(shoal);
        // smooth meander: the turning rate is a sum of two slow waves (curving paths, not a random walk)
        const float rate = 0.45f * std::sin(t * shoal.turnRate[0] + shoal.phase[0]) +
                           0.25f * std::sin(t * shoal.turnRate[1] + shoal.phase[1]);
        shoal.heading += rate * (shoal.mode == Mode::Cruise || shoal.mode == Mode::Split ? 1.0f : 0.3f) * dt;
        if (shoal.mode == Mode::Cruise && shoal.burst <= 0.0f && g_rng.next() < 0.06f * dt) {
            shoal.heading += (g_rng.next() < 0.5f ? -1.0f : 1.0f) * g_rng.range(1.2f, 2.4f);   // a sudden dart
            shoal.burst = g_rng.range(0.6f, 1.2f);
        }
        if (dist > g_spawnDistance * 1.25f) {   // drift back towards the diver's surroundings
            const float back = std::atan2(-toCam[1], -toCam[0]);
            float d = std::remainder(back - shoal.heading, 2.0f * kPi);
            shoal.heading += std::clamp(d, -0.5f * dt, 0.5f * dt);
        }
    }
    if (shoal.avoid > 0.0f) shoal.avoid -= dt;
    if (shoal.burst > 0.0f) shoal.burst -= dt;
    const bool panicking = shoal.panic > 0.0f;
    const Mode mode = shoal.mode;

    // the anchor: travelling (cruise, split) or slowly drifting (mill, ball, hover)
    float pace = 1.0f;
    if (mode == Mode::Mill || mode == Mode::Ball) pace = 0.15f;
    else if (mode == Mode::Hover) pace = 0.2f;
    else if (mode == Mode::Split) pace = 0.8f;
    pace *= 0.85f + 0.3f * std::sin(t * 0.4f + shoal.phase[2]);   // speed swells
    if (panicking) pace = 2.8f;
    else if (shoal.burst > 0.0f) pace = 2.2f;
    const float speed = sp.cruise * pace;
    const float top = surfaceZ - 1.0f - L;
    const float low = cam[2] - 6.0f;
    // inside land: rise towards the surface while turning away; otherwise a slow depth swell
    const float swell = std::sin(t * 0.25f + shoal.phase[3]) * 0.15f;
    const float wantZ = std::clamp(shoal.blocked > 0.0f ? top : shoal.anchor[2], low, top);
    const float av[3] = { std::cos(shoal.heading) * speed, std::sin(shoal.heading) * speed,
                          std::clamp((wantZ - shoal.anchor[2]) * 0.4f + swell, -0.5f, 0.5f) };
    for (int c = 0; c < 3; ++c) shoal.anchor[c] += av[c] * dt;

    // split: two side-by-side targets that part and merge again over the mode's length
    float splitOffset[3]{};
    if (mode == Mode::Split) {
        const float progress = 1.0f - shoal.modeTime / (std::max)(shoal.modeLength, 0.1f);
        const float apart = std::sin(kPi * std::clamp(progress, 0.0f, 1.0f)) * spread * 2.5f;
        splitOffset[0] = -std::sin(shoal.heading) * apart;
        splitOffset[1] = std::cos(shoal.heading) * apart;
    }
    const float ringRadius = (std::max)(spread * 1.4f, 3.0f * L);
    const float ballRadius = (std::max)(spread * 0.6f, 2.0f * L);

    const float sepRange = (mode == Mode::Ball ? 1.1f : mode == Mode::Hover ? 2.4f : 1.6f) * L;
    const float alignRange = 4.0f * L;
    const float maxSpeed = sp.cruise * (panicking ? 3.2f : shoal.burst > 0.0f ? 2.6f : 1.6f);
    const float minSpeed = sp.cruise * (mode == Mode::Hover ? 0.08f : 0.3f);
    for (size_t i = 0; i < n; ++i) {
        Fish& f = shoal.fish[i];
        float acc[3]{};
        float target[3];
        const float side = f.group ? 1.0f : -1.0f;
        for (int c = 0; c < 3; ++c) target[c] = shoal.anchor[c] + splitOffset[c] * side;
        const float r[3] = { f.p[0] - target[0], f.p[1] - target[1], f.p[2] - target[2] };

        // neighbours: separation and alignment with the local mean velocity (not with the anchor: no marching)
        float mean[3]{};
        int neighbours = 0;
        for (size_t j = 0; j < n; ++j) {
            if (j == i) continue;
            const Fish& g = shoal.fish[j];
            const float d[3] = { f.p[0] - g.p[0], f.p[1] - g.p[1], f.p[2] - g.p[2] };
            const float dd = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
            if (dd < sepRange && dd > 1e-4f) {
                const float push = (sepRange - dd) / L * 4.0f * sp.cruise / dd;
                for (int c = 0; c < 3; ++c) acc[c] += d[c] * push;
            }
            if (dd < alignRange && neighbours < 12) {
                for (int c = 0; c < 3; ++c) mean[c] += g.v[c];
                ++neighbours;
            }
        }
        if (mode == Mode::Mill || mode == Mode::Ball) {
            float vDes[3];
            if (mode == Mode::Mill) {   // a ring in the horizontal plane, a little depth spread
                const float rh = (std::max)(std::sqrt(r[0] * r[0] + r[1] * r[1]), 1e-3f);
                const float tan[2] = { -r[1] / rh * shoal.spin, r[0] / rh * shoal.spin };
                const float pull = (ringRadius - rh) * 1.0f;
                vDes[0] = tan[0] * sp.cruise * 1.1f + r[0] / rh * pull;
                vDes[1] = tan[1] * sp.cruise * 1.1f + r[1] / rh * pull;
                vDes[2] = -r[2] * 0.8f + std::sin(t * 0.7f + f.seed * 6.28f) * 0.1f * sp.cruise;
            } else {                    // a ball spinning around a tilted axis
                const float rl = (std::max)(std::sqrt(r[0] * r[0] + r[1] * r[1] + r[2] * r[2]), 1e-3f);
                const float* a = shoal.axis;
                float tan[3] = { a[1] * r[2] - a[2] * r[1], a[2] * r[0] - a[0] * r[2], a[0] * r[1] - a[1] * r[0] };
                const float tl = (std::max)(std::sqrt(tan[0] * tan[0] + tan[1] * tan[1] + tan[2] * tan[2]), 1e-3f);
                const float pull = (ballRadius - rl) * 1.5f;
                for (int c = 0; c < 3; ++c) vDes[c] = tan[c] / tl * shoal.spin * sp.cruise * 0.9f + r[c] / rl * pull;
            }
            for (int c = 0; c < 3; ++c) acc[c] += (vDes[c] + av[c] - f.v[c]) * 2.5f;
        } else {
            const float cohesion = mode == Mode::Hover ? 0.5f : 1.2f;
            for (int c = 0; c < 3; ++c) acc[c] += -r[c] * cohesion + (av[c] - f.v[c]) * 0.4f;
            if (neighbours > 0) {
                for (int c = 0; c < 3; ++c) acc[c] += (mean[c] / neighbours - f.v[c]) * 1.2f;
            }
        }
        // individual wobble, so no two fish swim the same line
        const float w = t * (0.9f + f.seed) + f.seed * 40.0f;
        const float wobble = (mode == Mode::Hover ? 0.35f : 0.6f) * sp.cruise;
        acc[0] += std::sin(w * 1.3f) * wobble;
        acc[1] += std::cos(w * 1.1f + 1.7f) * wobble;
        acc[2] += std::sin(w * 0.7f + 3.1f) * wobble * 0.3f;

        const float dc[3] = { f.p[0] - cam[0], f.p[1] - cam[1], f.p[2] - cam[2] };
        const float dcl = std::sqrt(dc[0] * dc[0] + dc[1] * dc[1] + dc[2] * dc[2]);
        if (dcl < g_cfg.fleeDistance && dcl > 1e-3f) {
            const float push = (g_cfg.fleeDistance - dcl) / g_cfg.fleeDistance * 12.0f * sp.cruise / dcl;
            for (int c = 0; c < 3; ++c) acc[c] += dc[c] * push;
        }
        if (f.p[2] > surfaceZ - 0.4f - sp.height * L) acc[2] -= 4.0f;
        for (int c = 0; c < 3; ++c) f.v[c] += acc[c] * dt;
        float s = std::sqrt(f.v[0] * f.v[0] + f.v[1] * f.v[1] + f.v[2] * f.v[2]);
        const float own = 0.9f + 0.2f * f.seed;   // each fish a little faster or slower
        const float clamped = std::clamp(s, minSpeed * own, maxSpeed * own);
        if (s > 1e-5f) {
            for (int c = 0; c < 3; ++c) f.v[c] *= clamped / s;
        } else {
            for (int c = 0; c < 3; ++c) f.v[c] = f.dir[c] * clamped;
        }
        s = clamped;
        for (int c = 0; c < 3; ++c) f.p[c] += f.v[c] * dt;
        const float k = (std::min)(1.0f, 6.0f * dt);
        float nd[3];
        for (int c = 0; c < 3; ++c) nd[c] = f.dir[c] + (f.v[c] / s - f.dir[c]) * k;
        nd[2] = std::clamp(nd[2], -0.6f, 0.6f);   // fish rarely swim straight up or down
        const float nl = std::sqrt(nd[0] * nd[0] + nd[1] * nd[1] + nd[2] * nd[2]);
        if (nl > 1e-4f) {
            for (int c = 0; c < 3; ++c) f.dir[c] = nd[c] / nl;
        }
        const float beat = std::clamp(s / (0.7f * L * f.lenScale), 1.5f, 9.0f);   // tail beats per second
        f.phase = std::fmod(f.phase + 2.0f * kPi * beat * dt, 2.0f * kPi * 64.0f);
    }
}
}

void Fauna::configure(const Config& config)
{
    g_cfg = config;
    g_cfg.shoals = std::clamp(g_cfg.shoals, 0, 16);
    g_cfg.fleeDistance = (std::max)(0.5f, g_cfg.fleeDistance);
    g_cfg.spawnDistance = (std::max)(8.0f, g_cfg.spawnDistance);
    g_spawnDistance = g_cfg.spawnDistance;
    g_rng.s ^= static_cast<std::uint32_t>(GetTickCount64() * 2654435761u) | 1u;
}

void Fauna::setVisibility(float hideDistance)
{
    g_spawnDistance = std::clamp(0.55f * hideDistance, (std::min)(10.0f, g_cfg.spawnDistance), g_cfg.spawnDistance);
}

const Fauna::Config& Fauna::config()
{
    return g_cfg;
}

int Fauna::update(const float camPos[3], float surfaceZ, const float forward[3], float dt, float life, Instance* out,
                  int max)
{
    int target = g_cfg.shoals;
    if (g_cfg.livingPlanetsOnly) {
        if (life >= 0.0f) {
            target = static_cast<int>(std::ceil(g_cfg.shoals * life - 0.01f));   // primordial: at least one shoal
        } else if (!g_cfg.unknownPlanets) {
            target = 0;
        }
    }
    if (!g_cfg.enabled || target <= 0) {
        g_shoals.clear();
        return 0;
    }
    const ULONGLONG now = GetTickCount64();
    const bool fresh = now - g_lastTick > 3000 || g_shoals.size() != static_cast<size_t>(target) ||
                       g_world != Life::worldSeed();
    g_lastTick = now;
    g_world = Life::worldSeed();
    if (fresh) {   // a new dive (or a load, or another planet): shoals around the diver, some already in view
        g_shoals.assign(target, Shoal{});
        for (Shoal& s : g_shoals) spawn(s, camPos, surfaceZ, forward, false);
        dt = 0.0f;
    }
    dt = std::clamp(dt, 0.0f, 0.1f);
    for (int c = 0; c < 3; ++c) g_camera[c] = camPos[c];
    int count = 0;
    for (Shoal& shoal : g_shoals) {
        if (dt > 0.0f) step(shoal, camPos, surfaceZ, forward, dt);
        for (const Fish& f : shoal.fish) {
            if (count >= max) return count;
            Instance& o = out[count++];
            const Species& sp = shoal.sp;
            for (int c = 0; c < 3; ++c) {
                o.pos[c] = f.p[c] - camPos[c];
                o.dir[c] = f.dir[c];
                o.colBack[c] = sp.back[c];
                o.colBelly[c] = sp.belly[c];
            }
            o.pos[3] = sp.length * f.lenScale;
            o.dir[3] = f.phase;
            o.colBack[3] = sp.shimmer;
            o.colBelly[3] = static_cast<float>(sp.plan) + shoal.seed * 0.99f;   // floor = plan 0..4, frac = seed
            o.shape[0] = sp.height;
            o.shape[1] = sp.width;
            o.shape[2] = sp.tail;
            o.shape[3] = sp.stripes;
        }
    }
    return count;
}

int Fauna::buildProbes(float* out4, int max, std::uint32_t tag)
{
    ProbeFrame& pf = g_probeFrames[tag % 16];
    pf = ProbeFrame{};
    pf.tag = tag;
    pf.time = GetTickCount64();
    int n = 0;
    for (const Shoal& shoal : g_shoals) {
        if (pf.shoals >= 16 || n + kProbesPerShoal > max) break;
        const int i = pf.shoals++;
        pf.serial[i] = shoal.serial;
        pf.heading[i] = shoal.heading;
        const float spread = 1.2f * shoal.sp.length * std::cbrt(static_cast<float>(shoal.fish.size()));
        const float reach = spread + (std::max)(1.5f, shoal.sp.cruise * 1.5f);
        for (int k = 0; k < kProbesPerShoal; ++k) {
            float* o = out4 + 4 * n++;
            const float a = shoal.heading + (k - 1) * (kPi / 4.0f);   // k 1 = ahead, then every 45 degrees
            const float r = k == 0 ? 0.0f : reach;
            o[0] = shoal.anchor[0] + std::cos(a) * r - g_camera[0];
            o[1] = shoal.anchor[1] + std::sin(a) * r - g_camera[1];
            o[2] = shoal.anchor[2] - g_camera[2];
            o[3] = 0.0f;
        }
    }
    return n;
}

void Fauna::readProbes(const float* results4, int count, std::uint32_t tag)
{
    const ProbeFrame& pf = g_probeFrames[tag % 16];
    if (pf.tag != tag) return;
    const float age = static_cast<float>(GetTickCount64() - pf.time) / 1000.0f;
    for (int i = 0; i < pf.shoals && (i + 1) * kProbesPerShoal <= count; ++i) {
        Shoal* shoal = nullptr;
        for (Shoal& s : g_shoals) {
            if (s.serial == pf.serial[i]) shoal = &s;
        }
        if (!shoal) continue;
        const float* r = results4 + 4 * (i * kProbesPerShoal);
        bool valid = true;
        for (int k = 0; k < kProbesPerShoal; ++k) {
            const float* p = r + 4 * k;
            if (!(p[0] >= 0.0f && p[0] <= 2.0f) || static_cast<std::uint32_t>(p[3]) != (tag & 0xFFFFFF)) valid = false;
        }
        if (!valid) continue;
        const bool centreBlocked = r[0] == 2.0f;
        // probes 1 (ahead), 2 (ahead-left), 8 (ahead-right)
        const bool aheadBlocked = r[4 * 1] == 2.0f || r[4 * 2] == 2.0f || r[4 * 8] == 2.0f;
        shoal->blocked = centreBlocked ? shoal->blocked + (std::max)(age, 0.016f) : 0.0f;
        if (shoal->blocked > 2.0f) {
            shoal->respawn = true;   // stuck in land: replace it out of sight
            continue;
        }
        if (!centreBlocked && !aheadBlocked) continue;
        // turn towards the most open water: clear probes with the most room in front of them, neighbours the heading
        int best = -1;
        float bestScore = -1e9f;
        for (int k = 1; k < kProbesPerShoal; ++k) {
            const float* p = r + 4 * k;
            const int step = k - 1 > 4 ? 9 - k : k - 1;   // 0..4 steps of 45 degrees from the heading
            float score;
            if (p[0] == 1.0f) score = 10.0f + (std::min)(p[1] - p[2], 30.0f) - static_cast<float>(step);   // open
            else if (p[0] == 0.0f) score = -static_cast<float>(step);                                    // unknown
            else continue;                                                                               // land
            if (score > bestScore) {
                bestScore = score;
                best = k;
            }
        }
        shoal->heading = best > 0 ? pf.heading[i] + (best - 1) * (kPi / 4.0f) : pf.heading[i] + kPi;
        shoal->avoid = 1.5f;
    }
}
