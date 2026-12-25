#include "logger.h"
#include "camera_hook.h"
#include "benthos.h"
#include "bubbles.h"
#include "drifters.h"
#include "dry_volumes.h"
#include "fauna.h"
#include "papyrus_bridge.h"
#include "render_fx.h"
#include "render_probe.h"
#include "swim_hook.h"
#include "underwater_fx.h"

#include "sfse/PluginAPI.h"
#include "sfse_common/sfse_version.h"

#include <algorithm>
#include <cctype>
#include <exception>
#include <filesystem>
#include <fstream>
#include <string>

#include <windows.h>

namespace
{
Logger g_logger;
DiveConfig g_config;
UnderwaterFx::Config g_fxConfig;
bool g_renderProbe = false;   // research: render-graph probe (water shader S0)
RenderFx::Config g_shaderConfig;
Fauna::Config g_faunaConfig;
Drifters::Config g_drifterConfig;
Benthos::Config g_benthosConfig;
Bubbles::Config g_bubbleConfig;
DryVolumes::Config g_dryConfig;

std::string trimCopy(std::string value)
{
    auto isSpace = [](unsigned char ch) { return std::isspace(ch) != 0; };
    const auto begin = std::find_if_not(value.begin(), value.end(), isSpace);
    const auto end = std::find_if_not(value.rbegin(), value.rend(), isSpace).base();
    return begin >= end ? std::string{} : std::string(begin, end);
}

std::string toLowerAscii(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return value;
}

bool parseBool(const std::string& value)
{
    const std::string v = toLowerAscii(value);
    return v == "1" || v == "true" || v == "yes" || v == "on";
}

float parseFloat(const std::string& value, float fallback, float lo, float hi)
{
    try {
        return std::clamp(std::stof(value), lo, hi);
    } catch (...) {
        return fallback;
    }
}

// A single character ("C"), or a virtual-key code ("0x20", "32").
int parseKey(const std::string& value, int fallback)
{
    if (value.size() == 1 && !std::isdigit(static_cast<unsigned char>(value[0]))) {
        return std::toupper(static_cast<unsigned char>(value[0]));   // a letter; digits are codes ("0" = off)
    }
    try {
        return static_cast<int>(std::stoul(value, nullptr, 0));
    } catch (...) {
        return fallback;
    }
}

// Starfield gamepad button names (Xbox and PlayStation aliases) or numeric idCode ("0" / "none" = off).
int parseGamepadButton(const std::string& value, int fallback)
{
    const std::string v = toLowerAscii(value);
    if (v == "0" || v == "none" || v == "off") return 0;
    if (v == "dpad_up" || v == "up") return 0x0001;
    if (v == "dpad_down" || v == "down") return 0x0002;
    if (v == "dpad_left" || v == "left") return 0x0004;
    if (v == "dpad_right" || v == "right") return 0x0008;
    if (v == "start" || v == "menu" || v == "options") return 0x0010;
    if (v == "back" || v == "view" || v == "share" || v == "select") return 0x0020;
    if (v == "ls" || v == "l3" || v == "left_thumb" || v == "leftstick") return 0x0040;
    if (v == "rs" || v == "r3" || v == "right_thumb" || v == "rightstick") return 0x0080;
    if (v == "lb" || v == "l1" || v == "left_shoulder") return 0x0100;
    if (v == "rb" || v == "r1" || v == "right_shoulder") return 0x0200;
    if (v == "a" || v == "cross") return 0x1000;
    if (v == "b" || v == "circle") return 0x2000;
    if (v == "x" || v == "square") return 0x4000;
    if (v == "y" || v == "triangle") return 0x8000;
    if (v == "lt" || v == "l2" || v == "left_trigger") return 0x0009;
    if (v == "rt" || v == "r2" || v == "right_trigger") return 0x000A;
    try {
        return static_cast<int>(std::stoul(value, nullptr, 0));
    } catch (...) {
        return fallback;
    }
}

void applyDiveKey(const std::string& key, const std::string& value)
{
    DiveConfig& c = g_config;
    if (key == "enabled") c.enabled = parseBool(value);
    else if (key == "diagnostics") c.diagnostics = parseBool(value);
    else if (key == "dive_key") c.diveKey = parseKey(value, c.diveKey);
    else if (key == "rise_key") c.riseKey = parseKey(value, c.riseKey);
    else if (key == "dive_button") c.diveButton = parseGamepadButton(value, c.diveButton);
    else if (key == "rise_button") c.riseButton = parseGamepadButton(value, c.riseButton);
    else if (key == "pitch_steering") c.pitchSteering = parseBool(value);
    else if (key == "pitch_axis") c.pitchAxis = value == "1" ? 1 : 0;
    else if (key == "pitch_deadzone_degrees") c.pitchDeadzoneDeg = parseFloat(value, c.pitchDeadzoneDeg, 0.0f, 80.0f);
    else if (key == "dive_speed") c.diveSpeed = parseFloat(value, c.diveSpeed, 0.1f, 20.0f);
    else if (key == "rise_speed") c.riseSpeed = parseFloat(value, c.riseSpeed, 0.1f, 20.0f);
    else if (key == "idle_rise_speed") c.idleRiseSpeed = parseFloat(value, c.idleRiseSpeed, -2.0f, 5.0f);
    else if (key == "acceleration") c.acceleration = parseFloat(value, c.acceleration, 0.1f, 100.0f);
    else if (key == "take_over_margin") c.takeOverMargin = parseFloat(value, c.takeOverMargin, 0.0f, 5.0f);
    else if (key == "plunge") c.plunge = parseFloat(value, c.plunge, 0.0f, 3.0f);
    else g_logger.warn("Unknown [Dive] key '" + key + "'.");
}

std::uint32_t parseFormId(const std::string& value, std::uint32_t fallback)
{
    try {
        return static_cast<std::uint32_t>(std::stoul(value, nullptr, 16));
    } catch (...) {
        return fallback;
    }
}

// [Underwater] water = <form id hex>, <Kd red>, <Kd green>, <Kd blue>, <haze>, <haze r>, <haze g>, <haze b>
void applyUnderwaterKey(const std::string& key, const std::string& value)
{
    UnderwaterFx::Config& c = g_fxConfig;
    if (key == "enabled") c.enabled = parseBool(value);
    else if (key == "diagnostics") c.diagnostics = parseBool(value);
    else if (key == "start_depth") c.startDepth = parseFloat(value, c.startDepth, 0.0f, 20.0f);
    else if (key == "oxygen_bar") c.oxygenBar = parseBool(value);
    else if (key == "menu_style") {
        const std::string v = toLowerAscii(value);
        if (v == "default" || v == "off" || v == "vanilla" || v == "none") c.menuStyle = UnderwaterFx::MenuStyle::kDefault;
        else if (v == "dark" || v == "dim") c.menuStyle = UnderwaterFx::MenuStyle::kDark;
        else if (v == "full" || v == "on" || v == "water") c.menuStyle = UnderwaterFx::MenuStyle::kFull;
        else g_logger.warn("Unknown [Underwater] menu_style '" + value + "' (use dark, default, or full).");
    }
    else if (key == "adaptation") c.adaptation = parseFloat(value, c.adaptation, 0.0f, 1.0f);
    else if (key == "tint_amount") c.tintAmount = parseFloat(value, c.tintAmount, 0.0f, 1.0f);
    else if (key == "brightness_floor") c.brightnessFloor = parseFloat(value, c.brightnessFloor, 0.0f, 1.0f);
    else if (key == "fade_per_second") c.fadePerSecond = parseFloat(value, c.fadePerSecond, 0.05f, 20.0f);
    else if (key == "water_probe") c.waterProbe = parseBool(value);
    else if (key == "experiment_key_a" || key == "brightness_down_key") c.experimentKeyA = parseKey(value, c.experimentKeyA);
    else if (key == "sun_probe_key") c.sunProbeKey = parseKey(value, c.sunProbeKey);
    else if (key == "surface_down_key") c.surfaceKeyDown = parseKey(value, c.surfaceKeyDown);
    else if (key == "surface_up_key") c.surfaceKeyUp = parseKey(value, c.surfaceKeyUp);
    else if (key == "caustics_key") c.causticsKey = parseKey(value, c.causticsKey);
    else if (key == "experiment_key_b" || key == "brightness_up_key") c.experimentKeyB = parseKey(value, c.experimentKeyB);
    else if (key == "experiment_a" || key == "experiment_b") {
        // "index*scale, index*scale, ..."
        auto& list = c.experiments[key == "experiment_a" ? 0 : 1];
        list.clear();
        std::size_t start = 0;
        while (start <= value.size()) {
            const std::size_t comma = value.find(',', start);
            const std::string item = trimCopy(value.substr(start, comma == std::string::npos ? std::string::npos : comma - start));
            const std::size_t star = item.find('*');
            if (star != std::string::npos) {
                UnderwaterFx::Experiment e;
                e.index = static_cast<int>(parseFloat(item.substr(0, star), -1.0f, -1.0f, 64.0f));
                e.scale = parseFloat(item.substr(star + 1), 1.0f, -1000.0f, 1000.0f);
                list.push_back(e);
            }
            if (comma == std::string::npos) break;
            start = comma + 1;
        }
    }
    else if (key == "fallback_imod") c.fallbackImod = parseFormId(value, c.fallbackImod);
    else if (key == "water") {
        std::string parts[8];
        std::size_t start = 0;
        int n = 0;
        for (; n < 8; ++n) {
            const std::size_t comma = value.find(',', start);
            parts[n] = trimCopy(value.substr(start, comma == std::string::npos ? std::string::npos : comma - start));
            if (comma == std::string::npos) { ++n; break; }
            start = comma + 1;
        }
        UnderwaterFx::WaterProfile p{};
        p.waterFormId = parseFormId(parts[0], 0);
        if (!p.waterFormId || n < 4) {
            g_logger.warn("[Underwater] water needs <form id>, <Kd r>, <Kd g>, <Kd b>[, <haze>, <r>, <g>, <b>]: '" +
                          value + "'");
            return;
        }
        for (int i = 0; i < 3; ++i) p.kd[i] = parseFloat(parts[1 + i], p.kd[i], 0.0f, 20.0f);
        if (n >= 5) p.haze = parseFloat(parts[4], p.haze, 0.0f, 1.0f);
        for (int i = 0; i < 3 && 5 + i < n; ++i) p.hazeColour[i] = parseFloat(parts[5 + i], p.hazeColour[i], 0.0f, 1.0f);
        c.profiles.push_back(p);
    } else g_logger.warn("Unknown [Underwater] key '" + key + "'.");
}


void applyShaderKey(const std::string& key, const std::string& value)
{
    RenderFx::Config& c = g_shaderConfig;
    try {
        if (key == "enabled") c.enabled = parseBool(value);
        else if (key == "near_plane") c.nearPlane = std::stof(value);
        else if (key == "max_distance") c.maxDistance = std::stof(value);
        else if (key == "inscatter_scale") c.inscatterScale = std::stof(value);
        else if (key == "distance_scale") c.distanceScale = std::stof(value);
        else if (key == "surface_brightness") c.surfaceBrightness = std::stof(value);
        else if (key == "surface_blend") c.surfaceBlend = std::stof(value);
        else if (key == "refraction") c.refraction = std::stof(value);
        else if (key == "lamp") c.lamp = std::stof(value);
        else if (key == "lamp_beam") c.lampBeam = std::stof(value);
        else if (key == "caustics") c.caustics = std::stof(value);
        else if (key == "caustics_scale") c.causticsScale = std::stof(value);
        else if (key == "caustics_blur") c.causticsBlur = std::stof(value);
        else if (key == "caustics_shadows") c.causticsShadows = std::stof(value);
        else if (key == "shafts") c.shafts = std::stof(value);
        else if (key == "shaft_scale") c.shaftScale = std::stof(value);
        else if (key == "shaft_shadows") c.shaftShadows = std::stof(value);
        else if (key == "glint") c.glint = std::stof(value);
        else if (key == "wave_size") c.waveSize = std::stof(value);
        else if (key == "wave_speed") c.waveSpeed = std::stof(value);
        else if (key == "wave_chop") c.waveChop = std::stof(value);
        else if (key == "wind_effect") c.windEffect = std::stof(value);
    } catch (const std::exception&) {
        g_logger.warn("Invalid [Shader] value for '" + key + "': '" + value + "'.");
    }
}

void applyFaunaKey(const std::string& key, const std::string& value)
{
    Fauna::Config& c = g_faunaConfig;
    try {
        if (key == "enabled") c.enabled = parseBool(value);
        else if (key == "shoals") c.shoals = std::stoi(value);
        else if (key == "density") c.density = std::stof(value);
        else if (key == "size") c.size = std::stof(value);
        else if (key == "speed") c.speed = std::stof(value);
        else if (key == "flee_distance") c.fleeDistance = std::stof(value);
        else if (key == "spawn_distance") c.spawnDistance = std::stof(value);
        else if (key == "shimmer") c.shimmer = std::stof(value);
        else if (key == "brightness") c.brightness = std::stof(value);
        else if (key == "living_planets_only") c.livingPlanetsOnly = parseBool(value);
        else if (key == "unknown_planets") c.unknownPlanets = parseBool(value);
        else g_logger.warn("Unknown [Fauna] key '" + key + "'.");
    } catch (const std::exception&) {
        g_logger.warn("Invalid [Fauna] value for '" + key + "': '" + value + "'.");
    }
}

void applyDrifterKey(const std::string& key, const std::string& value)
{
    Drifters::Config& c = g_drifterConfig;
    try {
        if (key == "enabled") c.enabled = parseBool(value);
        else if (key == "count") c.count = std::stoi(value);
        else if (key == "size") c.size = std::stof(value);
        else if (key == "speed") c.speed = std::stof(value);
        else if (key == "glow") c.glow = std::stof(value);
        else if (key == "brightness") c.brightness = std::stof(value);
        else if (key == "spawn_distance") c.spawnDistance = std::stof(value);
        else if (key == "min_depth") c.minDepth = std::stof(value);
        else g_logger.warn("Unknown [Jellies] key '" + key + "'.");
    } catch (const std::exception&) {
        g_logger.warn("Invalid [Jellies] value for '" + key + "': '" + value + "'.");
    }
}

void applyBenthosKey(const std::string& key, const std::string& value)
{
    Benthos::Config& c = g_benthosConfig;
    try {
        if (key == "enabled") c.enabled = parseBool(value);
        else if (key == "count") c.count = std::stoi(value);
        else if (key == "size") c.size = std::stof(value);
        else if (key == "hide_distance") c.hideDistance = std::stof(value);
        else if (key == "glow") c.glow = std::stof(value);
        else if (key == "brightness") c.brightness = std::stof(value);
        else if (key == "shadows") c.shadows = std::stof(value);
        else if (key == "skip_planets") {   // comma-separated planet form IDs (hex)
            c.skipPlanets.clear();
            std::size_t at = 0;
            while (at < value.size()) {
                const std::size_t comma = value.find(',', at);
                const std::string item = trimCopy(value.substr(at, comma == std::string::npos ? std::string::npos : comma - at));
                if (!item.empty()) c.skipPlanets.push_back(static_cast<std::uint32_t>(std::stoul(item, nullptr, 16)));
                if (comma == std::string::npos) break;
                at = comma + 1;
            }
        }
        else g_logger.warn("Unknown [Seabed] key '" + key + "'.");
    } catch (const std::exception&) {
        g_logger.warn("Invalid [Seabed] value for '" + key + "': '" + value + "'.");
    }
}

void applyBubbleKey(const std::string& key, const std::string& value)
{
    Bubbles::Config& c = g_bubbleConfig;
    try {
        if (key == "enabled") c.enabled = parseBool(value);
        else if (key == "breath") c.breath = parseBool(value);
        else if (key == "ambient") c.ambient = parseBool(value);
        else if (key == "density") c.density = std::stof(value);
        else if (key == "size") c.size = std::stof(value);
        else if (key == "brightness") c.brightness = std::stof(value);
        else g_logger.warn("Unknown [Bubbles] key '" + key + "'.");
    } catch (const std::exception&) {
        g_logger.warn("Invalid [Bubbles] value for '" + key + "': '" + value + "'.");
    }
}

void applyDryKey(const std::string& key, const std::string& value)
{
    DryVolumes::Config& c = g_dryConfig;
    if (key == "enabled") c.enabled = parseBool(value);
    else if (key == "diagnostics") c.diagnostics = parseBool(value);
    else if (key == "allow_underwater_building") c.allowUnderwaterBuilding = parseBool(value);
    else g_logger.warn("Unknown [DryHabs] key '" + key + "'.");
}

void applyOutpostKey(const std::string& key, const std::string& value)
{
    DryVolumes::Config& c = g_dryConfig;
    if (key == "allow_underwater_building") c.allowUnderwaterBuilding = parseBool(value);
    else g_logger.warn("Unknown [Outpost] key '" + key + "'.");
}

void applyIniConfig()
{
    const std::filesystem::path iniPath = std::filesystem::path("Data") / "SFSE" / "Plugins" / "SeaField.ini";
    std::ifstream stream(iniPath);
    if (!stream.is_open()) {
        g_logger.info("Config not found at " + iniPath.string() + ", using defaults.");
        return;
    }
    std::string line, section;
    while (std::getline(stream, line)) {
        std::string s = trimCopy(line);
        if (s.empty() || s[0] == ';' || s[0] == '#') continue;
        if (s.front() == '[' && s.back() == ']') {
            section = toLowerAscii(trimCopy(s.substr(1, s.size() - 2)));
            continue;
        }
        const std::size_t eq = s.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = toLowerAscii(trimCopy(s.substr(0, eq)));
        std::string value = trimCopy(s.substr(eq + 1));
        if (const auto sc = value.find(';'); sc != std::string::npos) value = trimCopy(value.substr(0, sc));
        if (key == "loglevel" && !value.empty()) {
            if (!g_logger.setLevelFromString(value)) g_logger.warn("Invalid log level '" + value + "'.");
        } else if (key == "render_probe" && !value.empty()) {
            g_renderProbe = parseBool(value);
        } else if (section == "dive") {
            applyDiveKey(key, value);
        } else if (section == "underwater") {
            applyUnderwaterKey(key, value);
        } else if (section == "shader") {
            applyShaderKey(key, value);
        } else if (section == "fauna") {
            applyFaunaKey(key, value);
        } else if (section == "jellies") {
            applyDrifterKey(key, value);
        } else if (section == "seabed") {
            applyBenthosKey(key, value);
        } else if (section == "bubbles") {
            applyBubbleKey(key, value);
        } else if (section == "dryhabs") {
            applyDryKey(key, value);
        } else if (section == "outpost") {
            applyOutpostKey(key, value);
        }
    }
}
}

extern "C"
{
__declspec(dllexport) SFSEPluginVersionData SFSEPlugin_Version = {
    SFSEPluginVersionData::kVersion,
    1,
    "SeaField",
    "comespm",
    SFSEPluginVersionData::kAddressIndependence_AddressLibraryV2,
    SFSEPluginVersionData::kStructureIndependence_NoStructs,
    { RUNTIME_VERSION_1_15_222, 0 },
    0,
    0,
    0
};
}

extern "C" __declspec(dllexport) bool SFSEPlugin_Load(const SFSEInterface* sfse)
{
    try {
        if (!g_logger.initialize()) {
            return false;
        }
        applyIniConfig();
        g_logger.info("SeaField load start.");
        if (!SwimHook::install(g_logger, g_config)) {
            g_logger.error("SeaField: swim hooks not installed; vanilla swimming unchanged.");
            return true;
        }
        CameraHook::install(sfse, g_logger);
        DryVolumes::configure(g_dryConfig);
        DryVolumes::install(sfse, g_logger);
        UnderwaterFx::install(sfse, g_logger, g_fxConfig);
        Fauna::configure(g_faunaConfig);
        Drifters::configure(g_drifterConfig);
        Benthos::configure(g_benthosConfig);
        Bubbles::configure(g_bubbleConfig);
        RenderFx::install(g_logger, g_shaderConfig);
        PapyrusBridge::init(g_logger);
        if (g_renderProbe) {
            RenderProbe::install(g_logger);
        }
        // Reset per-session state on loads (PD_HelmetAir is re-checked on the next swim) and register Papyrus natives.
        if (auto* messaging = static_cast<SFSEMessagingInterface*>(sfse->QueryInterface(kInterface_Messaging))) {
            messaging->RegisterListener(sfse->GetPluginHandle(), "SFSE", [](SFSEMessagingInterface::Message* msg) {
                if (!msg) return;
                PapyrusBridge::tryRegister("sfse_msg");
                if (msg->type == SFSEMessagingInterface::kMessage_PreLoadGame ||
                    msg->type == SFSEMessagingInterface::kMessage_PostLoadGame) {
                    UnderwaterFx::onGameLoad();
                }
            });
        }
        g_logger.info(std::string("SeaField loaded (dive control ") + (g_config.enabled ? "on" : "off") +
                      ", diagnostics " + (g_config.diagnostics ? "on" : "off") + ").");
        return true;
    } catch (const std::exception& ex) {
        g_logger.error(std::string("Unhandled exception in SFSEPlugin_Load: ") + ex.what());
        return false;
    } catch (...) {
        g_logger.error("Unhandled unknown exception in SFSEPlugin_Load.");
        return false;
    }
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module);
    }
    return TRUE;
}
