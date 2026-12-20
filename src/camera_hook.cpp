#include "camera_hook.h"

#include "dry_volumes.h"
#include "swim_hook.h"

#include <cstdint>
#include <cstdio>
#include <cstring>

#include <windows.h>

namespace
{
constexpr std::uint64_t kCameraHeightFnId = 113493;   // FUN_141E964B0 (third-person camera height update)
constexpr std::uint64_t kGetWaterHeightId = 62673;    // FUN_140AEEAB0
constexpr std::size_t kCallOffset = 0x411;            // the `call GetWaterHeight` inside it (E8 rel32)

// (cell, &pos, &outHeight, &outWaterForm, float, bool, bool) per the decompile; one spare argument so its stack
// home slots are ours (see ApplyArtObject in research/FINDINGS.md).
using GetWaterHeight = std::uint64_t (*)(void* cell, const float* pos, float* outHeight, void** outWater, float a5,
                                         std::uint8_t a6, std::uint8_t a7, void* spare);

GetWaterHeight g_original = nullptr;
Logger* g_logger = nullptr;

std::uint64_t hookedGetWaterHeight(void* cell, const float* pos, float* outHeight, void** outWater, float a5,
                                   std::uint8_t a6, std::uint8_t a7, void* spare)
{
    const std::uint64_t result = g_original(cell, pos, outHeight, outWater, a5, a6, a7, spare);
    if (outHeight && (SwimHook::isDiving() || (pos && DryVolumes::contains(pos, 0.50f, -0.15f, 0.50f)))) {
        *outHeight = -10000.0f;   // camZ = max(waterZ + 0.075, camZ) keeps camZ
    }
    return result;
}
}

bool CameraHook::install(const SFSEInterface* sfse, Logger& logger)
{
    g_logger = &logger;
    try {
        const std::uintptr_t fn = REL::Relocation<std::uintptr_t>{ REL::ID(kCameraHeightFnId) }.address();
        const std::uintptr_t target = REL::Relocation<std::uintptr_t>{ REL::ID(kGetWaterHeightId) }.address();
        auto* call = reinterpret_cast<std::uint8_t*>(fn + kCallOffset);
        std::int32_t rel = 0;
        std::memcpy(&rel, call + 1, 4);
        if (call[0] != 0xE8 || reinterpret_cast<std::uintptr_t>(call + 5) + rel != target) {
            char line[160];
            std::snprintf(line, sizeof(line), "[camera] unexpected code at %p (%02X): third-person hook not installed",
                          call, call[0]);
            logger.warn(line);
            return false;
        }
        auto* tramp = static_cast<SFSETrampolineInterface*>(sfse->QueryInterface(kInterface_Trampoline));
        if (!tramp || !tramp->AllocateFromBranchPool) {
            logger.warn("[camera] SFSE trampoline unavailable: third-person hook not installed");
            return false;
        }
        // 14-byte absolute jump stub within +-2 GB of the game: FF 25 00000000 <addr64>
        auto* stub = static_cast<std::uint8_t*>(tramp->AllocateFromBranchPool(sfse->GetPluginHandle(), 14));
        if (!stub) {
            logger.warn("[camera] branch pool exhausted: third-person hook not installed");
            return false;
        }
        const std::uintptr_t hook = reinterpret_cast<std::uintptr_t>(&hookedGetWaterHeight);
        const std::uint8_t jmp[6] = { 0xFF, 0x25, 0, 0, 0, 0 };
        std::memcpy(stub, jmp, 6);
        std::memcpy(stub + 6, &hook, 8);
        const std::int64_t newRel = reinterpret_cast<std::intptr_t>(stub) - reinterpret_cast<std::intptr_t>(call + 5);
        if (newRel < INT32_MIN || newRel > INT32_MAX) {
            logger.warn("[camera] stub out of rel32 range: third-person hook not installed");
            return false;
        }
        g_original = reinterpret_cast<GetWaterHeight>(target);
        DWORD old = 0;
        VirtualProtect(call + 1, 4, PAGE_EXECUTE_READWRITE, &old);
        const std::int32_t rel32 = static_cast<std::int32_t>(newRel);
        std::memcpy(call + 1, &rel32, 4);
        VirtualProtect(call + 1, 4, old, &old);
        FlushInstructionCache(GetCurrentProcess(), call, 5);
        char line[160];
        std::snprintf(line, sizeof(line), "[camera] third-person water clamp hooked at %p", call);
        logger.info(line);
        return true;
    } catch (const std::exception& ex) {
        logger.error(std::string("[camera] hook failed: ") + ex.what());
        return false;
    }
}
