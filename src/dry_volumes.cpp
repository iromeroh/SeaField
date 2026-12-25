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
constexpr std::uint64_t kWorkshopWaterCheckId = 73744;   // FUN_140F391C0 (+0x82B = jne after WaterAllowedAV check)
constexpr std::uint64_t kRefrHasKeywordId = 42794;   // TESObjectREFR::HasKeyword(refr, BGSKeyword*)
constexpr std::uint64_t kExtraKeywordsVtId = 398754;
constexpr std::uint64_t kExtraPrimitiveVtId = 398854;
constexpr std::uint64_t kPrimBoxVtId = 400550;
constexpr std::uint64_t kPrimCylinderVtId = 400558;
constexpr std::uint64_t kPrimSphereVtId = 400556;
constexpr std::uint64_t kPrimEllipsoidVtId = 400554;
constexpr std::uint64_t kCellVtId = 412984;
constexpr std::uint64_t kWorldSpaceVtId = 414098;

constexpr std::uint32_t kKwSealedEnv = 0x0023C7C7;       // ENV_SealedEnvironment
constexpr std::uint32_t kKwOutpostInterior = 0x001E4F40; // OutpostInteriorCollisionPrimitive
constexpr std::uint32_t kFormOutpostHabAspc = 0x00337EB5; // ASPC Ext_Int_Outpost_Hab
constexpr std::uint32_t kFormOutpostHabAopf = 0x0005BC28; // AOPF AudioOcclusionPrimitive_Occlude_000_Percent_OutpostHabs
constexpr std::uint32_t kFormAirlockAspc = 0x0013E3D5;    // ASPC Ext_Int_AirlockA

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
void* g_lastHitCell = nullptr;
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
    std::uintptr_t cellVt = 0;
    std::uintptr_t worldSpaceVt = 0;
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
    g_ids.cellVt = resolve(kCellVtId);
    g_ids.worldSpaceVt = resolve(kWorldSpaceVtId);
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

float volumeHalfZ(const DryVolumes::Volume& v)
{
    if (v.shape == DryVolumes::kCylinder) {
        const float rx = v.axisX[2] * v.half[0];
        const float ry = v.axisY[2] * v.half[1];
        return std::sqrt(rx * rx + ry * ry) + std::fabs(v.axisZ[2]) * v.half[2];
    }
    if (v.shape == DryVolumes::kSphere) {
        const float rx = v.axisX[2] * v.half[0];
        const float ry = v.axisY[2] * v.half[1];
        const float rz = v.axisZ[2] * v.half[2];
        return std::sqrt(rx * rx + ry * ry + rz * rz);
    }
    return std::fabs(v.axisX[2]) * v.half[0] + std::fabs(v.axisY[2]) * v.half[1] + std::fabs(v.axisZ[2]) * v.half[2];
}

// True when `lower` shares the horizontal footprint of `upper` and meets/overlaps it vertically (e.g. a room below
// a glass dome or co-located hex-hab primitives), without matching horizontally adjacent snapped modules.
bool stackedWithVolume(const DryVolumes::Volume& lower, const DryVolumes::Volume& upper)
{
    const float lhz = volumeHalfZ(lower);
    const float uhz = volumeHalfZ(upper);
    const float lBot = lower.center[2] - lhz, lTop = lower.center[2] + lhz;
    const float uBot = upper.center[2] - uhz, uTop = upper.center[2] + uhz;
    if (lTop < uBot - 0.35f || lBot > uTop + 0.35f) return false;

    const float dx = lower.center[0] - upper.center[0];
    const float dy = lower.center[1] - upper.center[1];
    const float dz = lower.center[2] - upper.center[2];
    const float lx = dx * upper.axisX[0] + dy * upper.axisX[1] + dz * upper.axisX[2];
    const float ly = dx * upper.axisY[0] + dy * upper.axisY[1] + dz * upper.axisY[2];
    const float hx = upper.half[0] + 0.25f;
    const float hy = upper.half[1] + 0.25f;
    if (upper.shape == DryVolumes::kCylinder || upper.shape == DryVolumes::kSphere) {
        const float nx = lx / hx;
        const float ny = ly / hy;
        return nx * nx + ny * ny <= 1.0f;
    }
    return std::fabs(lx) <= hx && std::fabs(ly) <= hy;
}

bool queryRawWaterHeight(void* cell, const float center[3], float& waterZ)
{
    if (!g_origWaterHeight || !cell) return false;
    __try {
        float pos[4] = { center[0], center[1], center[2], 0.0f };
        float h = 0.0f;
        void* water = nullptr;
        const std::uint64_t ok = g_origWaterHeight(cell, pos, &h, &water, 0.0f, 0, 0, nullptr);
        if ((ok & 0xFFu) == 0 || !std::isfinite(h) || h <= -9000.0f) return false;
        waterZ = h;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool pointInVolume(const DryVolumes::Volume& v, const float p[3], float xyMargin, float topZMargin, float botZMargin)
{
    const float dx = p[0] - v.center[0];
    const float dy = p[1] - v.center[1];
    const float dz = p[2] - v.center[2];
    const float maxM = (std::max)({ xyMargin, topZMargin, botZMargin, 0.0f });
    const float r = v.boundR + maxM;
    if (dx * dx + dy * dy + dz * dz > r * r) return false;
    const float lx = dx * v.axisX[0] + dy * v.axisX[1] + dz * v.axisX[2];
    const float ly = dx * v.axisY[0] + dy * v.axisY[1] + dz * v.axisY[2];
    const float lz = dx * v.axisZ[0] + dy * v.axisZ[1] + dz * v.axisZ[2];
    const float hx = (std::max)(0.05f, v.half[0] + xyMargin);
    const float hy = (std::max)(0.05f, v.half[1] + xyMargin);
    const float hzTop = (std::max)(0.05f, v.half[2] + topZMargin);
    const float hzBot = (std::max)(0.05f, v.half[2] + botZMargin);
    if (lz > hzTop || lz < -hzBot) return false;
    if (v.shape == DryVolumes::kCylinder) {
        const float u = lx / hx;
        const float w = ly / hy;
        return u * u + w * w <= 1.0f;
    }
    if (v.shape == DryVolumes::kSphere) {
        const float u = lx / hx;
        const float w = ly / hy;
        const float hz = lz >= 0.0f ? hzTop : hzBot;
        const float q = lz / hz;
        return u * u + w * w + q * q <= 1.0f;
    }
    return std::fabs(lx) <= hx && std::fabs(ly) <= hy;
}

bool pointInVolume(const DryVolumes::Volume& v, const float p[3], float margin)
{
    return pointInVolume(v, p, margin, margin, margin);
}

// Conservative test: returns true if volume `inner` lies completely inside `outer` (safe to prune from GPU list).
bool volumeContainedIn(const DryVolumes::Volume& inner, const DryVolumes::Volume& outer)
{
    if (inner.boundR > outer.boundR + 0.05f) return false;
    const float dx = inner.center[0] - outer.center[0];
    const float dy = inner.center[1] - outer.center[1];
    const float dz = inner.center[2] - outer.center[2];
    const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (dist + inner.boundR > outer.boundR + 0.08f) return false;

    const auto checkPt = [&](float ex, float ey, float ez) -> bool {
        const float pt[3] = {
            inner.center[0] + inner.axisX[0] * ex + inner.axisY[0] * ey + inner.axisZ[0] * ez,
            inner.center[1] + inner.axisX[1] * ex + inner.axisY[1] * ey + inner.axisZ[1] * ez,
            inner.center[2] + inner.axisX[2] * ex + inner.axisY[2] * ey + inner.axisZ[2] * ez,
        };
        return pointInVolume(outer, pt, 0.03f);
    };

    if (inner.shape == DryVolumes::kBox) {
        for (int sx = -1; sx <= 1; sx += 2) {
            for (int sy = -1; sy <= 1; sy += 2) {
                for (int sz = -1; sz <= 1; sz += 2) {
                    if (!checkPt(sx * inner.half[0], sy * inner.half[1], sz * inner.half[2])) return false;
                }
            }
        }
        return true;
    }
    // Cylinder / sphere: check 8 ring points on top & bottom caps (4 cardinal + 4 diagonal) plus poles.
    static constexpr float kRing[8][2] = {
        { 1.0f, 0.0f }, { -1.0f, 0.0f }, { 0.0f, 1.0f }, { 0.0f, -1.0f },
        { 0.70710678f, 0.70710678f }, { -0.70710678f, 0.70710678f },
        { 0.70710678f, -0.70710678f }, { -0.70710678f, -0.70710678f },
    };
    const float zScale = inner.shape == DryVolumes::kCylinder ? 1.0f : 0.70710678f;
    for (int sz = -1; sz <= 1; sz += 2) {
        if (!checkPt(0.0f, 0.0f, sz * inner.half[2])) return false;
        for (const auto& r : kRing) {
            if (!checkPt(r[0] * inner.half[0] * (inner.shape == DryVolumes::kSphere ? 0.70710678f : 1.0f),
                         r[1] * inner.half[1] * (inner.shape == DryVolumes::kSphere ? 0.70710678f : 1.0f),
                         sz * inner.half[2] * zScale)) {
                return false;
            }
        }
    }
    if (inner.shape == DryVolumes::kSphere) {
        for (const auto& r : kRing) {
            if (!checkPt(r[0] * inner.half[0], r[1] * inner.half[1], 0.0f)) return false;
        }
    }
    return true;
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

bool isValidCellPtr(void* p)
{
    if (!p || !g_ids.cellVt) return false;
    __try {
        return *reinterpret_cast<const std::uintptr_t*>(p) == g_ids.cellVt;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Find a cell's TESWorldSpace* (checking candidate offsets around +0x120) and extract its persistent/sky cells.
int gatherWorldCells(void* cell, void* out[8])
{
    int n = 0;
    if (!cell || !g_ids.cellVt || !g_ids.worldSpaceVt) return 0;
    __try {
        const auto* c = static_cast<const std::uint8_t*>(cell);
        const std::uint8_t* ws = nullptr;
        static constexpr std::size_t kWsOffsets[] = { 0x120, 0x118, 0x128, 0x110 };
        for (std::size_t off : kWsOffsets) {
            const auto* cand = *reinterpret_cast<const std::uint8_t* const*>(c + off);
            if (cand && *reinterpret_cast<const std::uintptr_t*>(cand) == g_ids.worldSpaceVt) {
                ws = cand;
                break;
            }
        }
        for (int hop = 0; ws && hop < 4 && n < 8; ++hop) {
            for (std::size_t poff : { static_cast<std::size_t>(0x1D8), static_cast<std::size_t>(0x0D8) }) {
                void* pcell = *reinterpret_cast<void* const*>(ws + poff);
                if (pcell && *reinterpret_cast<const std::uintptr_t*>(pcell) == g_ids.cellVt) {
                    out[n++] = pcell;
                }
            }
            const auto* parent = *reinterpret_cast<const std::uint8_t* const*>(ws + 0x1F0);
            if (!parent || parent == ws || *reinterpret_cast<const std::uintptr_t*>(parent) != g_ids.worldSpaceVt) {
                break;
            }
            ws = parent;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return n;
}

// Gather player's cell, worldspace persistent cell(s), and all loaded cells in the engine's cell registry
// (not restricted to GetWaterHeight's water-cell state mask, so outpost overlay / persistent cells are included).
int gatherAttachedCells(void* primaryCell, void* outCells[128], std::uint32_t* rawEntryCountOut = nullptr)
{
    int count = 0;
    const auto addUnique = [&](void* c) {
        if (!c || count >= 128) return;
        for (int i = 0; i < count; ++i) {
            if (outCells[i] == c) return;
        }
        outCells[count++] = c;
    };
    addUnique(primaryCell);
    if (g_attachedListAddr) {
        __try {
            const auto* mgr = *reinterpret_cast<const std::uint8_t* const*>(g_attachedListAddr);
            if (mgr) {
                const auto* list = mgr + 0x18;
                const std::uint32_t n = *reinterpret_cast<const std::uint32_t*>(list + 0x2C);
                if (rawEntryCountOut) *rawEntryCountOut = n;
                void* const* entries = *reinterpret_cast<void* const* const*>(list + 0x18);
                if (entries && n > 0 && n <= 2048) {
                    for (std::uint32_t i = 0; i < n && count < 120; ++i) {
                        const auto* e = static_cast<const std::uint8_t*>(entries[i]);
                        if (!e) continue;
                        void* cell = *reinterpret_cast<void* const*>(e + 0x30);
                        if (!cell || !isValidCellPtr(cell)) continue;
                        const std::uint8_t cellState = *(static_cast<const std::uint8_t*>(cell) + 0x4F);
                        if (cellState < 5) continue;   // kLoaded..kAttached (5..10)
                        addUnique(cell);
                    }
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    const int baseCount = count;
    for (int i = 0; i < baseCount && count < 128; ++i) {
        void* wcells[8]{};
        const int wn = gatherWorldCells(outCells[i], wcells);
        for (int k = 0; k < wn; ++k) addUnique(wcells[k]);
        if (wn > 0) break;
    }
    return count;
}

struct RawVolume
{
    DryVolumes::Volume vol;
    std::uint32_t baseId = 0;
    std::uint32_t formFlags = 0;
    float rz = 0.0f;
    bool fromKeyword = false;
};

struct SkippedPrim
{
    std::uint32_t baseId = 0;
    std::uint32_t formFlags = 0;
    std::uint32_t primType = 0;
    std::uintptr_t primVt = 0;
    float pos[3]{};
    float half[3]{};
    const char* reason = "";
};

constexpr int kMaxSkippedDiag = 16;

// Inspect a single TESObjectREFR inside its own SEH frame so one transient/invalid ref never aborts the cell scan.
bool inspectRefSafe(const void* refPtr, const float refPos[3], RawVolume& rvOut, SkippedPrim* skipOut, int& skipCount)
{
    __try {
        const auto* r = static_cast<const std::uint8_t*>(refPtr);
        if (!r) return false;

        // Quick distance cull before touching ExtraDataList (180 m radius around player).
        const float* loc = reinterpret_cast<const float*>(r + 0x8C);
        if (!std::isfinite(loc[0]) || !std::isfinite(loc[1]) || !std::isfinite(loc[2])) return false;
        const float dx = loc[0] - refPos[0];
        const float dy = loc[1] - refPos[1];
        const float dz = loc[2] - refPos[2];
        const float d2 = dx * dx + dy * dy + dz * dz;
        if (d2 > 180.0f * 180.0f) return false;

        const std::uint32_t formFlags = *reinterpret_cast<const std::uint32_t*>(r + 0x20);
        const bool nearbyDiag = d2 < 35.0f * 35.0f;

        const auto* edl = *reinterpret_cast<const std::uint8_t* const*>(r + 0xC8);
        if (!edl) return false;
        const auto* node = *reinterpret_cast<const std::uint8_t* const*>(edl + 0x08);
        if (!node) return false;

        const std::uint8_t* prim = nullptr;
        bool hasSealedKw = false;
        for (int guard = 0; node && guard < 64; ++guard) {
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
        if (!prim) return false;

        const auto* base = *reinterpret_cast<const std::uint8_t* const*>(r + 0x98);
        const std::uint32_t baseId = base ? *reinterpret_cast<const std::uint32_t*>(base + 0x28) : 0u;
        const std::uintptr_t pvt = *reinterpret_cast<const std::uintptr_t*>(prim);
        const std::uint32_t ptype = *reinterpret_cast<const std::uint32_t*>(prim + 0x08);
        const float* half = reinterpret_cast<const float*>(prim + 0x0C);

        const auto recordSkip = [&](const char* why) {
            if (!nearbyDiag || !skipOut || skipCount >= kMaxSkippedDiag) return;
            SkippedPrim& s = skipOut[skipCount++];
            s.baseId = baseId;
            s.formFlags = formFlags;
            s.primType = ptype;
            s.primVt = pvt;
            s.pos[0] = loc[0];
            s.pos[1] = loc[1];
            s.pos[2] = loc[2];
            s.half[0] = half[0];
            s.half[1] = half[1];
            s.half[2] = half[2];
            s.reason = why;
        };

        // Always skip deleted references (TESForm::formFlags bit 0x20). Note: we intentionally do NOT skip bit 0x800
        // (kDisabled) for outpost sealed-interior primitives — Starfield's Outpost system sets 0x800 on 00000021
        // CollisionMarker and airlock 0000573F/0013E3D5 volumes outside of Build Mode so actors can walk inside.
        if (formFlags & 0x20u) {
            recordSkip("deleted");
            return false;
        }

        // Also check native TESObjectREFR::HasKeyword (covers BGSKeywordForm_Component BFCB..BFCE on REFRs).
        if (!hasSealedKw && g_ids.hasKeyword) {
            if ((g_kwSealed && g_ids.hasKeyword(r, g_kwSealed)) ||
                (g_kwOutpostInt && g_ids.hasKeyword(r, g_kwOutpostInt))) {
                hasSealedKw = true;
            }
        }

        bool isHabFallback = false;
        if (!hasSealedKw) {
            if (baseId != kFormOutpostHabAspc && baseId != kFormOutpostHabAopf && baseId != kFormAirlockAspc) {
                recordSkip("noKw");
                return false;
            }
            isHabFallback = true;
        }

        std::uint32_t shape = DryVolumes::kBox;
        if (pvt == g_ids.cylVt || ptype == 7u) {
            shape = DryVolumes::kCylinder;
        } else if (pvt == g_ids.sphereVt || pvt == g_ids.ellipsoidVt || ptype == 2u || ptype == 5u) {
            shape = DryVolumes::kSphere;
        } else if (pvt != g_ids.boxVt && ptype != 1u) {
            recordSkip("badShape");
            return false;   // ignore lines / planes
        }

        if (!std::isfinite(half[0]) || !std::isfinite(half[1]) || !std::isfinite(half[2])) {
            recordSkip("nanHalf");
            return false;
        }
        if (half[0] < 0.1f || half[1] < 0.1f || half[2] < 0.1f || half[0] > 80.0f || half[1] > 80.0f ||
            half[2] > 40.0f) {
            recordSkip("badHalf");
            return false;
        }
        const std::uint16_t rawScale = *reinterpret_cast<const std::uint16_t*>(r + 0xD0);
        const float scale = (rawScale > 0 && rawScale != 100) ? (static_cast<float>(rawScale) / 100.0f) : 1.0f;
        const float* ang = reinterpret_cast<const float*>(r + 0x80);
        if (!std::isfinite(ang[0]) || !std::isfinite(ang[1]) || !std::isfinite(ang[2])) {
            recordSkip("nanAng");
            return false;
        }

        rvOut.fromKeyword = !isHabFallback;
        rvOut.baseId = baseId;
        rvOut.formFlags = formFlags;
        rvOut.rz = ang[2];
        rvOut.vol.center[0] = loc[0];
        rvOut.vol.center[1] = loc[1];
        rvOut.vol.center[2] = loc[2];
        rvOut.vol.half[0] = half[0] * scale;
        rvOut.vol.half[1] = half[1] * scale;
        rvOut.vol.half[2] = half[2] * scale;
        rvOut.vol.shape = shape;
        rvOut.vol.boundR = computeBoundR(rvOut.vol);
        buildAxes(ang[0], ang[1], ang[2], rvOut.vol.axisX, rvOut.vol.axisY, rvOut.vol.axisZ);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool readCellRefArray(void* cell, void* const*& refsOut, std::uint32_t& sizeOut)
{
    __try {
        const auto* c = static_cast<const std::uint8_t*>(cell);
        const std::uint32_t size = *reinterpret_cast<const std::uint32_t*>(c + 0x80);
        const std::uint32_t cap = *reinterpret_cast<const std::uint32_t*>(c + 0x84);
        void* const* refs = *reinterpret_cast<void* const* const*>(c + 0x88);
        if (!refs || size == 0 || size > cap || size > 65536) return false;
        refsOut = refs;
        sizeOut = size;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Scan a single cell's references array (+0x80: u32 size, u32 cap, TESObjectREFR** data).
int scanCellRaw(void* cell, const float refPos[3], RawVolume* out, int maxOut, SkippedPrim* skips, int& skipCount)
{
    void* const* refs = nullptr;
    std::uint32_t size = 0;
    if (!readCellRefArray(cell, refs, size)) return 0;

    int found = 0;
    for (std::uint32_t i = 0; i < size && found < maxOut; ++i) {
        RawVolume rv{};
        if (inspectRefSafe(refs[i], refPos, rv, skips, skipCount)) {
            out[found++] = rv;
        }
    }
    return found;
}

std::uint64_t hookedGetWaterHeight(void* cell, const float* pos, float* outHeight, void** outWater, float a5,
                                   std::uint8_t a6, std::uint8_t a7, void* spare)
{
    // Horizontal 0.25 m margin bridges curved dome rims and snapped doorway seams, while insetting the top Z cap by
    // -0.35 m keeps exterior hab roofs wet (vanilla XPRM tops reach the outer roof deck, well above interior ceilings).
    if (!g_bypassWaterHook && g_cfg.enabled && pos && DryVolumes::contains(pos, 0.25f, -0.35f, 0.20f)) {
        if (outHeight) *outHeight = -10000.0f;
        if (outWater) *outWater = nullptr;
        return 0;
    }
    return g_origWaterHeight(cell, pos, outHeight, outWater, a5, a6, a7, spare);
}

bool installUnderwaterBuildingPatch(Logger& logger)
{
    if (!g_cfg.allowUnderwaterBuilding) {
        logger.info("[outpost] underwater outpost building disabled in INI.");
        return true;
    }
    try {
        const std::uintptr_t fn = REL::Relocation<std::uintptr_t>{ REL::ID(kWorkshopWaterCheckId) }.address();
        auto* site = reinterpret_cast<std::uint8_t*>(fn + 0x82B);
        // Verify preceding `vucomiss xmm10, xmm0` (C4 C1 78 2E C2) + `jne +0x6FF` (0F 85 FF 06 00 00) -> 0x140F3A0F0.
        static constexpr std::uint8_t kExpected[11] = {
            0xC4, 0xC1, 0x78, 0x2E, 0xC2,
            0x0F, 0x85, 0xFF, 0x06, 0x00, 0x00,
        };
        if (std::memcmp(site - 5, kExpected, sizeof(kExpected)) != 0) {
            char line[180];
            std::snprintf(line, sizeof(line),
                          "[outpost] unexpected bytes at %p (%02X %02X %02X %02X %02X %02X): underwater building patch skipped",
                          static_cast<void*>(site), site[0], site[1], site[2], site[3], site[4], site[5]);
            logger.warn(line);
            return false;
        }
        // Replace `jne +0x6FF` (6 bytes) with `jmp +0x700; nop` (same target: skips IN_WATER rejection while
        // preserving WorkshopPlacementWaterOnlyAV checks handled before this branch).
        static constexpr std::uint8_t kPatch[6] = { 0xE9, 0x00, 0x07, 0x00, 0x00, 0x90 };
        DWORD old = 0;
        VirtualProtect(site, sizeof(kPatch), PAGE_EXECUTE_READWRITE, &old);
        std::memcpy(site, kPatch, sizeof(kPatch));
        VirtualProtect(site, sizeof(kPatch), old, &old);
        FlushInstructionCache(GetCurrentProcess(), site, sizeof(kPatch));
        char line[160];
        std::snprintf(line, sizeof(line), "[outpost] underwater outpost placement unlocked at %p",
                      static_cast<void*>(site));
        logger.info(line);
        return true;
    } catch (const std::exception& ex) {
        logger.error(std::string("[outpost] underwater building patch failed: ") + ex.what());
        return false;
    }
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
    installUnderwaterBuildingPatch(logger);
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
    g_lastHitCell = nullptr;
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

    void* cells[128]{};
    std::uint32_t rawEntries = 0;
    const int nCells = gatherAttachedCells(cell, cells, &rawEntries);
    static RawVolume raw[kMaxVolumes];
    SkippedPrim skips[kMaxSkippedDiag]{};
    int skipCount = 0;
    int total = 0;
    void* hitCell = nullptr;
    for (int i = 0; i < nCells && total < kMaxVolumes; ++i) {
        const int added = scanCellRaw(cells[i], refPos, raw + total, kMaxVolumes - total, skips, skipCount);
        if (added > 0 && !hitCell) hitCell = cells[i];
        total += added;
    }
    if (hitCell) g_lastHitCell = hitCell;

    // Keep keyworded volumes AND Ext_Int_Outpost_Hab / OutpostHabs AOPF volumes (hex habs have a smaller inscribed
    // cylinder with ENV_SealedEnvironment plus 3 rotated ASPC/AOPF boxes that cover the 6 corners). Redundant
    // duplicates and sub-volumes strictly contained inside a larger volume are pruned geometrically below.
    std::vector<RawVolume> built;
    built.reserve(static_cast<std::size_t>(total));
    for (int i = 0; i < total; ++i) {
        if (raw[i].fromKeyword) built.push_back(raw[i]);
    }
    for (int i = 0; i < total; ++i) {
        if (!raw[i].fromKeyword) built.push_back(raw[i]);
    }

    // Prune any sub-volume strictly contained inside a larger (or equal-sized earlier) volume.
    std::vector<Volume> pruned;
    std::vector<std::size_t> keptIdx;
    pruned.reserve(built.size());
    keptIdx.reserve(built.size());
    for (std::size_t i = 0; i < built.size(); ++i) {
        bool redundant = false;
        for (std::size_t j = 0; j < built.size(); ++j) {
            if (i == j) continue;
            if (built[j].vol.boundR < built[i].vol.boundR - 0.05f) continue;
            if (std::fabs(built[j].vol.boundR - built[i].vol.boundR) <= 0.05f && j > i) continue;
            if (volumeContainedIn(built[i].vol, built[j].vol)) {
                redundant = true;
                break;
            }
        }
        if (!redundant) {
            pruned.push_back(built[i].vol);
            keptIdx.push_back(i);
        }
    }

    // Keep only volumes that are completely underwater. Half-submerged habs have Starfield's own ocean surface mesh
    // slicing visibly through the room, so leaving them flooded keeps physics and underwater FX consistent with the
    // visible water plane. Dry-on-land habs are skipped too.
    int waterlineCount = 0;
    int aboveWaterCount = 0;
    if (g_origWaterHeight && !pruned.empty()) {
        constexpr float kRoofSubmergeMargin = 0.15f;   // keep roof/dome apex slightly below mean waterZ for waves
        const std::size_t n = pruned.size();
        std::vector<std::uint8_t> state(n, 0);   // 0 = fully submerged, 1 = straddles waterline, 2 = above/no water
        for (std::size_t i = 0; i < n; ++i) {
            const Volume& v = pruned[i];
            float wz = 0.0f;
            if (!queryRawWaterHeight(cell, v.center, wz)) {
                state[i] = 2;
                ++aboveWaterCount;
                continue;
            }
            const float hz = volumeHalfZ(v);
            const float botZ = v.center[2] - hz;
            const float topZ = v.center[2] + hz;
            if (botZ >= wz) {
                state[i] = 2;
                ++aboveWaterCount;
            } else if (topZ > wz - kRoofSubmergeMargin) {
                state[i] = 1;
                ++waterlineCount;
            }
        }
        // If a stacked upper volume (e.g. a glass dome or upper room share) straddles the waterline, keep any
        // directly overlapping lower volume in the same footprint flooded too.
        for (int pass = 0; pass < 4; ++pass) {
            bool changed = false;
            for (std::size_t i = 0; i < n; ++i) {
                if (state[i] != 0) continue;
                for (std::size_t j = 0; j < n; ++j) {
                    if (state[j] != 1) continue;
                    if (stackedWithVolume(pruned[i], pruned[j])) {
                        state[i] = 1;
                        ++waterlineCount;
                        changed = true;
                        break;
                    }
                }
            }
            if (!changed) break;
        }
        std::vector<Volume> submerged;
        std::vector<std::size_t> submergedIdx;
        submerged.reserve(n);
        submergedIdx.reserve(n);
        for (std::size_t i = 0; i < n; ++i) {
            if (state[i] == 0) {
                submerged.push_back(pruned[i]);
                submergedIdx.push_back(keptIdx[i]);
            }
        }
        pruned.swap(submerged);
        keptIdx.swap(submergedIdx);
    }

    const int count = static_cast<int>(pruned.size());
    AcquireSRWLockExclusive(&g_lock);
    g_volumes.swap(pruned);
    ReleaseSRWLockExclusive(&g_lock);

    if (count != g_lastLoggedCount && g_logger && (count > 0 || g_lastLoggedCount > 0)) {
        g_lastLoggedCount = count;
        char line[256];
        std::snprintf(line, sizeof(line),
                      "[dry] %d sealed hab volumes active (%zu pruned, %d waterline, %d above water) across %d cells",
                      count, built.size() - static_cast<std::size_t>(count) - static_cast<std::size_t>(waterlineCount) -
                                 static_cast<std::size_t>(aboveWaterCount),
                      waterlineCount, aboveWaterCount, nCells);
        g_logger->info(line);
        if (g_cfg.diagnostics) {
            const int logMax = (std::min)(count, 40);
            for (int i = 0; i < logMax; ++i) {
                const RawVolume& rv = built[keptIdx[static_cast<std::size_t>(i)]];
                const char shp = rv.vol.shape == kCylinder ? 'C' : (rv.vol.shape == kSphere ? 'S' : 'B');
                std::snprintf(line, sizeof(line),
                              "[dry]   #%d base=%08X %s %c pos=(%.1f,%.1f,%.1f) half=(%.2f,%.2f,%.2f) rz=%.2f flg=0x%X",
                              i, rv.baseId, rv.fromKeyword ? "kw" : "hab", shp,
                              rv.vol.center[0], rv.vol.center[1], rv.vol.center[2],
                              rv.vol.half[0], rv.vol.half[1], rv.vol.half[2], rv.rz, rv.formFlags);
                g_logger->info(line);
            }
            for (int i = 0; i < skipCount; ++i) {
                const SkippedPrim& s = skips[i];
                std::snprintf(line, sizeof(line),
                              "[dry-skip] base=%08X flg=0x%X ptype=%u vt=%p pos=(%.1f,%.1f,%.1f) half=(%.2f,%.2f,%.2f) why=%s",
                              s.baseId, s.formFlags, s.primType, reinterpret_cast<const void*>(s.primVt),
                              s.pos[0], s.pos[1], s.pos[2], s.half[0], s.half[1], s.half[2], s.reason);
                g_logger->info(line);
            }
        }
    }
}

bool DryVolumes::contains(const float worldPos[3], float margin)
{
    return contains(worldPos, margin, margin, margin);
}

bool DryVolumes::contains(const float worldPos[3], float xyMargin, float topZMargin, float botZMargin)
{
    if (!g_cfg.enabled || !worldPos) return false;
    AcquireSRWLockShared(&g_lock);
    bool inside = false;
    for (const Volume& v : g_volumes) {
        if (pointInVolume(v, worldPos, xyMargin, topZMargin, botZMargin)) {
            inside = true;
            break;
        }
    }
    ReleaseSRWLockShared(&g_lock);
    return inside;
}

bool DryVolumes::queryWaterHeight(void* cell, const float worldPos[3], float& outWaterZ)
{
    if (!worldPos) return false;
    if (!cell) {
        if (!readPlayerCell(cell) || !cell) return false;
    }
    return queryRawWaterHeight(cell, worldPos, outWaterZ);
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
