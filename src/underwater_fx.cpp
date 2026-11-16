#include "underwater_fx.h"

#include "render_fx.h"

#include "RE/P/PlayerCharacter.h"
#include "RE/S/Sky.h"
#include "RE/T/TESForm.h"
#include "RE/T/TESObjectREFR.h"
#include "RE/T/TESWaterForm.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

#include <windows.h>

namespace
{
// ImageSpaceModifierInstanceForm (1.16.244, research/FINDINGS.md "Image space modifiers"):
//   Trigger = Address Library ID 62480 (RVA 0xADE0C0), what Papyrus ImageSpaceModifier.Apply calls.
//   Each call allocates a NEW instance and adds it to the active list, so trigger once and then edit it.
constexpr std::size_t kInstRefCount = 0x08;   // int32, intrusive
constexpr std::size_t kInstStrength = 0x10;   // float
constexpr std::size_t kInstFlags = 0x30;      // uint32 (Papyrus Apply ORs 0x200)

// TESImageSpaceModifier reflection schema: Settings +0x230, Cinematic +0x1B0, Tint +0x24 / Fade +0x3C,
// ColorValue.Value +0x04  ->  tint rgba at +0x408, fade rgba at +0x420. Confirmed at runtime by the sentinels
// tools/build_plugin.py writes into PD_UnderwaterImod.
constexpr std::size_t kSchemaTint = 0x408;
constexpr std::size_t kSchemaFade = 0x420;
constexpr float kTintSentinel[3] = { 0.1234567f, 0.2345678f, 0.3456789f };
constexpr float kFadeSentinel[3] = { 0.4567891f, 0.5678912f, 0.6789123f };
constexpr std::size_t kScanBytes = 0x800;
constexpr float kFogSentinel = 0.7654321f;    // Fog.FogScaleValue (tools/build_plugin.py FOG_SENTINEL)
constexpr float kRaysSentinel = 0.8765432f;   // VolumetricLighting.VolumetricLightingDirectionalLightScale

using Trigger = void* (*)(void* imad, float strength, void* target, void* unk, const void* point, float a6,
                          std::uint32_t a7);

using UnderwaterFx::WaterProfile;

// Kd (1/m) R ~600 nm, G ~530 nm, B ~470 nm. Oceans: Jerlov types; lakes/algae/silt/mud: turbid coastal and inland
// values (phytoplankton absorbs blue and red, dissolved organics and sediment absorb blue most). Alien liquids:
// liquid nitrogen is nearly transparent; liquid methane absorbs red/near-IR. Haze colour = scattered light colour.
const WaterProfile kBuiltIn[] = {
    { 0x00000018, { 0.32f, 0.055f, 0.020f }, 0.04f, { 0.03f, 0.22f, 0.45f } },   // WaterClear (Jerlov IA)
    { 0x00062BE5, { 0.31f, 0.050f, 0.018f }, 0.02f, { 0.03f, 0.20f, 0.50f } },   // WaterClearSterile (Jerlov I)
    { 0x000560CF, { 0.33f, 0.060f, 0.022f }, 0.05f, { 0.03f, 0.22f, 0.45f } },   // WaterOceanClear (Jerlov I)
    { 0x000560D0, { 0.40f, 0.120f, 0.110f }, 0.15f, { 0.02f, 0.10f, 0.18f } },   // WaterOceanDark (Jerlov III)
    { 0x0001C0CC, { 0.42f, 0.130f, 0.170f }, 0.12f, { 0.04f, 0.20f, 0.20f } },   // WaterClearLake (coastal 1)
    { 0x000560D1, { 0.55f, 0.280f, 0.550f }, 0.30f, { 0.07f, 0.24f, 0.11f } },   // WaterOceanAlgae (coastal 5)
    { 0x00104792, { 0.70f, 0.400f, 0.900f }, 0.45f, { 0.09f, 0.28f, 0.07f } },   // WaterAlgae (bloom)
    { 0x00064B08, { 0.50f, 0.300f, 0.500f }, 0.30f, { 0.12f, 0.18f, 0.12f } },   // WaterClearPuddle
    { 0x00190D1F, { 1.10f, 1.000f, 1.300f }, 0.65f, { 0.34f, 0.29f, 0.20f } },   // WaterSilt (sediment)
    { 0x001806D3, { 1.40f, 1.700f, 2.600f }, 0.80f, { 0.30f, 0.19f, 0.09f } },   // WaterMudBrown (sediment + CDOM)
    { 0x000017E9, { 0.60f, 0.550f, 1.600f }, 0.40f, { 0.40f, 0.35f, 0.05f } },   // WaterSulfuric (dissolved S/Fe)
    { 0x000FE097, { 0.80f, 0.500f, 1.200f }, 0.50f, { 0.24f, 0.30f, 0.05f } },   // Masada III corrosive
    { 0x00396C63, { 0.05f, 0.040f, 0.040f }, 0.02f, { 0.20f, 0.25f, 0.30f } },   // WaterClearNitrogen (liquid N2)
    { 0x00396C64, { 0.25f, 0.080f, 0.050f }, 0.05f, { 0.10f, 0.20f, 0.30f } },   // WaterClearMethane (liquid CH4)
};

Logger* g_logger = nullptr;
UnderwaterFx::Config g_config;

std::atomic<float> g_cameraDepth{ -1.0f };
std::atomic<ULONGLONG> g_cameraDepthTick{ 0 };

struct FxState
{
    void* imad{ nullptr };
    bool optics{ false };          // our IMAD (colour model) vs. the darkness fallback
    std::size_t tintOffset{ kSchemaTint };
    std::size_t fadeOffset{ kSchemaFade };
    std::size_t fogOffset{ 0 };    // FloatValue.Value, found by sentinel
    std::size_t raysOffset{ 0 };
    float surfaceGain{ 1.0f };     // Numpad / and *: surface (sky window) brightness, live
    float inscatterGain{ 1.0f };   // Numpad - / +: water colour brightness of the shader, live
    bool resolved{ false };
    void* instance{ nullptr };     // we hold one reference
    float presence{ 0.0f };        // 0..1 fade in/out across the surface
    std::uint32_t waterId{ 0xFFFFFFFF };
    WaterProfile profile{};
    ULONGLONG lastFrame{ 0 };
    ULONGLONG lastWaterCheck{ 0 };
    ULONGLONG lastLog{ 0 };
};
FxState g_fx;

template <class T>
T& at(void* base, std::size_t offset)
{
    return *reinterpret_cast<T*>(static_cast<std::uint8_t*>(base) + offset);
}

// --- SEH-only helpers ---

std::uint32_t waterFormIdLocked()   // C++ objects (the lock guard): called only through the SEH wrapper below
{
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player) {
        return 0;
    }
    auto guard = player->loadedData.LockRead();
    const RE::LOADED_REF_DATA* data = *guard;
    return data && data->currentWaterType ? data->currentWaterType->GetFormID() : 0;
}

void* waterFormLocked()
{
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player) {
        return nullptr;
    }
    auto guard = player->loadedData.LockRead();
    const RE::LOADED_REF_DATA* data = *guard;
    return data ? data->currentWaterType : nullptr;
}

void* currentWaterForm()
{
    __try {
        return waterFormLocked();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

std::uint32_t currentWaterFormId()
{
    __try {
        return waterFormIdLocked();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

Trigger triggerFunction()
{
    static REL::Relocation<Trigger> trigger{ REL::ID(62480) };
    return trigger.get();
}

void* triggerImod(void* imad, float strength)
{
    Trigger trigger = triggerFunction();
    __try {
        void* inst = trigger(imad, strength, nullptr, nullptr, nullptr, 0.0f, 0);
        if (inst) {
            at<std::uint32_t>(inst, kInstFlags) |= 0x200;   // as Papyrus ImageSpaceModifier.Apply does
            InterlockedIncrement(reinterpret_cast<volatile LONG*>(static_cast<std::uint8_t*>(inst) + kInstRefCount));
        }
        return inst;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

bool writeFloats(void* base, std::size_t offset, const float* values, int count)
{
    __try {
        std::memcpy(static_cast<std::uint8_t*>(base) + offset, values, sizeof(float) * count);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

std::size_t findFloat(void* form, float value)
{
    __try {
        const auto* p = static_cast<const std::uint8_t*>(form);
        for (std::size_t off = 0x30; off + 4 <= kScanBytes; off += 4) {
            if (*reinterpret_cast<const float*>(p + off) == value) {
                return off;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return 0;
}

// Offset of three consecutive floats in the form, or 0 if not found.
std::size_t findFloats(void* form, const float* values)
{
    __try {
        const auto* p = static_cast<const std::uint8_t*>(form);
        for (std::size_t off = 0x30; off + 12 <= kScanBytes; off += 4) {
            const float* f = reinterpret_cast<const float*>(p + off);
            if (f[0] == values[0] && f[1] == values[1] && f[2] == values[2]) {
                return off;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return 0;
}

void* lookupEditorIdImpl(const char* editorId)
{
    return RE::TESForm::LookupByEditorID(editorId);
}

void* lookupEditorId(const char* editorId)
{
    __try {
        return lookupEditorIdImpl(editorId);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

// --- model ---

WaterProfile profileFor(std::uint32_t id)
{
    for (const auto& p : g_config.profiles) {
        if (p.waterFormId == id) return p;
    }
    for (const auto& p : kBuiltIn) {
        if (p.waterFormId == id) return p;
    }
    WaterProfile p = g_config.fallback;
    p.waterFormId = id;
    return p;
}

float luminance(const float c[3])
{
    return 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
}

struct Optics
{
    float tint[4];   // rgb + amount
    float fade[4];   // rgb + alpha
    float brightness;
};

Optics computeOptics(const WaterProfile& p, float depth)
{
    const UnderwaterFx::Config& c = g_config;
    const float d = (std::max)(0.0f, depth - c.startDepth);
    float t[3];
    for (int i = 0; i < 3; ++i) {
        t[i] = std::exp(-p.kd[i] * d);
    }
    const float lum = (std::max)(1e-6f, luminance(t));
    const float peak = (std::max)({ t[0], t[1], t[2], 1e-6f });
    const float brightness = (std::max)(c.brightnessFloor, std::pow(lum, 1.0f - c.adaptation));

    Optics o{};
    for (int i = 0; i < 3; ++i) {
        o.tint[i] = t[i] / peak * brightness;
    }
    o.tint[3] = c.tintAmount * (1.0f - lum);
    for (int i = 0; i < 3; ++i) {
        o.fade[i] = p.hazeColour[i] * (std::max)(t[i], c.brightnessFloor);
    }
    o.fade[3] = p.haze * (1.0f - std::exp(-d / 2.0f));
    o.brightness = brightness;
    return o;
}


// --- water form probe / live experiment (is the vanilla underwater volume driven by the WATR DNAM values?) ---
// Every vanilla DNAM has floats 1..3 = 0.1656, 0.09624, 0.07627: find them in the loaded form, log the block,
// and while an experiment key is toggled on, scale chosen DNAM indices in memory (restored on toggle off / leaving
// the water).
constexpr std::uint32_t kDnamMarker[3] = { 0x3E298DCE, 0x3DC518F4, 0x3D9C33F8 };
constexpr int kDnamFloats = 38;

struct WaterProbe
{
    void* form{ nullptr };
    float* block{ nullptr };
    float original[kDnamFloats]{};
    bool applied[2]{ false, false };
    bool keyWasDown[2]{ false, false };
};
WaterProbe g_probe;

float* findDnam(void* form)
{
    __try {
        auto* p = static_cast<std::uint8_t*>(form);
        for (std::size_t off = 0x30; off + 16 <= 0x600; off += 4) {
            const auto* u = reinterpret_cast<const std::uint32_t*>(p + off);
            if (u[0] == kDnamMarker[0] && u[1] == kDnamMarker[1] && u[2] == kDnamMarker[2]) {
                return reinterpret_cast<float*>(p + off - 4);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return nullptr;
}

bool copyFloats(float* dst, const float* src, int n)
{
    __try {
        std::memcpy(dst, src, sizeof(float) * n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// TESWaterForm::needUpdate (+0x40 in CommonLibSF; its +0xB8 data offset matches the DNAM block we find).
void markWaterDirty(void* form)
{
    __try {
        if (form) {
            *(static_cast<std::uint8_t*>(form) + 0x40) = 1;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void restoreProbe()
{
    if (g_probe.block && (g_probe.applied[0] || g_probe.applied[1])) {
        copyFloats(g_probe.block, g_probe.original, kDnamFloats);
        markWaterDirty(g_probe.form);
    }
    g_probe.applied[0] = g_probe.applied[1] = false;
}

void probeWater(void* form)
{
    if (form == g_probe.form) {
        return;
    }
    restoreProbe();
    g_probe = {};
    g_probe.form = form;
    if (!form) {
        return;
    }
    g_probe.block = findDnam(form);
    char line[900];
    if (!g_probe.block) {
        std::snprintf(line, sizeof(line), "[probe] water form %p: DNAM block not found", form);
        g_logger->info(line);
        return;
    }
    copyFloats(g_probe.original, g_probe.block, kDnamFloats);
    int n = std::snprintf(line, sizeof(line), "[probe] water form %p DNAM at +%zX:", form,
                          static_cast<std::size_t>(reinterpret_cast<std::uint8_t*>(g_probe.block) -
                                                   static_cast<std::uint8_t*>(form)));
    for (int i = 0; i < kDnamFloats && n < 860; ++i) {
        n += std::snprintf(line + n, sizeof(line) - n, " [%d]%.4g", i, g_probe.original[i]);
    }
    g_logger->info(line);
}

void applyExperiment(int set)
{
    float values[kDnamFloats];
    std::memcpy(values, g_probe.original, sizeof(values));
    for (int s = 0; s < 2; ++s) {
        if (!g_probe.applied[s]) continue;
        for (const auto& e : g_config.experiments[s]) {
            if (e.index >= 0 && e.index < kDnamFloats) values[e.index] *= e.scale;
        }
    }
    copyFloats(g_probe.block, values, kDnamFloats);
    markWaterDirty(g_probe.form);
    char line[160];
    std::snprintf(line, sizeof(line), "[probe] experiment %c %s", set == 0 ? 'A' : 'B',
                  g_probe.applied[set] ? "ON" : "off");
    g_logger->info(line);
}

void pollExperiments(bool under)
{
    if (!g_probe.block) {
        return;
    }
    if (!under) {
        restoreProbe();
        return;
    }
    const int keys[2] = { g_config.experimentKeyA, g_config.experimentKeyB };
    for (int s = 0; s < 2; ++s) {
        const bool down = keys[s] > 0 && (GetAsyncKeyState(keys[s]) & 0x8000) != 0;
        if (down && !g_probe.keyWasDown[s]) {
            g_probe.applied[s] = !g_probe.applied[s];
            applyExperiment(s);
        }
        g_probe.keyWasDown[s] = down;
    }
}


// --- sun probe: F12 logs every unit-length float3 in Sky; pressed twice an in-game hour apart, the vector that
// turned is the sun direction (for caustics / god rays aimed along the sunlight). ---
constexpr std::size_t kSkyScanBytes = 0xEC8;

bool readable(const void* p, std::size_t bytes)
{
    MEMORY_BASIC_INFORMATION mbi{};
    const auto* cur = static_cast<const std::uint8_t*>(p);
    const auto* end = cur + bytes;
    while (cur < end) {
        if (!VirtualQuery(cur, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
            (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) ||
            !(mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE))) {
            return false;
        }
        cur = static_cast<const std::uint8_t*>(mbi.BaseAddress) + mbi.RegionSize;
    }
    return true;
}

bool readable(const void* p, std::size_t bytes);

// Sky singleton: Sky's constructor (0x140D663C0) stores `this` in the global at RVA 0x61DF6F0 = Address Library ID
// 938081 (read in 81 places). Not CommonLibSF's TES route: its ID::TES::Singleton is 0 (unmapped; resolving it
// aborts the game, which crashed the first two probes) and TES held no Sky pointer either. Only trusted when the
// object carries Sky's vtables (IDs 421769 at +0x00, 421771 at +0x10).
bool isSky(const void* obj, std::uintptr_t vtPrimary, std::uintptr_t vtSecond)
{
    if (!obj || !readable(obj, 0x18)) {
        return false;
    }
    __try {
        const auto* q = static_cast<const std::uintptr_t*>(obj);
        return q[0] == vtPrimary && q[2] == vtSecond;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void* currentSky()
{
    static std::uintptr_t slot = 0, vtPrimary = 0, vtSecond = 0;
    static bool resolved = false;
    if (!resolved) {
        resolved = true;
        try {
            slot = REL::Relocation<std::uintptr_t>{ REL::ID(938081) }.address();
            vtPrimary = REL::Relocation<std::uintptr_t>{ REL::ID(421769) }.address();
            vtSecond = REL::Relocation<std::uintptr_t>{ REL::ID(421771) }.address();
        } catch (...) {
            slot = 0;
        }
    }
    if (!slot || !readable(reinterpret_cast<void*>(slot), 8)) {
        return nullptr;
    }
    void* sky = *reinterpret_cast<void**>(slot);
    return isSky(sky, vtPrimary, vtSecond) ? sky : nullptr;
}

int collectUnitVectors(void* sky, std::size_t* offsets, float (*vectors)[3], int max)
{
    int n = 0;
    if (!sky || !readable(sky, kSkyScanBytes)) {
        return -1;
    }
    __try {
        const auto* p = static_cast<const std::uint8_t*>(sky);
        for (std::size_t off = 0x18; off + 12 <= kSkyScanBytes && n < max; off += 4) {
            const float* f = reinterpret_cast<const float*>(p + off);
            if (!std::isfinite(f[0]) || !std::isfinite(f[1]) || !std::isfinite(f[2])) continue;
            const float len = f[0] * f[0] + f[1] * f[1] + f[2] * f[2];
            const bool axis = (std::fabs(f[0]) > 0.999f || std::fabs(f[1]) > 0.999f || std::fabs(f[2]) > 0.999f);
            if (std::fabs(len - 1.0f) < 0.002f && !axis) {
                offsets[n] = off;
                vectors[n][0] = f[0];
                vectors[n][1] = f[1];
                vectors[n][2] = f[2];
                ++n;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return n;
}

void pollSunProbe()
{
    static bool wasDown = false;
    const bool down = g_config.sunProbeKey > 0 && (GetAsyncKeyState(g_config.sunProbeKey) & 0x8000) != 0;
    if (down && !wasDown) {
        void* sky = currentSky();
        std::size_t offsets[96];
        float vectors[96][3];
        const int n = sky ? collectUnitVectors(sky, offsets, vectors, 96) : 0;
        char line[200];
        std::snprintf(line, sizeof(line), "[sun] Sky %p: %d unit vectors (not axis-aligned; -1 = unreadable)", sky, n);
        g_logger->info(line);
        for (int i = 0; i < n; ++i) {
            std::snprintf(line, sizeof(line), "[sun]   +%04zX (%.4f, %.4f, %.4f)", offsets[i], vectors[i][0],
                          vectors[i][1], vectors[i][2]);
            g_logger->info(line);
        }
    }
    wasDown = down;
}


// --- caustics prototype (debug): Home adds PD_CausticsAbility to the player via the engine's Actor::AddSpell
// (Address Library ID 101874, what Papyrus ObjectReference.AddSpell calls for actors), then dumps the player's 3D
// tree around AddOnNode9101 to see whether the engine spawned PD_CausticsLight there. ---
using AddSpellFn = bool (*)(void* actor, void* spell, bool unk);
constexpr std::size_t kNodeName = 0x10;       // NiObjectNET::name (BSFixedString -> char data)


// Our plugin's forms by local ID. Only some form types keep editor IDs at runtime (IMAD does, SPEL doesn't), so the
// runtime prefix of PD_UnderwaterImod (local 0x800) tells where PlayerDiving.esm loaded.
std::uint32_t formIdOf(void* form)
{
    __try {
        return static_cast<RE::TESForm*>(form)->GetFormID();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

void* ourForm(std::uint32_t localId)
{
    void* anchor = lookupEditorId("PD_UnderwaterImod");
    const std::uint32_t id = anchor ? formIdOf(anchor) : 0;
    if (!id) return nullptr;
    const bool light = (id >> 24) == 0xFE;
    const std::uint32_t full = light ? ((id & 0xFFFFF000u) | (localId & 0xFFF)) : ((id & 0xFF000000u) | localId);
    void* form = RE::TESForm::LookupByID(full);
    char line[160];
    std::snprintf(line, sizeof(line), "[caustics] PD_UnderwaterImod %08X -> local %03X = %08X %p", id, localId, full,
                  form);
    g_logger->info(line);
    return form;
}

// NiNode children offset: CommonLibSF's 0x130 read nothing on 1.16.244. Find a BSTArray {u32 size, u32 cap, ptr}
// whose entries are objects with vtables in the game image and printable names.
std::size_t g_childrenOffset = 0;
bool g_childrenPtrFirst = false;   // BSTArray layout {ptr, size, cap} instead of {size, cap, ptr}

bool looksLikeNiObject(const void* p)
{
    static const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    __try {
        const auto vt = *reinterpret_cast<const std::uintptr_t*>(p);
        return vt > base && vt < base + 0x8000000;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

std::size_t findChildrenOffset(const void* node)
{
    for (std::size_t off = 0x40; off <= 0x600; off += 8) {
        __try {
            const auto* arr = static_cast<const std::uint8_t*>(node) + off;
            for (int layout = 0; layout < 2; ++layout) {
                const bool ptrFirst = layout == 1;
                const std::uint32_t size = *reinterpret_cast<const std::uint32_t*>(arr + (ptrFirst ? 8 : 0));
                const std::uint32_t cap = *reinterpret_cast<const std::uint32_t*>(arr + (ptrFirst ? 12 : 4));
                void* const* data = *reinterpret_cast<void* const* const*>(arr + (ptrFirst ? 0 : 8));
                if (size == 0 || size > 512 || cap < size || cap > 4096 || !data) continue;
                // child arrays have empty slots: every non-null entry must look like an object, and at least one
                int valid = 0;
                bool ok = true;
                for (std::uint32_t i = 0; i < size && i < 16 && ok; ++i) {
                    if (!data[i]) continue;
                    ok = looksLikeNiObject(data[i]);
                    ++valid;
                }
                if (ok && valid > 0) {
                    g_childrenPtrFirst = ptrFirst;
                    return off;
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    return 0;
}

const char* rttiName(const void* obj)
{
    static const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    __try {
        const auto* vtbl = *reinterpret_cast<const std::uintptr_t* const*>(obj);
        const auto col = vtbl[-1];
        const auto tdRva = *reinterpret_cast<const std::uint32_t*>(col + 12);
        return reinterpret_cast<const char*>(base + tdRva + 0x10);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return "?";
    }
}

// NiObjectNET::name is a BSFixedString holding a BSStringPool::Entry* (0x18-byte header: _left, _length/_right,
// _refCount, _flags); the characters follow the header. External entries point at their leaf through _left.
bool nodeName(const void* node, char* out, std::size_t cap)
{
    out[0] = 0;
    __try {
        const auto* entry = *reinterpret_cast<const std::uint8_t* const*>(static_cast<const std::uint8_t*>(node) + kNodeName);
        for (int hop = 0; entry && hop < 4; ++hop) {
            const std::uint8_t flags = entry[0x14];
            if (!(flags & 0x02) || hop == 3) break;   // kExternal (1 << 1): real text lives in the leaf (_left)
            entry = *reinterpret_cast<const std::uint8_t* const*>(entry);
        }
        if (!entry) return true;
        const char* name = reinterpret_cast<const char*>(entry + 0x18);
        std::size_t i = 0;
        for (; i + 1 < cap && name[i]; ++i) {
            if (name[i] < 0x20 || name[i] > 0x7E) { out[0] = 0; return false; }
            out[i] = name[i];
        }
        out[i] = 0;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out[0] = 0;
        return false;
    }
}

int nodeChildren(const void* node, void** out, int max)
{
    __try {
        if (!g_childrenOffset) return 0;
        const auto* arr = static_cast<const std::uint8_t*>(node) + g_childrenOffset;
        const std::uint32_t size = *reinterpret_cast<const std::uint32_t*>(arr + (g_childrenPtrFirst ? 8 : 0));
        void* const* data = *reinterpret_cast<void* const* const*>(arr + (g_childrenPtrFirst ? 0 : 8));
        if (!data || size > 4096) return 0;
        int n = 0;
        for (std::uint32_t i = 0; i < size && n < max; ++i) {
            if (data[i]) out[n++] = data[i];
        }
        return n;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

bool isNodeClass(const char* rtti)
{
    return std::strstr(rtti, "Node") != nullptr;
}

void* player3DLocked()
{
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player) return nullptr;
    auto guard = player->loadedData.LockRead();
    const RE::LOADED_REF_DATA* data = *guard;
    return data ? data->data3D.get() : nullptr;
}

void* player3D()
{
    __try {
        return player3DLocked();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

void logNode(const void* node, int depth, const char* tag)
{
    char name[96];
    nodeName(node, name, sizeof(name));
    float t[3]{};
    copyFloats(t, reinterpret_cast<const float*>(static_cast<const std::uint8_t*>(node) + 0x80 + 0x30), 3);   // world translate
    char line[300];
    std::snprintf(line, sizeof(line), "[caustics] %s %*s%s '%s' %p world=(%.2f,%.2f,%.2f)", tag, depth * 2, "",
                  rttiName(node), name, node, t[0], t[1], t[2]);
    g_logger->info(line);
}

// Breadth-first walk; logs nodes whose names mention our art, plus their subtrees.
void dumpCausticsNodes()
{
    void* root = player3D();
    if (!root) {
        g_logger->info("[caustics] player 3D not available");
        return;
    }
    if (!g_childrenOffset) {
        // raw dump of the root node, to read the real layout if the search fails
        for (std::size_t off = 0x40; off < 0x240; off += 0x20) {
            std::uint64_t q[4]{};
            copyFloats(reinterpret_cast<float*>(q), reinterpret_cast<const float*>(static_cast<const std::uint8_t*>(root) + off), 8);
            char line[160];
            std::snprintf(line, sizeof(line), "[caustics] root+%03zX: %016llX %016llX %016llX %016llX", off,
                          static_cast<unsigned long long>(q[0]), static_cast<unsigned long long>(q[1]),
                          static_cast<unsigned long long>(q[2]), static_cast<unsigned long long>(q[3]));
            g_logger->info(line);
        }
        g_childrenOffset = findChildrenOffset(root);
        if (!g_childrenOffset) {
            g_childrenOffset = 0x170;   // read off the dump: {u32 size 16, u32 cap 16} at +0x170, data at +0x178
            g_childrenPtrFirst = false;
        }
        // raw look at the first slots, whatever the scan said
        std::uint64_t head[2]{};
        copyFloats(reinterpret_cast<float*>(head), reinterpret_cast<const float*>(static_cast<const std::uint8_t*>(root) + g_childrenOffset), 4);
        const auto* slots = reinterpret_cast<void* const*>(head[1]);
        for (int i = 0; i < 6; ++i) {
            std::uint64_t entry = 0, vt = 0;
            copyFloats(reinterpret_cast<float*>(&entry), reinterpret_cast<const float*>(slots + i), 2);
            if (entry) copyFloats(reinterpret_cast<float*>(&vt), reinterpret_cast<const float*>(entry), 2);
            char name[96] = "";
            if (entry) nodeName(reinterpret_cast<void*>(entry), name, sizeof(name));
            char line[220];
            std::snprintf(line, sizeof(line), "[caustics] child[%d] = %016llX vt=%016llX %s '%s'", i,
                          static_cast<unsigned long long>(entry), static_cast<unsigned long long>(vt),
                          entry ? rttiName(reinterpret_cast<void*>(entry)) : "-", name);
            g_logger->info(line);
        }
        char line[120];
        std::snprintf(line, sizeof(line), "[caustics] NiNode children offset: +%zX%s%s", g_childrenOffset,
                      g_childrenOffset ? "" : " (not found)", g_childrenPtrFirst ? " (ptr-first layout)" : "");
        g_logger->info(line);
    }
    struct Item { void* node; int depth; };
    static Item queue[8192];
    int head = 0, tail = 0, matches = 0, visited = 0;
    queue[tail++] = { root, 0 };
    while (head < tail && visited < 8000) {
        Item it = queue[head++];
        ++visited;
        char name[96];
        nodeName(it.node, name, sizeof(name));
        const char* cls = rttiName(it.node);
        const bool hit = std::strstr(name, "AddOn") || std::strstr(name, "addOn") || std::strstr(name, "PD_") ||
                         std::strstr(name, "9101") || std::strstr(cls, "Light");
        if (hit && matches < 40) {
            ++matches;
            logNode(it.node, it.depth, "match");
            void* kids[32];
            const int n = isNodeClass(cls) ? nodeChildren(it.node, kids, 32) : 0;
            for (int i = 0; i < n; ++i) logNode(kids[i], it.depth + 1, "child");
        }
        if (it.depth < 40 && isNodeClass(cls)) {
            void* kids[256];
            const int n = nodeChildren(it.node, kids, 256);
            for (int i = 0; i < n && tail < 8192; ++i) queue[tail++] = { kids[i], it.depth + 1 };
        }
    }
    char line[160];
    std::snprintf(line, sizeof(line), "[caustics] walked %d nodes from %s %p, %d matches", visited, rttiName(root), root,
                  matches);
    g_logger->info(line);
}

void* playerActor()
{
    __try {
        return RE::PlayerCharacter::GetSingleton();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

AddSpellFn addSpellFunction()
{
    static REL::Relocation<AddSpellFn> addSpell{ REL::ID(101874) };
    return addSpell.get();
}

bool callAddSpell(void* actor, void* spell)
{
    AddSpellFn fn = addSpellFunction();
    __try {
        return fn(actor, spell, false);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Engine "apply art object to reference" (what Papyrus VisualEffect.Play calls: 0x141EEAB80 -> 0x140359390),
// Address Library ID 38092: (ref, art, duration (-1 = until stopped), facing ref, flag, flag, ...). It writes to its
// 7th argument's home slot ([rsp+0xD0] in its frame), so declare two more arguments: with only six the write
// trampled the caller's locals (first prototype).
using ApplyArtFn = void* (*)(void* ref, void* art, float duration, void* facing, bool b1, bool b2, void* spare7,
                             void* spare8);

ApplyArtFn applyArtFunction()
{
    static REL::Relocation<ApplyArtFn> fn{ REL::ID(38092) };
    return fn.get();
}

void* callApplyArt(void* ref, void* art)
{
    ApplyArtFn fn = applyArtFunction();
    __try {
        return fn(ref, art, -1.0f, nullptr, false, false, nullptr, nullptr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

// The effect ApplyArtObject returns owns the art's 3D; find our NIF root (named PD_CausticsAddOn) among the
// pointers it holds (directly, or one object deeper) and remember the path for per-frame aiming.
void* g_causticsEffect = nullptr;
void* g_causticsRoot = nullptr;

bool nameIs(const void* obj, const char* want)
{
    if (!obj || !looksLikeNiObject(obj)) return false;
    char name[64];
    return nodeName(obj, name, sizeof(name)) && std::strcmp(name, want) == 0;
}

void* readPtr(const void* base, std::size_t off)
{
    std::uint64_t v = 0;
    copyFloats(reinterpret_cast<float*>(&v), reinterpret_cast<const float*>(static_cast<const std::uint8_t*>(base) + off), 2);
    return reinterpret_cast<void*>(v);
}

// Bounded search from the effect for the node that carries the light (AddOnNode9101), or our NIF root. Logs every
// named object at the first level so a miss still shows the structure.
void* findNamed(void* obj, int depth, const char* const* names, int nameCount, int& budget, bool log)
{
    if (!obj || depth > 3 || budget <= 0 || !looksLikeNiObject(obj)) return nullptr;
    for (std::size_t a = 0; a < 0x200 && budget > 0; a += 8) {
        void* p = readPtr(obj, a);
        if (!p || p == obj || !looksLikeNiObject(p)) continue;
        --budget;
        char name[64];
        const bool named = nodeName(p, name, sizeof(name)) && name[0];
        if (log && named) {
            char line[200];
            std::snprintf(line, sizeof(line), "[caustics]   effect+%03zX -> %s '%s' %p", a, rttiName(p), name, p);
            g_logger->info(line);
        }
        for (int i = 0; named && i < nameCount; ++i) {
            if (std::strcmp(name, names[i]) == 0) return p;
        }
        if (void* hit = findNamed(p, depth + 1, names, nameCount, budget, false)) return hit;
    }
    return nullptr;
}

void* findEffectRoot(void* effect)
{
    static const char* const names[] = { "AddOnNode9101", "PD_CausticsAddOn" };
    int budget = 20000;
    void* hit = findNamed(effect, 0, names, 2, budget, true);
    char line[200];
    char name[64] = "";
    if (hit) nodeName(hit, name, sizeof(name));
    std::snprintf(line, sizeof(line), "[caustics] effect %p (%s): %s %s '%s' %p (budget left %d)", effect,
                  rttiName(effect), hit ? "found" : "NOT found", hit ? rttiName(hit) : "", name, hit, budget);
    g_logger->info(line);
    return hit;
}

// --- per-frame caustics motion: aim the light node's +X (spot axis) along the sunlight, spin it around that axis
// and drift it in a slow circle so the caustic network slides and morphs. NiAVObject: local rotation rows at +0x40
// (3 x float4), local translate +0x70; world rotation +0x80. Column-vector convention: a node's axes are the columns
// of its rotation (the NIF's 90-degree turn mapped +X to -Z exactly that way). ---
constexpr std::size_t kLocalRot = 0x40, kLocalPos = 0x70, kWorldRot = 0x80;

bool readSun(float d[3])
{
    void* sky = currentSky();
    if (!sky) return false;
    copyFloats(d, reinterpret_cast<const float*>(static_cast<const std::uint8_t*>(sky) + 0x680), 3);
    const float len = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    if (!(len > 0.9f && len < 1.1f)) return false;
    for (int i = 0; i < 3; ++i) d[i] /= len;
    return true;
}

// Place the art root so the light (its child AddOnNode9101: +Z causticsHeight, spot axis turned to -Z) sits on the
// water surface above the player along the sun ray and shines along the sunlight. Caustics form at the surface, so
// the light's own falloff and 20 m radius fade them with depth. Parked far below when not wanted.
// Root local transform: rotation rows at +0x40 (3 x float4), translate +0x70; parent world rotation +0x80, world
// translate +0xB0 (column-vector convention: a node's axes are the columns of its rotation).
constexpr std::size_t kWorldPos = 0xB0;
std::atomic<float> g_waterZ{ 0.0f };

float hourDaylight(float* hourOut);

void placeCaustics(void* root, float seconds, bool active)
{
    void* parent = readPtr(root, 0x38);
    if (!parent || !looksLikeNiObject(parent)) return;
    float P[3][4]{};
    float ppos[3]{};
    copyFloats(&P[0][0], reinterpret_cast<const float*>(static_cast<const std::uint8_t*>(parent) + kWorldRot), 12);
    copyFloats(ppos, reinterpret_cast<const float*>(static_cast<const std::uint8_t*>(parent) + kWorldPos), 3);

    float d[3] = { 0.0f, 0.0f, -1.0f };
    float sun[3];
    const bool sunUp = readSun(sun) && sun[2] < -0.05f && hourDaylight(nullptr) > 0.05f;   // not by moonlight
    if (sunUp) {
        d[0] = sun[0]; d[1] = sun[1]; d[2] = sun[2];
    }
    // light direction in parent space, and an orthonormal frame spun around it
    float c0[3];
    for (int j = 0; j < 3; ++j) c0[j] = P[0][j] * d[0] + P[1][j] * d[1] + P[2][j] * d[2];
    float n = std::sqrt(c0[0] * c0[0] + c0[1] * c0[1] + c0[2] * c0[2]);
    if (n < 1e-4f) return;
    for (float& v : c0) v /= n;
    float ref[3] = { 0.0f, 0.0f, 1.0f };
    if (std::fabs(c0[2]) > 0.9f) { ref[0] = 1.0f; ref[2] = 0.0f; }
    float u[3] = { ref[1] * c0[2] - ref[2] * c0[1], ref[2] * c0[0] - ref[0] * c0[2], ref[0] * c0[1] - ref[1] * c0[0] };
    n = std::sqrt(u[0] * u[0] + u[1] * u[1] + u[2] * u[2]);
    for (float& v : u) v /= n;
    const float w[3] = { c0[1] * u[2] - c0[2] * u[1], c0[2] * u[0] - c0[0] * u[2], c0[0] * u[1] - c0[1] * u[0] };
    const float spin = seconds * g_config.causticsSpin, cs = std::cos(spin), sn = std::sin(spin);
    const float x[3] = { cs * u[0] + sn * w[0], cs * u[1] + sn * w[1], cs * u[2] + sn * w[2] };
    const float z[3] = { -c0[0], -c0[1], -c0[2] };
    const float y[3] = { z[1] * x[2] - z[2] * x[1], z[2] * x[0] - z[0] * x[2], z[0] * x[1] - z[1] * x[0] };
    const float L[3][4] = { { x[0], y[0], z[0], 0.0f }, { x[1], y[1], z[1], 0.0f }, { x[2], y[2], z[2], 0.0f } };

    float local[3] = { 0.0f, 0.0f, -100000.0f };   // parked far below the world
    if (active && sunUp) {
        // surface point S above the player along the sun ray, then root = S + h * d (the child adds h along -d)
        const float waterZ = g_waterZ.load(std::memory_order_relaxed);
        const float t = (waterZ - ppos[2]) / -d[2];
        const float r = g_config.causticsDrift, a = seconds * 0.35f;
        const float rootWorld[3] = { ppos[0] - t * d[0] + g_config.causticsHeight * d[0] + r * std::cos(a),
                                     ppos[1] - t * d[1] + g_config.causticsHeight * d[1] + r * std::sin(a * 0.8f),
                                     waterZ + g_config.causticsHeight * d[2] };
        const float delta[3] = { rootWorld[0] - ppos[0], rootWorld[1] - ppos[1], rootWorld[2] - ppos[2] };
        for (int j = 0; j < 3; ++j) local[j] = P[0][j] * delta[0] + P[1][j] * delta[1] + P[2][j] * delta[2];
    }
    copyFloats(reinterpret_cast<float*>(static_cast<std::uint8_t*>(root) + kLocalRot), &L[0][0], 12);
    copyFloats(reinterpret_cast<float*>(static_cast<std::uint8_t*>(root) + kLocalPos), local, 3);
}

// --- automatic underwater systems (main thread) ---
// Caustics: attached once the player swims (ApplyArtObject; temp effects die on load, so the state resets on load),
// found by name after the 3D loads, validated every frame before any write. Helmet air: PD_HelmetAir added once per
// session.
bool g_helmetAirAdded = false;
ULONGLONG g_causticsAttachAt = 0;
ULONGLONG g_causticsFindAt = 0;

bool causticsValid()
{
    return g_causticsEffect && g_causticsRoot && readPtr(g_causticsEffect, 0x80) == g_causticsRoot &&
           nameIs(g_causticsRoot, "PD_CausticsAddOn");
}

void resetUnderwaterState()
{
    g_causticsEffect = nullptr;
    g_causticsRoot = nullptr;
    g_causticsAttachAt = g_causticsFindAt = 0;
    g_helmetAirAdded = false;
}

void pollUnderwaterSystems(bool swimming)
{
    const ULONGLONG now = GetTickCount64();
    static const ULONGLONG start = now;
    if (swimming && !g_helmetAirAdded) {
        g_helmetAirAdded = true;
        void* spell = ourForm(0x806);   // PD_HelmetAir
        void* actor = playerActor();
        const bool added = spell && actor && callAddSpell(actor, spell);
        char line[160];
        std::snprintf(line, sizeof(line), "[air] AddSpell(player, PD_HelmetAir %p) -> %d (0 = already had it)", spell,
                      added ? 1 : 0);
        g_logger->info(line);
    }
    if (!g_config.causticsEnabled) {
        return;
    }
    if (g_causticsRoot && !causticsValid()) {
        g_logger->info("[caustics] effect gone (load or cell change); will re-attach");
        g_causticsEffect = g_causticsRoot = nullptr;
    }
    if (swimming && !g_causticsEffect && now >= g_causticsAttachAt) {
        g_causticsAttachAt = now + 5000;   // retry at most every 5 s
        void* art = ourForm(0x803);         // PD_CausticsArt
        void* actor = playerActor();
        g_causticsEffect = (art && actor) ? callApplyArt(actor, art) : nullptr;
        char line[160];
        std::snprintf(line, sizeof(line), "[caustics] attached: ApplyArtObject -> %p", g_causticsEffect);
        g_logger->info(line);
        g_causticsFindAt = now + 1500;   // the art's 3D loads asynchronously
    }
    if (g_causticsFindAt && now >= g_causticsFindAt) {
        g_causticsFindAt = 0;
        g_causticsRoot = g_causticsEffect ? findEffectRoot(g_causticsEffect) : nullptr;
        if (!g_causticsRoot || nameIs(g_causticsRoot, "AddOnNode9101")) {
            g_causticsRoot = nullptr;   // only the NIF root is handled
            g_causticsEffect = nullptr;
        }
    }
    if (g_causticsRoot) {
        placeCaustics(g_causticsRoot, (now - start) / 1000.0f, swimming);
    }
}

// --- per-frame logic (main thread) ---

bool resolveImod()
{
    if (g_fx.resolved) {
        return g_fx.imad != nullptr;
    }
    g_fx.resolved = true;
    g_fx.imad = lookupEditorId("PD_UnderwaterImod");
    char line[200];
    if (g_fx.imad) {
        g_fx.optics = true;
        const std::size_t tint = findFloats(g_fx.imad, kTintSentinel);
        const std::size_t fade = findFloats(g_fx.imad, kFadeSentinel);
        if (tint) g_fx.tintOffset = tint;
        if (fade) g_fx.fadeOffset = fade;
        g_fx.fogOffset = findFloat(g_fx.imad, kFogSentinel);
        g_fx.raysOffset = findFloat(g_fx.imad, kRaysSentinel);
        {
            char more[160];
            std::snprintf(more, sizeof(more), "[fx] imod layout: fog +%zX, sun volumetrics +%zX (0 = not found)",
                          g_fx.fogOffset, g_fx.raysOffset);
            g_logger->info(more);
        }
        std::snprintf(line, sizeof(line), "[fx] imod layout: PD_UnderwaterImod %p tint +%zX (%s) fade +%zX (%s)",
                      g_fx.imad, g_fx.tintOffset, tint ? "found" : "schema guess", g_fx.fadeOffset,
                      fade ? "found" : "schema guess");
        g_logger->info(line);
        // Neutral until the first underwater frame writes real values.
        const float neutral[4] = { 1.0f, 1.0f, 1.0f, 0.0f };
        const float clear[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        writeFloats(g_fx.imad, g_fx.tintOffset, neutral, 4);
        writeFloats(g_fx.imad, g_fx.fadeOffset, clear, 4);
        return true;
    }
    g_fx.imad = RE::TESForm::LookupByID(g_config.fallbackImod);
    std::snprintf(line, sizeof(line),
                  "[fx] PD_UnderwaterImod not found (PlayerDiving.esm not loaded?); darkness-only fallback %08X: %s",
                  g_config.fallbackImod, g_fx.imad ? "ok" : "missing too");
    g_logger->warn(line);
    return g_fx.imad != nullptr;
}

// 0..1 from the planet's local hour (Sky +0x680 may be the moon's light at night, so the sun direction alone is not
// enough). Papyrus Game.GetLocalTime() native, 0x14200FDD0 = Address Library 117451: a plain read, no arguments,
// returns the local time on a 24-hour scale for the current planet (12 when there is none).
using GetLocalTime = float (*)();

// The native dereferences the calendar without a null check (null before a game is loaded): guarded.
float callLocalTime(GetLocalTime fn)
{
    if (!fn) return -1.0f;
    __try {
        return fn();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1.0f;
    }
}

float hourDaylight(float* hourOut)
{
    static GetLocalTime fn = nullptr;
    static bool resolved = false;
    if (!resolved) {
        resolved = true;
        try {
            fn = reinterpret_cast<GetLocalTime>(REL::Relocation<std::uintptr_t>{ REL::ID(117451) }.address());
        } catch (...) {
            fn = nullptr;
        }
    }
    const float h = callLocalTime(fn);
    if (hourOut) *hourOut = h;
    if (!(h >= 0.0f && h <= 24.0f)) return 1.0f;   // unknown: trust the sun direction
    const auto smooth = [](float e0, float e1, float x) {
        const float t = (std::min)(1.0f, (std::max)(0.0f, (x - e0) / (e1 - e0)));
        return t * t * (3.0f - 2.0f * t);
    };
    return smooth(5.0f, 7.0f, h) * (1.0f - smooth(18.0f, 20.0f, h));
}

// Weather wind (research/FINDINGS.md "Weather and wind"): Sky +0x118 current / +0x120 outgoing weather settings
// (WTHS), +0xF00 transition 0..1; WTHS +0x280 = pWindForce (FORC, BGSForceData): +0x40 horizontal angle (degrees),
// +0x48 speed (vanilla 0 none, 0.25 light, 0.5 medium, 0.7 heavy, 0.8 very heavy).
struct WindSample
{
    bool ok = false;
    float speed = 0.0f;
    float angle = 90.0f;
    std::uint32_t forceId = 0;
};

WindSample windOf(void* weather)
{
    WindSample w;
    void* force = weather ? readPtr(weather, 0x280) : nullptr;
    if (!force) return w;
    float v[3]{};
    if (!copyFloats(v, reinterpret_cast<const float*>(static_cast<const std::uint8_t*>(force) + 0x40), 3)) return w;
    if (!(v[2] >= 0.0f && v[2] <= 5.0f && v[0] >= -720.0f && v[0] <= 720.0f)) return w;
    w.ok = true;
    w.angle = v[0];
    w.speed = v[2];
    w.forceId = static_cast<RE::TESForm*>(force)->GetFormID();
    return w;
}

// 0..1 wind strength and its direction (world xy), blended across a weather transition; false if unknown.
bool currentWind(float& strength, float dir[2])
{
    void* sky = currentSky();
    if (!sky) return false;
    void* current = readPtr(sky, 0x118);
    void* outgoing = readPtr(sky, 0x120);
    float transition = 1.0f;
    copyFloats(&transition, reinterpret_cast<const float*>(static_cast<const std::uint8_t*>(sky) + 0xF00), 1);
    if (!(transition >= 0.0f && transition <= 1.0f)) transition = 1.0f;
    const WindSample a = windOf(current);
    if (!a.ok) return false;
    const WindSample b = outgoing ? windOf(outgoing) : WindSample{};
    float speed = a.speed, angle = a.angle;
    if (b.ok) {
        speed = b.speed + (a.speed - b.speed) * transition;
        angle = b.angle + (a.angle - b.angle) * transition;
    }
    strength = (std::min)(1.0f, speed / 0.8f);
    const float rad = angle * 3.14159265f / 180.0f;
    dir[0] = std::sin(rad);   // compass-style: 0 = +y (north), 90 = +x (east)
    dir[1] = std::cos(rad);
    static std::uint32_t loggedForce = 0xFFFFFFFF;
    if (a.forceId != loggedForce && g_config.diagnostics) {
        loggedForce = a.forceId;
        char line[200];
        std::snprintf(line, sizeof(line), "[fx] wind: weather %08X force %08X speed %.2f angle %.0f (transition %.2f) -> %.2f",
                      static_cast<RE::TESForm*>(current)->GetFormID(), a.forceId, a.speed, a.angle, transition, strength);
        g_logger->info(line);
    }
    return true;
}

// Water shader state for the render thread (render_fx.h).
void publishWaterView(float depth)
{
    const WaterProfile& wp = g_fx.profile;
    RenderFx::WaterView v;
    v.strength = g_fx.presence;
    v.cameraDepth = (std::max)(0.0f, depth);

    float L[3];
    float hour = -1.0f;
    const float byHour = v.strength > 0.0f ? hourDaylight(&hour) : 0.0f;   // only underwater (in a loaded game)
    const bool haveSun = v.strength > 0.0f && readSun(L) && L[2] < 0.0f;   // light travelling down
    const float elevation = haveSun ? -L[2] : 0.0f;
    v.daylight = byHour * (std::min)(1.0f, (std::max)(0.0f, (elevation - 0.02f) / 0.2f));
    if (haveSun) {
        // refract the sunlight into the water (n = 1 / 1.333), then point back towards the sun
        const float n = 1.0f / 1.333f, cosi = -L[2];
        const float k = 1.0f - n * n * (1.0f - cosi * cosi);
        const float cost = std::sqrt((std::max)(0.0f, k));
        const float t[3] = { n * L[0], n * L[1], n * L[2] + (n * cosi - cost) };
        const float len = std::sqrt(t[0] * t[0] + t[1] * t[1] + t[2] * t[2]);
        for (int c = 0; c < 3; ++c) v.toSun[c] = -t[c] / len;
    }

    // the water colour: the haze colour lit by the light that reaches the camera depth (moonlight floor at night)
    const float light = 0.04f + 0.96f * v.daylight;
    for (int c = 0; c < 3; ++c) {
        v.kd[c] = wp.kd[c];
        v.inscatter[c] = wp.hazeColour[c] * std::exp(-wp.kd[c] * v.cameraDepth) * g_fx.inscatterGain * light;
    }
    v.surfaceGain = g_fx.surfaceGain;
    float skyWind[8]{};
    if (v.strength > 0.0f) {
        float strength = 0.0f, dir[2]{ 1.0f, 0.0f };
        if (currentWind(strength, dir)) {
            v.wind = strength;
            v.windDir[0] = dir[0];
            v.windDir[1] = dir[1];
        }
    }
    RenderFx::publish(v);

    static ULONGLONG lastLog = 0;
    const ULONGLONG now = GetTickCount64();
    if (g_config.diagnostics && v.strength > 0.0f && now - lastLog > 5000) {
        lastLog = now;
        char line[320];
        std::snprintf(line, sizeof(line),
                      "[fx] shader view: hour %.2f daylight %.2f (hour %.2f, sun elevation %.2f) wind %.2f | sky+0xEB8..: "
                      "%.3f %.3f %.3f [%.3f] %.3f %.3f %.3f %.3f",
                      hour, v.daylight, byHour, elevation, v.wind, skyWind[0], skyWind[1], skyWind[2], skyWind[3],
                      skyWind[4], skyWind[5], skyWind[6], skyWind[7]);
        g_logger->info(line);
    }
}

void frame()
{
    const ULONGLONG now = GetTickCount64();
    const float dt = g_fx.lastFrame ? (std::min)(0.1f, (now - g_fx.lastFrame) / 1000.0f) : 0.016f;
    g_fx.lastFrame = now;

    // Underwater only while the swim step keeps reporting (it stops when the player leaves the water).
    const bool fresh = now - g_cameraDepthTick.load(std::memory_order_relaxed) < 1000;
    const float depth = fresh ? g_cameraDepth.load(std::memory_order_relaxed) : -1.0f;
    const bool under = depth > g_config.startDepth;

    if (g_config.waterProbe) {
        pollSunProbe();   // works anywhere, also out of water
    }
    pollUnderwaterSystems(fresh);

    const float step = g_config.fadePerSecond * dt;
    g_fx.presence = under ? (std::min)(1.0f, g_fx.presence + step) : (std::max)(0.0f, g_fx.presence - step);
    publishWaterView(depth);
    if (g_fx.presence <= 0.0f && !g_fx.instance) {
        return;   // out of water, nothing alive: two atomic loads per frame
    }
    if (!resolveImod()) {
        return;
    }

    if (under && now - g_fx.lastWaterCheck > 500) {
        g_fx.lastWaterCheck = now;
        if (g_config.waterProbe) {
            probeWater(currentWaterForm());
        }
        const std::uint32_t id = currentWaterFormId();
        if (id != g_fx.waterId) {
            g_fx.waterId = id;
            g_fx.profile = profileFor(id);
            if (g_config.diagnostics) {
                char line[200];
                const WaterProfile& p = g_fx.profile;
                std::snprintf(line, sizeof(line), "[fx] water form %08X: Kd=(%.3f,%.3f,%.3f)/m haze=%.2f", id,
                              p.kd[0], p.kd[1], p.kd[2], p.haze);
                g_logger->info(line);
            }
        }
    }

    {
        static bool wasA = false, wasB = false;
        const bool a = g_config.experimentKeyA > 0 && (GetAsyncKeyState(g_config.experimentKeyA) & 0x8000) != 0;
        const bool b = g_config.experimentKeyB > 0 && (GetAsyncKeyState(g_config.experimentKeyB) & 0x8000) != 0;
        if ((a && !wasA) || (b && !wasB)) {
            g_fx.inscatterGain *= (a && !wasA) ? 0.5f : 2.0f;
            char line[160];
            std::snprintf(line, sizeof(line),
                          "[fx] water colour brightness x%.4g (make it permanent: [Shader] inscatter_scale = this x the "
                          "current inscatter_scale)", g_fx.inscatterGain);
            g_logger->info(line);
        }
        static bool wasC = false, wasD = false;
        const bool cK = g_config.surfaceKeyDown > 0 && (GetAsyncKeyState(g_config.surfaceKeyDown) & 0x8000) != 0;
        const bool dK = g_config.surfaceKeyUp > 0 && (GetAsyncKeyState(g_config.surfaceKeyUp) & 0x8000) != 0;
        if ((cK && !wasC) || (dK && !wasD)) {
            g_fx.surfaceGain *= (cK && !wasC) ? 0.5f : 2.0f;
            char line[160];
            std::snprintf(line, sizeof(line),
                          "[fx] surface brightness x%.4g (make it permanent: [Shader] surface_brightness = this x the "
                          "current surface_brightness)", g_fx.surfaceGain);
            g_logger->info(line);
        }
        wasC = cK;
        wasD = dK;
        wasA = a;
        wasB = b;
    }

    // Keep the optics of the last underwater depth while fading out above the surface.
    static float lastDepth = 0.0f;
    if (under) {
        lastDepth = depth;
    }
    const Optics o = computeOptics(g_fx.profile, lastDepth);

    float strength = g_fx.presence;
    if (g_fx.optics) {
        writeFloats(g_fx.imad, g_fx.tintOffset, o.tint, 4);
        writeFloats(g_fx.imad, g_fx.fadeOffset, o.fade, 4);
    } else {
        strength = g_fx.presence * (1.0f - o.brightness);   // darkness-only fallback
    }

    if (!g_fx.instance && strength > 0.0f) {
        g_fx.instance = triggerImod(g_fx.imad, strength);
        if (g_config.diagnostics) {
            char line[120];
            std::snprintf(line, sizeof(line), "[fx] instance triggered: %p", g_fx.instance);
            g_logger->info(line);
        }
    }
    if (g_fx.instance && !writeFloats(g_fx.instance, kInstStrength, &strength, 1)) {
        g_fx.instance = nullptr;
    }

    if (g_config.diagnostics && under && now - g_fx.lastLog >= 2000) {
        g_fx.lastLog = now;
        char line[300];
        std::snprintf(line, sizeof(line),
                      "[fx] camDepth=%.2f water=%08X tint=(%.2f,%.2f,%.2f) amount=%.2f haze=(%.2f,%.2f,%.2f) a=%.2f "
                      "brightness=%.2f presence=%.2f",
                      depth, g_fx.waterId, o.tint[0], o.tint[1], o.tint[2], o.tint[3], o.fade[0], o.fade[1],
                      o.fade[2], o.fade[3], o.brightness, g_fx.presence);
        g_logger->info(line);
    }
}

void frameGuarded()
{
    try {
        frame();
    } catch (...) {
    }
}

class FrameTask : public SFSETaskInterface::ITaskDelegate
{
public:
    void Run() override { frameGuarded(); }
    void Destroy() override {}   // permanent, static lifetime
};
FrameTask g_task;
}

bool UnderwaterFx::install(const SFSEInterface* sfse, Logger& logger, const Config& config)
{
    g_logger = &logger;
    g_config = config;
    g_fx.profile = config.fallback;
    if (!config.enabled) {
        logger.info("[fx] underwater optics disabled in the INI.");
        return true;
    }
    auto* tasks = static_cast<SFSETaskInterface*>(sfse->QueryInterface(kInterface_Task));
    if (!tasks || !tasks->AddTaskPermanent) {
        logger.warn("[fx] SFSE task interface unavailable; underwater optics off.");
        return false;
    }
    tasks->AddTaskPermanent(&g_task);
    logger.info("[fx] underwater optics ready.");
    return true;
}

void UnderwaterFx::reportWaterSurface(float waterZ)
{
    if (std::isfinite(waterZ)) {
        g_waterZ.store(waterZ, std::memory_order_relaxed);
    }
}

void UnderwaterFx::onGameLoad()
{
    resetUnderwaterState();
}

void UnderwaterFx::reportCameraDepth(float depth)
{
    if (std::isfinite(depth)) {
        g_cameraDepth.store(depth, std::memory_order_relaxed);
        g_cameraDepthTick.store(GetTickCount64(), std::memory_order_relaxed);
    }
}
