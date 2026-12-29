#pragma once

#include <string>
#include <vector>

namespace pl {

inline constexpr double kDefaultLatencyCompMs = 60.0;
inline constexpr unsigned int kMinFramesPerBuffer = 64;
inline constexpr unsigned int kMaxFramesPerBuffer = 4096;

struct GlobalConfig {
    // Audio backend selected for the TUI: "auto", "pipewire",
    // "pipewire-app", "rtaudio", "rtaudio:pulse", ... Explicit CLI backends
    // are persisted here so the next launch without an argument reuses them.
    std::string audioBackend = "auto";
    std::string interpolationMode = "lofi"; // "lofi" or "smooth"
    double latencyCompMs = kDefaultLatencyCompMs;
    double clockCompMs = 0.0;
    // Auto-calibrate compensation values from backend stream latency. When
    // true the stored ms values are ignored and replaced on stream open.
    bool latencyCompAuto = true;
    bool clockCompAuto = true;
    // Last value written by auto-calibration. A persisted manual edit of
    // *_comp_ms while *_comp_auto stayed true is detected by comparing it to
    // this marker, so hand-edited config values are not silently overwritten.
    bool clockCompAutoValueValid = false;
    double clockCompAutoValueMs = 0.0;
    bool latencyCompAutoValueValid = false;
    double latencyCompAutoValueMs = 0.0;
    int configVersion = 0;
    bool playMetronome = false;
    std::vector<int> hiddenDevices;
    int theme = 0;
    unsigned int framesPerBuffer = 1024;
    float offsetInterpFactor = 0.05f;
    float metronomeVolume = 0.5f;
    float outputGain = 1.0f;
    float inputGain = 1.0f;
    // Last activated output/input route (F1/F2 "*"/"u"): device names are
    // used to re-resolve backend ids across launches (and across backends),
    // with the stored id as fallback.
    std::string outputDeviceName;
    int outputDeviceId = -1;
    unsigned int outputFirstChannel = 0;
    std::string inputDeviceName;
    int inputDeviceId = -1;
    unsigned int inputFirstChannel = 0;
};

// Global config file, v1-style: ~/.pulselooper2 (JSON).
std::string globalConfigPath();
bool loadGlobalConfig(GlobalConfig& config, std::string& error);
bool saveGlobalConfig(const GlobalConfig& config, std::string& error);

// Shared helper for all JSON/text state files: write to <path>.tmp then
// rename over <path> so a crash never leaves a truncated config/session.
bool writeFileAtomic(const std::string& path, const std::string& contents,
                     std::string& error);

} // namespace pl
