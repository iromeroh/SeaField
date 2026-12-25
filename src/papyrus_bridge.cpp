#include "papyrus_bridge.h"

#include "dry_volumes.h"

#include "RE/A/AIProcess.h"
#include "RE/A/Actor.h"
#include "RE/A/Array.h"
#include "RE/B/BSScriptUtil.h"
#include "RE/P/PlayerCharacter.h"
#include "RE/T/TESObjectREFR.h"
#include "RE/V/VirtualMachine.h"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <variant>

#include <windows.h>

namespace
{
constexpr const char* kScriptName = "PD_SeaFieldNative";
constexpr std::size_t kCtrlStateId = 0x328;   // int32: 0=OnGround, 2=InAir, 5=Swimming, 6=Floating
constexpr std::size_t kCtrlWaterZ = 0x340;    // float

Logger* g_logger = nullptr;
std::atomic<bool> g_registered{ false };

struct RefProbe
{
    float pos[3]{};
    void* cell{ nullptr };
    bool haveCtrl{ false };
    std::int32_t stateId{ -1 };
    float ctrlWaterZ{ -10000.0f };
};

bool probeRefSafe(const RE::TESObjectREFR* ref, bool isActor, RefProbe& out)
{
    __try {
        if (!ref) return false;
        out.pos[0] = ref->data.location.x;
        out.pos[1] = ref->data.location.y;
        out.pos[2] = ref->data.location.z;
        if (!std::isfinite(out.pos[0]) || !std::isfinite(out.pos[1]) || !std::isfinite(out.pos[2])) {
            return false;
        }
        out.cell = ref->parentCell;
        if (isActor) {
            const auto* actor = static_cast<const RE::Actor*>(ref);
            if (actor->currentProcess && actor->currentProcess->middleHigh) {
                const auto* ctrl = reinterpret_cast<const std::uint8_t*>(
                    actor->currentProcess->middleHigh->charController.get());
                if (ctrl) {
                    out.haveCtrl = true;
                    out.stateId = *reinterpret_cast<const std::int32_t*>(ctrl + kCtrlStateId);
                    out.ctrlWaterZ = *reinterpret_cast<const float*>(ctrl + kCtrlWaterZ);
                }
            }
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void refreshDryVolumesNearPlayer()
{
    float ppos[3]{};
    bool ok = false;
    __try {
        if (auto* player = RE::PlayerCharacter::GetSingleton()) {
            ppos[0] = player->data.location.x;
            ppos[1] = player->data.location.y;
            ppos[2] = player->data.location.z;
            ok = std::isfinite(ppos[0]) && std::isfinite(ppos[1]) && std::isfinite(ppos[2]);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    if (ok) {
        DryVolumes::update(ppos, true);
    }
}

bool nativeIsPluginActive(std::monostate)
{
    return true;
}

bool nativeIsActorInWater(std::monostate, RE::Actor* actor)
{
    if (!actor) return false;
    refreshDryVolumesNearPlayer();

    RefProbe p{};
    if (!probeRefSafe(actor, true, p)) return false;

    // Never touch crew who are already standing/working inside a dry submerged hab.
    if (DryVolumes::contains(p.pos, 0.25f, -0.35f, 0.20f)) {
        return false;
    }

    // Swimming (5) or Floating (6) in Havok controller.
    if (p.haveCtrl && (p.stateId == 5 || p.stateId == 6)) {
        return true;
    }
    if (p.haveCtrl && std::isfinite(p.ctrlWaterZ) && p.ctrlWaterZ > -9000.0f && (p.ctrlWaterZ - p.pos[2]) > 1.0f) {
        return true;
    }

    // Fallback to raw exterior water height (catches seabed-spawned crew before Havok flips their state).
    float rawWaterZ = -10000.0f;
    if (DryVolumes::queryWaterHeight(p.cell, p.pos, rawWaterZ) && rawWaterZ > -9000.0f &&
        (rawWaterZ - p.pos[2]) > 1.0f) {
        return true;
    }
    return false;
}

bool nativeIsRefInWater(std::monostate, RE::TESObjectREFR* ref)
{
    if (!ref) return false;
    refreshDryVolumesNearPlayer();

    RefProbe p{};
    if (!probeRefSafe(ref, false, p)) return false;

    if (DryVolumes::contains(p.pos, 0.25f, -0.35f, 0.20f)) {
        return false;
    }

    float rawWaterZ = -10000.0f;
    if (DryVolumes::queryWaterHeight(p.cell, p.pos, rawWaterZ) && rawWaterZ > -9000.0f &&
        (rawWaterZ - p.pos[2]) > 0.25f) {
        return true;
    }
    return false;
}

void nativeLog(std::monostate, std::string msg)
{
    if (g_logger && !msg.empty()) {
        g_logger->info(std::string("[muster] ") + msg);
    }
}
}

void PapyrusBridge::init(Logger& logger)
{
    g_logger = &logger;
    (void)tryRegister("plugin_load");
}

bool PapyrusBridge::tryRegister(const char* reason)
{
    if (g_registered.load(std::memory_order_acquire)) {
        return true;
    }

    auto* vmImpl = RE::BSScript::Internal::VirtualMachine::GetSingleton();
    if (!vmImpl) {
        return false;
    }

    auto* vm = static_cast<RE::BSScript::IVirtualMachine*>(vmImpl);
    if (!vm) {
        return false;
    }

    vm->BindNativeMethod(kScriptName, "isPluginActive", &nativeIsPluginActive, std::nullopt, false);
    vm->BindNativeMethod(kScriptName, "isActorInWater", &nativeIsActorInWater, std::nullopt, false);
    vm->BindNativeMethod(kScriptName, "isRefInWater", &nativeIsRefInWater, std::nullopt, false);
    vm->BindNativeMethod(kScriptName, "log", &nativeLog, std::nullopt, false);

    g_registered.store(true, std::memory_order_release);
    if (g_logger) {
        g_logger->info(std::string("[papyrus] registered ") + kScriptName + " natives (" +
                       (reason ? reason : "unknown") + ").");
    }
    return true;
}
