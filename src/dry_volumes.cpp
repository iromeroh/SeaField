#include "dry_volumes.h"

#include "RE/P/PlayerCharacter.h"
#include "RE/T/TESForm.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include <windows.h>

namespace
{
constexpr std::uint64_t kGetWaterHeightId = 62673;   // FUN_140AEEAB0
constexpr std::uint64_t kRefrHasKeywordId = 42794;   // TESObjectREFR::HasKeyword(refr, BGSKeyword*)
constexpr std::uint64_t kExtraKeywordsVtId = 398754;
constexpr std::uint64_t kExtraPrimitiveVtId = 398854;
constexpr std::uint64_t kPrimBoxVtId = 400550;
constexpr std::uint64_t kPrimCylinderVtId = 400558;
constexpr std::uint64_t kPrimSphereVtId = 400556;
constexpr std::uint64_t kPrimEllipsoidVtId = 400554;

constexpr std::uint32_t kKwSealedEnv = 0x0023C7C7;       // ENV_SealedEnvironment
constexpr std::uint32_t kKwOutpostInterior = 0x001E4F40; // OutpostInteriorCollisionPrimitive
constexpr std::uint32_t kFormOutpostHabAspc = 0x00337EB5; // ASPC Ext_Int_Outpost_Hab

constexpr int kMaxVolumes = 256;

using GetWaterHeightFn = std::uint64_t (*)(void* cell, const float* pos, float* outHeight, void** outWater, float a5,
                                           std::uint8_t a6, std::uint8_t a7, void* spare);
using HasKeywordFn = bool (*)(const void* refr, const void* keyword);

DryVolumes::Config g_cfg;
Logger* g_logger = nullptr;
GetWaterHeightFn g_origWaterHeight = nullptr;
std::uintptr_t g_attachedListAddr = 0;

SRWLOCK g_lock = SRWLOCK_INIT;
std::vector<DryVolumes::Volume> g_volumes;
void* g_lastCell = nullptr;
ULONGLONG g_lastScanTick = 0;
int g_lastLoggedCount = -1;

thread_local bool g_bypassWaterHook = false;

struct ResolvedIds
{
    bool done = false;
    std::uintptr_t extraKeywordsVt = 0;
    std::uintptr_t extraPrimitiveVt = 0;
    std::uintptr_t boxVt = 0;
    std::uintptr_t cylVt = 0;
    std::uintptr_t sphereVt = 0;
    std::uintptr_t ellipsoidVt = 0;
    HasKeywordFn hasKeyword = nullptr;
};
ResolvedIds g_ids;
const void* g_kwSealed = nullptr;
const void* g_kwOutpostInt = nullptr;

void resolveIds()
{
    if (g_ids.done) return;
    g_ids.done = true;
    const auto resolve = [](std::uint64_t id) -> std::uintptr_t {
        try {
            return REL::Relocation<std::uintptr_t>{ REL::ID(id) }.address();
        } catch (...) {
            return 0;
        }
    };
    g_ids.extraKeywordsVt = resolve(kExtraKeywordsVtId);
    g_ids.extraPrimitiveVt = resolve(kExtraPrimitiveVtId);
    g_ids.boxVt = resolve(kPrimBoxVtId);
    g_ids.cylVt = resolve(kPrimCylinderVtId);
    g_ids.sphereVt = resolve(kPrimSphereVtId);
    g_ids.ellipsoidVt = resolve(kPrimEllipsoidVtId);
    g_ids.hasKeyword = reinterpret_cast<HasKeywordFn>(resolve(kRefrHasKeywordId));
}

float computeBoundR(const DryVolumes::Volume& v)
{
    if (v.shape == DryVolumes::kCylinder) {
        const float rxy = (std::max)(v.half[0], v.half[1]);
        return std::sqrt(rxy * rxy + v.half[2] * v.half[2]);
    }
    if (v.shape == DryVolumes::kSphere) {
        return (std::max)({ v.half[0], v.half[1], v.half[2] });
    }
    return std::sqrt(v.half[0] * v.half[0] + v.half[1] * v.half[1] + v.half[2] * v.half[2]);
}

bool pointInVolume(const DryVolumes::Volume& v, const float p[3], float margin)
{
    const float dx = p[0] - v.center[0];
    const float dy = p[1] - v.center[1];
    const float dz = p[2] - v.center[2];
    const float r = v.boundR + margin;
    if (dx * dx + dy * dy + dz * dz > r * r) return false;
    const float lx = dx * v.axisX[0] + dy * v.axisX[1] + dz * v.axisX[2];
    const float ly = dx * v.axisY[0] + dy * v.axisY[1] + dz * v.axisY[2];
    const float lz = dx * v.axisZ[0] + dy * v.axisZ[1] + dz * v.axisZ[2];
    const float hx = (std::max)(0.05f, v.half[0] + margin);
    const float hy = (std::max)(0.05f, v.half[1] + margin);
    const float hz = (std::max)(0.05f, v.half[2] + margin);
    if (v.shape == DryVolumes::kCylinder) {
        if (std::fabs(lz) > hz) return false;
        const float u = lx / hx;
        const float w = ly / hy;
        return u * u + w * w <= 1.0f;
    }
    if (v.shape == DryVolumes::kSphere) {
        const float u = lx / hx;
        const float w = ly / hy;
        const float q = lz / hz;
        return u * u + w * w + q * q <= 1.0f;
    }
    return std::fabs(lx) <= hx && std::fabs(ly) <= hy && std::fabs(lz) <= hz;
}

// Conservative test: returns true if volume `inner` lies completely inside `outer` (safe to prune from GPU list).
bool volumeContainedIn(const DryVolumes::Volume& inner, const DryVolumes::Volume& outer)
{
    if (inner.boundR > outer.boundR + 0.05f) return false;
    const float dx = inner.center[0] - outer.center[0];
    const float dy = inner.center[1] - outer.center[1];
    const float dz = inner.center[2] - outer.center[2];
    const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (dist + inner.boundR <= outer.boundR - 0.05f) {
        // Check all 8 extreme corners (or cylinder top/bottom 8 ring points) of `inner` against `outer`.
        for (int sx = -1; sx <= 1; sx += 2) {
            for (int sy = -1; sy <= 1; sy += 2) {
                for (int sz = -1; sz <= 1; sz += 2) {
                    const float k = inner.shape == DryVolumes::kBox ? 1.0f : 0.70710678f;
                    const float ex = sx * inner.half[0] * k;
                    const float ey = sy * inner.half[1] * k;
                    const float ez = sz * inner.half[2];
                    const float pt[3] = {
                        inner.center[0] + inner.axisX[0] * ex + inner.axisY[0] * ey + inner.axisZ[0] * ez,
                        inner.center[1] + inner.axisX[1] * ex + inner.axisY[1] * ey + inner.axisZ[1] * ez,
                        inner.center[2] + inner.axisX[2] * ex + inner.axisY[2] * ey + inner.axisZ[2] * ez,
                    };
                    if (!pointInVolume(outer, pt, 0.02f)) return false;
                }
            }
        }
        return true;
    }
    return false;
}

// Starfield Euler convention: R = Rx(-rx) * Ry(-ry) * Rz(-rz), columns = local X, Y, Z axes in world space.
void buildAxes(float rx, float ry, float rz, float ax[3], float ay[3], float az[3])
{
    const float cx = std::cos(-rx), sx = std::sin(-rx);
    const float cy = std::cos(-ry), sy = std::sin(-ry);
    const float cz = std::cos(-rz), sz = std::sin(-rz);
    // Rx(-rx) * Ry(-ry) * Rz(-rz)
    ax[0] = cy * cz;
    ax[1] = sx * sy * cz + cx * sz;
    ax[2] = -cx * sy * cz + sx * sz;

    ay[0] = -cy * sz;
    ay[1] = -sx * sy * sz + cx * cz;
    ay[2] = cx * sy * sz + sx * cz;

    az[0] = sy;
    az[1] = -sx * cy;
    az[2] = cx * cy;
}

bool readPlayerCell(void*& cellOut)
{
    __try {
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!player) return false;
        cellOut = *reinterpret_cast<void* const*>(reinterpret_cast<const std::uint8_t*>(player) + 0xB0);
        return cellOut != nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        cellOut = nullptr;
        return false;
    }
}

// Gather player's cell plus any other attached exterior cells (from GetWaterHeight's attached-cell registry).
int gatherAttachedCells(void* primaryCell, void* outCells[64])
{
    int count = 0;
    const auto addUnique = [&](void* c) {
        if (!c || count >= 64) return;
        for (int i = 0; i < count; ++i) {
            if (outCells[i] == c) return;
        }
        outCells[count++] = c;
    };
    addUnique(primaryCell);
    if (!g_attachedListAddr) return count;
    __try {
        const auto* mgr = *reinterpret_cast<const std::uint8_t* const*>(g_attachedListAddr);
        if (!mgr) return count;
        const auto* list = mgr + 0x18;
        const std::uint32_t n = *reinterpret_cast<const std::uint32_t*>(list + 0x2C);
        void* const* entries = *reinterpret_cast<void* const* const*>(list + 0x18);
        if (!entries || n == 0 || n > 2048) return count;
        for (std::uint32_t i = 0; i < n && count < 64; ++i) {
            const auto* e = static_cast<const std::uint8_t*>(entries[i]);
            if (!e) continue;
            const std::uint32_t state = *reinterpret_cast<const std::uint32_t*>(e + 0x14);
            // Match GetWaterHeight's exact filter: ((state & 0x70000000) + 0xD0000000) & 0xEFFFFFFF == 0
            if ((((state & 0x70000000u) + 0xD0000000u) & 0xEFFFFFFFu) != 0) continue;
            void* cell = *reinterpret_cast<void* const*>(e + 0x30);
            if (!cell) continue;
            const std::uint8_t cellState = *(static_cast<const std::uint8_t*>(cell) + 0x4F);
            if (cellState != 10) continue;   // kAttached
            addUnique(cell);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return count;
}

struct RawVolume
{
    DryVolumes::Volume vol;
    bool fromKeyword = false;
};

// Scan a single cell's references array (+0x80: u32 size, u32 cap, TESObjectREFR** data) in SEH.
int scanCellRaw(void* cell, const float refPos[3], RawVolume* out, int maxOut)
{
    int found = 0;
    __try {
        const auto* c = static_cast<const std::uint8_t*>(cell);
        const std::uint32_t size = *reinterpret_cast<const std::uint32_t*>(c + 0x80);
        const std::uint32_t cap = *reinterpret_cast<const std::uint32_t*>(c + 0x84);
        void* const* refs = *reinterpret_cast<void* const* const*>(c + 0x88);
        if (!refs || size == 0 || size > cap || size > 65536) return 0;

        for (std::uint32_t i = 0; i < size && found < maxOut; ++i) {
            const auto* r = static_cast<const std::uint8_t*>(refs[i]);
            if (!r) continue;
            // Skip deleted (0x20) or disabled (0x800) references (TESForm::formFlags at +0x20).
            const std::uint32_t formFlags = *reinterpret_cast<const std::uint32_t*>(r + 0x20);
            if (formFlags & 0x820u) continue;

            // Quick distance cull before touching ExtraDataList (180 m radius around player).
            const float* loc = reinterpret_cast<const float*>(r + 0x8C);
            if (!std::isfinite(loc[0]) || !std::isfinite(loc[1]) || !std::isfinite(loc[2])) continue;
            const float dx = loc[0] - refPos[0];
            const float dy = loc[1] - refPos[1];
            const float dz = loc[2] - refPos[2];
            if (dx * dx + dy * dy + dz * dz > 180.0f * 180.0f) continue;

            const auto* edl = *reinterpret_cast<const std::uint8_t* const*>(r + 0xC8);
            if (!edl) continue;
            const auto* node = *reinterpret_cast<const std::uint8_t* const*>(edl + 0x08);
            if (!node) continue;

            const std::uint8_t* prim = nullptr;
            bool hasSealedKw = false;
            for (int guard = 0; node && guard < 48; ++guard) {
                const std::uintptr_t vt = *reinterpret_cast<const std::uintptr_t*>(node);
                if (vt == g_ids.extraPrimitiveVt) {
                    prim = *reinterpret_cast<const std::uint8_t* const*>(node + 0x18);
                } else if (vt == g_ids.extraKeywordsVt) {
                    const std::uint32_t kwCount = *reinterpret_cast<const std::uint32_t*>(node + 0x18);
                    const auto* entries = *reinterpret_cast<const std::uint8_t* const*>(node + 0x20);
                    if (entries && kwCount > 0 && kwCount <= 64) {
                        for (std::uint32_t k = 0; k < kwCount; ++k) {
                            const std::uintptr_t raw = *reinterpret_cast<const std::uintptr_t*>(entries + 16ull * k);
                            if (!raw || (raw & 1u)) continue;
                            const std::uint32_t kwId = *reinterpret_cast<const std::uint32_t*>(raw + 0x28);
                            if (kwId == kKwSealedEnv || kwId == kKwOutpostInterior) {
                                hasSealedKw = true;
                                break;
                            }
                        }
                    }
                }
                node = *reinterpret_cast<const std::uint8_t* const*>(node + 0x08);
            }
            if (!prim) continue;

            // Also check native TESObjectREFR::HasKeyword (covers BGSKeywordForm_Component BFCB..BFCE on REFRs).
            if (!hasSealedKw && g_ids.hasKeyword) {
                if ((g_kwSealed && g_ids.hasKeyword(r, g_kwSealed)) ||
                    (g_kwOutpostInt && g_ids.hasKeyword(r, g_kwOutpostInt))) {
                    hasSealedKw = true;
                }
            }

            bool isAspcFallback = false;
            if (!hasSealedKw) {
                const auto* base = *reinterpret_cast<const std::uint8_t* const*>(r + 0x98);
                if (!base) continue;
                const std::uint32_t baseId = *reinterpret_cast<const std::uint32_t*>(base + 0x28);
                if (baseId != kFormOutpostHabAspc) continue;
                isAspcFallback = true;
            }

            const std::uintptr_t pvt = *reinterpret_cast<const std::uintptr_t*>(prim);
            std::uint32_t shape = DryVolumes::kBox;
            if (pvt == g_ids.cylVt) {
                shape = DryVolumes::kCylinder;
            } else if (pvt == g_ids.sphereVt || pvt == g_ids.ellipsoidVt) {
                shape = DryVolumes::kSphere;
            } else if (pvt != g_ids.boxVt) {
                continue;   // ignore lines / planes
            }

            const float* half = reinterpret_cast<const float*>(prim + 0x0C);
            if (!std::isfinite(half[0]) || !std::isfinite(half[1]) || !std::isfinite(half[2])) continue;
            if (half[0] < 0.1f || half[1] < 0.1f || half[2] < 0.1f || half[0] > 80.0f || half[1] > 80.0f ||
                half[2] > 40.0f) {
                continue;
            }
            const std::uint16_t rawScale = *reinterpret_cast<const std::uint16_t*>(r + 0xD0);
            const float scale = (rawScale > 0 && rawScale != 100) ? (static_cast<float>(rawScale) / 100.0f) : 1.0f;
            const float* ang = reinterpret_cast<const float*>(r + 0x80);
            if (!std::isfinite(ang[0]) || !std::isfinite(ang[1]) || !std::isfinite(ang[2])) continue;

            RawVolume& rv = out[found++];
            rv.fromKeyword = !isAspcFallback;
            rv.vol.center[0] = loc[0];
            rv.vol.center[1] = loc[1];
            rv.vol.center[2] = loc[2];
            rv.vol.half[0] = half[0] * scale;
            rv.vol.half[1] = half[1] * scale;
            rv.vol.half[2] = half[2] * scale;
            rv.vol.shape = shape;
            rv.vol.boundR = computeBoundR(rv.vol);
            buildAxes(ang[0], ang[1], ang[2], rv.vol.axisX, rv.vol.axisY, rv.vol.axisZ);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return found;
}

std::uint64_t hookedGetWaterHeight(void* cell, const float* pos, float* outHeight, void** outWater, float a5,
                                   std::uint8_t a6, std::uint8_t a7, void* spare)
{
    // Small 0.28 m margin bridges curved dome rims and snapped doorway seams without letting water clip inside.
    if (!g_bypassWaterHook && g_cfg.enabled && pos && DryVolumes::contains(pos, 0.28f)) {
        if (outHeight) *outHeight = -10000.0f;
        if (outWater) *outWater = nullptr;
        return 0;
    }
    return g_origWaterHeight(cell, pos, outHeight, outWater, a5, a6, a7, spare);
}
}

DryVolumes::ScopedBypass::ScopedBypass() : prev(g_bypassWaterHook)
{
    g_bypassWaterHook = true;
}

DryVolumes::ScopedBypass::~ScopedBypass()
{
    g_bypassWaterHook = prev;
}

void DryVolumes::configure(const Config& config)
{
    g_cfg = config;
}

const DryVolumes::Config& DryVolumes::config()
{
    return g_cfg;
}

bool DryVolumes::install(const SFSEInterface* sfse, Logger& logger)
{
    g_logger = &logger;
    resolveIds();
    if (!g_cfg.enabled) {
        logger.info("[dry] dry hab interiors disabled in INI.");
        return true;
    }
    try {
        const std::uintptr_t target = REL::Relocation<std::uintptr_t>{ REL::ID(kGetWaterHeightId) }.address();
        auto* fn = reinterpret_cast<std::uint8_t*>(target);

        // Locate GetWaterHeight's attached-cell registry global at +0xA6 (`48 8B 35 <rel32>`).
        if (fn[0xA6] == 0x48 && fn[0xA7] == 0x8B && fn[0xA8] == 0x35) {
            std::int32_t disp = 0;
            std::memcpy(&disp, fn + 0xA9, 4);
            g_attachedListAddr = target + 0xAD + disp;
        }

        // Verify exact 5-byte RIP-independent prologue (`mov [rsp+10h], rbx` = 48 89 5C 24 10).
        static constexpr std::uint8_t kExpected[5] = { 0x48, 0x89, 0x5C, 0x24, 0x10 };
        if (std::memcmp(fn, kExpected, 5) != 0) {
            char line[160];
            std::snprintf(line, sizeof(line),
                          "[dry] unexpected GetWaterHeight prologue (%02X %02X %02X %02X %02X): hook skipped",
                          fn[0], fn[1], fn[2], fn[3], fn[4]);
            logger.warn(line);
            return false;
        }

        auto* tramp = static_cast<SFSETrampolineInterface*>(sfse->QueryInterface(kInterface_Trampoline));
        if (!tramp || !tramp->AllocateFromBranchPool) {
            logger.warn("[dry] SFSE trampoline unavailable: dry hab hook skipped");
            return false;
        }
        // 14 bytes incoming abs jump + 19 bytes outgoing trampoline (5 orig bytes + 14-byte abs jump to target+5)
        auto* pool = static_cast<std::uint8_t*>(tramp->AllocateFromBranchPool(sfse->GetPluginHandle(), 33));
        if (!pool) {
            logger.warn("[dry] branch pool exhausted: dry hab hook skipped");
            return false;
        }
        const std::int64_t rel = reinterpret_cast<std::intptr_t>(pool) - reinterpret_cast<std::intptr_t>(fn + 5);
        if (rel < INT32_MIN || rel > INT32_MAX) {
            logger.warn("[dry] branch stub out of rel32 range: dry hab hook skipped");
            return false;
        }

        // Incoming stub at pool + 0: jmp qword ptr [rip+0]; <hookedGetWaterHeight>
        const std::uint8_t jmpAbs[6] = { 0xFF, 0x25, 0, 0, 0, 0 };
        const std::uintptr_t hookAddr = reinterpret_cast<std::uintptr_t>(&hookedGetWaterHeight);
        std::memcpy(pool, jmpAbs, 6);
        std::memcpy(pool + 6, &hookAddr, 8);

        // Outgoing trampoline at pool + 14: original 5 bytes + jmp qword ptr [rip+0]; <target + 5>
        auto* origStub = pool + 14;
        const std::uintptr_t resumeAddr = target + 5;
        std::memcpy(origStub, kExpected, 5);
        std::memcpy(origStub + 5, jmpAbs, 6);
        std::memcpy(origStub + 11, &resumeAddr, 8);
        g_origWaterHeight = reinterpret_cast<GetWaterHeightFn>(origStub);

        DWORD old = 0;
        VirtualProtect(fn, 5, PAGE_EXECUTE_READWRITE, &old);
        fn[0] = 0xE9;
        const std::int32_t rel32 = static_cast<std::int32_t>(rel);
        std::memcpy(fn + 1, &rel32, 4);
        VirtualProtect(fn, 5, old, &old);
        FlushInstructionCache(GetCurrentProcess(), fn, 5);
        FlushInstructionCache(GetCurrentProcess(), pool, 33);

        char line[160];
        std::snprintf(line, sizeof(line), "[dry] GetWaterHeight hooked at %p (attached cells %s)",
                      static_cast<void*>(fn), g_attachedListAddr ? "ok" : "parent-only");
        logger.info(line);
        return true;
    } catch (const std::exception& ex) {
        logger.error(std::string("[dry] hook failed: ") + ex.what());
        return false;
    }
}

void DryVolumes::onGameLoad()
{
    AcquireSRWLockExclusive(&g_lock);
    g_volumes.clear();
    g_lastCell = nullptr;
    g_lastScanTick = 0;
    g_lastLoggedCount = -1;
    ReleaseSRWLockExclusive(&g_lock);
}

void DryVolumes::update(const float refPos[3], bool refOk)
{
    if (!g_cfg.enabled || !refOk || !g_ids.extraPrimitiveVt) return;
    if (!g_kwSealed) g_kwSealed = RE::TESForm::LookupByID(kKwSealedEnv);
    if (!g_kwOutpostInt) g_kwOutpostInt = RE::TESForm::LookupByID(kKwOutpostInterior);
    void* cell = nullptr;
    if (!readPlayerCell(cell)) return;
    const ULONGLONG now = GetTickCount64();
    if (cell == g_lastCell && now - g_lastScanTick < 750) return;
    g_lastCell = cell;
    g_lastScanTick = now;

    void* cells[64]{};
    const int nCells = gatherAttachedCells(cell, cells);
    static RawVolume raw[kMaxVolumes];
    int total = 0;
    for (int i = 0; i < nCells && total < kMaxVolumes; ++i) {
        total += scanCellRaw(cells[i], refPos, raw + total, kMaxVolumes - total);
    }

    std::vector<Volume> built;
    built.reserve(static_cast<std::size_t>(total));
    // Keyworded ENV_SealedEnvironment / OutpostInteriorCollisionPrimitive volumes first.
    for (int i = 0; i < total; ++i) {
        if (raw[i].fromKeyword) built.push_back(raw[i].vol);
    }
    const std::size_t keywordedCount = built.size();
    // ASPC Ext_Int_Outpost_Hab fallback only where not already covered by a keyworded volume (never collapse
    // overlapping rotated ASPC boxes against each other, since hex habs use 3 boxes sharing the same center).
    for (int i = 0; i < total; ++i) {
        if (raw[i].fromKeyword) continue;
        bool covered = false;
        for (std::size_t j = 0; j < keywordedCount; ++j) {
            if (pointInVolume(built[j], raw[i].vol.center, 0.25f)) {
                covered = true;
                break;
            }
        }
        if (!covered) built.push_back(raw[i].vol);
    }

    // Prune any sub-volume strictly contained inside a larger volume (reduces GPU volume loops significantly).
    std::vector<Volume> pruned;
    pruned.reserve(built.size());
    for (std::size_t i = 0; i < built.size(); ++i) {
        bool redundant = false;
        for (std::size_t j = 0; j < built.size(); ++j) {
            if (i == j) continue;
            if (built[j].boundR < built[i].boundR) continue;
            if (built[j].boundR == built[i].boundR && j > i) continue;
            if (volumeContainedIn(built[i], built[j])) {
                redundant = true;
                break;
            }
        }
        if (!redundant) pruned.push_back(built[i]);
    }

    const int count = static_cast<int>(pruned.size());
    AcquireSRWLockExclusive(&g_lock);
    g_volumes.swap(pruned);
    ReleaseSRWLockExclusive(&g_lock);

    if (count != g_lastLoggedCount && g_logger && (count > 0 || g_lastLoggedCount > 0)) {
        g_lastLoggedCount = count;
        char line[180];
        std::snprintf(line, sizeof(line), "[dry] %d sealed hab volumes active (%zu pruned) across %d attached cells",
                      count, built.size() - static_cast<std::size_t>(count), nCells);
        g_logger->info(line);
    }
}

bool DryVolumes::contains(const float worldPos[3], float margin)
{
    if (!g_cfg.enabled || !worldPos) return false;
    AcquireSRWLockShared(&g_lock);
    bool inside = false;
    for (const Volume& v : g_volumes) {
        if (pointInVolume(v, worldPos, margin)) {
            inside = true;
            break;
        }
    }
    ReleaseSRWLockShared(&g_lock);
    return inside;
}

int DryVolumes::snapshotForGpu(const float camPos[3], const float camFwd[3], GpuVolume* out, int max,
                               float maxDistance)
{
    if (!g_cfg.enabled || !out || max <= 0) return 0;
    const int limit = (std::min)(max, kMaxGpu);

    struct Cand
    {
        Volume v;
        bool hasCam;
        float sortKey;
    };
    static thread_local std::vector<Cand> cands;
    cands.clear();

    AcquireSRWLockShared(&g_lock);
    for (const Volume& v : g_volumes) {
        const float dx = v.center[0] - camPos[0];
        const float dy = v.center[1] - camPos[1];
        const float dz = v.center[2] - camPos[2];
        const float r = v.boundR;
        const float d2 = dx * dx + dy * dy + dz * dz;
        const float reach = maxDistance + r;
        if (d2 > reach * reach) continue;
        // Frustum half-space cull: skip volumes completely behind the camera (never intersected by forward view rays).
        const float along = dx * camFwd[0] + dy * camFwd[1] + dz * camFwd[2];
        if (along < -(r + 0.5f)) continue;
        const bool hasCam = pointInVolume(v, camPos, 0.35f);
        // Put camera-containing volumes FIRST (largest radius first) so dryExitDist finishes in 1 iteration for
        // interior pixels; then sort remaining forward volumes nearest-first.
        const float key = hasCam ? -r : (std::max)(0.0f, std::sqrt(d2) - r);
        cands.push_back({ v, hasCam, key });
    }
    ReleaseSRWLockShared(&g_lock);

    std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) {
        if (a.hasCam != b.hasCam) return a.hasCam > b.hasCam;
        return a.sortKey < b.sortKey;
    });
    if (static_cast<int>(cands.size()) > limit) {
        cands.resize(static_cast<std::size_t>(limit));
    }

    int n = 0;
    for (const Cand& c : cands) {
        GpuVolume& g = out[n++];
        g.centerType[0] = c.v.center[0] - camPos[0];
        g.centerType[1] = c.v.center[1] - camPos[1];
        g.centerType[2] = c.v.center[2] - camPos[2];
        g.centerType[3] = static_cast<float>(c.v.shape);
        g.axisXHalf[0] = c.v.axisX[0];
        g.axisXHalf[1] = c.v.axisX[1];
        g.axisXHalf[2] = c.v.axisX[2];
        g.axisXHalf[3] = c.v.half[0];
        g.axisYHalf[0] = c.v.axisY[0];
        g.axisYHalf[1] = c.v.axisY[1];
        g.axisYHalf[2] = c.v.axisY[2];
        g.axisYHalf[3] = c.v.half[1];
        g.axisZHalf[0] = c.v.axisZ[0];
        g.axisZHalf[1] = c.v.axisZ[1];
        g.axisZHalf[2] = c.v.axisZ[2];
        g.axisZHalf[3] = c.v.half[2];
    }
    return n;
}
