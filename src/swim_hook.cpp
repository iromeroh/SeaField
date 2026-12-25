#include "swim_hook.h"
#include "dry_volumes.h"
#include "underwater_fx.h"

#include "RE/A/AIProcess.h"
#include "RE/A/Actor.h"
#include "RE/B/BSInputEventUser.h"
#include "RE/IDs_VTABLE.h"
#include "RE/P/PlayerCamera.h"
#include "RE/P/PlayerCharacter.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>

#include <windows.h>

namespace
{
// bhkCharacterController fields read by the vanilla swim step (research/FINDINGS.md, 1.16.244). Inferred from the
// disassembly; the diagnostics log prints them so the guesses can be checked in game.
constexpr std::size_t kDeltaTime = 0x0C8;     // float, step seconds (multiplies gravity)
constexpr std::size_t kVelocity = 0x0D0;      // float[4], the velocity the step edits
constexpr std::size_t kZOffset = 0x138;       // float, subtracted from position z before the depth tests
constexpr std::size_t kFlags = 0x320;         // uint32; bit 10 = leave swimming, bit 23 = below float line, bit 31 = ?
constexpr std::size_t kStateId = 0x328;       // int32
constexpr std::size_t kWaterZ = 0x340;        // float, water surface height
constexpr std::size_t kGravityScale = 0x350;  // float
constexpr std::size_t kSubmerged = 0x364;     // float, compared with 0.5
constexpr std::size_t kSubmergedSpan = 0x368; // float
constexpr std::size_t kPlayerRules = 0x3E8;   // int32, 1 = player float rules (fPlayerWaterSurface etc.)
constexpr std::size_t kGetPositionSlot = 0x238 / sizeof(void*);   // vfunc: (out float[4], int 0)

constexpr std::size_t kSimulateSlot = 8;   // bhkCharacterState vfunc: physics step (this, controller)
constexpr std::size_t kProcessInputSlot = 1;   // BSInputEventReceiver::PerformInputProcessing

using Simulate = std::uintptr_t (*)(void* state, void* controller, void* a3, void* a4);
using GetPosition = void* (*)(void* controller, float* out, int flags);
using ProcessInput = void (*)(void* receiver, const RE::InputEvent* queueHead);

Logger* g_logger = nullptr;
DiveConfig g_config;
Simulate g_origSwim = nullptr;
Simulate g_origFloat = nullptr;
Simulate g_origInAir = nullptr;
Simulate g_origJump = nullptr;
Simulate g_origOnGround = nullptr;
ProcessInput g_origInput = nullptr;

// Falling speed tracked before entering water (physics thread).
std::atomic<float> g_airDownSpeed{ 0.0f };
std::atomic<ULONGLONG> g_airTick{ 0 };
std::atomic<bool> g_leftSwim{ false };

// Gamepad button state updated on the main thread from PlayerControls::Manager::PerformInputProcessing,
// read on the physics thread in inputVerticalSpeed. Supports all controllers Starfield supports
// (Xbox/XInput, DualShock 4, DualSense, Switch Pro, Steam Deck, Steam Input).
std::atomic<std::uint32_t> g_padHeld{ 0 };
std::atomic<ULONGLONG> g_padLastTick{ 0 };

// Map Starfield gamepad idCode (0x0001..0x8000 buttons, 0x0009 LT, 0x000A RT) to a single bit in g_padHeld.
std::uint32_t padBitForCode(int idCode)
{
    if (idCode == 0x0009) return 1u << 16;   // LT / L2
    if (idCode == 0x000A) return 1u << 17;   // RT / R2
    if (idCode > 0 && idCode <= 0x8000 && (idCode & (idCode - 1)) == 0) {
        return static_cast<std::uint32_t>(idCode);
    }
    return 0;
}

struct PadLogEvent
{
    int idCode = 0;
    float value = 0.0f;
    bool mapped = false;
    char userEvent[48]{};
};

int readInputQueue(const RE::InputEvent* head, PadLogEvent* logs, int maxLogs)
{
    int logCount = 0;
    __try {
        int guard = 0;
        for (const RE::InputEvent* e = head; e && guard < 128; e = e->next, ++guard) {
            if (e->deviceType != RE::InputEvent::DeviceType::kGamepad ||
                e->eventType != RE::InputEvent::EventType::kButton) {
                continue;
            }
            const auto* b = static_cast<const RE::ButtonEvent*>(e);
            const std::uint32_t bit = padBitForCode(b->idCode);
            const bool down = b->value > 0.25f;
            const bool up = b->value <= 0.05f;
            bool record = false;
            if (bit != 0) {
                if (down) {
                    const std::uint32_t before = g_padHeld.fetch_or(bit, std::memory_order_relaxed);
                    record = g_config.diagnostics && (before & bit) == 0;
                } else if (up) {
                    g_padHeld.fetch_and(~bit, std::memory_order_relaxed);
                }
            } else if (g_config.diagnostics && down && b->heldDownSecs == 0.0f) {
                record = true;
            }
            if (record && logCount < maxLogs) {
                PadLogEvent& ev = logs[logCount++];
                ev.idCode = b->idCode;
                ev.value = b->value;
                ev.mapped = bit != 0;
                const char* ue = b->strUserEvent.c_str();
                if (ue) {
                    std::snprintf(ev.userEvent, sizeof(ev.userEvent), "%s", ue);
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return logCount;
}

void scanInputQueue(const RE::InputEvent* head)
{
    const ULONGLONG now = GetTickCount64();
    const ULONGLONG prev = g_padLastTick.exchange(now, std::memory_order_relaxed);
    if (prev != 0 && now - prev > 300) {
        // PlayerControls paused (e.g. a menu was opened): clear any button that may have been released there.
        g_padHeld.store(0, std::memory_order_relaxed);
    }
    PadLogEvent logs[8]{};
    const int n = readInputQueue(head, logs, 8);
    if (n > 0 && g_logger) {
        for (int i = 0; i < n; ++i) {
            char line[160];
            std::snprintf(line, sizeof(line), "[pad] %s id=0x%04X val=%.2f event='%s'",
                          logs[i].mapped ? "down" : "unmapped", logs[i].idCode, logs[i].value, logs[i].userEvent);
            g_logger->info(line);
        }
    }
}

void hookProcessInput(void* receiver, const RE::InputEvent* queueHead)
{
    if (queueHead) {
        scanInputQueue(queueHead);
    } else {
        const ULONGLONG now = GetTickCount64();
        const ULONGLONG prev = g_padLastTick.exchange(now, std::memory_order_relaxed);
        if (prev != 0 && now - prev > 300) {
            g_padHeld.store(0, std::memory_order_relaxed);
        }
    }
    g_origInput(receiver, queueHead);
}

struct Sample
{
    float pos[4]{};
    float vel[4]{};
    float dt{}, zOffset{}, waterZ{}, gravityScale{}, submerged{}, submergedSpan{};
    std::uint32_t flags{};
    std::int32_t stateId{}, playerRules{};
};

// --- raw reads, SEH only (no C++ objects in these frames) ---

void* playerController()
{
    __try {
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!player || !player->currentProcess || !player->currentProcess->middleHigh) {
            return nullptr;
        }
        return player->currentProcess->middleHigh->charController.get();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

// The player camera's root node, world transform (NiAVObject::world at +0x80: rotate 3 x float[4], translate at
// +0x30). The player reference's angle.x is always 0 (P0 log), so pitch must come from the camera.
struct CameraInfo
{
    float pos[3]{};
    float rot[3][4]{};
    int firstPerson{ -1 };
};

bool readCamera(CameraInfo& c)
{
    __try {
        auto* camera = RE::PlayerCamera::GetSingleton();
        if (!camera || !camera->cameraRoot) {
            return false;
        }
        auto* node = reinterpret_cast<const std::uint8_t*>(camera->cameraRoot.get());
        const float* rot = reinterpret_cast<const float*>(node + 0x80);
        const float* pos = reinterpret_cast<const float*>(node + 0x80 + 0x30);
        for (int r = 0; r < 3; ++r) {
            c.pos[r] = pos[r];
            for (int k = 0; k < 4; ++k) {
                c.rot[r][k] = rot[r * 4 + k];
            }
        }
        c.firstPerson = camera->IsInFirstPerson() ? 1 : 0;
        return std::isfinite(c.pos[2]);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Bethesda pitch sign: positive looks down. NiAVObject::world.rotate is stored row-major (row 1 = camera forward),
// so row 1's Z component (rot[1][2]) is always sin(elevation) regardless of yaw. (Reading column 1 = rot[2][1]
// gave Up.y, which flipped sign when facing north.)
float cameraPitch(const CameraInfo& c, int)
{
    return -std::asin(std::clamp(c.rot[1][2], -1.0f, 1.0f));
}

bool playerRefZ(float& z)
{
    __try {
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!player) {
            return false;
        }
        z = player->data.location.z;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

template <class T>
T field(void* base, std::size_t offset)
{
    return *reinterpret_cast<T*>(static_cast<std::uint8_t*>(base) + offset);
}

bool readSample(void* ctrl, Sample& s)
{
    __try {
        auto** vtbl = *reinterpret_cast<void***>(ctrl);
        alignas(16) float pos[4]{};
        reinterpret_cast<GetPosition>(vtbl[kGetPositionSlot])(ctrl, pos, 0);
        for (int i = 0; i < 4; ++i) {
            s.pos[i] = pos[i];
            s.vel[i] = field<float>(ctrl, kVelocity + 4 * i);
        }
        s.dt = field<float>(ctrl, kDeltaTime);
        s.zOffset = field<float>(ctrl, kZOffset);
        s.flags = field<std::uint32_t>(ctrl, kFlags);
        s.stateId = field<std::int32_t>(ctrl, kStateId);
        s.waterZ = field<float>(ctrl, kWaterZ);
        s.gravityScale = field<float>(ctrl, kGravityScale);
        s.submerged = field<float>(ctrl, kSubmerged);
        s.submergedSpan = field<float>(ctrl, kSubmergedSpan);
        s.playerRules = field<std::int32_t>(ctrl, kPlayerRules);
        return std::isfinite(s.pos[2]) && std::isfinite(s.waterZ);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool readVerticalVelocity(void* ctrl, float& vz)
{
    __try {
        vz = field<float>(ctrl, kVelocity + 8);
        return std::isfinite(vz);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool writeVerticalVelocity(void* ctrl, float vz)
{
    __try {
        *reinterpret_cast<float*>(static_cast<std::uint8_t*>(ctrl) + kVelocity + 8) = vz;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool nudgeNpcIntoSwim(void* ctrl, Sample& s)
{
    __try {
        // Clear leave-swimming bit (10) if set and request bhkCharacterStateSwimming (GetType() == 5).
        auto& flags = *reinterpret_cast<std::uint32_t*>(static_cast<std::uint8_t*>(ctrl) + kFlags);
        flags &= ~(1u << 10);
        *reinterpret_cast<std::int32_t*>(static_cast<std::uint8_t*>(ctrl) + kStateId) = 5;
        auto& vz = *reinterpret_cast<float*>(static_cast<std::uint8_t*>(ctrl) + kVelocity + 8);
        if (std::isfinite(vz) && vz < 1.2f) {
            vz = 1.5f;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Fast-traveling to an underwater outpost can drop NPCs directly onto the seabed in OnGround/Floating state where
// seabed navmesh fights Havok buoyancy. When Starfield's own water update has already flagged a non-player actor as
// below the float line (flags bit 23) and deep underwater outside any dry hab, nudge them cleanly into Swimming (5).
void rescueSubmergedNpc(void* ctrl, const char* fromState)
{
    Sample s{};
    if (!readSample(ctrl, s)) return;
    if ((s.flags & (1u << 23)) == 0) return;          // not flagged below float line by Actor::UpdateWater
    if (!(s.waterZ > -9000.0f)) return;               // no valid water surface
    const float depth = s.waterZ - s.pos[2];
    if (depth < 1.85f) return;                        // shallow wading: leave untouched
    if (DryVolumes::contains(s.pos, 0.35f, -0.25f, 0.25f)) return;   // inside a dry submerged hab

    if (nudgeNpcIntoSwim(ctrl, s)) {
        static std::atomic<ULONGLONG> lastLog{ 0 };
        const ULONGLONG now = GetTickCount64();
        ULONGLONG prev = lastLog.load(std::memory_order_relaxed);
        if ((prev == 0 || (g_config.diagnostics && now - prev > 5000)) &&
            lastLog.compare_exchange_strong(prev, now)) {
            if (g_logger) {
                char line[220];
                std::snprintf(line, sizeof(line),
                              "[swim] nudged submerged NPC %p from %s into Swimming (depth=%.2f m, state=%d, flags=0x%X)",
                              ctrl, fromState, depth, s.stateId, s.flags);
                g_logger->info(line);
            }
        }
    }
}

// PlayerCamera +0x2E5: set by PlayerCamera::ToggleFreeCameraMode while a free camera is active (vanilla tfc or
// FreeCameraSFSE; research/FINDINGS.md). Read-only, from the physics thread.
bool cameraIsFree()
{
    __try {
        auto* camera = RE::PlayerCamera::GetSingleton();
        return camera && *(reinterpret_cast<const std::uint8_t*>(camera) + 0x2E5) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// --- input ---

bool gameHasFocus()
{
    HWND window = GetForegroundWindow();
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    return pid == GetCurrentProcessId();
}

bool keyDown(int vk)
{
    return vk > 0 && (GetAsyncKeyState(vk) & 0x8000) != 0;
}

bool padDown(int idCode)
{
    const std::uint32_t bit = padBitForCode(idCode);
    if (bit == 0) {
        return false;
    }
    if (GetTickCount64() - g_padLastTick.load(std::memory_order_relaxed) > 500) {
        return false;
    }
    return (g_padHeld.load(std::memory_order_relaxed) & bit) != 0;
}

// --- dive state (touched only from the player's swim step) ---

struct DiveState
{
    bool diving{ false };
    bool plunging{ false };      // coasting downward from a jump/fall into water
    float vz{ 0.0f };            // our vertical speed last step
    ULONGLONG lastLog{ 0 };
    ULONGLONG lastStep{ 0 };
    std::uint32_t steps{ 0 };
    std::uint32_t otherSteps{ 0 };   // swim steps of other controllers since the last log
    std::uint32_t floatSteps{ 0 };   // floating-state steps of the player since the last log
};
DiveState g_dive;
std::atomic<bool> g_publicDiving{ false };
std::atomic<ULONGLONG> g_publicDivingTick{ 0 };

float approach(float current, float target, float maxDelta)
{
    if (current < target) {
        return (std::min)(current + maxDelta, target);
    }
    return (std::max)(current - maxDelta, target);
}

void logSample(const char* tag, const Sample& s, const Sample& after, float depth, float wanted, float pitch,
               float refZ)
{
    char line[640];
    std::snprintf(line, sizeof(line),
                  "[%s] pos=(%.2f,%.2f,%.2f) refZ=%.2f waterZ=%.2f depth=%.2f vel=(%.2f,%.2f,%.2f)->vz %.2f "
                  "wanted=%.2f diving=%d pitch=%.1f dt=%.4f zOff=%.3f flags=%08X state=%d rules=%d gScale=%.3f "
                  "sub=%.3f span=%.3f steps=%u other=%u float=%u",
                  tag, s.pos[0], s.pos[1], s.pos[2], refZ, s.waterZ, depth, s.vel[0], s.vel[1], s.vel[2],
                  after.vel[2], wanted, g_dive.diving ? 1 : 0, pitch * 57.29578f, s.dt, s.zOffset, s.flags,
                  s.stateId, s.playerRules, s.gravityScale, s.submerged, s.submergedSpan, g_dive.steps,
                  g_dive.otherSteps, g_dive.floatSteps);
    g_logger->info(line);
}

// The player's wanted vertical speed underwater, or NaN for "no input".
float inputVerticalSpeed(const Sample& before, float pitch, bool focus)
{
    const DiveConfig& c = g_config;
    if (cameraIsFree()) {
        return std::nanf("");   // a free camera (FreeCameraSFSE, vanilla tfc) owns the keys meanwhile
    }
    if (focus && (keyDown(c.diveKey) || padDown(c.diveButton))) {
        return -c.diveSpeed;
    }
    if (focus && (keyDown(c.riseKey) || padDown(c.riseButton))) {
        return c.riseSpeed;
    }
    if (c.pitchSteering) {
        const float horizontal = std::sqrt(before.vel[0] * before.vel[0] + before.vel[1] * before.vel[1]);
        const float deadzone = c.pitchDeadzoneDeg / 57.29578f;
        if (horizontal > 0.35f && std::fabs(pitch) > deadzone) {
            // Bethesda pitch: positive looks down.
            const float speed = (std::min)(horizontal, pitch > 0 ? c.diveSpeed : c.riseSpeed);
            return -std::sin(pitch) * speed;
        }
    }
    return std::nanf("");
}

void playerSwimStep(void* ctrl, const Sample& before)
{
    Sample after{};
    if (!readSample(ctrl, after)) {
        return;
    }
    float refZ = 0.0f;
    playerRefZ(refZ);
    CameraInfo cam{};
    const bool haveCamera = readCamera(cam);
    if (haveCamera) {
        UnderwaterFx::reportCameraDepth(after.waterZ - cam.pos[2]);
        UnderwaterFx::reportWaterSurface(after.waterZ);
    }
    const float pitch = haveCamera ? cameraPitch(cam, g_config.pitchAxis) : 0.0f;

    const float floatDepth = 1.2f;   // fPlayerWaterSurface:Havok default; refined once logs confirm the reference
    const float depth = after.waterZ - after.pos[2];

    const ULONGLONG now = GetTickCount64();
    const bool leftWater = g_leftSwim.exchange(false, std::memory_order_relaxed);
    const bool longGap = now - g_dive.lastStep > 1000;
    const bool freshEntry = longGap || leftWater || (now - g_dive.lastStep > 150);
    if (freshEntry) {
        // A fresh swim session: jumped/walked into water, loaded a save, or back from a menu/inventory.
        g_dive.diving = g_config.enabled && depth > floatDepth + g_config.takeOverMargin;
        g_dive.plunging = false;
        g_dive.vz = 0.0f;

        float entrySpeed = 0.0f;
        const ULONGLONG airTick = g_airTick.exchange(0, std::memory_order_relaxed);
        const float airDown = g_airDownSpeed.exchange(0.0f, std::memory_order_relaxed);
        if (airTick != 0 && now - airTick <= 600) {
            entrySpeed = airDown;
        }
        if (before.vel[2] < 0.0f && -before.vel[2] > entrySpeed) {
            entrySpeed = -before.vel[2];
        }
        // Jumping/falling into water carries the diver below the surface proportionally to landing speed.
        constexpr float kPlungeMinSpeed = 2.5f;   // m/s: ignore walking into water from a beach
        if (g_config.enabled && g_config.plunge > 0.0f && entrySpeed >= kPlungeMinSpeed &&
            depth < floatDepth + 1.2f) {
            const float v0 = (std::min)(entrySpeed * 0.65f * g_config.plunge, 12.0f);
            g_dive.diving = true;
            g_dive.plunging = true;
            g_dive.vz = -v0;
            if (g_config.diagnostics) {
                char line[128];
                std::snprintf(line, sizeof(line), "[plunge] impact=%.2f m/s (depth %.2f) -> initial vz=%.2f m/s",
                              entrySpeed, depth, g_dive.vz);
                g_logger->info(line);
            }
        } else if (longGap && g_config.diagnostics) {
            char line[96];
            std::snprintf(line, sizeof(line), "Player entered the swimming state (depth %.2f, diving %d).", depth,
                          g_dive.diving ? 1 : 0);
            g_logger->info(line);
        }
    }
    g_dive.lastStep = now;
    ++g_dive.steps;
    const float dt = (after.dt > 0.0f && after.dt < 0.1f) ? after.dt : (1.0f / 60.0f);

    float wanted = std::nanf("");
    if (g_config.enabled) {
        const float input = inputVerticalSpeed(before, pitch, gameHasFocus());
        if (!g_dive.diving && std::isfinite(input) && input < 0.0f) {
            g_dive.diving = true;
            g_dive.vz = after.vel[2];
        }
        if (g_dive.plunging) {
            // Stop plunging if Havok halted us on a shallow seabed (only check after the first plunge step
            // has actually written vz into Havok) or if the player actively steers upward.
            const bool hitFloor = !freshEntry && before.vel[2] > g_dive.vz + 1.5f && before.vel[2] >= -0.25f;
            if (hitFloor) {
                g_dive.vz = (std::max)(g_dive.vz, before.vel[2]);
                g_dive.plunging = false;
            } else if (std::isfinite(input) && input > 0.0f) {
                g_dive.plunging = false;
            } else {
                // Quadratic water drag + buoyancy decelerates the plunge smoothly to a stop.
                const float drag = 2.6f + 0.22f * g_dive.vz * g_dive.vz;
                g_dive.vz += drag * dt;
                if (std::isfinite(input) && input < 0.0f && g_dive.vz > input) {
                    g_dive.vz = input;
                    g_dive.plunging = false;
                } else if (g_dive.vz >= 0.0f) {
                    g_dive.vz = 0.0f;
                    g_dive.plunging = false;
                }
                wanted = g_dive.vz;
                writeVerticalVelocity(ctrl, g_dive.vz);
                after.vel[2] = g_dive.vz;
            }
        }
        if (g_dive.diving && !g_dive.plunging) {
            wanted = std::isfinite(input) ? input : g_config.idleRiseSpeed;
            // Back near the float line and not pushing down: hand the body back to vanilla surface swimming.
            if (depth < floatDepth + g_config.takeOverMargin && wanted >= 0.0f) {
                g_dive.diving = false;
            } else {
                g_dive.vz = approach(g_dive.vz, wanted, g_config.acceleration * dt);
                writeVerticalVelocity(ctrl, g_dive.vz);
                after.vel[2] = g_dive.vz;
            }
        }
    }

    g_publicDiving.store(g_dive.diving, std::memory_order_relaxed);
    g_publicDivingTick.store(now, std::memory_order_relaxed);

    if (g_config.diagnostics && now - g_dive.lastLog >= 1000) {
        g_dive.lastLog = now;
        logSample("swim", before, after, depth, wanted, pitch, refZ);
        if (haveCamera) {
            // camZ - waterZ > 0 means the camera is above the surface; camZ - refZ is the eye height it keeps.
            char line[400];
            std::snprintf(line, sizeof(line),
                          "[cam] firstPerson=%d camZ=%.2f camAboveWater=%.2f camAboveBody=%.2f "
                          "fwdCol=(%.2f,%.2f,%.2f) fwdRow=(%.2f,%.2f,%.2f) pitchCol=%.1f pitchRow=%.1f",
                          cam.firstPerson, cam.pos[2], cam.pos[2] - after.waterZ, cam.pos[2] - refZ,
                          cam.rot[0][1], cam.rot[1][1], cam.rot[2][1], cam.rot[1][0], cam.rot[1][1], cam.rot[1][2],
                          cameraPitch(cam, 0) * 57.29578f, cameraPitch(cam, 1) * 57.29578f);
            g_logger->info(line);
        } else {
            g_logger->info("[cam] player camera not readable");
        }
        g_dive.steps = 0;
        g_dive.otherSteps = 0;
        g_dive.floatSteps = 0;
    }
}

std::int32_t playerRulesOf(void* ctrl)
{
    __try {
        return field<std::int32_t>(ctrl, kPlayerRules);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

// If CommonLibSF's process layout were wrong we would never match the player: report controllers that run the
// player float rules ([ctrl+0x3E8] == 1) but aren't the one we resolved.
void reportUnmatched(void* ctrl, void* player)
{
    static std::atomic<ULONGLONG> last{ 0 };
    const ULONGLONG now = GetTickCount64();
    if (!g_config.diagnostics || now - last.load() < 5000 || playerRulesOf(ctrl) != 1) {
        return;
    }
    last = now;
    char line[200];
    std::snprintf(line, sizeof(line),
                  "Swim step for a controller with player float rules (%p) that isn't the resolved player "
                  "controller (%p).", ctrl, player);
    g_logger->warn(line);
}

std::uintptr_t hookSwim(void* state, void* ctrl, void* a3, void* a4)
{
    void* player = playerController();
    if (!ctrl || ctrl != player) {
        ++g_dive.otherSteps;   // racy counter, diagnostics only
        if (ctrl) {
            reportUnmatched(ctrl, player);
        }
        return g_origSwim(state, ctrl, a3, a4);
    }
    Sample before{};
    const bool ok = readSample(ctrl, before);
    const std::uintptr_t result = g_origSwim(state, ctrl, a3, a4);
    if (ok) {
        playerSwimStep(ctrl, before);
    }
    return result;
}

std::uintptr_t hookFloat(void* state, void* ctrl, void* a3, void* a4)
{
    void* player = playerController();
    if (ctrl && ctrl == player) {
        ++g_dive.floatSteps;
        float vz = 0.0f;
        if (readVerticalVelocity(ctrl, vz) && vz < 0.0f) {
            const float down = -vz;
            const float prev = g_airDownSpeed.load(std::memory_order_relaxed);
            if (down > prev) {
                g_airDownSpeed.store(down, std::memory_order_relaxed);
            }
            g_airTick.store(GetTickCount64(), std::memory_order_relaxed);
        }
        g_leftSwim.store(true, std::memory_order_relaxed);
        return g_origFloat(state, ctrl, a3, a4);
    }
    const std::uintptr_t res = g_origFloat(state, ctrl, a3, a4);
    if (ctrl && player) {
        rescueSubmergedNpc(ctrl, "Floating");
    }
    return res;
}

std::uintptr_t hookInAir(void* state, void* ctrl, void* a3, void* a4)
{
    if (ctrl && ctrl == playerController()) {
        float vz = 0.0f;
        if (readVerticalVelocity(ctrl, vz)) {
            g_airDownSpeed.store(vz < 0.0f ? -vz : 0.0f, std::memory_order_relaxed);
            g_airTick.store(GetTickCount64(), std::memory_order_relaxed);
        }
        g_leftSwim.store(true, std::memory_order_relaxed);
    }
    return g_origInAir(state, ctrl, a3, a4);
}

std::uintptr_t hookJump(void* state, void* ctrl, void* a3, void* a4)
{
    if (ctrl && ctrl == playerController()) {
        float vz = 0.0f;
        if (readVerticalVelocity(ctrl, vz)) {
            g_airDownSpeed.store(vz < 0.0f ? -vz : 0.0f, std::memory_order_relaxed);
            g_airTick.store(GetTickCount64(), std::memory_order_relaxed);
        }
        g_leftSwim.store(true, std::memory_order_relaxed);
    }
    return g_origJump(state, ctrl, a3, a4);
}

std::uintptr_t hookOnGround(void* state, void* ctrl, void* a3, void* a4)
{
    void* player = playerController();
    if (ctrl && ctrl == player) {
        g_airDownSpeed.store(0.0f, std::memory_order_relaxed);
        g_airTick.store(0, std::memory_order_relaxed);
        g_leftSwim.store(true, std::memory_order_relaxed);
        return g_origOnGround(state, ctrl, a3, a4);
    }
    const std::uintptr_t res = g_origOnGround(state, ctrl, a3, a4);
    if (ctrl && player) {
        rescueSubmergedNpc(ctrl, "OnGround");
    }
    return res;
}
}

bool SwimHook::isDiving()
{
    return g_publicDiving.load(std::memory_order_relaxed) &&
           GetTickCount64() - g_publicDivingTick.load(std::memory_order_relaxed) < 500;
}

bool SwimHook::install(Logger& logger, const DiveConfig& config)
{
    g_logger = &logger;
    g_config = config;
    try {
        REL::Relocation<std::uintptr_t> swim{ RE::VTABLE::bhkCharacterStateSwimming[0] };
        g_origSwim = reinterpret_cast<Simulate>(swim.write_vfunc(kSimulateSlot, &hookSwim));
        REL::Relocation<std::uintptr_t> floating{ RE::VTABLE::bhkCharacterStateFloating[0] };
        g_origFloat = reinterpret_cast<Simulate>(floating.write_vfunc(kSimulateSlot, &hookFloat));
        REL::Relocation<std::uintptr_t> inAir{ RE::VTABLE::bhkCharacterStateInAir[0] };
        g_origInAir = reinterpret_cast<Simulate>(inAir.write_vfunc(kSimulateSlot, &hookInAir));
        REL::Relocation<std::uintptr_t> jumping{ RE::VTABLE::bhkCharacterStateJumping[0] };
        g_origJump = reinterpret_cast<Simulate>(jumping.write_vfunc(kSimulateSlot, &hookJump));
        REL::Relocation<std::uintptr_t> onGround{ RE::VTABLE::bhkCharacterStateOnGround[0] };
        g_origOnGround = reinterpret_cast<Simulate>(onGround.write_vfunc(kSimulateSlot, &hookOnGround));
        try {
            // PlayerControls::Manager BSInputEventReceiver base (offset +0x00 -> vtable index 8).
            REL::Relocation<std::uintptr_t> inputVtbl{ RE::VTABLE::PlayerControls__Manager[8] };
            g_origInput = reinterpret_cast<ProcessInput>(inputVtbl.write_vfunc(kProcessInputSlot, &hookProcessInput));
            char iline[160];
            std::snprintf(iline, sizeof(iline), "[pad] gamepad input hooked (PlayerControls vtable %p, dive 0x%04X, rise 0x%04X).",
                          reinterpret_cast<void*>(inputVtbl.address()), config.diveButton, config.riseButton);
            logger.info(iline);
        } catch (const std::exception& ex) {
            logger.warn(std::string("[pad] gamepad input hook unavailable: ") + ex.what());
        }
        char line[200];
        std::snprintf(line, sizeof(line), "Swim hooks installed: swimming vtable %p, floating vtable %p.",
                      reinterpret_cast<void*>(swim.address()), reinterpret_cast<void*>(floating.address()));
        logger.info(line);
        return true;
    } catch (const std::exception& ex) {
        logger.error(std::string("Swim hook install failed: ") + ex.what());
        return false;
    }
}
