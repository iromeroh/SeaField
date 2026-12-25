#include "underwater_fx.h"

#include "dry_volumes.h"
#include "fauna.h"
#include "planet_life.h"
#include "render_fx.h"

#include "RE/P/PlayerCamera.h"
#include "RE/A/ActorValues.h"
#include "RE/P/PlayerCharacter.h"
#include "RE/S/Sky.h"
#include "RE/T/TESForm.h"
#include "RE/T/TESObjectREFR.h"
#include "RE/T/TESWaterForm.h"
#include "RE/U/UI.h"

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
    int causticsMode{ 0 };         // Numpad .: 0 as configured, 1 without shadows, 2 off
    bool resolved{ false };
    void* instance{ nullptr };     // we hold one reference
    float presence{ 0.0f };        // 0..1 fade in/out for whole-screen IMAD (off inside dry habs)
    float shaderPresence{ 0.0f };  // 0..1 fade in/out for 3D shader (stays on inside submerged dry habs for domes)
    float menuBlend{ 0.0f };       // 0..1 smooth transition into menu_style when a 3D menu opens
    ULONGLONG menuOpenSince{ 0 };  // tick when the current fullscreen 3D menu opened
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


// --- our forms and the player: PD_HelmetAir is added with the engine's Actor::AddSpell (Address Library ID 101874,
// what Papyrus ObjectReference.AddSpell calls for actors). ---
using AddSpellFn = bool (*)(void* actor, void* spell, bool unk);

// Our plugin's forms by local ID. Only some form types keep editor IDs at runtime (IMAD does, SPEL doesn't), so the
// runtime prefix of PD_UnderwaterImod (local 0x800) tells where SeaField.esm loaded.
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
    std::snprintf(line, sizeof(line), "[form] PD_UnderwaterImod %08X -> local %03X = %08X %p", id, localId, full, form);
    g_logger->info(line);
    return form;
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

void* readPtr(const void* base, std::size_t off)
{
    std::uint64_t v = 0;
    copyFloats(reinterpret_cast<float*>(&v), reinterpret_cast<const float*>(static_cast<const std::uint8_t*>(base) + off), 2);
    return reinterpret_cast<void*>(v);
}

// Direction the sunlight travels (unit, world, z up; z < 0 while the sun is up): Sky +0x680. At night it may be the
// moon's light, so daylight also checks the planet's hour.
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

std::atomic<float> g_waterZ{ 0.0f };   // water surface height (world z), from the swim step

// --- automatic underwater systems (main thread): PD_HelmetAir added once per session. (The sun-aimed caustic light
// that lived here was removed on 2026-11-16; recipe in docs/CAUSTICS_LIGHT.md, code at git tag caustics-light.) ---
bool g_helmetAirAdded = false;
bool g_precipDetached = false;

// Visual rain/snow/dust precipitation is driven by Sky (+0x178 Precipitation) -> activeEffect (+0x10
// ModelReferenceEffect). Its NIF (WeatherPrecipitation_Origin.nif, +0x128 artObject3D) is just an empty origin node;
// the actual particles are BGSEffectSequenceComponent / ParticleSystem_Component attached to the player by
// ModelReferenceEffect::Attach (ID 96735, 0x14176E930) and torn down by ModelReferenceEffect::Detach (ID 96736,
// 0x14176FAA0) — the exact pair UpdatePosition uses when switching between 1st and 3rd person. Detaching while the
// camera is submerged stops all precipitation emitters immediately (and re-detaches automatically if a 1st <-> 3rd
// person camera switch re-attaches them); re-attaching on surfacing restarts them cleanly while leaving
// Precipitation::wetnessAmount (+0x3C) untouched so water-surface rain ripples keep working.
using ModelEffectDetachFn = void (*)(void* effect, bool keepResources);
using ModelEffectAttachFn = bool (*)(void* effect);

constexpr std::size_t kSkyPrecipOffset = 0x178;
constexpr std::size_t kPrecipEffectOffset = 0x10;
constexpr std::size_t kEffect3DOffset = 0x128;
constexpr std::size_t kEffectFlagsOffset = 0x130;
constexpr std::size_t kNiParentOffset = 0x38;
constexpr std::uint32_t kEffectAttachedAndInit = 0x11;   // bit 0 = attached, bit 4 = initialized

struct PrecipEffectState
{
    void* precip{ nullptr };
    void* effect{ nullptr };
    void* node{ nullptr };
    void* parent{ nullptr };
    std::uint32_t effectFlags{ 0 };
};

PrecipEffectState readPrecipEffect(void* sky)
{
    PrecipEffectState s;
    if (!sky) return s;
    __try {
        s.precip = *reinterpret_cast<void* const*>(static_cast<const std::uint8_t*>(sky) + kSkyPrecipOffset);
        if (!s.precip) return s;
        s.effect = *reinterpret_cast<void* const*>(static_cast<const std::uint8_t*>(s.precip) + kPrecipEffectOffset);
        if (!s.effect) return s;
        s.effectFlags = *reinterpret_cast<const std::uint32_t*>(
            static_cast<const std::uint8_t*>(s.effect) + kEffectFlagsOffset);
        s.node = *reinterpret_cast<void* const*>(static_cast<const std::uint8_t*>(s.effect) + kEffect3DOffset);
        if (s.node) {
            s.parent = *reinterpret_cast<void* const*>(static_cast<const std::uint8_t*>(s.node) + kNiParentOffset);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        s = {};
    }
    return s;
}

bool callEffectDetach(ModelEffectDetachFn fn, void* effect)
{
    if (!fn || !effect) return false;
    __try {
        fn(effect, true);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool callEffectAttach(ModelEffectAttachFn fn, void* effect)
{
    if (!fn || !effect) return false;
    __try {
        return fn(effect);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void syncUnderwaterRain(bool under)
{
    static ModelEffectDetachFn detachFn = nullptr;
    static ModelEffectAttachFn attachFn = nullptr;
    static bool resolved = false;
    static bool loggedFirst = false;

    if (!resolved) {
        resolved = true;
        try {
            detachFn = reinterpret_cast<ModelEffectDetachFn>(REL::Relocation<std::uintptr_t>{ REL::ID(96736) }.address());
            attachFn = reinterpret_cast<ModelEffectAttachFn>(REL::Relocation<std::uintptr_t>{ REL::ID(96735) }.address());
        } catch (...) {
            g_logger->warn("[fx] precipitation attach/detach unavailable (Address Library IDs 96735/96736)");
            detachFn = nullptr;
            attachFn = nullptr;
        }
    }
    if (!detachFn || !attachFn) return;

    if (under) {
        const PrecipEffectState s = readPrecipEffect(currentSky());
        // Detach whenever precipitation is live and attached (also catches 1st <-> 3rd person re-attach and new storms).
        if (s.effect && s.node && s.parent && (s.effectFlags & kEffectAttachedAndInit) == kEffectAttachedAndInit) {
            if (callEffectDetach(detachFn, s.effect)) {
                g_precipDetached = true;
                if (!loggedFirst || g_config.diagnostics) {
                    loggedFirst = true;
                    char line[200];
                    std::snprintf(line, sizeof(line),
                                  "[fx] underwater rain detached: precip=%p effect=%p flags=%X",
                                  s.precip, s.effect, s.effectFlags);
                    g_logger->info(line);
                }
            }
        }
    } else if (g_precipDetached) {
        const PrecipEffectState s = readPrecipEffect(currentSky());
        bool restored = false;
        if (s.effect && s.node && !s.parent && (s.effectFlags & kEffectAttachedAndInit) == kEffectAttachedAndInit) {
            restored = callEffectAttach(attachFn, s.effect);
        }
        g_precipDetached = false;
        if (g_config.diagnostics) {
            char line[192];
            std::snprintf(line, sizeof(line), "[fx] underwater rain restored: effect=%p attached=%d",
                          s.effect, restored ? 1 : 0);
            g_logger->info(line);
        }
    }
}

void* g_headCacheRoot = nullptr;
void* g_headCacheNode = nullptr;
ULONGLONG g_headCacheRetryTick = 0;

void resetUnderwaterState()
{
    syncUnderwaterRain(false);
    DryVolumes::onGameLoad();
    g_helmetAirAdded = false;
    g_headCacheRoot = nullptr;
    g_headCacheNode = nullptr;
    g_headCacheRetryTick = 0;
}

void pollUnderwaterSystems(bool swimming)
{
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
}

// --- the camera's own depth (main thread) ---
// The swim step reports the camera depth only while the game has the player swimming; wading in, or a camera that
// dips under first, must switch the look on as well. GetWaterHeight (ID 62673, FUN_140AEEAB0, as the third-person
// camera calls it): bool (cell, &pos, &outHeight, &outWaterForm, 0.0f, false, false); false = no water there.
using GetWaterHeightFn = std::uint64_t (*)(void* cell, const float* pos, float* outHeight, void** outWater, float a5,
                                           std::uint8_t a6, std::uint8_t a7);
std::uint32_t g_directWaterId = 0;   // water form at the camera, when the player's own water type is not set yet

bool callWaterHeight(GetWaterHeightFn fn, void* cell, const float* pos, float& height, void*& water)
{
    __try {
        height = 0.0f;
        water = nullptr;
        return (fn(cell, pos, &height, &water, 0.0f, 0, 0) & 0xFF) != 0 && std::isfinite(height);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool cameraAndCell(float pos[4], void*& cell)
{
    __try {
        auto* camera = RE::PlayerCamera::GetSingleton();
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!camera || !camera->cameraRoot || !player) return false;
        const auto* node = reinterpret_cast<const std::uint8_t*>(camera->cameraRoot.get());
        const float* t = reinterpret_cast<const float*>(node + 0x80 + 0x30);   // world translate
        pos[0] = t[0];
        pos[1] = t[1];
        pos[2] = t[2];
        pos[3] = 0.0f;
        cell = *reinterpret_cast<void* const*>(reinterpret_cast<const std::uint8_t*>(player) + 0xB0);   // parentCell
        return cell != nullptr && std::isfinite(pos[2]);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool directCameraDepth(float& depth, float& waterZ, float camPosOut[3])
{
    static GetWaterHeightFn fn = nullptr;
    static bool failed = false;
    if (failed) return false;
    if (!fn) {
        try {
            fn = reinterpret_cast<GetWaterHeightFn>(REL::Relocation<std::uintptr_t>{ REL::ID(62673) }.address());
        } catch (...) {
            failed = true;
            return false;
        }
    }
    float pos[4];
    void* cell = nullptr;
    if (!cameraAndCell(pos, cell)) return false;
    camPosOut[0] = pos[0];
    camPosOut[1] = pos[1];
    camPosOut[2] = pos[2];
    void* water = nullptr;
    DryVolumes::ScopedBypass bypass;   // read true ocean height even when camera is inside a submerged dry hab
    if (!callWaterHeight(fn, cell, pos, waterZ, water)) return false;
    depth = waterZ - pos[2];
    if (water) g_directWaterId = formIdOf(water);
    return true;
}

// --- the HUD oxygen bar shows the breath left (main thread) ---
// The game's own drowning keeps a hidden breath timer (research/FINDINGS.md "Drowning"): actor->currentProcess
// (+0x228) -> +0x10 -> +0x3E0, seconds left, refilled out of water, not counting with WaterBreathing (helmet:
// PD_HelmetAir). While it counts down, the Oxygen actor value is held at the same fraction, so the bar empties exactly
// when the game starts the drowning damage; on surfacing the game regenerates it as after a sprint.
float breathLeft(void* player, bool& ok)
{
    __try {
        const auto base = reinterpret_cast<std::uint64_t>(player);
        const auto process = *reinterpret_cast<const std::uint64_t*>(base + 0x228);
        const auto high = process ? *reinterpret_cast<const std::uint64_t*>(process + 0x10) : 0;
        ok = high != 0;
        return high ? *reinterpret_cast<const float*>(high + 0x3E0) : 0.0f;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
        return 0.0f;
    }
}

// Through the game's own Papyrus natives (CommonLib's ActorValueOwner calls faulted on 1.16.244, 2026-11-27):
// ObjectReference.GetValue (ID 118329) float (vm, stack, ref, av); DamageValue (ID 118265) void (vm, stack, ref, av,
// amount; the native takes |amount| and damages).
using GetValueFn = float (*)(void* vm, std::uint32_t stack, void* ref, void* av);
using DamageValueFn = void (*)(void* vm, std::uint32_t stack, void* ref, void* av, float amount);

bool oxygenNow(GetValueFn get, void* player, void* oxygen, float& value)
{
    __try {
        value = get(nullptr, 0, player, oxygen);
        return std::isfinite(value);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool damageOxygen(DamageValueFn damage, void* player, void* oxygen, float amount)
{
    __try {
        damage(nullptr, 0, player, oxygen, amount);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void syncOxygenBar()
{
    static float fullBreath = 0.0f;   // learned out of water (fActorSwimBreathTime, perks included)
    static float fullOxygen = 0.0f;   // the bar's value while breath is full
    static GetValueFn get = nullptr;
    static DamageValueFn damage = nullptr;
    static void* oxygen = nullptr;
    static bool failed = false;
    static bool logged = false;
    if (!g_config.oxygenBar || failed) return;
    if (!get) {
        try {
            get = reinterpret_cast<GetValueFn>(REL::Relocation<std::uintptr_t>{ REL::ID(118329) }.address());
            damage = reinterpret_cast<DamageValueFn>(REL::Relocation<std::uintptr_t>{ REL::ID(118265) }.address());
        } catch (...) {
            failed = true;
            g_logger->warn("[air] oxygen bar: natives unavailable (Address Library)");
            return;
        }
        oxygen = RE::TESForm::LookupByID(0x2D5);   // AVIF Oxygen
        if (!oxygen) {
            failed = true;
            g_logger->warn("[air] oxygen bar: Oxygen actor value not found");
            return;
        }
    }
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player) return;
    bool ok = false;
    const float breath = breathLeft(player, ok);
    if (!ok || !std::isfinite(breath)) return;
    if (breath > fullBreath) fullBreath = breath;
    float now = 0.0f;
    if (!oxygenNow(get, player, oxygen, now)) {
        failed = true;
        g_logger->warn("[air] oxygen bar: GetValue failed; bar left to the game");
        return;
    }
    if (fullBreath < 1.0f || breath >= fullBreath - 0.05f) {   // not counting down: the game's bar as usual
        if (now > fullOxygen) fullOxygen = now;
        return;
    }
    if (fullOxygen <= 0.0f) fullOxygen = now;
    const float want = fullOxygen * (std::max)(0.0f, breath / fullBreath);
    if (now > want + 0.01f && !damageOxygen(damage, player, oxygen, now - want)) {
        failed = true;
        g_logger->warn("[air] oxygen bar: DamageValue failed; bar left to the game");
        return;
    }
    if (!logged) {
        logged = true;
        char line[200];
        std::snprintf(line, sizeof(line), "[air] oxygen bar follows the breath: %.1f of %.1f s left, oxygen %.1f -> %.1f of %.1f",
                      breath, fullBreath, now, want, fullOxygen);
        g_logger->info(line);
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
                  "[fx] PD_UnderwaterImod not found (SeaField.esm not loaded?); darkness-only fallback %08X: %s",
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

bool playerPosition(float out[3])
{
    __try {
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!player) return false;
        out[0] = player->data.location.x;
        out[1] = player->data.location.y;
        out[2] = player->data.location.z;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool cameraIsFirstPerson()
{
    __try {
        auto* camera = RE::PlayerCamera::GetSingleton();
        return camera && camera->IsInFirstPerson();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void* playerData3DLocked()
{
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player) return nullptr;
    auto guard = player->loadedData.LockRead();
    const RE::LOADED_REF_DATA* data = *guard;
    return data ? data->data3D.get() : nullptr;
}

void* playerData3D()
{
    __try {
        return playerData3DLocked();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

bool asciiEqualNoCase(const char* a, std::uint32_t aLen, const char* b)
{
    std::uint32_t i = 0;
    for (; i < aLen && b[i] != '\0'; ++i) {
        unsigned char ca = static_cast<unsigned char>(a[i]);
        unsigned char cb = static_cast<unsigned char>(b[i]);
        if (ca >= 'A' && ca <= 'Z') ca += 'a' - 'A';
        if (cb >= 'A' && cb <= 'Z') cb += 'a' - 'A';
        if (ca != cb) return false;
    }
    return i == aLen && b[i] == '\0';
}

// Walk the player's 3D NiNode hierarchy (verified 1.16.244 layout: children BSTArray {size, cap, ptr} at +0x168,
// NiObjectNET::name BSStringPool::Entry* at +0x10, NiAVObject::world.translate at +0x80 + 0x30) with zero virtual
// calls to find the C_Head bone for third-person breath bubble emission.
void* findHeadNodeRaw(void* root, const std::uintptr_t* nodeVtables, int vtableCount)
{
    __try {
        if (!root) return nullptr;
        void* queue[256]{};
        int head = 0, tail = 0;
        queue[tail++] = root;
        void* fallback = nullptr;
        while (head < tail) {
            auto* node = static_cast<const std::uint8_t*>(queue[head++]);
            if (!node) continue;
            // Read BSFixedString name at +0x10 (BSStringPool::Entry*)
            const auto* entry = *reinterpret_cast<const std::uint8_t* const*>(node + 0x10);
            for (int hops = 0; entry && hops < 4 && (entry[0x14] & 2u); ++hops) {
                entry = *reinterpret_cast<const std::uint8_t* const*>(entry + 0x08);
            }
            if (entry) {
                const std::uint32_t len = *reinterpret_cast<const std::uint32_t*>(entry + 0x08);
                if (len > 0 && len < 64) {
                    const char* s = reinterpret_cast<const char*>(entry + 0x18);
                    if (asciiEqualNoCase(s, len, "C_Head")) {
                        return const_cast<std::uint8_t*>(node);
                    }
                    if (!fallback && (asciiEqualNoCase(s, len, "Head") || asciiEqualNoCase(s, len, "NPC Head") ||
                                      asciiEqualNoCase(s, len, "C_Neck1"))) {
                        fallback = const_cast<std::uint8_t*>(node);
                    }
                }
            }
            // Only expand children if this object's vtable is a known NiNode subclass
            const std::uintptr_t vt = *reinterpret_cast<const std::uintptr_t*>(node);
            bool isNode = false;
            for (int v = 0; v < vtableCount; ++v) {
                if (vt == nodeVtables[v]) {
                    isNode = true;
                    break;
                }
            }
            if (!isNode) continue;
            const std::uint32_t size = *reinterpret_cast<const std::uint32_t*>(node + 0x168);
            const std::uint32_t cap = *reinterpret_cast<const std::uint32_t*>(node + 0x16C);
            void* const* arr = *reinterpret_cast<void* const* const*>(node + 0x170);
            if (!arr || size == 0 || size > cap || size > 256) continue;
            for (std::uint32_t i = 0; i < size && tail < 256; ++i) {
                if (arr[i]) queue[tail++] = arr[i];
            }
        }
        return fallback;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

bool readNodeWorldPos(void* node, float out[3])
{
    __try {
        if (!node) return false;
        const float* t = reinterpret_cast<const float*>(static_cast<const std::uint8_t*>(node) + 0x80 + 0x30);
        if (!std::isfinite(t[0]) || !std::isfinite(t[1]) || !std::isfinite(t[2])) return false;
        out[0] = t[0];
        out[1] = t[1];
        out[2] = t[2];
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool playerHeadPosition(float out[3], const float feet[3], bool feetOk)
{
    static std::uintptr_t vtables[4]{};
    static int vtableCount = 0;
    static bool resolved = false;
    if (!resolved) {
        resolved = true;
        const std::uint64_t ids[4] = { 497979, 472039, 472072, 427178 };   // NiNode, BSFadeNode, BSNiNode, BSFaceGenNiNode
        for (std::uint64_t id : ids) {
            try {
                const auto a = REL::Relocation<std::uintptr_t>{ REL::ID(id) }.address();
                if (a) vtables[vtableCount++] = a;
            } catch (...) {
            }
        }
    }
    void* root = vtableCount > 0 ? playerData3D() : nullptr;
    if (root) {
        if (root != g_headCacheRoot) {
            g_headCacheRoot = root;
            g_headCacheNode = nullptr;
            g_headCacheRetryTick = 0;
        }
        const ULONGLONG now = GetTickCount64();
        if (!g_headCacheNode && now >= g_headCacheRetryTick) {
            g_headCacheNode = findHeadNodeRaw(root, vtables, vtableCount);
            if (!g_headCacheNode) {
                g_headCacheRetryTick = now + 1000;
            } else if (g_config.diagnostics) {
                char line[128];
                std::snprintf(line, sizeof(line), "[bubbles] player head bone located at %p (root %p)",
                              g_headCacheNode, root);
                g_logger->info(line);
            }
        }
        float p[3]{};
        if (g_headCacheNode && readNodeWorldPos(g_headCacheNode, p)) {
            bool sane = true;
            if (feetOk) {
                const float dx = p[0] - feet[0], dy = p[1] - feet[1], dz = p[2] - feet[2];
                if (dx * dx + dy * dy + dz * dz > 12.25f) {   // > 3.5 m from player root: stale bone
                    sane = false;
                    g_headCacheNode = nullptr;
                    g_headCacheRetryTick = GetTickCount64() + 500;
                }
            }
            if (sane) {
                out[0] = p[0];
                out[1] = p[1];
                out[2] = p[2];
                return true;
            }
        }
    }
    if (feetOk) {
        out[0] = feet[0];
        out[1] = feet[1];
        out[2] = feet[2] + 1.48f;
        return true;
    }
    return false;
}

// The helmet light / headlamp: Starfield's authoritative player light toggle is the global bool at Address Library
// ID 897022 (0x145ED40C7 on 1.16.244, toggled by PlayerCharacter::ToggleHelmetLight ID 102919 and read by
// SetHelmetLight ID 102922). It stays accurate whether the player wears a spacesuit helmet, wears the Aquatic
// Rebreather, is bare-headed, or swims in first or third person. The animation graph bool bHelmetLightIsOn
// (actor +0x60 vfunc +0xA0, BSFixedString at ID 889180) only exists when a spacesuit helmet graph is active, so it
// is kept as a fallback if ID 897022 cannot be resolved (research/FINDINGS.md "Helmet light").
using GraphBoolFn = bool (*)(void* holder, const void* name, bool* out);

bool readLampGlobal(const void* addr, bool& value)
{
    __try {
        value = *static_cast<const volatile bool*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool readGraphBool(void* player, const void* name, bool& value)
{
    __try {
        auto* holder = static_cast<std::uint8_t*>(player) + 0x60;
        auto* vtbl = *reinterpret_cast<void***>(holder);
        auto fn = reinterpret_cast<GraphBoolFn>(vtbl[0xA0 / 8]);
        bool out = false;
        if (!fn(holder, name, &out)) return false;
        value = out;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool helmetLightOn()
{
    static const void* globalFlag = nullptr;
    static bool globalTried = false;
    static const void* graphName = nullptr;
    static bool graphTried = false;

    if (!globalTried) {
        globalTried = true;
        try {
            globalFlag = reinterpret_cast<const void*>(REL::Relocation<std::uintptr_t>{ REL::ID(897022) }.address());
        } catch (...) {
            g_logger->warn("[lamp] global lamp state unavailable (ID 897022): falling back to graph bool");
        }
    }
    if (!graphTried) {
        graphTried = true;
        try {
            graphName = reinterpret_cast<const void*>(REL::Relocation<std::uintptr_t>{ REL::ID(889180) }.address());
        } catch (...) {
            if (!globalFlag) {
                g_logger->warn("[lamp] helmet light unavailable (Address Library): lamp off");
            }
        }
    }

    bool globalOn = false;
    const bool haveGlobal = globalFlag && readLampGlobal(globalFlag, globalOn);
    bool graphOn = false;
    auto* player = RE::PlayerCharacter::GetSingleton();
    const bool haveGraph = player && graphName && readGraphBool(player, graphName, graphOn);
    if (!haveGlobal && !haveGraph) return false;

    const bool on = haveGlobal ? (globalOn || graphOn) : graphOn;
    static int last = -1;
    if (static_cast<int>(on) != last && g_config.diagnostics) {
        last = on;
        char line[128];
        std::snprintf(line, sizeof(line), "[lamp] helmet light %s (global=%d/%d graph=%d/%d)", on ? "on" : "off",
                      haveGlobal ? 1 : 0, globalOn ? 1 : 0, haveGraph ? 1 : 0, graphOn ? 1 : 0);
        g_logger->info(line);
    }
    return on;
}

// Fullscreen / 3D menus that replace the live world viewport (Inventory, Ship, Star Map, Skills, Powers, etc.)
// where SeaField's underwater shader & IMAD can switch to vanilla (default) or a darker aquatic theme (dark).
// Intentionally excludes live-world overlays (DataMenu Tab wheel, PauseMenu, HUDMenu, MonocleMenu scanner,
// PhotoModeMenu, WorkshopBuilderMenu, DialogueMenu, Console) so the live underwater world stays underwater behind
// them with no flash back to above-water air lighting.
RE::UI* getUiSingletonSafe()
{
    __try {
        return RE::UI::GetSingleton();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

bool callIsMenuOpenSafe(RE::UI* ui, const RE::BSFixedString* name)
{
    __try {
        return ui && name && ui->IsMenuOpen(*name);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

const char* activeFullscreenMenuName()
{
    static constexpr const char* kMenuNames[] = {
        "DataMenu",
        "InventoryMenu",
        "GalaxyStarMapMenu",
        "StarMapMenu",
        "MapMenu",
        "SpaceshipEditorMenu",
        "SpaceshipInfoMenu",
        "ShipCrewMenu",
        "ShipCrewAssignMenu",
        "ShipRefuelMenu",
        "WeaponGroupAssignmentMenu",
        "SkillsMenu",
        "PowersMenu",
        "StatusMenu",
        "MissionMenu",
        "BSMissionMenu",
        "MissionBoardMenu",
        "ContainerMenu",
        "BarterMenu",
        "ResearchMenu",
        "ArmorCraftingMenu",
        "WeaponsCraftingMenu",
        "DrugsCraftingMenu",
        "FoodCraftingMenu",
        "IndustrialCraftingMenu",
        "BookMenu",
        "DataSlateMenu",
        "TerminalMenu",
        "GenesisTerminalMenu",
        "ChargenMenu",
        "LooksMenu",
        "SecurityMenu",
        "PhotoGalleryMenu",
        "CreationsMenu",
        "LoadingMenu",
        "MainMenu",
    };
    static constexpr std::size_t kCount = sizeof(kMenuNames) / sizeof(kMenuNames[0]);

    RE::UI* ui = getUiSingletonSafe();
    if (!ui) return nullptr;

    static RE::BSFixedString cached[kCount];
    static bool initialized = false;
    if (!initialized) {
        initialized = true;
        try {
            for (std::size_t i = 0; i < kCount; ++i) {
                cached[i] = kMenuNames[i];
            }
        } catch (...) {
            return nullptr;
        }
    }
    for (std::size_t i = 0; i < kCount; ++i) {
        if (callIsMenuOpenSafe(ui, &cached[i])) {
            return kMenuNames[i];
        }
    }
    return nullptr;
}

// Water shader state for the render thread (render_fx.h).
void publishWaterView(float depth, bool dryInterior, float menuSuppress, float menuDark)
{
    const WaterProfile& wp = g_fx.profile;
    RenderFx::WaterView v;
    v.strength = g_fx.shaderPresence * (1.0f - menuSuppress);
    v.cameraDepth = (std::max)(0.0f, depth);
    v.playerOk = playerPosition(v.player);   // seabed samples must not land on the diver (render_fx.cpp)
    v.firstPerson = cameraIsFirstPerson();
    v.dryInterior = dryInterior;
    v.menuDark = menuDark;
    v.playerHeadOk = menuDark < 0.5f && v.strength > 0.0f && playerHeadPosition(v.playerHead, v.player, v.playerOk);
    v.helmetLight = menuDark < 0.5f && v.strength > 0.0f && helmetLightOn();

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
    v.causticsMode = g_fx.causticsMode;
    float skyWind[8]{};
    if (v.strength > 0.0f) {
        float strength = 0.0f, dir[2]{ 1.0f, 0.0f };
        if (currentWind(strength, dir)) {
            v.wind = strength;
            v.windDir[0] = dir[0];
            v.windDir[1] = dir[1];
        }
    }
    if (v.strength > 0.0f) {   // the planet: its fauna level and its endemic species (asked again only on a cell change)
        v.fauna = PlanetLife::faunaLevel(*g_logger);
        v.planet = PlanetLife::planetId();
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
    syncOxygenBar();
    const ULONGLONG now = GetTickCount64();
    const float dt = g_fx.lastFrame ? (std::min)(0.1f, (now - g_fx.lastFrame) / 1000.0f) : 0.016f;
    g_fx.lastFrame = now;

    // Periodically scan attached cells for sealed outpost hab interiors (dry volumes).
    float pPos[3]{};
    const bool pOk = playerPosition(pPos);
    DryVolumes::update(pPos, pOk);

    // Underwater only while the swim step keeps reporting (it stops when the player leaves the water).
    const bool fresh = now - g_cameraDepthTick.load(std::memory_order_relaxed) < 1000;
    float depth = fresh ? g_cameraDepth.load(std::memory_order_relaxed) : -1.0f;
    float directDepth = 0.0f, directWaterZ = 0.0f, camPos[3]{};
    const bool haveCam = directCameraDepth(directDepth, directWaterZ, camPos);
    if (haveCam) {   // also before the game counts the player as swimming, and inside submerged dry habs
        depth = directDepth;
        g_waterZ.store(directWaterZ, std::memory_order_relaxed);
    }
    const bool belowSurface = depth > g_config.startDepth;
    const bool camDry = belowSurface && haveCam && DryVolumes::contains(camPos, 0.25f, -0.15f, 0.15f);
    const bool under = belowSurface && !camDry;
    syncUnderwaterRain(belowSurface);

    if (g_config.waterProbe) {
        pollSunProbe();   // works anywhere, also out of water
    }
    pollUnderwaterSystems(fresh);

    const float step = g_config.fadePerSecond * dt;
    g_fx.presence = under ? (std::min)(1.0f, g_fx.presence + step) : (std::max)(0.0f, g_fx.presence - step);
    g_fx.shaderPresence =
        belowSurface ? (std::min)(1.0f, g_fx.shaderPresence + step) : (std::max)(0.0f, g_fx.shaderPresence - step);

    const char* menuName =
        ((belowSurface || g_fx.presence > 0.0f || g_fx.shaderPresence > 0.0f) &&
         g_config.menuStyle != UnderwaterFx::MenuStyle::kFull)
            ? activeFullscreenMenuName()
            : nullptr;
    const bool menuOpen = menuName != nullptr;
    if (menuOpen) {
        if (!g_fx.menuOpenSince) g_fx.menuOpenSince = now;
        const bool isDefault = g_config.menuStyle == UnderwaterFx::MenuStyle::kDefault;
        // Wait briefly (~140 ms) while Starfield finishes hiding/capturing the live world behind the menu
        // transition, preventing a flash of raw above-water air/sunset lighting; then blend smoothly.
        if (now - g_fx.menuOpenSince >= 140) {
            const float rate = isDefault ? 12.0f : 4.5f;
            g_fx.menuBlend = (std::min)(1.0f, g_fx.menuBlend + rate * dt);
        }
    } else {
        g_fx.menuOpenSince = 0;
        g_fx.menuBlend = 0.0f;   // snap back immediately on exit so returning to the world never flashes air
    }
    const float menuSuppress = (g_config.menuStyle == UnderwaterFx::MenuStyle::kDefault) ? g_fx.menuBlend : 0.0f;
    const float menuDark = (g_config.menuStyle == UnderwaterFx::MenuStyle::kDark) ? g_fx.menuBlend : 0.0f;
    if (g_config.diagnostics) {
        static const char* lastMenu = nullptr;
        if (menuName != lastMenu) {
            lastMenu = menuName;
            if (menuName) {
                g_logger->info(std::string("[fx] fullscreen menu open: ") + menuName +
                               (g_config.menuStyle == UnderwaterFx::MenuStyle::kDark ? " (dark water theme)"
                                                                                     : " (vanilla default)"));
            } else {
                g_logger->info("[fx] fullscreen menu closed");
            }
        }
    }

    publishWaterView(depth, camDry, menuSuppress, menuDark);
    if (belowSurface && now - g_fx.lastWaterCheck > 500) {
        g_fx.lastWaterCheck = now;
        if (g_config.waterProbe && under) {
            probeWater(currentWaterForm());
        }
        std::uint32_t id = currentWaterFormId();
        if (!id) id = g_directWaterId;   // not swimming yet (or inside a dry hab): the ocean water at the camera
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
    if (g_fx.presence <= 0.0f && !g_fx.instance) {
        return;   // dry or out of water, IMAD inactive
    }
    if (!resolveImod()) {
        return;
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
        static bool wasE = false;
        const bool eK = g_config.causticsKey > 0 && (GetAsyncKeyState(g_config.causticsKey) & 0x8000) != 0;
        if (eK && !wasE) {
            g_fx.causticsMode = (g_fx.causticsMode + 1) % 3;
            static const char* const names[3] = { "on", "on, no shadows", "off" };
            g_logger->info(std::string("[fx] seabed caustics: ") + names[g_fx.causticsMode]);
        }
        wasE = eK;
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

    const float imadScale = 1.0f - g_fx.menuBlend;
    float strength = g_fx.presence * imadScale;
    if (g_fx.optics) {
        writeFloats(g_fx.imad, g_fx.tintOffset, o.tint, 4);
        writeFloats(g_fx.imad, g_fx.fadeOffset, o.fade, 4);
    } else {
        strength = g_fx.presence * imadScale * (1.0f - o.brightness);   // darkness-only fallback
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
