#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#include "backend/backend_factory.hpp"
#include "core/config.hpp"
#include "core/debug_log.hpp"
#include "ui/app.hpp"

namespace {

void printUsage() {
    std::cout
        << "PulseLooper 2 — backend-agnostic audio looper\n\n"
        << "Usage:\n"
        << "  pulselooper2 [workspace] [backend]        launch the TUI\n"
        << "  pulselooper2 --tui [workspace] [backend]  launch the TUI\n"
        << "  pulselooper2 --backend <spec> [workspace] launch the TUI with backend\n"
        << "  pulselooper2 --list-backends\n"
        << "  pulselooper2 --list-audio [backend]      (default: auto)\n"
        << "  pulselooper2 --list-midi [backend]       (default: rtmidi)\n"
        << "  pulselooper2 --tone [backend] [seconds]  (default: auto, 1s)\n"
        << "  pulselooper2 --help\n\n"
        << "Audio backends: auto, pipewire, pipewire-app, rtaudio, rtaudio:alsa,\n"
        << "                rtaudio:pulse, rtaudio:jack, rtaudio:pipe\n"
        << "MIDI backends:  rtmidi\n\n"
        << "An explicit TUI backend is saved in ~/.pulselooper2 and reused on the\n"
        << "next launch when no backend argument is given. `auto` prefers the native\n"
        << "PipeWire backend when available, then falls back to RtAudio.\n";
}

// C libraries (ALSA, RtAudio, PulseAudio...) write directly to stderr, which
// corrupts the curses screen. Redirect fd 2 to a dedicated log file (rewritten
// on each launch) before any backend is created.
constexpr const char* kStderrLogPath = "/tmp/pulselooper.stderr.log";
constexpr double kToneAmplitude = 0.2;

void redirectStderrToLog() {
    // O_NOFOLLOW + 0600: the fixed /tmp path must not be redirected through a
    // symlink planted by another local user.
    const int fd = ::open(kStderrLogPath,
                          O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW,
                          0600);
    if (fd < 0) return;
    ::dup2(fd, STDERR_FILENO);
    if (fd != STDERR_FILENO) ::close(fd);
}

void reportOnTty(const std::string& message) {
    std::ofstream tty("/dev/tty");
    if (tty) tty << message << "\n";
}

int runTui(const std::string& workspace, const std::string& cliBackendSpec) {
    pl::debugLogInit();
    redirectStderrToLog();

    pl::GlobalConfig config;
    std::string configError;
    pl::loadGlobalConfig(config, configError);
    if (!configError.empty()) {
        pl::debugLog("main: config load warning: " + configError);
    }
    std::string wantedBackend =
        config.audioBackend.empty() ? std::string("auto") : config.audioBackend;
    if (!cliBackendSpec.empty()) {
        wantedBackend = cliBackendSpec;
    } else {
        pl::debugLog("main: using configured backend=" + wantedBackend);
    }

    pl::debugLog("main: launch TUI workspace=" + workspace +
                 " backendSpec=" + wantedBackend +
                 " (stderr -> " + kStderrLogPath + ")");
    std::string error;
    auto backend = pl::createAudioBackend(wantedBackend, error);
    if (!backend) {
        pl::debugLog("main: backend creation FAILED: " + error);
        reportOnTty("Error: " + error);
        return 1;
    }
    if (!cliBackendSpec.empty()) {
        // Explicit CLI backend becomes the persisted default for next
        // launches (only after it was validated successfully).
        config.audioBackend = cliBackendSpec;
        std::string saveError;
        if (!pl::saveGlobalConfig(config, saveError)) {
            pl::debugLog("main: persist CLI backend FAILED: " + saveError);
        } else {
            pl::debugLog("main: persisted CLI backend=" + cliBackendSpec);
        }
    }
    const std::string runtimeSpec = backend->name();
    pl::debugLog("main: backend created spec=" + wantedBackend +
                 " runtime=" + runtimeSpec);
    pl::ui::App app(workspace, runtimeSpec, std::move(backend));
    return app.run();
}

int listBackends() {
    std::cout << "Audio backends:";
    for (const auto& name : pl::availableAudioBackends()) std::cout << " " << name;
    std::cout << "\nMIDI backends:";
    for (const auto& name : pl::availableMidiBackends()) std::cout << " " << name;
    std::cout << "\n";
    return 0;
}

int listAudio(const std::string& spec) {
    std::string error;
    auto backend = pl::createAudioBackend(spec, error);
    if (!backend) {
        std::cerr << "Error: " << error << "\n";
        return 1;
    }
    auto devices = backend->listDevices(error);
    if (!error.empty()) {
        std::cerr << "Error: " << error << "\n";
        return 1;
    }
    std::cout << "Audio backend: " << backend->name() << " (" << spec << ")\n";
    if (devices.empty()) {
        std::cout << "  (no devices)\n";
        return 0;
    }
    for (const auto& dev : devices) {
        std::cout << "  [" << dev.id << "] " << dev.displayName << "  in="
                  << dev.inputChannels << " out=" << dev.outputChannels;
        if (dev.defaultSampleRate > 0) {
            std::cout << " rate=" << static_cast<unsigned int>(dev.defaultSampleRate);
        }
        if (dev.isDefaultOutput) std::cout << " (default out)";
        if (dev.isDefaultInput) std::cout << " (default in)";
        std::cout << "\n";
    }
    return 0;
}

int listMidi(const std::string& spec) {
    std::string error;
    auto backend = pl::createMidiBackend(spec, error);
    if (!backend) {
        std::cerr << "Error: " << error << "\n";
        return 1;
    }
    auto inputs = backend->listInputPorts(error);
    if (!error.empty()) {
        std::cerr << "Error listing MIDI inputs: " << error << "\n";
        return 1;
    }
    auto outputs = backend->listOutputPorts(error);
    if (!error.empty()) {
        std::cerr << "Error listing MIDI outputs: " << error << "\n";
        return 1;
    }
    std::cout << "MIDI backend: " << backend->name() << " (" << spec << ")\n";
    std::cout << "  inputs (" << inputs.size() << "):\n";
    for (const auto& p : inputs) std::cout << "    " << p.index << ": " << p.name << "\n";
    std::cout << "  outputs (" << outputs.size() << "):\n";
    for (const auto& p : outputs) std::cout << "    " << p.index << ": " << p.name << "\n";
    return 0;
}

int playTone(const std::string& spec, double seconds) {
    std::string error;
    auto backend = pl::createAudioBackend(spec, error);
    if (!backend) {
        std::cerr << "Error: " << error << "\n";
        return 1;
    }
    double phase = 0.0;
    const double freq = 440.0;
    pl::AudioStreamConfig config;
    config.outputChannels = 2;
    config.inputChannels = 0;
    config.sampleRate = 44100;
    config.bufferFrames = 1024;
    std::atomic<unsigned int> actualRate{config.sampleRate};

    bool ok = backend->openStream(
        config,
        [&phase, freq, &actualRate](float* out, const float* /*in*/,
                                    unsigned int frames) {
            const double rate = static_cast<double>(actualRate.load());
            for (unsigned int i = 0; i < frames; ++i) {
                float s = static_cast<float>(kToneAmplitude * std::sin(phase));
                out[i * 2] = s;
                out[i * 2 + 1] = s;
                phase += 2.0 * M_PI * freq / rate;
            }
        },
        error);
    if (!ok) {
        std::cerr << "Error opening stream: " << error << "\n";
        return 1;
    }
    const unsigned int negotiatedRate =
        backend->sampleRate() > 0 ? backend->sampleRate() : config.sampleRate;
    actualRate.store(negotiatedRate);
    std::cout << "Playing 440 Hz tone for " << seconds << "s at "
              << negotiatedRate << " Hz, buffer "
              << backend->bufferFrames() << " frames...\n";
    backend->startStream();
    std::this_thread::sleep_for(
        std::chrono::duration<double>(seconds));
    backend->stopStream();
    backend->closeStream();
    std::cout << "Done.\n";
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        return runTui("/tmp/pulselooper2", "");
    }
    std::string cmd = argv[1];
    if (cmd == "--help" || cmd == "-h") {
        printUsage();
        return 0;
    }
    if (cmd == "--backend" || cmd == "--audio" || cmd == "--audio-backend") {
        if (argc < 3) {
            std::cerr << "Error: " << cmd << " requires a backend spec\n";
            printUsage();
            return 1;
        }
        const std::string workspace = argc > 3 ? argv[3] : "/tmp/pulselooper2";
        return runTui(workspace, argv[2]);
    }
    if (cmd == "--tui") {
        const std::string workspace = argc > 2 ? argv[2] : "/tmp/pulselooper2";
        // No backend argument => use the persisted/config default (auto).
        const std::string backend = argc > 3 ? argv[3] : "";
        return runTui(workspace, backend);
    }
    if (cmd == "--list-backends") {
        return listBackends();
    }
    if (cmd == "--list-audio") {
        return listAudio(argc > 2 ? argv[2] : "auto");
    }
    if (cmd == "--list-midi") {
        return listMidi(argc > 2 ? argv[2] : "rtmidi");
    }
    if (cmd == "--tone") {
        std::string spec = argc > 2 ? argv[2] : "auto";
        double seconds = argc > 3 ? std::atof(argv[3]) : 1.0;
        if (seconds <= 0.0) seconds = 1.0;
        return playTone(spec, seconds);
    }
    if (!cmd.empty() && cmd[0] != '-') {
        // Existing syntax: pulselooper2 [workspace] [backend].
        return runTui(cmd, argc > 2 ? argv[2] : "");
    }
    std::cerr << "Unknown option: " << cmd << "\n";
    printUsage();
    return 1;
}
