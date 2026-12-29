#include "app.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <curses.h>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>
#include <utility>

#include "backend/backend_factory.hpp"
#include "core/debug_log.hpp"
#include "core/session.hpp"
#include "ui/draw.hpp"
#include "ui/theme.hpp"

namespace pl {
namespace ui {

namespace {
const char* kVersion = "2.0.0";
volatile std::sig_atomic_t g_quitSignal = 0;

void handleQuitSignal(int /*sig*/) { g_quitSignal = 1; }

std::string keyName(int key) {
    if (key >= 32 && key < 127) {
        std::string s = "'";
        s.push_back(static_cast<char>(key));
        s.push_back('\'');
        return s;
    }
    switch (key) {
        case KEY_UP: return "KEY_UP";
        case KEY_DOWN: return "KEY_DOWN";
        case KEY_LEFT: return "KEY_LEFT";
        case KEY_RIGHT: return "KEY_RIGHT";
        case KEY_ENTER: return "KEY_ENTER";
        case 10: return "ENTER(LF)";
        case 13: return "ENTER(CR)";
        case KEY_BACKSPACE: return "KEY_BACKSPACE";
        case KEY_DC: return "KEY_DC";
        case KEY_PPAGE: return "KEY_PPAGE";
        case KEY_NPAGE: return "KEY_NPAGE";
        case KEY_HOME: return "KEY_HOME";
        case KEY_END: return "KEY_END";
        case KEY_RESIZE: return "KEY_RESIZE";
        case KEY_F(1): return "KEY_F1";
        case KEY_F(2): return "KEY_F2";
        case KEY_F(3): return "KEY_F3";
        case KEY_F(4): return "KEY_F4";
        case 27: return "ESC";
        default: return "code_" + std::to_string(key);
    }
}

void logDeviceList(const std::vector<AudioDeviceInfo>& list) {
    debugLog("Devices refreshed: " + std::to_string(list.size()) +
             " device(s)");
    for (const auto& d : list) {
        char line[256];
        std::snprintf(line, sizeof(line),
                      "  dev id=%d in=%u out=%u rate=%.0f defIn=%d "
                      "defOut=%d name=%s",
                      d.id, d.inputChannels, d.outputChannels,
                      d.defaultSampleRate, d.isDefaultInput ? 1 : 0,
                      d.isDefaultOutput ? 1 : 0, d.displayName.c_str());
        debugLog(line);
    }
}

double clampBpmRounded(double bpm) {
    if (!std::isfinite(bpm)) return 120.0;
    const double clamped = std::max(30.0, std::min(300.0, bpm));
    return std::round(clamped * 100.0) / 100.0;
}

std::string formatBpm(double bpm) {
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%.2f", bpm);
    return buf;
}

unsigned int nextBufferFrames(unsigned int current, int delta) {
    // Offer practical power-of-two buffer sizes so low-latency values below
    // the old 256-frame floor stay reachable from the options menu.
    static constexpr unsigned int kChoices[] = {
        kMinFramesPerBuffer, 128, 256, 512, 1024, 2048, kMaxFramesPerBuffer};
    if (delta > 0) {
        for (unsigned int value : kChoices) {
            if (value > current) return value;
        }
        return kMaxFramesPerBuffer;
    }
    unsigned int result = kMinFramesPerBuffer;
    for (unsigned int value : kChoices) {
        if (value < current) result = value;
    }
    return result;
}
} // namespace

App::App(std::string workspaceDir, std::string backendSpec,
         std::unique_ptr<AudioBackend> backend)
    : workspace_(std::move(workspaceDir)),
      backendSpec_(std::move(backendSpec)) {
    debugLogInit();
    debugLog("App init: workspace=" + workspace_ + " backendSpec=" +
             backendSpec_ +
             " backendName=" + (backend ? backend->name() : "<null>"));

    std::error_code ec;
    std::filesystem::create_directories(workspace_, ec);

    engine_ = std::make_unique<LooperEngine>(std::move(backend));

    // Global configuration (v1-style ~/.pulselooper2).
    std::string configError;
    loadGlobalConfig(config_, configError);
    if (!configError.empty()) initialStatus_ = "Config: " + configError;
    hiddenDevices_.insert(config_.hiddenDevices.begin(),
                          config_.hiddenDevices.end());
    themeIdx_ = config_.theme;
    bufferFrames_ = std::max(kMinFramesPerBuffer,
                             std::min(kMaxFramesPerBuffer,
                                      config_.framesPerBuffer));

    engine_->setSmoothInterpolation(config_.interpolationMode == "smooth");
    engine_->setLatencyCompMs(config_.latencyCompMs);
    engine_->setClockCompMs(config_.clockCompMs);
    engine_->setLatencyCompAuto(config_.latencyCompAuto);
    engine_->setClockCompAuto(config_.clockCompAuto);
    engine_->setMetronomeEnabled(config_.playMetronome);
    engine_->setMetronomeVolume(config_.metronomeVolume);
    engine_->setOffsetInterpFactor(config_.offsetInterpFactor);
    engine_->setOutputGain(config_.outputGain);
    engine_->setInputGain(config_.inputGain);
    outputDeviceId_ = config_.outputDeviceId;
    outputFirstChannel_ = config_.outputFirstChannel;
    inputDeviceId_ = config_.inputDeviceId;
    inputFirstChannel_ = config_.inputFirstChannel;
    debugLog("Config loaded: backend=" + config_.audioBackend +
             " interp=" + config_.interpolationMode +
             " latMs=" + std::to_string(config_.latencyCompMs) +
             " latAuto=" + (config_.latencyCompAuto ? "1" : "0") +
             " clockMs=" + std::to_string(config_.clockCompMs) +
             " clockAuto=" + (config_.clockCompAuto ? "1" : "0") +
             " theme=" + std::to_string(themeIdx_) +
             " bufferFrames=" + std::to_string(bufferFrames_) +
             " smooth=" + (engine_->smoothInterpolation() ? "1" : "0"));

    tabBar_ = std::make_unique<TabBar>(kVersion);
    transportBar_ = std::make_unique<TransportBar>(*engine_);
    statusBar_ = std::make_unique<StatusBar>();
    deviceList_ = std::make_unique<DeviceListWidget>(devices_, hiddenDevices_,
                                                    *engine_);
    cardsView_ = std::make_unique<CardsViewWidget>(devices_, hiddenDevices_);
    bufferList_ = std::make_unique<BufferListWidget>(*engine_);
    patternMenu_ = std::make_unique<PatternMenuWidget>(*engine_);
    dropdown_ = std::make_unique<DropdownWidget>();
    textInput_ = std::make_unique<TextInputWidget>();

    bufferList_->onRename = [this](int id) { promptRenameBuffer(id); };
    bufferList_->onRecord = [this](int id) {
        targetBufferId_ = id;
        toggleRecordTarget();
    };
    bufferList_->onOpenPatterns = [this]() {
        patternMenu_->open(engine_->currentPatternIndex());
    };
    bufferList_->onExport = [this]() { startExport(); };
    bufferList_->onSaveConfig = [this]() { saveConfig(); };
    bufferList_->onStatus = [this](const std::string& msg) { showStatus(msg); };

    patternMenu_->onRenamePattern = [this](int idx) { promptRenamePattern(idx); };
    patternMenu_->onStatus = [this](const std::string& msg) { showStatus(msg); };

    // MIDI sync subsystem (RtMidi backend, master/slave).
    std::string midiError;
    auto midiBackend = createMidiBackend("rtmidi", midiError);
    if (midiBackend) {
        midiSync_ =
            std::make_unique<MidiSync>(*engine_, std::move(midiBackend));
    } else if (initialStatus_.empty()) {
        initialStatus_ = "MIDI: " + midiError;
    }
    refreshMidiStatus();

    // Load existing session (if any) before opening audio.
    const auto sessionPath = std::filesystem::path(workspace_) / "session.json";
    if (std::filesystem::exists(sessionPath)) {
        std::string err;
        if (!loadSession(*engine_, workspace_, err)) {
            initialStatus_ = "Session load failed: " + err;
            debugLog("Session load FAILED: " + err);
        } else {
            debugLog("Session loaded: bpm=" +
                     std::to_string(engine_->clock().bpm()) +
                     " sig=" + engine_->clock().timeSignature() +
                     " patterns=" +
                     std::to_string(engine_->patterns().size()));
        }
    } else {
        debugLog("No session.json in workspace (fresh session)");
    }

    refreshDevices();
    resolveStoredOutputDevice();
    resolveStoredInputDevice();
    openAudio();
}

void App::resolveStoredOutputDevice() {
    if (config_.outputDeviceName.empty() && config_.outputDeviceId < 0) return;
    const AudioDeviceInfo* found = nullptr;
    if (!config_.outputDeviceName.empty()) {
        for (const auto& d : devices_) {
            if (d.outputChannels > 0 &&
                d.displayName == config_.outputDeviceName) {
                found = &d;
                break;
            }
        }
    }
    if (!found && !config_.outputDeviceName.empty()) {
        for (const auto& d : devices_) {
            if (d.outputChannels > 0 &&
                (d.displayName.rfind(config_.outputDeviceName, 0) == 0 ||
                 config_.outputDeviceName.rfind(d.displayName, 0) == 0)) {
                found = &d;
                break;
            }
        }
    }
    if (!found && config_.outputDeviceId >= 0) {
        for (const auto& d : devices_) {
            if (d.outputChannels > 0 && d.id == config_.outputDeviceId) {
                found = &d;
                break;
            }
        }
    }
    if (!found) {
        debugLog("Stored output device '" + config_.outputDeviceName +
                 "' (id " + std::to_string(config_.outputDeviceId) +
                 ") not found, falling back to default output");
        outputDeviceId_ = kDefaultDevice;
        outputFirstChannel_ = 0;
        return;
    }
    outputDeviceId_ = found->id;
    if (outputFirstChannel_ >= found->outputChannels) {
        outputFirstChannel_ = 0;
    }
    debugLog("Stored output node restored: " + found->displayName +
             " id=" + std::to_string(found->id) +
             " firstCh=" + std::to_string(outputFirstChannel_));
}

void App::resolveStoredInputDevice() {
    if (config_.inputDeviceName.empty() && config_.inputDeviceId < 0) return;
    const AudioDeviceInfo* found = nullptr;
    if (!config_.inputDeviceName.empty()) {
        for (const auto& d : devices_) {
            if (d.inputChannels > 0 &&
                d.displayName == config_.inputDeviceName) {
                found = &d;
                break;
            }
        }
    }
    if (!found && !config_.inputDeviceName.empty()) {
        // Tolerate description refinements between runs (e.g. old
        // "UMC1820" -> new "UMC1820 Multichannel").
        for (const auto& d : devices_) {
            if (d.inputChannels > 0 &&
                (d.displayName.rfind(config_.inputDeviceName, 0) == 0 ||
                 config_.inputDeviceName.rfind(d.displayName, 0) == 0)) {
                found = &d;
                break;
            }
        }
    }
    if (!found && config_.inputDeviceId >= 0) {
        for (const auto& d : devices_) {
            if (d.inputChannels > 0 && d.id == config_.inputDeviceId) {
                found = &d;
                break;
            }
        }
    }
    if (!found) {
        debugLog("Stored input device '" + config_.inputDeviceName +
                 "' (id " + std::to_string(config_.inputDeviceId) +
                 ") not found, falling back to default input");
        inputDeviceId_ = kDefaultDevice;
        inputFirstChannel_ = 0;
        return;
    }
    inputDeviceId_ = found->id;
    if (inputFirstChannel_ >= found->inputChannels) inputFirstChannel_ = 0;
    debugLog("Stored input node restored: " + found->displayName +
             " id=" + std::to_string(found->id) +
             " firstCh=" + std::to_string(inputFirstChannel_));
}

App::~App() { stopDeviceRefreshWorker(); }

const AudioDeviceInfo* App::findDevice(int id, bool input) const {
    const AudioDeviceInfo* first = nullptr;
    for (const auto& d : devices_) {
        const bool channels = input ? (d.inputChannels > 0)
                                    : (d.outputChannels > 0);
        if (!channels) continue;
        if (!first) first = &d;
        if ((id == kDefaultDevice &&
             (input ? d.isDefaultInput : d.isDefaultOutput)) ||
            d.id == id) {
            return &d;
        }
    }
    if (id == kDefaultDevice) return first;
    return nullptr;
}

std::vector<AudioDeviceInfo> App::collectDevicesLocked() {
    std::vector<AudioDeviceInfo> list;
    if (!engine_ || !engine_->backend()) return list;
    std::lock_guard<std::recursive_mutex> queryLock(deviceQueryMutex_);
    std::string error;
    list = engine_->backend()->listDevices(error);
    if (!error.empty() && list.empty()) {
        debugLog("refreshDevices error: " + error);
        return list;
    }
    // Append PipeWire application playback streams as capture devices when
    // the selected backend does not list them itself (native `pipewire` is
    // unified and already includes [APP] entries).
    if (!audioBackendHandlesApplicationStreams(backendSpec_)) {
        std::string appErr;
        auto appBackend = createAudioBackend("pipewire-app", appErr);
        if (appBackend) {
            auto appStreams = appBackend->listDevices(appErr);
            for (auto& streamDev : appStreams) {
                streamDev.isApplicationStream = true;
                list.push_back(std::move(streamDev));
            }
        }
    }
    return list;
}

void App::refreshDevices() {
    if (!engine_ || !engine_->backend()) return;
    std::lock_guard<std::recursive_mutex> queryLock(deviceQueryMutex_);
    auto list = collectDevicesLocked();
    if (list.empty() && !devices_.empty()) {
        // Enumeration failed/timed out: keep the last good list available so
        // the TUI stays usable instead of clearing all device choices.
        debugLog("refreshDevices: keeping previous device list");
        return;
    }
    if (list.size() != devices_.size()) {
        logDeviceList(list);
    }
    devices_ = std::move(list);
    hasDeviceList_.store(!devices_.empty(), std::memory_order_release);
}

void App::startDeviceRefreshWorker() {
    if (deviceRefreshStarted_) return;
    deviceRefreshStarted_ = true;
    deviceRefreshStop_.store(false);
    deviceRefreshThread_ = std::thread([this]() {
        while (!deviceRefreshStop_.load()) {
            auto list = collectDevicesLocked();
            if (!list.empty() || !hasDeviceList_.load(std::memory_order_acquire)) {
                std::lock_guard<std::mutex> lock(deviceSnapshotMutex_);
                pendingDevices_ = std::move(list);
                pendingDevicesDirty_ = true;
            }
            std::unique_lock<std::mutex> waitLock(deviceRefreshWaitMutex_);
            deviceRefreshCv_.wait_for(waitLock, std::chrono::seconds(2),
                                      [this]() {
                                          return deviceRefreshStop_.load();
                                      });
        }
    });
}

void App::stopDeviceRefreshWorker() {
    if (!deviceRefreshStarted_) return;
    deviceRefreshStop_.store(true);
    deviceRefreshCv_.notify_all();
    if (deviceRefreshThread_.joinable()) deviceRefreshThread_.join();
    deviceRefreshStarted_ = false;
}

void App::applyPendingDevices() {
    std::vector<AudioDeviceInfo> incoming;
    {
        std::lock_guard<std::mutex> lock(deviceSnapshotMutex_);
        if (!pendingDevicesDirty_) return;
        incoming = std::move(pendingDevices_);
        pendingDevicesDirty_ = false;
    }
    if (incoming.size() != devices_.size()) {
        logDeviceList(incoming);
    }
    devices_ = std::move(incoming);
    hasDeviceList_.store(!devices_.empty(), std::memory_order_release);
}

bool App::openCapture(double sampleRate, std::string& capErr) {
    capErr.clear();
    captureReady_ = false;
    const AudioDeviceInfo* inDev = findDevice(inputDeviceId_, true);
    // Capture uses a small block size for low-latency, tighter quantized
    // recording even when the output stream uses a larger buffer.
    const unsigned int captureFrames = std::min<unsigned>(bufferFrames_, 256);
    auto openCaptureAttempt =
        [this, &capErr, sampleRate, inDev, captureFrames](
            unsigned int streamChannels, unsigned int firstChannel,
            unsigned int leftChannel, unsigned int rightChannel) -> bool {
        captureReady_ = false;
        std::string backendErr;
        const bool appStream = isApplicationStreamDeviceId(inputDeviceId_);
        const std::string captureSpec =
            appStream ? (audioBackendHandlesApplicationStreams(backendSpec_)
                             ? backendSpec_
                             : std::string("pipewire-app"))
                      : backendSpec_;
        auto captureBackend = createAudioBackend(captureSpec, backendErr);
        if (!captureBackend) {
            capErr = backendErr;
            return false;
        }
        CaptureStreamConfig cc;
        cc.inputDeviceId = inputDeviceId_;
        cc.inputChannels = std::max(1u, streamChannels);
        cc.inputFirstChannel = firstChannel;
        cc.sampleRate = static_cast<unsigned int>(sampleRate);
        cc.bufferFrames = captureFrames;
        cc.inputLeftChannel = leftChannel;
        cc.inputRightChannel = rightChannel;
        cc.latencyCompMs = engine_->latencyCompMs();
        if (!engine_->openCaptureStream(std::move(captureBackend), cc, capErr)) {
            return false;
        }
        captureReady_ = true;
        activeInputDeviceId_ = inDev ? inDev->id : -1;
        activeInputFirstChannel_ = inputFirstChannel_;
        debugLog("openCapture ready dev=" +
                 std::to_string(activeInputDeviceId_) + " pairStart=" +
                 std::to_string(activeInputFirstChannel_) + " streamCh=" +
                 std::to_string(cc.inputChannels) + " firstCh=" +
                 std::to_string(firstChannel) + " left/right=" +
                 std::to_string(leftChannel) + "/" +
                 std::to_string(rightChannel) + " bufs=" +
                 std::to_string(captureFrames));
        return true;
    };

    if (inDev && inDev->inputChannels > 2 && inDev->inputChannels <= 64) {
        const unsigned int pairEnd =
            std::min(inputFirstChannel_ + 1, inDev->inputChannels - 1);
        if (!openCaptureAttempt(inDev->inputChannels, 0,
                                inputFirstChannel_, pairEnd)) {
            debugLog("openCapture: full-channel failed (" + capErr +
                     "), trying channel-offset tuple");
            const unsigned int remaining =
                inDev->inputChannels > inputFirstChannel_
                    ? inDev->inputChannels - inputFirstChannel_
                    : 0;
            const unsigned int pairChannels =
                remaining == 0 ? 1 : std::min(2u, remaining);
            if (!openCaptureAttempt(pairChannels, inputFirstChannel_, 0,
                                    pairChannels > 1 ? 1 : 0)) {
                debugLog("openCapture: channel-offset failed: " + capErr);
            }
        }
    } else if (inDev && inputFirstChannel_ > 0 && inDev->inputChannels > 1) {
        const unsigned int remaining =
            inDev->inputChannels > inputFirstChannel_
                ? inDev->inputChannels - inputFirstChannel_
                : 0;
        const unsigned int pairChannels =
            remaining == 0 ? 1 : std::min(2u, remaining);
        if (!openCaptureAttempt(pairChannels, inputFirstChannel_, 0,
                                pairChannels > 1 ? 1 : 0)) {
            debugLog("openCapture: channel-offset failed: " + capErr);
        }
    } else {
        unsigned int inputChannels = 2;
        if (inDev) {
            inputChannels = std::min(2u, inDev->inputChannels);
            if (inDev->inputChannels == 1) inputChannels = 1;
        }
        if (!openCaptureAttempt(inputChannels, 0, 0,
                                inputChannels > 1 ? 1 : 0)) {
            debugLog("openCapture: failed: " + capErr);
        }
    }
    if (!captureReady_) {
        activeInputDeviceId_ = -2;
        activeInputFirstChannel_ = 0;
        debugLog("openCapture: no capture active: " + capErr);
    }
    return captureReady_;
}

bool App::openCaptureOnly() {
    debugLog("openCaptureOnly: inputDev=" + std::to_string(inputDeviceId_) +
             " firstCh=" + std::to_string(inputFirstChannel_));
    // Keep the output stream running so the metronome/playback and its
    // transport phase are not interrupted while switching the input node.
    engine_->closeCaptureStream();
    captureReady_ = false;
    deviceList_->setActiveInput(-2, 0);
    const double sampleRate = engine_->clock().sampleRate() > 0
                                  ? static_cast<double>(engine_->clock().sampleRate())
                                  : 44100.0;
    std::string err;
    openCapture(sampleRate, err);
    deviceList_->setActiveInput(activeInputDeviceId_, activeInputFirstChannel_);
    if (captureReady_) {
        saveConfig();
        const AudioDeviceInfo* dev = findDevice(inputDeviceId_, true);
        showStatus("Record node: " +
                   std::string(dev ? dev->displayName
                                   : std::to_string(inputDeviceId_)));
    } else {
        showStatus("Capture error: " + err);
    }
    return captureReady_;
}

bool App::openAudio() {
    if (!engine_ || !engine_->backend()) {
        showStatus("No audio backend");
        debugLog("openAudio: no backend");
        return false;
    }
    std::lock_guard<std::recursive_mutex> queryLock(deviceQueryMutex_);
    debugLog("openAudio: closing previous streams");
    engine_->stop();
    engine_->close();
    captureReady_ = false;
    // Do not perform a blocking PipeWire enumeration here: the selected
    // device already comes from the current device list, and the PipeWire
    // backend resolves it from its snapshot cache. The background worker
    // keeps the list fresh without blocking audio reopen.

    double sampleRate = 44100.0;
    const AudioDeviceInfo* outDev =
        findDevice(outputDeviceId_, false);
    if (outDev && outDev->defaultSampleRate >= 8000.0) {
        sampleRate = outDev->defaultSampleRate;
    }

    EngineStreamConfig cfg;
    cfg.outputDeviceId = outputDeviceId_;
    cfg.outputChannels = 2;
    cfg.outputFirstChannel = outputFirstChannel_;
    cfg.inputChannels = 0;
    cfg.sampleRate = static_cast<unsigned int>(sampleRate);
    cfg.bufferFrames = bufferFrames_;
    cfg.latencyCompMs = engine_->latencyCompMs();

    std::string error;
    if (!engine_->openStream(cfg, error)) {
        showStatus("Audio output error: " + error);
        debugLog("openAudio: output open failed: " + error);
        return false;
    }

    activeOutputDeviceId_ = outDev ? outDev->id : -1;
    activeOutputFirstChannel_ = outputFirstChannel_;

    // Open the capture stream independently: several backends (ALSA duplex
    // across devices, PulseAudio duplex, ...) cannot do input+output in a
    // single stream, so recording uses a second backend instance.
    std::string capErr;
    openCapture(sampleRate, capErr);
    if (!captureReady_) {
        activeInputDeviceId_ = -2;
        activeInputFirstChannel_ = 0;
    }

    engine_->start();
    deviceList_->setActiveOutput(activeOutputDeviceId_,
                                 activeOutputFirstChannel_);
    deviceList_->setActiveInput(activeInputDeviceId_,
                                activeInputFirstChannel_);
    if (captureReady_) {
        showStatus("Audio ready (" + std::to_string(static_cast<int>(sampleRate)) +
                   " Hz, " + std::to_string(bufferFrames_) +
                   " frames, capture on)");
    } else {
        showStatus("Audio ready, capture error: " + capErr);
    }
    writeWorkspaceReadme();
    return true;
}

void App::showStatus(const std::string& msg) {
    if (statusBar_) statusBar_->setMessage(msg);
    debugLog("STATUS: " + msg);
}

void App::setMode(int mode) {
    const int newMode = std::max(1, std::min(4, mode));
    if (newMode != mode_) {
        debugLog("Mode -> " + std::to_string(newMode));
    }
    mode_ = newMode;
    deviceList_->setInputMode(mode_ == 2);
}

LoopBuffer* App::findCurrentBuffer(int id) {
    for (auto& b : engine_->buffers()) {
        if (b.id == id) return &b;
    }
    return nullptr;
}

void App::openTimeSigMenu() {
    const std::vector<std::string> opts = {"1/8", "1/4", "2/4", "3/4", "4/4",
                                           "8/4", "16/4", "32/4"};
    int sel = 4;
    for (int i = 0; i < static_cast<int>(opts.size()); ++i) {
        if (opts[static_cast<std::size_t>(i)] ==
            engine_->clock().timeSignature()) {
            sel = i;
            break;
        }
    }
    dropdown_->open(
        "Select Time Signature", opts, sel,
        [this, opts](int idx) {
            if (idx < 0 || idx >= static_cast<int>(opts.size())) return;
            engine_->clock().setTimeSignature(opts[static_cast<std::size_t>(idx)]);
            engine_->syncControlState();
            showStatus("Time signature: " +
                       opts[static_cast<std::size_t>(idx)]);
        });
}

void App::promptBpm() {
    textInput_->open(
        "BPM (30-300, current " + formatBpm(engine_->clock().bpm()) + "):",
        "",
        [this](const std::string& val) {
            std::string normalized = val;
            std::replace(normalized.begin(), normalized.end(), ',', '.');
            try {
                std::size_t pos = 0;
                const double parsed = std::stod(normalized, &pos);
                if (pos != normalized.size() || !std::isfinite(parsed)) {
                    showStatus("Invalid BPM: " + val);
                    return;
                }
                const double bpm = clampBpmRounded(parsed);
                engine_->clock().setBpm(bpm);
                engine_->syncControlState();
                showStatus("BPM: " + formatBpm(bpm));
                debugLog("BPM set: " + formatBpm(bpm));
            } catch (const std::exception&) {
                showStatus("Invalid BPM: " + val);
            }
        });
}

void App::openBufferSelect() {
    std::vector<std::string> opts;
    const auto& bufs = engine_->buffers();
    for (const auto& b : bufs) {
        char line[128];
        std::snprintf(line, sizeof(line), "%-10.10s [%-5.5s] (%02d Bts)",
                      b.name.c_str(), toString(b.state.load()),
                      b.lengthBeats.load());
        opts.emplace_back(line);
    }
    int sel = 0;
    for (int i = 0; i < static_cast<int>(bufs.size()); ++i) {
        if (bufs[static_cast<std::size_t>(i)].id == targetBufferId_) {
            sel = i;
            break;
        }
    }
    dropdown_->open(
        "Select Target Buffer", opts, sel,
        [this](int idx) {
            const auto& bufsNow = engine_->buffers();
            if (idx < 0 || idx >= static_cast<int>(bufsNow.size())) return;
            targetBufferId_ = bufsNow[static_cast<std::size_t>(idx)].id;
            bufferList_->setSelectedIndex(idx + 1); // +1 for CLICK row
            showStatus("Target buffer: " +
                       bufsNow[static_cast<std::size_t>(idx)].name);
        });
}

std::vector<std::string> App::buildOptionsList() const {
    char line[160];
    std::vector<std::string> opts;
    std::snprintf(line, sizeof(line), "Rec Latency Comp: %s %03d ms",
                  engine_->latencyCompAuto() ? "AUTO" : "MAN ",
                  static_cast<int>(std::llround(engine_->latencyCompMs())));
    opts.emplace_back(line);
    std::snprintf(line, sizeof(line), "Clock Comp: %s %+04d ms",
                  engine_->clockCompAuto() ? "AUTO" : "MAN ",
                  static_cast<int>(std::llround(engine_->clockCompMs())));
    opts.emplace_back(line);
    opts.emplace_back(std::string("UI Theme: ") + themeName(themeIdx_));
    std::snprintf(line, sizeof(line), "Frames/Buffer: %u", bufferFrames_);
    opts.emplace_back(line);
    std::snprintf(line, sizeof(line), "Offset Interp %%: %d",
                  static_cast<int>(std::llround(engine_->offsetInterpFactor() * 100.0f)));
    opts.emplace_back(line);
    opts.emplace_back(std::string("Interpolation: ") +
                      (engine_->smoothInterpolation() ? "smooth" : "lofi"));
    std::snprintf(line, sizeof(line), "Metronome Vol %%: %d",
                  static_cast<int>(std::llround(engine_->metronomeVolume() * 100.0f)));
    opts.emplace_back(line);
    return opts;
}

void App::adjustOption(int delta, int optionIndex) {
    switch (optionIndex) {
        case 0: {
            double v = engine_->latencyCompMs() + delta * 5.0;
            engine_->setLatencyCompAuto(false);
            engine_->setLatencyCompMs(std::max(0.0, std::min(1000.0, v)));
            break;
        }
        case 1: {
            double v = engine_->clockCompMs() + delta * 1.0;
            engine_->setClockCompAuto(false);
            engine_->setClockCompMs(std::max(-500.0, std::min(500.0, v)));
            break;
        }
        case 2: {
            const int n = themeCount();
            themeIdx_ = (themeIdx_ + (delta > 0 ? 1 : -1) + n) % n;
            applyTheme(themeIdx_);
            break;
        }
        case 3: {
            const unsigned int newVal =
                nextBufferFrames(bufferFrames_, delta);
            if (newVal != bufferFrames_) {
                std::string err;
                debugLog("Options: reconfigure bufferFrames " +
                         std::to_string(bufferFrames_) + " -> " +
                         std::to_string(newVal));
                std::lock_guard<std::recursive_mutex> queryLock(deviceQueryMutex_);
                if (engine_->reconfigureBufferFrames(newVal, err)) {
                    bufferFrames_ = newVal;
                    captureReady_ = engine_->captureStreamOpen();
                    showStatus("Buffer: " + std::to_string(bufferFrames_) +
                               " frames");
                    debugLog("Options: buffer reconfigured ok, captureReady=" +
                             std::to_string(captureReady_ ? 1 : 0));
                } else {
                    showStatus("Reconfigure failed: " + err);
                    debugLog("Options: buffer reconfigure FAILED: " + err);
                }
            }
            break;
        }
        case 4: {
            const float v = engine_->offsetInterpFactor() + delta * 0.01f;
            engine_->setOffsetInterpFactor(v);
            break;
        }
        case 5: {
            engine_->setSmoothInterpolation(!engine_->smoothInterpolation());
            break;
        }
        case 6: {
            const float v = engine_->metronomeVolume() + delta * 0.05f;
            engine_->setMetronomeVolume(v);
            break;
        }
        default: break;
    }
    if (optionIndex != 3) {
        debugLog("Options adjust: idx=" + std::to_string(optionIndex) +
                 " delta=" + std::to_string(delta));
    }
    // Persist immediately: option changes must survive a crash/kill too, not
    // only a clean quit.
    saveConfig();
    dropdown_->setOptions(buildOptionsList(), optionIndex);
}

void App::openOptionsMenu() {
    dropdown_->open(
        "Settings (Left/Right to Adjust, Enter to Close)", buildOptionsList(), 0,
        [](int) {},
        [this](int delta, int idx) { adjustOption(delta, idx); });
}

void App::refreshMidiStatus() {
    if (transportBar_ && midiSync_) {
        transportBar_->setMidiStatus(midiSync_->modeName());
    }
}

void App::openMidiMenu() {
    if (!midiSync_ || !midiSync_->backend()) {
        showStatus("No MIDI backend");
        return;
    }
    std::string error;
    auto outputs = midiSync_->backend()->listOutputPorts(error);
    auto inputs = midiSync_->backend()->listInputPorts(error);

    const int virtualOutIdx = 1;
    const int outFirstIdx = 2;
    const int virtualInIdx =
        outFirstIdx + static_cast<int>(outputs.size());
    const int inFirstIdx = virtualInIdx + 1;

    std::vector<std::string> options;
    options.emplace_back("Sync: OFF");
    options.emplace_back(std::string("Master -> [VIRTUAL] ") +
                         MidiSync::kVirtualOutputName);
    for (const auto& p : outputs) {
        options.emplace_back("Master -> [" + std::to_string(p.index) + "] " +
                             p.name);
    }
    options.emplace_back(std::string("Slave  <- [VIRTUAL] ") +
                         MidiSync::kVirtualInputName);
    for (const auto& p : inputs) {
        options.emplace_back("Slave  <- [" + std::to_string(p.index) + "] " +
                             p.name);
    }

    int selected = 0;
    const int active = midiSync_->activePortIndex();
    if (midiSync_->mode() == MidiSyncMode::Master) {
        if (active < 0) {
            selected = virtualOutIdx;
        } else {
            for (int i = 0; i < static_cast<int>(outputs.size()); ++i) {
                if (static_cast<int>(
                        outputs[static_cast<std::size_t>(i)].index) == active) {
                    selected = outFirstIdx + i;
                    break;
                }
            }
        }
    } else if (midiSync_->mode() == MidiSyncMode::Slave) {
        if (active < 0) {
            selected = virtualInIdx;
        } else {
            for (int i = 0; i < static_cast<int>(inputs.size()); ++i) {
                if (static_cast<int>(
                        inputs[static_cast<std::size_t>(i)].index) == active) {
                    selected = inFirstIdx + i;
                    break;
                }
            }
        }
    }

    dropdown_->open(
        "MIDI Clock Sync (Master/Slave)", options, selected,
        [this, outputs, inputs, virtualOutIdx, outFirstIdx, virtualInIdx,
         inFirstIdx](int idx) {
            std::string err;
            if (idx == 0) {
                midiSync_->stop();
                showStatus("MIDI sync OFF");
                debugLog("MIDI sync -> OFF");
            } else if (idx == virtualOutIdx) {
                if (midiSync_->startMasterVirtual(err)) {
                    showStatus(std::string("MIDI Master -> ") +
                               MidiSync::kVirtualOutputName +
                               " (connect in aconnect/qpwgraph)");
                    debugLog("MIDI sync -> MASTER virtual " +
                             std::string(MidiSync::kVirtualOutputName));
                } else {
                    showStatus("MIDI error: " + err);
                    debugLog("MIDI master virtual start FAILED: " + err);
                }
            } else if (idx >= outFirstIdx && idx < virtualInIdx) {
                const int outIdx = idx - outFirstIdx;
                if (outIdx >= 0 &&
                    outIdx < static_cast<int>(outputs.size())) {
                    const auto& p =
                        outputs[static_cast<std::size_t>(outIdx)];
                    if (midiSync_->startMaster(p.index, err)) {
                        showStatus("MIDI Master -> " + p.name);
                        debugLog("MIDI sync -> MASTER port " +
                                 std::to_string(p.index) + " " + p.name);
                    } else {
                        showStatus("MIDI error: " + err);
                        debugLog("MIDI master start FAILED: " + err);
                    }
                }
            } else if (idx == virtualInIdx) {
                if (midiSync_->startSlaveVirtual(err)) {
                    showStatus(std::string("MIDI Slave <- ") +
                               MidiSync::kVirtualInputName +
                               " (connect in aconnect/qpwgraph)");
                    debugLog("MIDI sync -> SLAVE virtual " +
                             std::string(MidiSync::kVirtualInputName));
                } else {
                    showStatus("MIDI error: " + err);
                    debugLog("MIDI slave virtual start FAILED: " + err);
                }
            } else if (idx >= inFirstIdx) {
                const int inIdx = idx - inFirstIdx;
                if (inIdx >= 0 &&
                    inIdx < static_cast<int>(inputs.size())) {
                    const auto& p = inputs[static_cast<std::size_t>(inIdx)];
                    if (midiSync_->startSlave(p.index, err)) {
                        showStatus("MIDI Slave <- " + p.name);
                        debugLog("MIDI sync -> SLAVE port " +
                                 std::to_string(p.index) + " " + p.name);
                    } else {
                        showStatus("MIDI error: " + err);
                        debugLog("MIDI slave start FAILED: " + err);
                    }
                }
            }
            refreshMidiStatus();
        });
}

void App::promptRenameBuffer(int bufferId) {
    std::string initial;
    if (LoopBuffer* b = findCurrentBuffer(bufferId)) initial = b->name;
    textInput_->open(
        "Rename Buffer:", initial, [this, bufferId](const std::string& val) {
            for (auto& pat : engine_->patterns()) {
                for (auto& b : pat.buffers) {
                    if (b.id == bufferId) b.name = val;
                }
            }
            showStatus("Renamed buffer");
        });
}

void App::promptRenamePattern(int patternIndex) {
    if (patternIndex < 0 ||
        patternIndex >= static_cast<int>(engine_->patterns().size())) {
        return;
    }
    const std::string initial =
        engine_->patterns()[static_cast<std::size_t>(patternIndex)].name;
    textInput_->open(
        "Rename Pattern:", initial, [this, patternIndex](const std::string& val) {
            if (patternIndex >= 0 &&
                patternIndex < static_cast<int>(engine_->patterns().size())) {
                engine_->patterns()[static_cast<std::size_t>(patternIndex)].name =
                    val;
                showStatus("Renamed pattern");
            }
        });
}

void App::startExport() {
    textInput_->open(
        "Export filename:", "export.wav",
        [this](const std::string& raw) {
            std::string filename = raw;
            if (filename.size() < 4 ||
                filename.substr(filename.size() - 4) != ".wav") {
                filename += ".wav";
            }
            textInput_->open(
                "Number of bars to export:", "4",
                [this, filename](const std::string& barsStr) {
                    int bars = 4;
                    try {
                        bars = std::stoi(barsStr);
                    } catch (...) {
                        bars = 4;
                    }
                    if (bars <= 0) bars = 4;
                    const auto path =
                        std::filesystem::path(workspace_) / filename;
                    std::string err;
                    debugLog("Export requested: file=" + filename +
                             " bars=" + std::to_string(bars));
                    if (engine_->exportMixWav(path.string(), bars, err)) {
                        showStatus("Exported " + std::to_string(bars) +
                                   " bars to " + filename);
                        debugLog("Export ok: " + path.string());
                    } else {
                        showStatus("Export error: " + err);
                        debugLog("Export FAILED: " + err);
                    }
                });
        });
}

void App::toggleRecordTarget() {
    LoopBuffer* buf = findCurrentBuffer(targetBufferId_);
    if (!buf) return;
    const int id = buf->id.load();
    const bool wasRecording = engine_->recordingBufferId() == id;
    const bool wasArmed = engine_->armedBufferId() == id;
    debugLog("Record key: targetId=" + std::to_string(id) +
             " name=" + buf->name + " state=" + toString(buf->state.load()) +
             " wasRecording=" + std::to_string(wasRecording ? 1 : 0) +
             " wasArmed=" + std::to_string(wasArmed ? 1 : 0) +
             " captureReady=" + std::to_string(captureReady_ ? 1 : 0) +
             " activeInDev=" + std::to_string(activeInputDeviceId_) +
             " activeInFirstCh=" + std::to_string(activeInputFirstChannel_));
    if (!wasRecording && !wasArmed && !captureReady_) {
        showStatus("No capture stream: select an input (F2, u/*) first");
        debugLog("Record refused: capture stream not ready");
        return;
    }
    const RecordAction action = engine_->toggleRecord(id);
    buf = findCurrentBuffer(id);
    const std::string name = buf ? buf->name : "";
    switch (action) {
        case RecordAction::Armed:
            showStatus("Armed " + name + " (starts next downbeat)");
            break;
        case RecordAction::Disarmed:
            showStatus("Recording cancelled");
            break;
        case RecordAction::Stopped:
            showStatus("Recording finished");
            break;
        case RecordAction::None:
            showStatus("Recording unavailable (no buffer slot?)");
            break;
    }
    debugLog("Record key result: action=" +
             std::to_string(static_cast<int>(action)) +
             " buf state=" +
             std::string(buf ? toString(buf->state.load()) : "?") +
             " armedId=" + std::to_string(engine_->armedBufferId()) +
             " recId=" + std::to_string(engine_->recordingBufferId()));
}

void App::useSelectedDevice() {
    const AudioDeviceInfo* dev = deviceList_->selectedDevice();
    if (!dev) {
        debugLog("Use device: no device selected");
        return;
    }
    const unsigned int firstCh = deviceList_->selectedFirstChannel();
    if (mode_ == 1) {
        if (dev->id == activeOutputDeviceId_ &&
            firstCh == activeOutputFirstChannel_) {
            debugLog("Use device: output already active, no reopen");
            showStatus("Output already active: " + dev->displayName);
            return;
        }
        outputDeviceId_ = dev->id;
        outputFirstChannel_ = firstCh;
    } else {
        if (captureReady_ && dev->id == activeInputDeviceId_) {
            if (firstCh == activeInputFirstChannel_) {
                debugLog("Use device: input already active, no reopen");
                showStatus("Input node already active: " + dev->displayName);
                return;
            }
            // Same multichannel device already streaming: just re-target
            // the record/meter pair inside the open capture stream. This is
            // a lightweight "record node activation", no stream restart.
            if (firstCh < engine_->captureChannelCount()) {
                inputFirstChannel_ = firstCh;
                activeInputFirstChannel_ = firstCh;
                engine_->setCaptureChannelPair(
                    firstCh, std::min(firstCh + 1,
                                      engine_->captureChannelCount() - 1));
                deviceList_->setActiveInput(activeInputDeviceId_, firstCh);
                debugLog("Use device: switched capture pair without reopen, "
                         "firstCh=" + std::to_string(firstCh));
                saveConfig();
                showStatus("Record node: " + dev->displayName + " Ch " +
                           std::to_string(firstCh + 1) + "/" +
                           std::to_string(std::min(firstCh + 1,
                                                   engine_->captureChannelCount() - 1) + 1));
                return;
            }
        }
        inputDeviceId_ = dev->id;
        inputFirstChannel_ = firstCh;
    }
    debugLog("Use device: mode=" + std::to_string(mode_) +
             " id=" + std::to_string(dev->id) + " firstCh=" +
             std::to_string(firstCh) + " name=" + dev->displayName);
    if (mode_ == 2) {
        // Input-node change only: do not tear down the output stream.
        showStatus("Activating input node: " + dev->displayName);
        openCaptureOnly();
    } else {
        showStatus("Reopening audio on " + dev->displayName);
        if (openAudio()) saveConfig();
    }
}

void App::writeWorkspaceReadme() {
    const std::string path =
        (std::filesystem::path(workspace_) / "README.md").string();
    std::ofstream f(path, std::ios::trunc);
    if (!f) return;
    const unsigned int rate = engine_->clock().sampleRate() > 0
                                  ? engine_->clock().sampleRate()
                                  : 44100u;
    f << "# PulseLooper Audio Buffers\n\n"
      << "This directory contains the raw audio buffers recorded by PulseLooper 2.\n\n"
      << "## Audio Format Specifications\n"
      << "- **Format:** 32-bit Float Little-Endian (`float32le`)\n"
      << "- **Sample Rate:** `" << rate << "` Hz\n"
      << "- **Channels:** 2 (Stereo Normalized)\n\n"
      << "You can listen to the file using :\n"
      << "aplay -f FLOAT_LE -r " << rate << " -c 2 buffer_01.raw\n\n"
      << "You can convert them using :\n"
      << "ffmpeg -f f32le -ar " << rate
      << " -ac 2 -i buffer_01.raw -af \"volume=0.5\" buffer_01.wav\n"
      << "for f in buffer_*.raw; do ffmpeg -f f32le -ar " << rate
      << " -ac 2 -i \"$f\" \"${f%.raw}.wav\"; done\n";
}

void App::saveConfig() {
    debugLog("saveConfig: writing " + globalConfigPath());
    config_.interpolationMode =
        engine_->smoothInterpolation() ? "smooth" : "lofi";
    config_.latencyCompMs = engine_->latencyCompMs();
    config_.clockCompMs = engine_->clockCompMs();
    config_.latencyCompAuto = engine_->latencyCompAuto();
    config_.clockCompAuto = engine_->clockCompAuto();
    config_.latencyCompAutoValueValid = config_.latencyCompAuto;
    config_.latencyCompAutoValueMs = config_.latencyCompMs;
    config_.clockCompAutoValueValid = config_.clockCompAuto;
    config_.clockCompAutoValueMs = config_.clockCompMs;
    config_.playMetronome = engine_->metronomeEnabled();
    config_.theme = themeIdx_;
    config_.framesPerBuffer = bufferFrames_;
    config_.offsetInterpFactor = engine_->offsetInterpFactor();
    config_.metronomeVolume = engine_->metronomeVolume();
    config_.outputGain = engine_->outputGain();
    config_.inputGain = engine_->inputGain();
    const AudioDeviceInfo* storedOut =
        activeOutputDeviceId_ >= 0
            ? findDevice(activeOutputDeviceId_, false)
            : findDevice(outputDeviceId_, false);
    if (storedOut) {
        config_.outputDeviceId = storedOut->id;
        config_.outputDeviceName = storedOut->displayName;
    }
    config_.outputFirstChannel =
        activeOutputDeviceId_ >= 0 ? activeOutputFirstChannel_
                                   : outputFirstChannel_;
    const AudioDeviceInfo* storedIn =
        captureReady_ ? findDevice(activeInputDeviceId_, true)
                      : findDevice(inputDeviceId_, true);
    if (storedIn) {
        config_.inputDeviceId = storedIn->id;
        config_.inputDeviceName = storedIn->displayName;
    }
    config_.inputFirstChannel =
        captureReady_ ? activeInputFirstChannel_ : inputFirstChannel_;
    config_.hiddenDevices.assign(hiddenDevices_.begin(), hiddenDevices_.end());
    std::string err;
    if (!saveGlobalConfig(config_, err)) {
        debugLog("saveConfig FAILED: " + err);
    }
}

void App::persistPendingRecording() {
    if (!engine_) return;
    engine_->drainAudioEvents();
    // Collect every recording finalized since the last UI pass (several may
    // complete before the UI polls).
    const std::vector<int> finalized = engine_->takeFinalizedBufferIds();
    for (int id : finalized) {
        if (id < 0) continue;
        dirtyRawBuffers_.insert(id);
    }
    if (dirtyRawBuffers_.empty() && !metadataDirty_) return;
    const auto now = std::chrono::steady_clock::now();
    if (now < nextPersistRetry_) return;

    bool allOk = true;
    std::string err;
    for (auto it = dirtyRawBuffers_.begin(); it != dirtyRawBuffers_.end();) {
        const int id = *it;
        const auto* audio = engine_->bufferAudio(id);
        if (!audio || audio->empty()) {
            // Buffer was cleared/removed before it could be written: drop the
            // raw write but refresh metadata so state stays consistent.
            it = dirtyRawBuffers_.erase(it);
            metadataDirty_ = true;
            continue;
        }
        if (!writeRawBuffer(workspace_, id, *audio, err)) {
            debugLog("Auto-save raw FAILED for buf " + std::to_string(id) +
                     ": " + err);
            allOk = false;
            ++it;
        } else {
            debugLog("Auto-saved raw buffer buf " + std::to_string(id));
            it = dirtyRawBuffers_.erase(it);
            metadataDirty_ = true;
        }
    }
    // RAW files are the source of truth for buffer audio: metadata is only
    // flushed once every dirty RAW has been written successfully (failed ids
    // stay in dirtyRawBuffers_ and are retried). Otherwise session.json could
    // describe a PLAYING buffer whose buffer_XX.raw does not exist yet.
    if (metadataDirty_ && dirtyRawBuffers_.empty()) {
        if (saveSessionMetadata(*engine_, workspace_, err)) {
            metadataDirty_ = false;
            debugLog("Auto-saved session metadata");
        } else {
            debugLog("Auto-save session FAILED: " + err);
            allOk = false;
        }
    }
    if (!allOk) {
        // Retry failed raw/session writes on a later UI pass.
        nextPersistRetry_ = now + std::chrono::milliseconds(250);
    } else {
        nextPersistRetry_ = {};
    }
}

void App::handleInput(int key) {
    const bool modal = textInput_->isOpen() || patternMenu_->isOpen() ||
                       dropdown_->isOpen();
    debugLog("Key " + keyName(key) + " mode=" + std::to_string(mode_) +
             (modal ? " modal" : ""));
    if (textInput_->isOpen()) {
        textInput_->handleKey(key);
        return;
    }
    if (patternMenu_->isOpen()) {
        patternMenu_->handleKey(key);
        return;
    }
    if (dropdown_->isOpen()) {
        dropdown_->handleKey(key);
        return;
    }
    if (handleGlobalKey(key)) return;

    switch (mode_) {
        case 1:
        case 2:
            if (deviceList_->handleKey(key)) return;
            if (key == 'b') {
                openBufferSelect();
            } else if (key == 'r') {
                if (mode_ == 2) {
                    const AudioDeviceInfo* dev = deviceList_->selectedDevice();
                    const unsigned int first =
                        deviceList_->selectedFirstChannel();
                    const bool matchesActive =
                        dev && captureReady_ &&
                        dev->id == activeInputDeviceId_ &&
                        first == activeInputFirstChannel_;
                    if (dev && !matchesActive) {
                        debugLog("Record key: activating selected input "
                                 "channel first");
                        useSelectedDevice();
                    }
                }
                toggleRecordTarget();
            } else if (key == 'u' || key == '*') {
                useSelectedDevice();
            }
            break;
        case 3:
            cardsView_->handleKey(key);
            break;
        case 4:
            bufferList_->handleKey(key);
            break;
        default: break;
    }
}

bool App::handleGlobalKey(int key) {
    if (key == 'q' || key == 3) { // 3 = ETX (^C) if delivered as a key
        if (key == 3) debugLog("Ctrl+C key received -> graceful quit");
        running_ = false;
        return true;
    }
    if (key == '1' || key == KEY_F(1)) { setMode(1); return true; }
    if (key == '2' || key == KEY_F(2)) { setMode(2); return true; }
    if (key == '3' || key == KEY_F(3)) { setMode(3); return true; }
    if (key == '4' || key == KEY_F(4)) { setMode(4); return true; }
    if (key == 'c') {
        engine_->setMetronomeEnabled(!engine_->metronomeEnabled());
        showStatus(engine_->metronomeEnabled() ? "Metronome ON" : "Metronome OFF");
        return true;
    }
    if (key == 'M') {
        openMidiMenu();
        return true;
    }
    if (key == '+' || key == '=' || key == '-' || key == '_') {
        const double delta = (key == '+' || key == '=') ? 1.0 : -1.0;
        const double bpm = clampBpmRounded(engine_->clock().bpm() + delta);
        engine_->clock().setBpm(bpm);
        engine_->syncControlState();
        showStatus("BPM: " + formatBpm(bpm));
        return true;
    }
    if (key == 'B') {
        promptBpm();
        return true;
    }
    // Fine 0.01 BPM steps outside the looper rack (where ,/. adjust buffer
    // micro-timing instead).
    if (mode_ != 4 && (key == ',' || key == '.')) {
        const double delta = key == '.' ? 0.01 : -0.01;
        const double bpm = clampBpmRounded(engine_->clock().bpm() + delta);
        engine_->clock().setBpm(bpm);
        engine_->syncControlState();
        showStatus("BPM: " + formatBpm(bpm));
        return true;
    }
    if (key == ' ') {
        const bool nowPlaying = !engine_->clock().isPlaying();
        engine_->clock().setPlaying(nowPlaying);
        if (!nowPlaying) {
            engine_->clock().reset();
            for (auto& pat : engine_->patterns()) {
                for (auto& b : pat.buffers) b.syncBeat = 0.0;
            }
        }
        showStatus(nowPlaying ? "Transport playing" : "Transport stopped");
        return true;
    }
    if (key == 't') {
        openTimeSigMenu();
        return true;
    }
    if (key == 'o') {
        openOptionsMenu();
        return true;
    }
    return false;
}

void App::draw() {
    erase();
    int h = 0;
    int w = 0;
    getmaxyx(stdscr, h, w);
    if (h != lastH_ || w != lastW_) {
        debugLog("Terminal size: " + std::to_string(w) + "x" +
                 std::to_string(h) +
                 (lastW_ < 0 ? " (initial)"
                             : " (resized from " + std::to_string(lastW_) +
                                   "x" + std::to_string(lastH_) + ")"));
        lastW_ = w;
        lastH_ = h;
        clearok(stdscr, TRUE);
    }
    const Rect screen{0, 0, h, w};

    if (h < 12 || w < 50) {
        const std::string msg = "Terminal too small (min 50x12)";
        const int y = std::max(0, h / 2);
        const int x = std::max(0, (w - static_cast<int>(msg.size())) / 2);
        putText(y, x, msg, colorAttr(ColorRole::Alert) | A_BOLD);
        refresh();
        return;
    }

    tabBar_->setActiveMode(mode_);
    tabBar_->draw(Rect{0, 0, 1, w});
    drawRule(1, w);
    transportBar_->draw(Rect{2, 0, 1, w});
    drawRule(3, w);

    const Rect body{5, 0, std::max(1, h - 8), w};

    if (mode_ == 1 || mode_ == 2) {
        const LoopBuffer* target = findCurrentBuffer(targetBufferId_);
        const std::string targetName = target ? target->name : "?";
        std::string stateStr = target ? toString(target->state) : "?";
        if (target && target->state == BufferState::Recording) {
            char pct[16];
            std::snprintf(pct, sizeof(pct), " %3.0f%%",
                          engine_->recordingProgress() * 100.0f);
            stateStr += pct;
        }
        const std::string targetText =
            " TARGET BUFFER: [ " + targetName + " (" + stateStr +
            ") ] (Press 'b' to change)";
        putText(4, 0, fitText(targetText, w - 1),
                colorAttr(ColorRole::Accent) | A_BOLD);
        deviceList_->draw(body);
    } else if (mode_ == 3) {
        cardsView_->draw(body);
    } else {
        bufferList_->draw(body);
    }

    const char* hint = "";
    if (mode_ == 1 || mode_ == 2) {
        hint = "j/k:Sel Ent:Fold u/*:Use h/l:Gain b:Tgt r:Rec Spc:Play M:MIDI q:Quit";
    } else if (mode_ == 3) {
        hint = "j/k: Select | Spc/Enter: Show-Hide | 1-4: Tabs | M: MIDI | q: Quit";
    } else {
        hint = "Ent:Play C/V:Copy J/K:Move </>:Off m/s:M/S r:Rec n:Ren e:Exp p:Pat M:MIDI q:Quit";
    }
    statusBar_->setHint(hint);
    statusBar_->draw(Rect{h - 2, 0, 1, w});

    if (patternMenu_->isOpen()) patternMenu_->draw(screen);
    if (dropdown_->isOpen()) dropdown_->draw(screen);
    if (textInput_->isOpen()) textInput_->draw(screen);

    refresh();
}

int App::run() {
    debugLog("App::run: entering curses");
    g_quitSignal = 0;
    struct sigaction sa {};
    sa.sa_handler = handleQuitSignal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    sigaction(SIGHUP, &sa, nullptr);
    sigaction(SIGQUIT, &sa, nullptr);
    initscr();
    cbreak();
    noecho();
    keypad(stdscr, TRUE);
    curs_set(0);
    timeout(20);
    initCursesColors();
    applyTheme(themeIdx_);

    if (!initialStatus_.empty()) {
        showStatus(initialStatus_);
    }

    startDeviceRefreshWorker();
    while (running_ && !g_quitSignal) {
        engine_->drainAudioEvents();
        engine_->syncControlState();
        applyPendingDevices();
        persistPendingRecording();
        const int key = getch();
        if (key != ERR) handleInput(key);
        engine_->drainAudioEvents();
        engine_->syncControlState();
        persistPendingRecording();
        draw();
    }
    persistPendingRecording();
    stopDeviceRefreshWorker();

    if (g_quitSignal) {
        debugLog("App::run: termination signal received -> graceful save");
    }
    debugLog("App::run: exiting loop (quit)");
    timeout(-1);
    endwin();

    if (midiSync_) midiSync_->stop();
    engine_->finalizeActiveRecording();
    engine_->stop();
    engine_->drainAudioEvents();
    std::string err;
    if (!saveSession(*engine_, workspace_, err)) {
        debugLog("saveSession FAILED: " + err);
    } else {
        debugLog("saveSession ok: " + workspace_);
    }
    saveConfig();
    engine_->close();
    debugLog("App::run: exit complete");
    return 0;
}

} // namespace ui
} // namespace pl
