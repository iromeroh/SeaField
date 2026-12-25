#pragma once

// Dry interior volumes for submerged outpost habs (vanilla and modded).
// Scans attached cells for TESObjectREFRs carrying ExtraPrimitive (XPRM) tagged with Starfield's own
// ENV_SealedEnvironment (0x0023C7C7) or OutpostInteriorCollisionPrimitive (0x001E4F40) keywords (plus
// ASPC Ext_Int_Outpost_Hab 0x00337EB5 fallback), hooks GetWaterHeight so actors walk and breathe normally inside
// submerged habs, and publishes nearby volumes (oriented boxes, cylinders, spheres) for RenderFx glass-dome masking
// and marine-life exclusion.
#include "logger.h"

#include "sfse/PluginAPI.h"

#include <cstdint>

namespace DryVolumes
{
enum Shape : std::uint32_t
{
    kBox = 0,
    kCylinder = 1,
    kSphere = 2,
};

struct Config
{
    bool enabled{ true };
    bool allowUnderwaterBuilding{ true };   // unlock Outpost Beacon & module placement underwater (skip IN_WATER)
    bool diagnostics{ false };
};

// CPU + GPU representation (world-space; converted to camera-relative on upload).
struct Volume
{
    float center[3]{};
    float axisX[3]{ 1.0f, 0.0f, 0.0f };
    float axisY[3]{ 0.0f, 1.0f, 0.0f };
    float axisZ[3]{ 0.0f, 0.0f, 1.0f };
    float half[3]{};
    float boundR{ 0.0f };   // bounding sphere radius (m)
    std::uint32_t shape{ kBox };
};

// Packed GPU instance (64 bytes = 4 float4s; matches HLSL struct DryVol).
struct GpuVolume
{
    float centerType[4];   // xyz camera-relative center (m), w shape (0=box, 1=cylinder, 2=sphere)
    float axisXHalf[4];    // xyz local X axis in world space, w half-extent X (m)
    float axisYHalf[4];    // xyz local Y axis in world space, w half-extent Y (m)
    float axisZHalf[4];    // xyz local Z axis in world space, w half-extent Z (m)
};

constexpr int kMaxGpu = 64;

void configure(const Config& config);
const Config& config();

// Install the GetWaterHeight detour (call once during SFSEPlugin_Load).
bool install(const SFSEInterface* sfse, Logger& logger);

// Clear cached volumes on game load / cell transition.
void onGameLoad();

// Main thread: periodically rescan attached cells around refPos for sealed hab primitives.
void update(const float refPos[3], bool refOk);

// Thread-safe point containment test (margin > 0 expands each volume by margin metres; overload allows asymmetric
// top/bottom Z margins so roof exteriors stay wet while doorway seams stay dry).
bool contains(const float worldPos[3], float margin = 0.0f);
bool contains(const float worldPos[3], float xyMargin, float topZMargin, float botZMargin);

// Query Starfield's true exterior water height at worldPos (bypassing SeaField's dry-volume hook).
// If cell is null, falls back to the player's current cell. Returns false if no water surface exists there.
bool queryWaterHeight(void* cell, const float worldPos[3], float& outWaterZ);

// Thread-safe snapshot of the closest visible dry volumes around camPos (frustum-culled against camFwd, sorted
// with camera-containing volumes first for 1-iteration shader early-out). Returns count written (0..min(max, kMaxGpu)).
int snapshotForGpu(const float camPos[3], const float camFwd[3], GpuVolume* out, int max, float maxDistance = 65.0f);

// RAII bypass for SeaField's own GetWaterHeight calls so it always knows the true exterior ocean surface height
// even while the player/camera is inside a dry submerged hab.
struct ScopedBypass
{
    bool prev;
    ScopedBypass();
    ~ScopedBypass();
    ScopedBypass(const ScopedBypass&) = delete;
    ScopedBypass& operator=(const ScopedBypass&) = delete;
};
}
