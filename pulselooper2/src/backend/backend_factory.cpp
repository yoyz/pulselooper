#include "backend_factory.hpp"

#include <algorithm>
#include <cctype>

#include "core/debug_log.hpp"
#include "pipewire_backend.hpp"
#include "rtaudio_backend.hpp"
#include "rtmidi_backend.hpp"

namespace pl {

namespace {
std::string toLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::unique_ptr<AudioBackend> createRtAudioAuto() {
    // Prefer sound-server APIs (Pulse/PipeWire-Pulse, native PipeWire, JACK)
    // so devices owned by the server are not skipped as busy ALSA PCMs.
    for (const char* api : {"pulse", "pipe", "jack", "alsa"}) {
        auto candidate = std::make_unique<RtAudioBackend>(api);
        std::string probeError;
        auto devices = candidate->listDevices(probeError);
        if (!devices.empty()) {
            debugLog(std::string("Audio backend auto-selected: rtaudio:") +
                     api + " (" + std::to_string(devices.size()) +
                     " devices)");
            return candidate;
        }
        debugLog(std::string("Audio API rtaudio:") + api +
                 " unavailable: " + probeError);
    }
    debugLog("Audio backend auto-selection found no devices, falling back to rtaudio default");
    return std::make_unique<RtAudioBackend>();
}
} // namespace

std::vector<std::string> availableAudioBackends() {
    return {"auto", "pipewire", "pipewire-app", "rtaudio", "rtaudio:alsa",
            "rtaudio:pulse", "rtaudio:jack", "rtaudio:pipe"};
}

std::vector<std::string> availableMidiBackends() {
    return {"rtmidi"};
}

bool isApplicationStreamDeviceId(int id) { return isAppStreamId(id); }

bool audioBackendHandlesApplicationStreams(const std::string& spec) {
    const std::string lower = toLower(spec);
    return lower == "pipewire" || lower == "pipewire-app";
}

std::unique_ptr<AudioBackend> createAudioBackend(const std::string& spec,
                                                 std::string& error) {
    error.clear();
    std::string lower = toLower(spec);
    if (lower.empty() || lower == "auto") {
        // Native PipeWire first on Linux when the server exposes usable
        // devices, then the portable RtAudio auto-selection chain.
#ifdef PL_HAVE_PIPEWIRE
        {
            auto candidate = std::make_unique<PipeWireBackend>(false);
            std::string probeError;
            auto devices = candidate->listDevices(probeError);
            if (!devices.empty()) {
                debugLog("Audio backend auto-selected: pipewire (" +
                         std::to_string(devices.size()) + " devices)");
                return candidate;
            }
            debugLog("Audio backend pipewire unavailable/empty: " +
                     (probeError.empty() ? std::string("no devices")
                                         : probeError));
        }
#else
        debugLog("Audio backend pipewire unavailable: not compiled");
#endif
        return createRtAudioAuto();
    }
    if (lower == "rtaudio") {
        return createRtAudioAuto();
    }
    if (lower == "pipewire") {
#ifdef PL_HAVE_PIPEWIRE
        return std::make_unique<PipeWireBackend>(false);
#else
        error = "PipeWire support not compiled (install libpipewire-0.3-dev)";
        return nullptr;
#endif
    }
    if (lower == "pipewire-app") {
#ifdef PL_HAVE_PIPEWIRE
        return std::make_unique<PipeWireBackend>(true);
#else
        error = "PipeWire support not compiled (install libpipewire-0.3-dev)";
        return nullptr;
#endif
    }
    if (lower.rfind("rtaudio:", 0) == 0) {
        std::string api = lower.substr(8);
        auto backend = std::make_unique<RtAudioBackend>(api);
        // Validate the API eagerly so callers get an error from the factory.
        std::string probeError;
        auto devices = backend->listDevices(probeError);
        if (!probeError.empty() && devices.empty() &&
            probeError.find("not compiled") != std::string::npos) {
            error = probeError;
            return nullptr;
        }
        return backend;
    }
    error = "unknown audio backend '" + spec +
            "' (available: auto, pipewire, pipewire-app, rtaudio, "
            "rtaudio:<api>)";
    return nullptr;
}

std::unique_ptr<MidiBackend> createMidiBackend(const std::string& spec,
                                               std::string& error) {
    error.clear();
    if (toLower(spec) == "rtmidi") {
        return std::make_unique<RtMidiBackend>();
    }
    error = "unknown MIDI backend '" + spec + "' (available: rtmidi)";
    return nullptr;
}

} // namespace pl
