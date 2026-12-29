#include "config.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "core/json.hpp"

namespace pl {

namespace {
constexpr int kCurrentConfigVersion = 2;

bool writeFileAtomicImpl(const std::string& path, const std::string& contents,
                         std::string& error) {
    const std::string tmpPath = path + ".tmp";
    {
        std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
        if (!out) {
            error = "cannot write " + tmpPath;
            return false;
        }
        out.write(contents.data(),
                  static_cast<std::streamsize>(contents.size()));
        out.flush();
        if (!out) {
            error = "error writing " + tmpPath;
            return false;
        }
    }
    std::error_code ec;
    std::filesystem::rename(tmpPath, path, ec);
    if (ec) {
        std::filesystem::remove(tmpPath, ec);
        error = "cannot replace " + path;
        return false;
    }
    return true;
}
} // namespace

bool writeFileAtomic(const std::string& path, const std::string& contents,
                     std::string& error) {
    error.clear();
    if (writeFileAtomicImpl(path, contents, error)) return true;
    std::error_code ignored;
    std::filesystem::remove(path + ".tmp", ignored);
    return false;
}

std::string globalConfigPath() {
    const char* home = std::getenv("HOME");
    std::string base = (home && *home) ? std::string(home) : std::string(".");
    return (std::filesystem::path(base) / ".pulselooper2").string();
}

bool loadGlobalConfig(GlobalConfig& config, std::string& error) {
    error.clear();
    const std::string path = globalConfigPath();
    std::ifstream in(path);
    if (!in) return false; // no config yet is not an error
    std::stringstream ss;
    ss << in.rdbuf();

    json::Value root;
    std::string parseError;
    if (!json::parse(ss.str(), root, parseError) || !root.isObject()) {
        error = "invalid global config: " + parseError;
        return false;
    }
    config.audioBackend =
        root.getString("audio_backend", config.audioBackend);
    if (config.audioBackend.empty()) config.audioBackend = "auto";
    config.interpolationMode =
        root.getString("interpolation_mode", config.interpolationMode);
    const int loadedVersion = root.getInt("config_version", 0);
    config.configVersion = loadedVersion;
    const bool legacyConfig = loadedVersion < kCurrentConfigVersion;

    const json::Value* latencyMsValue = root.get("latency_comp_ms");
    const json::Value* clockMsValue = root.get("clock_comp_ms");
    const bool hasLatencyMs =
        latencyMsValue && latencyMsValue->type == json::Value::Type::Number;
    const bool hasClockMs =
        clockMsValue && clockMsValue->type == json::Value::Type::Number;
    if (hasLatencyMs) config.latencyCompMs = latencyMsValue->number;
    if (hasClockMs) config.clockCompMs = clockMsValue->number;

    const bool latencyAutoInFile =
        root.getBool("latency_comp_auto", config.latencyCompAuto);
    const bool clockAutoInFile =
        root.getBool("clock_comp_auto", config.clockCompAuto);
    const json::Value* latencyAutoValue = root.get("latency_comp_auto_value_ms");
    const json::Value* clockAutoValue = root.get("clock_comp_auto_value_ms");

    auto resolveCompensation = [&](bool hasMs, double ms, bool autoInFile,
                                   const json::Value* autoValue,
                                   bool& autoOut, bool& autoValueValid,
                                   double& autoValueMs) {
        autoValueValid = false;
        autoValueMs = 0.0;
        if (!autoInFile) {
            autoOut = false;
            return;
        }
        if (!hasMs) {
            autoOut = true;
            return;
        }
        if (legacyConfig) {
            // Pre-versioned configs always wrote clock_comp_ms/latency_comp_ms,
            // including auto-calibrated values. Preserve the explicit value as
            // manual rather than silently replacing a user edit on next open.
            autoOut = false;
            return;
        }
        if (autoValue && autoValue->type == json::Value::Type::Number) {
            if (std::abs(ms - autoValue->number) > 1e-6) {
                // Hand-edited *_comp_ms while *_comp_auto stayed true.
                autoOut = false;
                return;
            }
            autoOut = true;
            autoValueValid = true;
            autoValueMs = autoValue->number;
            return;
        }
        // New-format config with auto enabled but no marker yet (e.g. user
        // re-enabled auto by editing the file).
        autoOut = true;
    };

    bool latencyAuto = false;
    resolveCompensation(hasLatencyMs, config.latencyCompMs, latencyAutoInFile,
                        latencyAutoValue, latencyAuto,
                        config.latencyCompAutoValueValid,
                        config.latencyCompAutoValueMs);
    config.latencyCompAuto = latencyAuto;
    bool clockAuto = false;
    resolveCompensation(hasClockMs, config.clockCompMs, clockAutoInFile,
                        clockAutoValue, clockAuto,
                        config.clockCompAutoValueValid,
                        config.clockCompAutoValueMs);
    config.clockCompAuto = clockAuto;

    config.playMetronome = root.getBool("play_metronome", config.playMetronome);
    config.theme = root.getInt("theme", config.theme);
    const int loadedFrames = root.getInt(
        "frames_per_buffer", static_cast<int>(config.framesPerBuffer));
    config.framesPerBuffer = static_cast<unsigned int>(std::max(
        static_cast<int>(kMinFramesPerBuffer),
        std::min(static_cast<int>(kMaxFramesPerBuffer), loadedFrames)));
    config.offsetInterpFactor = static_cast<float>(
        root.getNumber("offset_interp_factor", config.offsetInterpFactor));
    config.metronomeVolume = static_cast<float>(
        root.getNumber("metronome_volume", config.metronomeVolume));
    config.outputGain = static_cast<float>(
        root.getNumber("output_gain", config.outputGain));
    config.inputGain = static_cast<float>(
        root.getNumber("input_gain", config.inputGain));
    config.outputDeviceName =
        root.getString("output_device_name", config.outputDeviceName);
    config.outputDeviceId =
        root.getInt("output_device_id", config.outputDeviceId);
    config.outputFirstChannel = static_cast<unsigned int>(
        std::max(0, root.getInt("output_first_channel",
                                static_cast<int>(config.outputFirstChannel))));
    config.inputDeviceName =
        root.getString("input_device_name", config.inputDeviceName);
    config.inputDeviceId = root.getInt("input_device_id", config.inputDeviceId);
    config.inputFirstChannel = static_cast<unsigned int>(
        std::max(0, root.getInt("input_first_channel",
                                static_cast<int>(config.inputFirstChannel))));

    config.hiddenDevices.clear();
    if (const json::Value* hidden = root.get("hidden_devices")) {
        if (hidden->isArray()) {
            for (const auto& v : hidden->array) {
                if (v.type == json::Value::Type::Number) {
                    config.hiddenDevices.push_back(
                        static_cast<int>(v.number));
                }
            }
        }
    }
    return true;
}

bool saveGlobalConfig(const GlobalConfig& config, std::string& error) {
    error.clear();
    json::Value root = json::Value::makeObject();
    root.object["config_version"] =
        json::Value::makeNumber(kCurrentConfigVersion);
    root.object["audio_backend"] =
        json::Value::makeString(config.audioBackend.empty() ? "auto"
                                                            : config.audioBackend);
    root.object["interpolation_mode"] = json::Value::makeString(config.interpolationMode);
    root.object["latency_comp_ms"] = json::Value::makeNumber(config.latencyCompMs);
    root.object["clock_comp_ms"] = json::Value::makeNumber(config.clockCompMs);
    root.object["latency_comp_auto"] =
        json::Value::makeBool(config.latencyCompAuto);
    root.object["clock_comp_auto"] =
        json::Value::makeBool(config.clockCompAuto);
    if (config.latencyCompAuto && config.latencyCompAutoValueValid) {
        root.object["latency_comp_auto_value_ms"] =
            json::Value::makeNumber(config.latencyCompAutoValueMs);
    }
    if (config.clockCompAuto && config.clockCompAutoValueValid) {
        root.object["clock_comp_auto_value_ms"] =
            json::Value::makeNumber(config.clockCompAutoValueMs);
    }
    root.object["play_metronome"] = json::Value::makeBool(config.playMetronome);
    root.object["theme"] = json::Value::makeNumber(config.theme);
    root.object["frames_per_buffer"] = json::Value::makeNumber(
        std::max(kMinFramesPerBuffer,
                 std::min(kMaxFramesPerBuffer, config.framesPerBuffer)));
    root.object["offset_interp_factor"] =
        json::Value::makeNumber(config.offsetInterpFactor);
    root.object["metronome_volume"] =
        json::Value::makeNumber(config.metronomeVolume);
    root.object["output_gain"] = json::Value::makeNumber(config.outputGain);
    root.object["input_gain"] = json::Value::makeNumber(config.inputGain);
    root.object["output_device_name"] =
        json::Value::makeString(config.outputDeviceName);
    root.object["output_device_id"] =
        json::Value::makeNumber(config.outputDeviceId);
    root.object["output_first_channel"] =
        json::Value::makeNumber(config.outputFirstChannel);
    root.object["input_device_name"] =
        json::Value::makeString(config.inputDeviceName);
    root.object["input_device_id"] = json::Value::makeNumber(config.inputDeviceId);
    root.object["input_first_channel"] =
        json::Value::makeNumber(config.inputFirstChannel);

    json::Value hidden = json::Value::makeArray();
    for (int id : config.hiddenDevices) {
        hidden.array.push_back(json::Value::makeNumber(id));
    }
    root.object["hidden_devices"] = std::move(hidden);

    return writeFileAtomic(globalConfigPath(), json::serialize(root, 2), error);
}

} // namespace pl
