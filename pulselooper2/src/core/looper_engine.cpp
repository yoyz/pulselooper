#include "looper_engine.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <new>
#include <thread>
#include <utility>

#include "core/debug_log.hpp"

namespace pl {

namespace {
constexpr int kStereoChannels = 2;
constexpr double kTickDurationSec = 0.01;
constexpr double kPi = 3.14159265358979323846;
constexpr float kMeterDecay = 0.90f;
constexpr float kOutputMeterDecay = 0.85f;
constexpr float kTrackPeakDecay = 0.80f;
constexpr int kMaxExportBars = 256;
constexpr double kMaxExportSeconds = 600.0;
constexpr double kMaxLatencyCompMs = 1000.0;
constexpr double kMinLatencyCompMs = 0.0;

static_assert((16384u & 16383u) == 0, "pre-roll ring size must be a power of two");

std::int64_t steadyNowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

double positiveMod(double value, double mod) {
    if (!(mod > 0.0)) return 0.0;
    double r = std::fmod(value, mod);
    return r < 0.0 ? r + mod : r;
}

// 4-point Catmull-Rom / cubic Hermite interpolation. Used whenever a track
// is resampled (tempo sync / small BPM offsets): linear/nearest-neighbour
// resampling introduces audible harmonic/aliasing artifacts as soon as the
// playback ratio is not exactly 1.0.
inline float cubicInterp(float p0, float p1, float p2, float p3, float t) {
    const float a0 = -0.5f * p0 + 1.5f * p1 - 1.5f * p2 + 0.5f * p3;
    const float a1 = p0 - 2.5f * p1 + 2.0f * p2 - 0.5f * p3;
    const float a2 = -0.5f * p0 + 0.5f * p2;
    return ((a0 * t + a1) * t + a2) * t + p1;
}

double clampLatencyMs(double value) {
    if (!std::isfinite(value)) return 0.0;
    return std::max(kMinLatencyCompMs, std::min(kMaxLatencyCompMs, value));
}

void clampCapturePair(unsigned int channels, unsigned int maxMeterChannels,
                      unsigned int left, unsigned int right,
                      unsigned int& outLeft, unsigned int& outRight) {
    unsigned int limit = maxMeterChannels > 0 ? maxMeterChannels : 1;
    if (channels > 0) limit = std::min(limit, channels);
    if (limit == 0) limit = 1;
    outLeft = std::min(left, limit - 1);
    outRight = std::min(right, limit - 1);
}

void resetDefaultBuffer(LoopBuffer& b, int id) {
    b.id.store(id);
    b.name = std::string("Buf ") + (id < 10 ? "0" : "") + std::to_string(id);
    b.state.store(BufferState::Empty);
    b.lengthBeats.store(4);
    b.volume.store(1.0f);
    b.recordedBpm.store(120.0);
    b.offsetMs.store(0.0);
    b.offsetTargetMs.store(0.0);
    b.syncBeat.store(0.0);
    b.muted.store(false);
    b.soloed.store(false);
    b.peak.store(0.0f);
    b.playheadRatio.store(0.0f);
}

void fillDefaultPatterns(std::vector<Pattern>& patterns) {
    patterns.resize(kPatternCount);
    for (int p = 0; p < kPatternCount; ++p) {
        Pattern& pat = patterns[static_cast<std::size_t>(p)];
        pat.id = p + 1;
        pat.name = std::string("Pattern ") + (pat.id < 10 ? "0" : "") +
                   std::to_string(pat.id);
        pat.buffers.resize(kMaxBuffers);
        for (int j = 1; j <= kMaxBuffers; ++j) {
            resetDefaultBuffer(pat.buffers[static_cast<std::size_t>(j - 1)], j);
        }
    }
}

} // namespace

LooperEngine::LooperEngine(std::unique_ptr<AudioBackend> backend)
    : backend_(std::move(backend)) {
    for (auto& peak : inputChannelPeaks_) peak.store(0.0f, std::memory_order_relaxed);
    captureRing_ = std::make_unique<float[]>(
        kPreRollFrames * static_cast<std::size_t>(kStereoChannels));
    initPatternsInPlace();
    // Pre-build the default metronome waveform on the UI thread. The audio
    // thread only applies commands, it never allocates waveforms.
    syncControlState();
}

LooperEngine::~LooperEngine() {
    if (captureBackend_) captureBackend_->detachCallback();
    if (backend_) backend_->detachCallback();
    stop();
    close();
}

void LooperEngine::initPatternsInPlace() {
    fillDefaultPatterns(patterns_);
    currentPatternIndex_.store(0, std::memory_order_release);
}

void LooperEngine::writeStructureBegin() {
    structureSeq_.fetch_add(1, std::memory_order_acq_rel);
}

void LooperEngine::writeStructureEnd() {
    structureSeq_.fetch_add(1, std::memory_order_release);
}

bool LooperEngine::pushCommand(EngineCommand&& command) {
    if (!commands_.push(std::move(command))) {
        debugLog("engine: command queue full, dropping command");
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Stream lifecycle
// ---------------------------------------------------------------------------

bool LooperEngine::openStream(const EngineStreamConfig& engineConfig,
                              std::string& error) {
    error.clear();
    if (!backend_) {
        error = "no audio backend";
        return false;
    }
    streamOpen_.store(false, std::memory_order_release);
    if (backend_->isStreamOpen() || backend_->isStreamRunning()) {
        backend_->detachCallback();
        backend_->stopStream();
        backend_->closeStream();
    }
    AudioStreamConfig config;
    config.outputDeviceId = engineConfig.outputDeviceId;
    config.inputDeviceId = engineConfig.inputDeviceId;
    config.outputChannels = engineConfig.outputChannels;
    config.outputFirstChannel = engineConfig.outputFirstChannel;
    config.inputChannels = engineConfig.inputChannels;
    config.inputFirstChannel = engineConfig.inputFirstChannel;
    config.sampleRate = engineConfig.sampleRate;
    config.bufferFrames = engineConfig.bufferFrames;

    if (!backend_->openStream(
            config,
            [this](float* out, const float* in, unsigned int frames) {
                process(out, in, frames);
            },
            error)) {
        debugLog("engine.openStream FAILED: " + error);
        return false;
    }
    const unsigned int gotRate =
        backend_->sampleRate() > 0 ? backend_->sampleRate()
                                   : engineConfig.sampleRate;
    const unsigned int gotBuf =
        backend_->bufferFrames() > 0 ? backend_->bufferFrames()
                                     : engineConfig.bufferFrames;
    clock_.setSampleRate(gotRate);
    {
        char line[320];
        std::snprintf(line, sizeof(line),
                      "engine.openStream ok: outDev=%d outCh=%u outFirst=%u "
                      "inDev=%d inCh=%u inFirst=%u reqRate=%u reqBuf=%u "
                      "gotRate=%u gotBuf=%u",
                      engineConfig.outputDeviceId, engineConfig.outputChannels,
                      engineConfig.outputFirstChannel,
                      engineConfig.inputDeviceId, engineConfig.inputChannels,
                      engineConfig.inputFirstChannel, engineConfig.sampleRate,
                      engineConfig.bufferFrames, gotRate, gotBuf);
        debugLog(line);
    }
    // Only apply duplex input layout when this stream actually has input;
    // an output-only stream must not clobber a separate capture stream's layout.
    if (engineConfig.inputChannels > 0) {
        unsigned int left = 0;
        unsigned int right = 0;
        clampCapturePair(engineConfig.inputChannels, kMaxMeterChannels,
                         engineConfig.inputLeftChannel,
                         engineConfig.inputRightChannel, left, right);
        inputChannels_.store(engineConfig.inputChannels,
                             std::memory_order_release);
        inputLeftChannel_.store(left, std::memory_order_release);
        inputRightChannel_.store(right, std::memory_order_release);
    }
    lastStreamConfig_ = engineConfig;
    lastStreamConfig_.sampleRate = gotRate;
    lastStreamConfig_.bufferFrames = gotBuf;

    // Automatic latency calibration from the backend stream.
    const double measuredOutput = backend_->outputLatencyMs();
    measuredOutputLatencyMs_.store(measuredOutput, std::memory_order_release);
    if (clockCompAuto_.load(std::memory_order_acquire)) {
        clockCompMs_.store(measuredOutput, std::memory_order_release);
    }
    if (latencyCompAuto_.load(std::memory_order_acquire)) {
        const double total =
            measuredOutput + measuredInputLatencyMs_.load(std::memory_order_acquire);
        latencyCompMs_.store(clampLatencyMs(total), std::memory_order_release);
    }
    lastStreamConfig_.latencyCompMs = latencyCompMs_.load(std::memory_order_acquire);
    {
        char line[200];
        std::snprintf(line, sizeof(line),
                      "engine.latency: output=%.1fms input=%.1fms -> "
                      "clockComp=%.1fms(auto=%d) latencyComp=%.1fms(auto=%d)",
                      measuredOutput,
                      measuredInputLatencyMs_.load(std::memory_order_acquire),
                      clockCompMs_.load(std::memory_order_acquire),
                      clockCompAuto_.load(std::memory_order_acquire) ? 1 : 0,
                      latencyCompMs_.load(std::memory_order_acquire),
                      latencyCompAuto_.load(std::memory_order_acquire) ? 1 : 0);
        debugLog(line);
    }
    streamOpen_.store(true, std::memory_order_release);
    // Regenerate the metronome for the negotiated sample rate.
    syncControlState();
    return true;
}

bool LooperEngine::openOutput(unsigned int sampleRate, unsigned int bufferFrames,
                              std::string& error) {
    EngineStreamConfig config;
    config.outputChannels = kStereoChannels;
    config.inputChannels = 0;
    config.sampleRate = sampleRate;
    config.bufferFrames = bufferFrames;
    return openStream(config, error);
}

bool LooperEngine::openCaptureWithBackend(const CaptureStreamConfig& config,
                                          std::string& error) {
    error.clear();
    if (!captureBackend_) {
        error = "no capture backend";
        return false;
    }
    captureStreamOpen_.store(false, std::memory_order_release);
    AudioStreamConfig ac;
    ac.outputChannels = 0;
    ac.inputDeviceId = config.inputDeviceId;
    ac.inputChannels = config.inputChannels;
    ac.inputFirstChannel = config.inputFirstChannel;
    ac.sampleRate = config.sampleRate;
    ac.bufferFrames = config.bufferFrames;
    if (!captureBackend_->openStream(
            ac,
            [this](float* /*out*/, const float* in, unsigned int frames) {
                // The backend may renegotiate its channel count / sample rate
                // asynchronously after open (PipeWire param_changed). Query
                // the format that matches this callback's buffer before the
                // engine uses it, so stride/timestamps never go stale.
                if (captureBackend_) {
                    const unsigned int liveCh =
                        captureBackend_->inputChannelCount();
                    const unsigned int liveRate = captureBackend_->sampleRate();
                    if (liveCh > 0) {
                        inputChannels_.store(liveCh, std::memory_order_release);
                        unsigned int left = 0;
                        unsigned int right = 0;
                        clampCapturePair(
                            liveCh, kMaxMeterChannels,
                            inputLeftChannel_.load(std::memory_order_acquire),
                            inputRightChannel_.load(std::memory_order_acquire),
                            left, right);
                        inputLeftChannel_.store(left, std::memory_order_release);
                        inputRightChannel_.store(right,
                                                 std::memory_order_release);
                    }
                    if (liveRate > 0) {
                        captureSampleRate_.store(liveRate,
                                                 std::memory_order_release);
                    }
                }
                const std::int64_t nowNs = steadyNowNs();
                processInputAudio(in, frames, nowNs);
            },
            error)) {
        debugLog("engine.openCapture FAILED: " + error);
        return false;
    }
    const unsigned int gotRate =
        captureBackend_->sampleRate() > 0 ? captureBackend_->sampleRate()
                                          : config.sampleRate;
    const unsigned int gotBuf =
        captureBackend_->bufferFrames() > 0 ? captureBackend_->bufferFrames()
                                            : config.bufferFrames;
    const unsigned int gotChannels = captureBackend_->inputChannelCount();
    const unsigned int effectiveChannels =
        gotChannels > 0 ? gotChannels : config.inputChannels;
    {
        char line[256];
        std::snprintf(line, sizeof(line),
                      "engine.openCapture ok: inDev=%d inCh=%u gotCh=%u "
                      "inFirst=%u reqRate=%u gotRate=%u gotBuf=%u",
                      config.inputDeviceId, config.inputChannels,
                      effectiveChannels, config.inputFirstChannel,
                      config.sampleRate, gotRate, gotBuf);
        debugLog(line);
    }
    unsigned int pairLeft = 0;
    unsigned int pairRight = 0;
    clampCapturePair(effectiveChannels, kMaxMeterChannels,
                     config.inputLeftChannel, config.inputRightChannel,
                     pairLeft, pairRight);
    inputChannels_.store(effectiveChannels, std::memory_order_release);
    inputLeftChannel_.store(pairLeft, std::memory_order_release);
    inputRightChannel_.store(pairRight, std::memory_order_release);
    captureSampleRate_.store(gotRate, std::memory_order_release);
    capturePrerollUnderrun_.store(false, std::memory_order_release);
    lastLoggedCaptureChannels_.store(0, std::memory_order_relaxed);
    lastLoggedCaptureRate_.store(0, std::memory_order_relaxed);
    lastCaptureConfig_ = config;
    lastCaptureConfig_.inputChannels = effectiveChannels;
    lastCaptureConfig_.sampleRate = gotRate;
    lastCaptureConfig_.bufferFrames = gotBuf;
    lastCaptureConfig_.inputLeftChannel = pairLeft;
    lastCaptureConfig_.inputRightChannel = pairRight;

    const double measuredInput = captureBackend_->inputLatencyMs();
    measuredInputLatencyMs_.store(measuredInput, std::memory_order_release);
    if (latencyCompAuto_.load(std::memory_order_acquire)) {
        const double total =
            measuredInput + measuredOutputLatencyMs_.load(std::memory_order_acquire);
        latencyCompMs_.store(clampLatencyMs(total), std::memory_order_release);
    }
    lastCaptureConfig_.latencyCompMs =
        latencyCompMs_.load(std::memory_order_acquire);
    {
        char line[220];
        std::snprintf(line, sizeof(line),
                      "engine.captureLatency: input=%.1fms output=%.1fms -> "
                      "latencyComp=%.1fms(auto=%d)",
                      measuredInput,
                      measuredOutputLatencyMs_.load(std::memory_order_acquire),
                      latencyCompMs_.load(std::memory_order_acquire),
                      latencyCompAuto_.load(std::memory_order_acquire) ? 1 : 0);
        debugLog(line);
    }

    // Reset the capture pre-roll timeline while the stream is stopped.
    captureGlobalFrame_ = 0;
    captureTimelineSet_ = false;
    captureStartFrame_ = 0;
    captureActive_.store(false, std::memory_order_release);
    captureStopping_.store(false, std::memory_order_release);
    captureInProgress_.store(false, std::memory_order_release);
    captureDone_.store(false, std::memory_order_release);
    captureTargetSamples_.store(nullptr, std::memory_order_release);
    captureStreamOpen_.store(true, std::memory_order_release);
    if (backend_ && backend_->isStreamRunning() && captureBackend_) {
        captureBackend_->startStream();
    }
    return true;
}

void LooperEngine::closeCaptureStream() {
    if (recordingBufferId() >= 0) {
        EngineCommand stop;
        stop.type = EngineCommand::Type::StopRecording;
        stop.discard = false;
        pushCommand(std::move(stop));
    }
    if (captureBackend_) {
        captureStopping_.store(true, std::memory_order_seq_cst);
        captureActive_.store(false, std::memory_order_release);
        captureGeneration_.fetch_add(1, std::memory_order_acq_rel);
        // Wait for any in-flight capture callback, then tear down backend.
        captureBackend_->detachCallback();
        captureBackend_->stopStream();
        captureBackend_->closeStream();
    }
    captureInProgress_.store(false, std::memory_order_release);
    captureTargetSamples_.store(nullptr, std::memory_order_release);
    captureStreamOpen_.store(false, std::memory_order_release);
}

bool LooperEngine::openCaptureStream(
    std::unique_ptr<AudioBackend> captureBackend,
    const CaptureStreamConfig& config, std::string& error) {
    error.clear();
    if (captureBackend_) {
        captureBackend_->detachCallback();
        captureBackend_->stopStream();
        captureBackend_->closeStream();
    }
    captureStreamOpen_.store(false, std::memory_order_release);
    captureBackend_ = std::move(captureBackend);
    captureGlobalFrame_ = 0;
    captureTimelineSet_ = false;
    captureStartFrame_ = 0;
    return openCaptureWithBackend(config, error);
}

void LooperEngine::start() {
    if (backend_) backend_->startStream();
    if (captureBackend_ && captureStreamOpen_.load(std::memory_order_acquire)) {
        captureBackend_->startStream();
    }
}

void LooperEngine::stop() {
    if (captureBackend_ && captureStreamOpen_.load(std::memory_order_acquire)) {
        captureBackend_->stopStream();
    }
    if (backend_) backend_->stopStream();
}

void LooperEngine::close() {
    if (captureBackend_) {
        captureBackend_->detachCallback();
        captureBackend_->stopStream();
        captureBackend_->closeStream();
    }
    captureStreamOpen_.store(false, std::memory_order_release);
    if (backend_) {
        backend_->detachCallback();
        backend_->stopStream();
        backend_->closeStream();
    }
    streamOpen_.store(false, std::memory_order_release);
}

bool LooperEngine::reconfigureBufferFrames(unsigned int bufferFrames,
                                           std::string& error) {
    error.clear();
    if (!backend_ || !streamOpen_.load(std::memory_order_acquire)) {
        error = "stream is not open";
        return false;
    }
    const EngineStreamConfig oldConfig = lastStreamConfig_;
    const CaptureStreamConfig oldCapture = lastCaptureConfig_;
    const bool hadCapture =
        captureStreamOpen_.load(std::memory_order_acquire) && captureBackend_;
    const bool wasRunning = backend_->isStreamRunning();
    stop();
    closeCaptureStream();
    backend_->detachCallback();
    backend_->closeStream();
    streamOpen_.store(false, std::memory_order_release);

    EngineStreamConfig newConfig = oldConfig;
    newConfig.bufferFrames = bufferFrames;
    std::string firstError;
    if (openStream(newConfig, firstError)) {
        if (hadCapture) {
            CaptureStreamConfig capConfig = oldCapture;
            // Keep capture at a low-latency block size independent of the
            // output stream's buffer.
            capConfig.bufferFrames = std::min(bufferFrames, 256u);
            std::string capError;
            if (!openCaptureWithBackend(capConfig, capError)) {
                std::string restoreCapError;
                openCaptureWithBackend(oldCapture, restoreCapError);
            }
        }
        if (wasRunning) start();
        return true;
    }
    // Restore previous configuration on failure.
    std::string restoreError;
    if (openStream(oldConfig, restoreError)) {
        if (hadCapture) {
            std::string capError;
            openCaptureWithBackend(oldCapture, capError);
        }
        if (wasRunning) start();
    }
    error = firstError;
    return false;
}

// ---------------------------------------------------------------------------
// Pattern / metadata model (UI thread, structural edits under seqlock)
// ---------------------------------------------------------------------------

std::vector<LoopBuffer>& LooperEngine::buffers() {
    return patterns_[static_cast<std::size_t>(
                         currentPatternIndex_.load(std::memory_order_acquire))]
        .buffers;
}

const std::vector<LoopBuffer>& LooperEngine::buffers() const {
    return patterns_[static_cast<std::size_t>(
                         currentPatternIndex_.load(std::memory_order_acquire))]
        .buffers;
}

LoopBuffer* LooperEngine::findBuffer(int id) {
    for (auto& buf : buffers()) {
        if (buf.id.load(std::memory_order_acquire) == id) return &buf;
    }
    return nullptr;
}

bool LooperEngine::switchPattern(int index) {
    if (index < 0 || index >= static_cast<int>(patterns_.size())) return false;
    writeStructureBegin();
    const int oldIndex = currentPatternIndex_.load(std::memory_order_acquire);
    if (index == oldIndex) {
        writeStructureEnd();
        return false;
    }
    auto& oldBuffers = patterns_[static_cast<std::size_t>(oldIndex)].buffers;
    auto& newBuffers = patterns_[static_cast<std::size_t>(index)].buffers;
    const std::size_t count = std::min(oldBuffers.size(), newBuffers.size());
    for (std::size_t i = 0; i < count; ++i) {
        LoopBuffer& oldB = oldBuffers[i];
        LoopBuffer& newB = newBuffers[i];
        const BufferState oldState = oldB.state.load(std::memory_order_acquire);
        const BufferState newState = newB.state.load(std::memory_order_acquire);
        const bool oldActive = oldState == BufferState::Playing ||
                               oldState == BufferState::QueuedStop;
        if (newState == BufferState::Playing && !oldActive) {
            newB.state.store(BufferState::QueuedPlay, std::memory_order_release);
        } else if ((newState == BufferState::Stopped ||
                    newState == BufferState::Empty) &&
                   oldActive) {
            if (oldState == BufferState::Playing) {
                newB.recordedBpm.store(
                    oldB.recordedBpm.load(std::memory_order_acquire),
                    std::memory_order_release);
                newB.offsetMs.store(oldB.offsetMs.load(std::memory_order_acquire),
                                    std::memory_order_release);
                newB.offsetTargetMs.store(
                    oldB.offsetTargetMs.load(std::memory_order_acquire),
                    std::memory_order_release);
            }
            newB.state.store(BufferState::QueuedStop, std::memory_order_release);
        }
    }
    currentPatternIndex_.store(index, std::memory_order_release);
    writeStructureEnd();
    return true;
}

void LooperEngine::togglePlay(int bufferId) {
    EngineCommand cmd;
    cmd.type = EngineCommand::Type::TogglePlay;
    cmd.id = bufferId;
    if (!pushCommand(std::move(cmd))) {
        debugLog("engine.togglePlay: command queue full, ignored");
    }
}

void LooperEngine::swapSlots(int slotA, int slotB) {
    if (slotA < 0 || slotB < 0) return;
    writeStructureBegin();
    for (auto& pat : patterns_) {
        if (slotA >= static_cast<int>(pat.buffers.size()) ||
            slotB >= static_cast<int>(pat.buffers.size())) {
            continue;
        }
        std::swap(pat.buffers[static_cast<std::size_t>(slotA)],
                  pat.buffers[static_cast<std::size_t>(slotB)]);
    }
    writeStructureEnd();
}

void LooperEngine::clearBuffer(int bufferId) {
    if (armedBufferId() == bufferId) {
        EngineCommand cancel;
        cancel.type = EngineCommand::Type::CancelArm;
        cancel.id = bufferId;
        if (!pushCommand(std::move(cancel))) {
            debugLog("engine.clearBuffer: command queue full, cannot cancel "
                     "arm");
            return;
        }
        armedBufferId_.store(-1, std::memory_order_release);
    }
    const bool wasRecording =
        recordingBufferId() == bufferId;
    if (wasRecording) {
        EngineCommand stop;
        stop.type = EngineCommand::Type::StopRecording;
        stop.discard = true;
        if (!pushCommand(std::move(stop))) {
            debugLog("engine.clearBuffer: command queue full, cannot stop "
                     "recording");
            return;
        }
    }
    writeStructureBegin();
    const std::string resetName =
        std::string("Buf ") + (bufferId < 10 ? "0" : "") +
        std::to_string(bufferId);
    for (auto& pat : patterns_) {
        for (auto& b : pat.buffers) {
            if (b.id.load(std::memory_order_acquire) != bufferId) continue;
            b.state.store(BufferState::Empty, std::memory_order_release);
            b.name = resetName;
            b.peak.store(0.0f, std::memory_order_release);
            b.playheadRatio.store(0.0f, std::memory_order_release);
            b.offsetMs.store(0.0, std::memory_order_release);
            b.offsetTargetMs.store(0.0, std::memory_order_release);
            b.syncBeat.store(0.0, std::memory_order_release);
            b.muted.store(false, std::memory_order_release);
            b.soloed.store(false, std::memory_order_release);
        }
    }
    writeStructureEnd();
    removeBufferAudio(bufferId);
}

void LooperEngine::movePattern(int fromIndex, int delta) {
    const int toIndex = fromIndex + delta;
    if (fromIndex < 0 || toIndex < 0 ||
        fromIndex >= static_cast<int>(patterns_.size()) ||
        toIndex >= static_cast<int>(patterns_.size()) ||
        fromIndex == toIndex) {
        return;
    }
    // Never swap Pattern objects / std::vector storage while the audio thread
    // may be reading live buffers: the fixed 16 x 32 layout is part of the
    // lock-free contract. Swap the metadata fields in place using atomic
    // operations instead (names are UI-only), keeping every LoopBuffer address
    // stable for the audio callback.
    writeStructureBegin();
    Pattern& from = patterns_[static_cast<std::size_t>(fromIndex)];
    Pattern& to = patterns_[static_cast<std::size_t>(toIndex)];
    std::swap(from.name, to.name);
    const std::size_t count = std::min(from.buffers.size(), to.buffers.size());
    for (std::size_t i = 0; i < count; ++i) {
        std::swap(from.buffers[i], to.buffers[i]);
    }
    int cur = currentPatternIndex_.load(std::memory_order_acquire);
    if (cur == fromIndex) {
        cur = toIndex;
    } else if (cur == toIndex) {
        cur = fromIndex;
    }
    currentPatternIndex_.store(cur, std::memory_order_release);
    writeStructureEnd();
}

bool LooperEngine::replacePattern(int index, const Pattern& pattern) {
    if (index < 0 || index >= static_cast<int>(patterns_.size())) return false;
    writeStructureBegin();
    Pattern& dst = patterns_[static_cast<std::size_t>(index)];
    const int keepId = dst.id;
    dst.name = pattern.name;
    dst.id = keepId;
    dst.buffers.resize(kMaxBuffers);
    for (int i = 0; i < kMaxBuffers; ++i) {
        if (static_cast<std::size_t>(i) < pattern.buffers.size()) {
            dst.buffers[static_cast<std::size_t>(i)] =
                pattern.buffers[static_cast<std::size_t>(i)];
        } else {
            resetDefaultBuffer(dst.buffers[static_cast<std::size_t>(i)], i + 1);
        }
    }
    writeStructureEnd();
    return true;
}

void LooperEngine::copyBuffer(int bufferId) {
    for (const auto& b : buffers()) {
        if (b.id.load(std::memory_order_acquire) != bufferId) continue;
        bufferClipboard_ = b;
        auto it = uiPool_.find(bufferId);
        if (it != uiPool_.end() && it->second && !it->second->samples.empty()) {
            bufferClipboardClip_ = it->second;
        } else {
            bufferClipboardClip_.reset();
        }
        return;
    }
}

bool LooperEngine::pasteBuffer(int bufferId) {
    if (!bufferClipboard_) return false;
    LoopBuffer* dst = findBuffer(bufferId);
    if (!dst) return false;

    const bool wasArmed =
        armedBufferId() == bufferId;
    const bool wasRecording =
        recordingBufferId() == bufferId;
    if (wasArmed) {
        EngineCommand cancel;
        cancel.type = EngineCommand::Type::CancelArm;
        cancel.id = bufferId;
        if (!pushCommand(std::move(cancel))) {
            debugLog("engine.pasteBuffer: command queue full, cannot cancel "
                     "arm");
            return false;
        }
        armedBufferId_.store(-1, std::memory_order_release);
    }

    writeStructureBegin();
    const LoopBuffer& src = *bufferClipboard_;
    const BufferState srcState = src.state.load(std::memory_order_acquire);
    if (wasRecording &&
        (srcState == BufferState::Playing ||
         srcState == BufferState::QueuedPlay)) {
        dst->state.store(BufferState::Stopped, std::memory_order_release);
    } else {
        dst->state.store(srcState, std::memory_order_release);
    }
    dst->name = src.name;
    dst->lengthBeats.store(src.lengthBeats.load(std::memory_order_acquire),
                           std::memory_order_release);
    dst->volume.store(src.volume.load(std::memory_order_acquire),
                      std::memory_order_release);
    dst->syncBeat.store(src.syncBeat.load(std::memory_order_acquire),
                        std::memory_order_release);
    dst->recordedBpm.store(src.recordedBpm.load(std::memory_order_acquire),
                           std::memory_order_release);
    dst->offsetMs.store(src.offsetMs.load(std::memory_order_acquire),
                        std::memory_order_release);
    dst->offsetTargetMs.store(
        src.offsetTargetMs.load(std::memory_order_acquire),
        std::memory_order_release);
    dst->muted.store(src.muted.load(std::memory_order_acquire),
                     std::memory_order_release);
    dst->soloed.store(src.soloed.load(std::memory_order_acquire),
                      std::memory_order_release);
    // Propagate the copied track name across all patterns (v1 behavior).
    for (auto& pat : patterns_) {
        for (auto& b : pat.buffers) {
            if (b.id.load(std::memory_order_acquire) == bufferId) {
                b.name = src.name;
            }
        }
    }
    writeStructureEnd();

    if (wasRecording) {
        EngineCommand stop;
        stop.type = EngineCommand::Type::StopRecording;
        stop.discard = true;
        if (!pushCommand(std::move(stop))) {
            debugLog("engine.pasteBuffer: command queue full, cannot stop "
                     "recording");
        }
    }
    if (bufferClipboardClip_) {
        auto oldIt = uiPool_.find(bufferId);
        AudioClipPtr oldClip =
            oldIt != uiPool_.end() ? oldIt->second : AudioClipPtr{};
        uiPool_[bufferId] = bufferClipboardClip_;
        EngineCommand cmd;
        cmd.type = EngineCommand::Type::SetPoolClip;
        cmd.id = bufferId;
        cmd.clip = bufferClipboardClip_;
        if (!pushCommand(std::move(cmd))) {
            if (oldClip) {
                uiPool_[bufferId] = oldClip;
            } else {
                uiPool_.erase(bufferId);
            }
            debugLog("engine.pasteBuffer: command queue full, audio not set");
        }
    } else {
        removeBufferAudio(bufferId);
    }
    return true;
}

void LooperEngine::setBufferAudio(int bufferId, std::vector<float> stereoAudio) {
    if (stereoAudio.size() % kStereoChannels != 0) {
        stereoAudio.pop_back();
    }
    auto clip = std::make_shared<AudioClip>();
    clip->samples = std::move(stereoAudio);
    clip->frames = clip->samples.size() / kStereoChannels;
    AudioClipPtr shared = clip;
    auto oldIt = uiPool_.find(bufferId);
    AudioClipPtr oldClip =
        oldIt != uiPool_.end() ? oldIt->second : AudioClipPtr{};
    uiPool_[bufferId] = shared;
    EngineCommand cmd;
    cmd.type = EngineCommand::Type::SetPoolClip;
    cmd.id = bufferId;
    cmd.clip = shared;
    if (!pushCommand(std::move(cmd))) {
        // Keep the UI mirror coherent with the audio pool on queue failure.
        if (oldClip) {
            uiPool_[bufferId] = oldClip;
        } else {
            uiPool_.erase(bufferId);
        }
        debugLog("engine.setBufferAudio: command queue full");
    }
}

const std::vector<float>* LooperEngine::bufferAudio(int bufferId) const {
    drainAudioEvents();
    auto it = uiPool_.find(bufferId);
    if (it == uiPool_.end() || !it->second) return nullptr;
    return &it->second->samples;
}

AudioClipPtr LooperEngine::bufferClip(int bufferId) const {
    drainAudioEvents();
    auto it = uiPool_.find(bufferId);
    if (it == uiPool_.end()) return nullptr;
    return it->second;
}

const std::unordered_map<int, AudioClipPtr>& LooperEngine::audioPool() const {
    drainAudioEvents();
    return uiPool_;
}

void LooperEngine::removeBufferAudio(int bufferId) {
    auto oldIt = uiPool_.find(bufferId);
    AudioClipPtr oldClip =
        oldIt != uiPool_.end() ? oldIt->second : AudioClipPtr{};
    uiPool_.erase(bufferId);
    EngineCommand cmd;
    cmd.type = EngineCommand::Type::RemovePoolClip;
    cmd.id = bufferId;
    if (!pushCommand(std::move(cmd))) {
        if (oldClip) uiPool_[bufferId] = oldClip;
        debugLog("engine.removeBufferAudio: command queue full");
    }
}

void LooperEngine::clearAudioPool() {
    auto oldPool = uiPool_;
    uiPool_.clear();
    EngineCommand cmd;
    cmd.type = EngineCommand::Type::ClearPool;
    if (!pushCommand(std::move(cmd))) {
        uiPool_ = std::move(oldPool);
        debugLog("engine.clearAudioPool: command queue full");
    }
}

void LooperEngine::resetPatterns() {
    writeStructureBegin();
    fillDefaultPatterns(patterns_);
    currentPatternIndex_.store(0, std::memory_order_release);
    writeStructureEnd();
}

void LooperEngine::setPatterns(std::vector<Pattern> patterns) {
    writeStructureBegin();
    fillDefaultPatterns(patterns_);
    const int count =
        std::min(static_cast<int>(patterns.size()), static_cast<int>(patterns_.size()));
    for (int p = 0; p < count; ++p) {
        Pattern& dst = patterns_[static_cast<std::size_t>(p)];
        const Pattern& src = patterns[static_cast<std::size_t>(p)];
        dst.id = src.id;
        dst.name = src.name;
        for (const LoopBuffer& sb : src.buffers) {
            const int id = sb.id.load(std::memory_order_acquire);
            if (id <= 0 || id > kMaxBuffers) continue;
            dst.buffers[static_cast<std::size_t>(id - 1)] = sb;
        }
    }
    const int cur = currentPatternIndex_.load(std::memory_order_acquire);
    if (cur < 0 || cur >= static_cast<int>(patterns_.size())) {
        currentPatternIndex_.store(0, std::memory_order_release);
    }
    writeStructureEnd();
}

void LooperEngine::setCurrentPatternIndex(int index) {
    if (index >= 0 && index < static_cast<int>(patterns_.size())) {
        currentPatternIndex_.store(index, std::memory_order_release);
    }
}

// ---------------------------------------------------------------------------
// Recording API
// ---------------------------------------------------------------------------

void LooperEngine::setInputLayout(unsigned int inputChannels,
                                  unsigned int leftChannel,
                                  unsigned int rightChannel) {
    unsigned int left = 0;
    unsigned int right = 0;
    clampCapturePair(inputChannels, kMaxMeterChannels, leftChannel,
                     rightChannel, left, right);
    inputChannels_.store(inputChannels, std::memory_order_release);
    inputLeftChannel_.store(left, std::memory_order_release);
    inputRightChannel_.store(right, std::memory_order_release);
}

void LooperEngine::setLatencyCompMs(double ms) {
    const double v = clampLatencyMs(ms);
    latencyCompMs_.store(v, std::memory_order_release);
    lastCaptureConfig_.latencyCompMs = v;
    lastStreamConfig_.latencyCompMs = v;
}

void LooperEngine::setLatencyCompAuto(bool automatic) {
    latencyCompAuto_.store(automatic, std::memory_order_release);
    if (automatic) {
        const double total = measuredInputLatencyMs_.load(std::memory_order_acquire) +
                             measuredOutputLatencyMs_.load(std::memory_order_acquire);
        if (total > 0.0) {
            setLatencyCompMs(total);
        }
    }
}

void LooperEngine::setClockCompMs(double ms) {
    if (!std::isfinite(ms)) return;
    clockCompMs_.store(std::max(-500.0, std::min(500.0, ms)),
                       std::memory_order_release);
}

void LooperEngine::setClockCompAuto(bool automatic) {
    clockCompAuto_.store(automatic, std::memory_order_release);
    if (automatic) {
        clockCompMs_.store(
            measuredOutputLatencyMs_.load(std::memory_order_acquire),
            std::memory_order_release);
    }
}

RecordAction LooperEngine::toggleRecord(int bufferId) {
    LoopBuffer* buf = findBuffer(bufferId);
    if (!buf) return RecordAction::None;

    const int rec = recordingBufferId();
    if (rec == bufferId) {
        EngineCommand stop;
        stop.type = EngineCommand::Type::StopRecording;
        stop.discard = false;
        if (!pushCommand(std::move(stop))) {
            debugLog("engine.toggleRecord: command queue full, cannot stop");
            return RecordAction::None;
        }
        debugLog("engine.toggleRecord: stop/finalize recording buf " +
                 std::to_string(bufferId));
        return RecordAction::Stopped;
    }

    const int armed = armedBufferId();
    if (armed == bufferId) {
        int expected = bufferId;
        if (armedBufferId_.compare_exchange_strong(
                expected, -1, std::memory_order_acq_rel)) {
            buf->state.store(BufferState::Empty, std::memory_order_release);
            EngineCommand cancel;
            cancel.type = EngineCommand::Type::CancelArm;
            cancel.id = bufferId;
            if (!pushCommand(std::move(cancel))) {
                debugLog("engine.toggleRecord: command queue full, cancel "
                         "deferred");
            }
            debugLog("engine.toggleRecord: cancel armed buf " +
                     std::to_string(bufferId));
            return RecordAction::Disarmed;
        }
    }

    if (armed >= 0 && armed != bufferId) {
        int expected = armed;
        if (armedBufferId_.compare_exchange_strong(
                expected, -1, std::memory_order_acq_rel)) {
            if (LoopBuffer* other = findBuffer(armed)) {
                if (other->state.load(std::memory_order_acquire) ==
                    BufferState::Armed) {
                    other->state.store(BufferState::Empty,
                                       std::memory_order_release);
                }
            }
            EngineCommand cancel;
            cancel.type = EngineCommand::Type::CancelArm;
            cancel.id = armed;
            if (!pushCommand(std::move(cancel))) {
                debugLog("engine.toggleRecord: command queue full, cancel "
                         "deferred");
            }
        }
    }

    if (rec >= 0 && rec != bufferId) {
        debugLog("engine.toggleRecord: finalizing previous recording buf " +
                 std::to_string(rec) + " before arming " +
                 std::to_string(bufferId));
        EngineCommand stop;
        stop.type = EngineCommand::Type::StopRecording;
        stop.discard = false;
        if (!pushCommand(std::move(stop))) {
            debugLog("engine.toggleRecord: command queue full, cannot stop "
                     "previous recording");
            return RecordAction::None;
        }
    }

    // Preallocate the exact recording target on the UI thread so the audio
    // callback never allocates when the downbeat arrives.
    const int lengthBeats =
        std::max(1, std::min(64, buf->lengthBeats.load(std::memory_order_acquire)));
    const double bpm =
        std::max(30.0, std::min(300.0, clock_.effectiveBpm()));
    const unsigned int outputRate =
        clock_.sampleRate() > 0 ? clock_.sampleRate() : 44100;
    // Recording clips are stored and played at the output clock rate; the
    // capture ring/copy timeline is indexed at captureSampleRate_. If the
    // capture backend negotiated a different rate, frames would map to the
    // wrong musical length, so refuse to arm until both rates match.
    if (captureStreamOpen()) {
        const unsigned int capRate =
            captureSampleRate_.load(std::memory_order_acquire);
        if (capRate > 0 && capRate != outputRate) {
            debugLog("engine.toggleRecord: capture rate " +
                     std::to_string(capRate) + " != output rate " +
                     std::to_string(outputRate) + ", refusing arm");
            return RecordAction::None;
        }
    }
    const double sampleRate = static_cast<double>(outputRate);
    const double framesPerBeat = sampleRate * 60.0 / bpm;
    std::size_t targetFrames = static_cast<std::size_t>(
        std::llround(framesPerBeat * static_cast<double>(lengthBeats)));
    if (targetFrames == 0) targetFrames = 1;
    auto slot = std::make_shared<AudioClip>();
    try {
        slot->samples.resize(targetFrames * kStereoChannels, 0.0f);
    } catch (const std::bad_alloc&) {
        debugLog("engine.toggleRecord: cannot allocate recording buffer");
        return RecordAction::None;
    }
    slot->frames = 0;

    // Publish the command before changing any UI-visible state: a full
    // command queue must never leave a buffer marked Armed with no actual
    // ArmRecording command behind it (ghost armed state).
    EngineCommand arm;
    arm.type = EngineCommand::Type::ArmRecording;
    arm.id = bufferId;
    arm.recordingClip = slot;
    arm.targetFrames = targetFrames;
    if (!pushCommand(std::move(arm))) {
        debugLog("engine.toggleRecord: command queue full, arm rejected");
        return RecordAction::None;
    }

    // Discard old audio like v1 does when re-arming.
    removeBufferAudio(bufferId);

    buf->state.store(BufferState::Armed, std::memory_order_release);
    buf->peak.store(0.0f, std::memory_order_release);
    buf->playheadRatio.store(0.0f, std::memory_order_release);
    armedBufferId_.store(bufferId, std::memory_order_release);
    debugLog("engine.toggleRecord: armed buf " + std::to_string(bufferId) +
             " lengthBeats=" + std::to_string(lengthBeats) +
             " targetFrames=" + std::to_string(targetFrames) +
             " captureOpen=" + (captureStreamOpen() ? "1" : "0"));
    return RecordAction::Armed;
}

float LooperEngine::recordingProgress() const {
    if (recordingBufferId() < 0) return 0.0f;
    const std::size_t target =
        recordingTargetFrames_.load(std::memory_order_acquire);
    if (target == 0) return 0.0f;
    const std::size_t captured =
        recordingCapturedFrames_.load(std::memory_order_acquire);
    const float ratio = static_cast<float>(captured) / static_cast<float>(target);
    return std::max(0.0f, std::min(1.0f, ratio));
}

void LooperEngine::finalizeActiveRecording() {
    if (recordingBufferId() < 0) return;
    bool sent = false;
    for (int attempt = 0; attempt < 25 && !sent; ++attempt) {
        EngineCommand stop;
        stop.type = EngineCommand::Type::StopRecording;
        stop.discard = false;
        sent = pushCommand(std::move(stop));
        if (!sent) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
    if (!sent) {
        debugLog("engine.finalizeActiveRecording: command queue full");
    }
    const bool running = backend_ && backend_->isStreamRunning();
    if (!running) {
        // No output callback will consume the StopRecording command: mark the
        // request directly (the output thread is not running).
        finalizeRequested_ = true;
        finalizeDiscard_ = false;
    }
    const auto deadline =
        std::chrono::steady_clock::now() +
        std::chrono::milliseconds(running ? 500 : 120);
    while (recordingBufferId() >= 0 &&
           std::chrono::steady_clock::now() < deadline) {
        drainAudioEvents();
        if (!running) {
            if (tryFinalizeRecordingAudio()) break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    drainAudioEvents();
}

// ---------------------------------------------------------------------------
// Mix parameters
// ---------------------------------------------------------------------------

void LooperEngine::setOffsetInterpFactor(float factor) {
    offsetInterpFactor_.store(std::max(0.01f, std::min(0.5f, factor)),
                              std::memory_order_release);
}

void LooperEngine::setMetronomeVolume(float volume) {
    metronomeVolume_.store(std::max(0.0f, std::min(1.5f, volume)),
                           std::memory_order_release);
}

void LooperEngine::setOutputGain(float gain) {
    outputGain_.store(std::max(0.0f, std::min(1.5f, gain)),
                      std::memory_order_release);
}

void LooperEngine::setInputGain(float gain) {
    inputGain_.store(std::max(0.0f, std::min(1.5f, gain)),
                     std::memory_order_release);
}

float LooperEngine::inputChannelPeak(unsigned int channel) const {
    if (channel >= kMaxMeterChannels) return 0.0f;
    return inputChannelPeaks_[channel].load(std::memory_order_relaxed);
}

void LooperEngine::setCaptureChannelPair(unsigned int left,
                                         unsigned int right) {
    const unsigned int channels =
        inputChannels_.load(std::memory_order_acquire);
    unsigned int clampedLeft = 0;
    unsigned int clampedRight = 0;
    clampCapturePair(channels, kMaxMeterChannels, left, right, clampedLeft,
                     clampedRight);
    inputLeftChannel_.store(clampedLeft, std::memory_order_release);
    inputRightChannel_.store(clampedRight, std::memory_order_release);
    lastCaptureConfig_.inputLeftChannel = clampedLeft;
    lastCaptureConfig_.inputRightChannel = clampedRight;
    debugLog("engine.setCaptureChannelPair: left=" +
             std::to_string(clampedLeft) + " right=" +
             std::to_string(clampedRight) + " requested=" +
             std::to_string(left) + "/" + std::to_string(right) +
             " streamChannels=" + std::to_string(captureChannelCount()));
}

// ---------------------------------------------------------------------------
// Audio-thread event/command helpers
// ---------------------------------------------------------------------------

void LooperEngine::flushAudioOverflow() {
    // Move deferred retired clips into the UI hand-off queue. Never destroys
    // a live reference on the audio thread: moved-from slots are null.
    std::size_t moved = 0;
    while (moved < retiredOverflowCount_) {
        if (!retiredQueue_.push(std::move(retiredOverflow_[moved]))) break;
        ++moved;
    }
    if (moved > 0) {
        for (std::size_t j = moved; j < retiredOverflowCount_; ++j) {
            retiredOverflow_[j - moved] = std::move(retiredOverflow_[j]);
        }
        for (std::size_t j = retiredOverflowCount_ - moved;
             j < retiredOverflowCount_; ++j) {
            retiredOverflow_[j].reset();
        }
        retiredOverflowCount_ -= moved;
    }
    // Reclaim the last-resort emergency slots once the UI queue has room
    // again. Moving them into retiredQueue_ never frees memory on the audio
    // thread; the UI releases them on its next drain.
    std::size_t emergencyMoved = 0;
    while (emergencyMoved < emergencyRetiredCount_) {
        if (!retiredQueue_.push(
                std::move(emergencyRetired_[emergencyMoved]))) {
            break;
        }
        ++emergencyMoved;
    }
    if (emergencyMoved > 0) {
        for (std::size_t j = emergencyMoved; j < emergencyRetiredCount_;
             ++j) {
            emergencyRetired_[j - emergencyMoved] =
                std::move(emergencyRetired_[j]);
        }
        for (std::size_t j = emergencyRetiredCount_ - emergencyMoved;
             j < emergencyRetiredCount_; ++j) {
            emergencyRetired_[j].reset();
        }
        emergencyRetiredCount_ -= emergencyMoved;
    }
    std::size_t finalizedMoved = 0;
    while (finalizedMoved < finalizedOverflowCount_) {
        if (!finalizedEvents_.push(std::move(finalizedOverflow_[finalizedMoved]))) {
            break;
        }
        ++finalizedMoved;
    }
    if (finalizedMoved > 0) {
        for (std::size_t j = finalizedMoved; j < finalizedOverflowCount_; ++j) {
            finalizedOverflow_[j - finalizedMoved] =
                std::move(finalizedOverflow_[j]);
        }
        for (std::size_t j = finalizedOverflowCount_ - finalizedMoved;
             j < finalizedOverflowCount_; ++j) {
            finalizedOverflow_[j] = FinalizedEvent{};
        }
        finalizedOverflowCount_ -= finalizedMoved;
    }
}

void LooperEngine::retireVoid(std::shared_ptr<const void> ptr) {
    if (!ptr) return;
    if (retiredQueue_.push(std::move(ptr))) return;
    // Dedicated retire queue full: park the reference in a bounded audio-side
    // overflow so the last shared_ptr is still released on the UI thread.
    if (retiredOverflowCount_ < kRetiredOverflowSlots) {
        retiredOverflow_[retiredOverflowCount_++] = std::move(ptr);
        return;
    }
    // Pathological stall (UI never drains >1000 retires): keep it alive in a
    // dedicated emergency slot rather than freeing memory in the callback.
    // Those slots are reclaimed when the engine is destroyed (UI thread).
    if (emergencyRetiredCount_ < kEmergencyRetiredSlots) {
        emergencyRetired_[emergencyRetiredCount_++] = std::move(ptr);
    }
    // If every bounded slot is full, the local shared_ptr releases at scope
    // exit on the audio thread. This requires >1408 undrained retirements
    // (pathological UI stall) and is the only possible last-resort behavior
    // without allocating in the callback. Normal recovery drains the
    // emergency slots via flushAudioOverflow() on the UI thread.
}

void LooperEngine::retireClip(AudioClipPtr clip) {
    if (!clip) return;
    std::shared_ptr<const void> voidPtr = std::move(clip);
    retireVoid(std::move(voidPtr));
}

void LooperEngine::retireMutableClip(std::shared_ptr<AudioClip> clip) {
    if (!clip) return;
    std::shared_ptr<const void> voidPtr = clip;
    clip.reset();
    retireVoid(std::move(voidPtr));
}

void LooperEngine::logEvent(const char* line) {
    EngineEvent ev;
    ev.type = EngineEvent::Type::Log;
    std::snprintf(ev.message, sizeof(ev.message), "%s", line ? line : "");
    if (!events_.push(std::move(ev))) {
        // Log queue full: drop (never block the audio callback).
    }
}

void LooperEngine::logFormat(const char* fmt, ...) {
    char line[256];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(line, sizeof(line), fmt, args);
    va_end(args);
    logEvent(line);
}

void LooperEngine::setAudioPoolClip(int id, AudioClipPtr clip) {
    if (id < 1 || id > kMaxBuffers) return;
    AudioClipPtr old = std::move(audioPool_[static_cast<std::size_t>(id)]);
    audioPool_[static_cast<std::size_t>(id)] = std::move(clip);
    if (old) retireClip(std::move(old));
}

void LooperEngine::processAudioCommands(EngineCommand& cmd) {
    switch (cmd.type) {
        case EngineCommand::Type::SetPoolClip:
            setAudioPoolClip(cmd.id, std::move(cmd.clip));
            break;
        case EngineCommand::Type::RemovePoolClip: {
            if (cmd.id >= 1 && cmd.id <= kMaxBuffers) {
                AudioClipPtr old =
                    std::move(audioPool_[static_cast<std::size_t>(cmd.id)]);
                if (old) retireClip(std::move(old));
            }
            break;
        }
        case EngineCommand::Type::ClearPool: {
            for (auto& slot : audioPool_) {
                if (slot) retireClip(std::move(slot));
            }
            break;
        }
        case EngineCommand::Type::TogglePlay: {
            LoopBuffer* buf = findBuffer(cmd.id);
            if (!buf) break;
            const BufferState s = buf->state.load(std::memory_order_acquire);
            switch (s) {
                case BufferState::Playing:
                    buf->state.store(BufferState::QueuedStop,
                                     std::memory_order_release);
                    break;
                case BufferState::Stopped:
                    buf->state.store(BufferState::QueuedPlay,
                                     std::memory_order_release);
                    break;
                case BufferState::QueuedPlay:
                    buf->state.store(BufferState::Stopped,
                                     std::memory_order_release);
                    break;
                case BufferState::QueuedStop:
                    buf->state.store(BufferState::Playing,
                                     std::memory_order_release);
                    break;
                default:
                    break;
            }
            break;
        }
        case EngineCommand::Type::ArmRecording: {
            if (cmd.id < 1 || cmd.id > kMaxBuffers || !cmd.recordingClip) break;
            if (armedRecordingClip_) {
                retireMutableClip(std::move(armedRecordingClip_));
            }
            armedRecordingClip_ = std::move(cmd.recordingClip);
            armedRecordingSlotId_ = cmd.id;
            armedRecordingTargetFrames_ = cmd.targetFrames;
            break;
        }
        case EngineCommand::Type::CancelArm: {
            if (armedRecordingSlotId_ == cmd.id || cmd.id < 0) {
                if (armedRecordingClip_) {
                    retireMutableClip(std::move(armedRecordingClip_));
                }
                armedRecordingSlotId_ = -1;
                armedRecordingTargetFrames_ = 0;
            }
            break;
        }
        case EngineCommand::Type::StopRecording:
            finalizeRequested_ = true;
            finalizeDiscard_ = cmd.discard;
            tryFinalizeRecordingAudio();
            break;
        case EngineCommand::Type::SetMetronome:
            if (cmd.metronomeData) {
                if (metronomeData_) {
                    std::shared_ptr<const void> old = metronomeData_;
                    retireVoid(std::move(old));
                }
                metronomeData_ = std::move(cmd.metronomeData);
                metroBpm_ = cmd.metronomeBpm;
                metroBeats_ = cmd.metronomeBeats;
                metroSampleRate_ = cmd.metronomeSampleRate;
            }
            break;
    }
}

void LooperEngine::drainCommandsAudio() {
    constexpr int kMaxCommandsPerBlock = 32;
    EngineCommand cmd;
    for (int i = 0; i < kMaxCommandsPerBlock; ++i) {
        // Backpressure: if the UI has not drained retired clips, keep
        // commands queued for the next block instead of overflowing while
        // destroying audio clips on the realtime thread.
        if (retiredQueue_.size() + 64 >= retiredQueue_.capacity()) break;
        if (!commands_.pop(cmd)) break;
        processAudioCommands(cmd);
    }
}

void LooperEngine::drainAudioEvents() const {
    FinalizedEvent finalized;
    while (finalizedEvents_.pop(finalized)) {
        if (finalized.clip) {
            uiPool_[finalized.id] = std::move(finalized.clip);
        }
        finalizedIdsUi_.push_back(finalized.id);
    }
    std::shared_ptr<const void> retired;
    while (retiredQueue_.pop(retired)) {
        // Dropping the shared_ptr frees retired clips on the UI thread.
        retired.reset();
    }
    EngineEvent ev;
    while (events_.pop(ev)) {
        switch (ev.type) {
            case EngineEvent::Type::FinalizedClip:
                if (ev.clip) {
                    uiPool_[ev.id] = std::move(ev.clip);
                    finalizedIdsUi_.push_back(ev.id);
                }
                break;
            case EngineEvent::Type::Retired:
                // Dropping the shared_ptr frees retired clips on the UI thread.
                break;
            case EngineEvent::Type::Log:
                debugLog(ev.message);
                break;
        }
    }
}

std::vector<int> LooperEngine::takeFinalizedBufferIds() {
    drainAudioEvents();
    std::vector<int> ids;
    ids.swap(finalizedIdsUi_);
    return ids;
}

// ---------------------------------------------------------------------------
// Metronome waveform (UI-side generation, audio-side playback)
// ---------------------------------------------------------------------------

std::shared_ptr<const std::vector<float>> LooperEngine::buildMetronomeData(
    double bpm, int beatsPerMeasure, unsigned int sampleRate) const {
    if (sampleRate == 0 || bpm <= 0.0 || beatsPerMeasure <= 0) return nullptr;
    const double fpb = static_cast<double>(sampleRate) * 60.0 / bpm;
    const int framesPerBeat = static_cast<int>(fpb);
    const int tickFrames =
        std::max(1, static_cast<int>(sampleRate * kTickDurationSec));
    const int measureFrames = framesPerBeat * beatsPerMeasure;
    if (measureFrames <= 0) return nullptr;

    auto data = std::make_shared<std::vector<float>>(
        static_cast<std::size_t>(measureFrames) * kStereoChannels, 0.0f);
    std::vector<float> tick(static_cast<std::size_t>(tickFrames), 0.0f);
    for (int beat = 0; beat < beatsPerMeasure; ++beat) {
        const double freq = beat == 0 ? 1200.0 : 600.0;
        for (int i = 0; i < tickFrames; ++i) {
            const double t = static_cast<double>(i) /
                             static_cast<double>(sampleRate);
            const double envelope = std::exp(-t * 300.0);
            tick[static_cast<std::size_t>(i)] = static_cast<float>(
                std::sin(2.0 * kPi * freq * t) * envelope * 0.5);
        }
        const int start = beat * framesPerBeat;
        for (int i = 0; i < tickFrames && start + i < measureFrames; ++i) {
            const std::size_t idx =
                static_cast<std::size_t>(start + i) * kStereoChannels;
            (*data)[idx] += tick[static_cast<std::size_t>(i)];
            (*data)[idx + 1] += tick[static_cast<std::size_t>(i)];
        }
    }
    return data;
}

void LooperEngine::syncControlState() {
    // Refresh auto latency calibration from live backends. PipeWire (and
    // other graph-based servers) only knows the real stream latency after the
    // stream is streaming, and it can change with the graph quantum/topology.
    if (backend_ && streamOpen_.load(std::memory_order_acquire)) {
        bool changed = false;
        const double oldOut =
            measuredOutputLatencyMs_.load(std::memory_order_acquire);
        const double newOut = backend_->outputLatencyMs();
        if (std::isfinite(newOut) && std::abs(newOut - oldOut) > 0.05) {
            measuredOutputLatencyMs_.store(newOut, std::memory_order_release);
            changed = true;
            if (clockCompAuto_.load(std::memory_order_acquire)) {
                const double clamped =
                    std::max(-500.0, std::min(500.0, newOut));
                if (std::abs(clamped -
                             clockCompMs_.load(std::memory_order_acquire)) >
                    0.05) {
                    clockCompMs_.store(clamped, std::memory_order_release);
                }
            }
        }
        double newIn = measuredInputLatencyMs_.load(std::memory_order_acquire);
        if (captureBackend_ &&
            captureStreamOpen_.load(std::memory_order_acquire)) {
            const double liveIn = captureBackend_->inputLatencyMs();
            if (std::isfinite(liveIn)) newIn = liveIn;
        } else {
            newIn = 0.0;
        }
        if (std::abs(newIn -
                     measuredInputLatencyMs_.load(std::memory_order_acquire)) >
            0.05) {
            measuredInputLatencyMs_.store(newIn, std::memory_order_release);
            changed = true;
        }
        if (changed) {
            if (latencyCompAuto_.load(std::memory_order_acquire)) {
                const double total =
                    measuredOutputLatencyMs_.load(std::memory_order_acquire) +
                    measuredInputLatencyMs_.load(std::memory_order_acquire);
                const double clamped = clampLatencyMs(total);
                if (std::abs(clamped -
                             latencyCompMs_.load(std::memory_order_acquire)) >
                    0.05) {
                    latencyCompMs_.store(clamped, std::memory_order_release);
                }
            }
            lastStreamConfig_.latencyCompMs =
                latencyCompMs_.load(std::memory_order_acquire);
            lastCaptureConfig_.latencyCompMs =
                latencyCompMs_.load(std::memory_order_acquire);
            char line[220];
            std::snprintf(
                line, sizeof(line),
                "engine.latency.refresh: output=%.2fms input=%.2fms -> "
                "clockComp=%.2fms(auto=%d) latencyComp=%.2fms(auto=%d)",
                measuredOutputLatencyMs_.load(std::memory_order_acquire),
                measuredInputLatencyMs_.load(std::memory_order_acquire),
                clockCompMs_.load(std::memory_order_acquire),
                clockCompAuto_.load(std::memory_order_acquire) ? 1 : 0,
                latencyCompMs_.load(std::memory_order_acquire),
                latencyCompAuto_.load(std::memory_order_acquire) ? 1 : 0);
            debugLog(line);
        }
    }
    const double bpm = clock_.bpm();
    const int beats = clock_.beatsPerMeasure();
    const unsigned int sr = clock_.sampleRate();
    if (bpm == generatedMetroBpm_ && beats == generatedMetroBeats_ &&
        sr == generatedMetroSampleRate_) {
        return;
    }
    auto data = buildMetronomeData(bpm, beats, sr);
    if (!data) return;
    EngineCommand cmd;
    cmd.type = EngineCommand::Type::SetMetronome;
    cmd.metronomeData = data;
    cmd.metronomeBpm = bpm;
    cmd.metronomeBeats = beats;
    cmd.metronomeSampleRate = sr;
    if (pushCommand(std::move(cmd))) {
        generatedMetroBpm_ = bpm;
        generatedMetroBeats_ = beats;
        generatedMetroSampleRate_ = sr;
    }
}

// ---------------------------------------------------------------------------
// Input capture / recording
// ---------------------------------------------------------------------------

void LooperEngine::updateInputMeter(const float* input, unsigned int frames) {
    const unsigned int channels =
        inputChannels_.load(std::memory_order_acquire);
    if (!input || channels == 0 || frames == 0) {
        inputPeak_.store(inputPeak_.load(std::memory_order_relaxed) * kMeterDecay,
                         std::memory_order_relaxed);
        for (auto& peak : inputChannelPeaks_) {
            peak.store(peak.load(std::memory_order_relaxed) * kMeterDecay,
                       std::memory_order_relaxed);
        }
        return;
    }
    const unsigned int meterChannels =
        std::min(channels, kMaxMeterChannels);
    float peaks[kMaxMeterChannels] = {};
    for (unsigned int i = 0; i < frames; ++i) {
        const float* frame = input + static_cast<std::size_t>(i) * channels;
        for (unsigned int ch = 0; ch < meterChannels; ++ch) {
            peaks[ch] = std::max(peaks[ch], std::abs(frame[ch]));
        }
    }
    const float gain = inputGain_.load(std::memory_order_acquire);
    for (unsigned int ch = 0; ch < meterChannels; ++ch) {
        const float decayed =
            inputChannelPeaks_[ch].load(std::memory_order_relaxed) * kMeterDecay;
        inputChannelPeaks_[ch].store(std::max(peaks[ch] * gain, decayed),
                                     std::memory_order_relaxed);
    }
    const unsigned int left = std::min(
        inputLeftChannel_.load(std::memory_order_acquire), meterChannels - 1);
    const unsigned int right = std::min(
        inputRightChannel_.load(std::memory_order_acquire), meterChannels - 1);
    const float pairPeak =
        std::max(inputChannelPeaks_[left].load(std::memory_order_relaxed),
                 inputChannelPeaks_[right].load(std::memory_order_relaxed));
    inputPeak_.store(pairPeak, std::memory_order_relaxed);
}

void LooperEngine::processInputAudio(const float* input, unsigned int frames,
                                     std::int64_t callbackTimeNs) {
    if (!input || frames == 0) return;
    updateInputMeter(input, frames);
    const unsigned int channels =
        inputChannels_.load(std::memory_order_acquire);
    if (channels == 0 || !captureRing_) return;
    const unsigned int channelLimit =
        std::min(channels, kMaxMeterChannels) - 1;
    const unsigned int left = std::min(
        inputLeftChannel_.load(std::memory_order_acquire), channelLimit);
    const unsigned int right = std::min(
        inputRightChannel_.load(std::memory_order_acquire), channelLimit);
    const float gain = inputGain_.load(std::memory_order_acquire);

    const std::uint64_t blockStart = captureGlobalFrame_;
    const std::size_t mask = kPreRollFrames - 1;
    for (unsigned int i = 0; i < frames; ++i) {
        const std::size_t idx =
            static_cast<std::size_t>((blockStart + i) & mask);
        const float* frame = input + static_cast<std::size_t>(i) * channels;
        captureRing_[idx * 2] = frame[left] * gain;
        captureRing_[idx * 2 + 1] = frame[right] * gain;
    }
    captureGlobalFrame_ = blockStart + frames;

    if (!captureActive_.load(std::memory_order_acquire) ||
        captureStopping_.load(std::memory_order_seq_cst) ||
        captureDone_.load(std::memory_order_acquire)) {
        return;
    }
    const std::uint64_t generation =
        captureGeneration_.load(std::memory_order_acquire);
    bool expected = false;
    if (!captureInProgress_.compare_exchange_strong(
            expected, true, std::memory_order_seq_cst)) {
        return;
    }
    if (captureGeneration_.load(std::memory_order_acquire) != generation ||
        !captureActive_.load(std::memory_order_acquire) ||
        captureStopping_.load(std::memory_order_seq_cst) ||
        captureDone_.load(std::memory_order_acquire)) {
        captureInProgress_.store(false, std::memory_order_release);
        return;
    }

    const std::size_t target =
        recordingTargetFrames_.load(std::memory_order_acquire);
    float* targetSamples =
        captureTargetSamples_.load(std::memory_order_acquire);
    if (target == 0 || !targetSamples) {
        captureInProgress_.store(false, std::memory_order_release);
        return;
    }

    if (!captureTimelineSet_) {
        const unsigned int capRate =
            captureSampleRate_.load(std::memory_order_acquire) > 0
                ? captureSampleRate_.load(std::memory_order_acquire)
                : clock_.sampleRate();
        const double sr =
            capRate > 0 ? static_cast<double>(capRate) : 44100.0;
        const std::int64_t startNs =
            recordingStartTimeNs_.load(std::memory_order_acquire);
        const double offsetFrames =
            static_cast<double>(startNs - callbackTimeNs) * sr / 1.0e9;
        if (offsetFrames > static_cast<double>(frames)) {
            // Downbeat is in a future capture block; keep filling the
            // pre-roll ring and wait.
            captureInProgress_.store(false, std::memory_order_release);
            return;
        }
        std::int64_t startGlobal =
            static_cast<std::int64_t>(blockStart) +
            static_cast<std::int64_t>(std::llround(offsetFrames));
        const std::uint64_t oldest =
            captureGlobalFrame_ > kPreRollFrames
                ? captureGlobalFrame_ - kPreRollFrames
                : 0;
        if (startGlobal < static_cast<std::int64_t>(oldest)) {
            // The output downbeat is older than the capture pre-roll window:
            // do not silently pretend `oldest` is the downbeat. Flag the
            // partial/truncated start so it is logged and observable.
            capturePrerollUnderrun_.store(true, std::memory_order_release);
            startGlobal = static_cast<std::int64_t>(oldest);
        }
        if (startGlobal < 0) startGlobal = 0;
        captureStartFrame_ = static_cast<std::uint64_t>(startGlobal);
        captureTimelineSet_ = true;
    }

    std::size_t captured =
        recordingCapturedFrames_.load(std::memory_order_relaxed);
    if (captured > target) captured = target;
    const std::uint64_t oldest =
        captureGlobalFrame_ > kPreRollFrames ? captureGlobalFrame_ - kPreRollFrames
                                             : 0;
    const std::uint64_t wantedEnd = captureStartFrame_ + target;
    std::uint64_t copyStart = captureStartFrame_ + captured;
    if (copyStart < oldest) {
        // Samples were overwritten in the ring faster than they were copied
        // into the preallocated clip: flag the discontinuity.
        capturePrerollUnderrun_.store(true, std::memory_order_release);
        copyStart = oldest;
    }
    const std::uint64_t copyEnd = std::min(wantedEnd, captureGlobalFrame_);
    if (copyStart < copyEnd) {
        // Write samples sequentially into the preallocated target clip.
        for (std::uint64_t g = copyStart; g < copyEnd; ++g) {
            const std::size_t outFrame =
                static_cast<std::size_t>(g - captureStartFrame_);
            if (outFrame >= target) break;
            const std::size_t ringIdx =
                static_cast<std::size_t>(g & mask);
            targetSamples[outFrame * 2] = captureRing_[ringIdx * 2];
            targetSamples[outFrame * 2 + 1] = captureRing_[ringIdx * 2 + 1];
        }
        captured = static_cast<std::size_t>(copyEnd - captureStartFrame_);
        if (captured > target) captured = target;
        recordingCapturedFrames_.store(captured, std::memory_order_release);
        if (captured >= target) {
            captureDone_.store(true, std::memory_order_release);
            captureActive_.store(false, std::memory_order_release);
        }
    } else if (captured >= target) {
        captureDone_.store(true, std::memory_order_release);
        captureActive_.store(false, std::memory_order_release);
    }
    captureInProgress_.store(false, std::memory_order_release);
}

void LooperEngine::startRecordingAudio(unsigned int frameOffset,
                                       unsigned int frames,
                                       std::int64_t callbackTimeNs) {
    (void)frames;
    // Never overwrite an in-flight recording (recordingClip_ /
    // captureTargetSamples_) while the capture thread or a deferred
    // finalization still owns it. Keep the newly armed buffer armed and start
    // it on the next downbeat once the previous recording is fully finalized.
    if (recordingBufferId() >= 0 || finalizeRequested_ || recordingClip_ ||
        captureInProgress_.load(std::memory_order_acquire)) {
        const int pendingArmed = armedBufferId_.load(std::memory_order_acquire);
        if (pendingArmed >= 0) {
            logFormat("engine.startRecording: deferred buf=%d "
                      "previousRec=%d finalize=%d captureBusy=%d",
                      pendingArmed, recordingBufferId(),
                      finalizeRequested_ ? 1 : 0,
                      captureInProgress_.load(std::memory_order_acquire) ? 1
                                                                        : 0);
        }
        return;
    }
    const int armed = armedBufferId_.load(std::memory_order_acquire);
    if (armed < 0) return;
    int expected = armed;
    if (!armedBufferId_.compare_exchange_strong(
            expected, -1, std::memory_order_acq_rel)) {
        return;
    }
    LoopBuffer* buf = findBuffer(armed);
    if (!buf || !armedRecordingClip_ || armedRecordingSlotId_ != armed ||
        armedRecordingTargetFrames_ == 0) {
        if (buf) buf->state.store(BufferState::Empty, std::memory_order_release);
        if (armedRecordingClip_) {
            retireMutableClip(std::move(armedRecordingClip_));
        }
        armedRecordingSlotId_ = -1;
        armedRecordingTargetFrames_ = 0;
        logFormat("engine.startRecording: buf=%d missing preallocated slot",
                  armed);
        return;
    }

    std::size_t targetFrames = armedRecordingTargetFrames_;
    const std::size_t capacityFrames = armedRecordingClip_->samples.size() / 2;
    if (targetFrames > capacityFrames) targetFrames = capacityFrames;
    if (targetFrames == 0) {
        buf->state.store(BufferState::Empty, std::memory_order_release);
        retireMutableClip(std::move(armedRecordingClip_));
        armedRecordingSlotId_ = -1;
        armedRecordingTargetFrames_ = 0;
        return;
    }

    recordingClip_ = std::move(armedRecordingClip_);
    armedRecordingSlotId_ = -1;
    armedRecordingTargetFrames_ = 0;
    recordingTargetFrames_.store(targetFrames, std::memory_order_release);
    recordingCapturedFrames_.store(0, std::memory_order_release);
    captureDone_.store(false, std::memory_order_release);
    captureStopping_.store(false, std::memory_order_release);
    captureInProgress_.store(false, std::memory_order_release);
    capturePrerollUnderrun_.store(false, std::memory_order_release);
    captureTimelineSet_ = false;
    captureStartFrame_ = 0;
    captureGeneration_.fetch_add(1, std::memory_order_acq_rel);
    captureTargetSamples_.store(recordingClip_->samples.data(),
                                std::memory_order_release);

    const unsigned int sr = clock_.sampleRate() > 0 ? clock_.sampleRate() : 44100;
    const std::int64_t startNs =
        callbackTimeNs +
        static_cast<std::int64_t>(static_cast<double>(frameOffset) * 1.0e9 /
                                  static_cast<double>(sr));
    recordingStartTimeNs_.store(startNs, std::memory_order_release);
    recordingStartWallNs_.store(steadyNowNs(), std::memory_order_release);
    recordingBufferId_.store(armed, std::memory_order_release);

    buf->state.store(BufferState::Recording, std::memory_order_release);
    buf->recordedBpm.store(clock_.effectiveBpm(), std::memory_order_release);
    buf->syncBeat.store(clock_.lastDownbeatBeat(), std::memory_order_release);
    buf->offsetMs.store(0.0, std::memory_order_release);
    buf->offsetTargetMs.store(0.0, std::memory_order_release);
    buf->peak.store(0.0f, std::memory_order_release);
    buf->playheadRatio.store(0.0f, std::memory_order_release);
    captureActive_.store(true, std::memory_order_release);
    logFormat("engine.startRecording: buf=%d bpm=%.1f syncBeat=%.2f "
              "targetFrames=%zu offsetFrames=%u inputCh=%u",
              armed, clock_.effectiveBpm(), clock_.lastDownbeatBeat(), targetFrames,
              frameOffset, captureChannelCount());
}

bool LooperEngine::tryFinalizeRecordingAudio() {
    if (recordingBufferId() < 0) {
        finalizeRequested_ = false;
        finalizeDiscard_ = false;
        return true;
    }
    const bool done = captureDone_.load(std::memory_order_acquire);
    if (!done && !finalizeRequested_) return false;

    // Stop capture and wait lock-free for the capture thread to leave its
    // critical section (non-blocking: defer to next output block if busy).
    captureStopping_.store(true, std::memory_order_seq_cst);
    captureActive_.store(false, std::memory_order_release);
    if (captureInProgress_.load(std::memory_order_seq_cst)) {
        return false;
    }
    captureGeneration_.fetch_add(1, std::memory_order_acq_rel);

    const int id = recordingBufferId();
    const bool discard = finalizeDiscard_;
    // Note: the buffer state is only cleared below if it still belongs to the
    // aborted recording; pasteBuffer() may already have installed another
    // state and clip for this slot via commands.
    finalizeRequested_ = false;
    finalizeDiscard_ = false;
    captureTargetSamples_.store(nullptr, std::memory_order_release);

    const std::size_t captured =
        recordingCapturedFrames_.load(std::memory_order_acquire);
    const std::size_t target =
        recordingTargetFrames_.load(std::memory_order_acquire);
    const double elapsedMs =
        static_cast<double>(steadyNowNs() -
                            recordingStartWallNs_.load(std::memory_order_acquire)) /
        1.0e6;
    const double latencyComp = latencyCompMs();
    std::shared_ptr<AudioClip> clip = std::move(recordingClip_);

    LoopBuffer* buf = findBuffer(id);
    if (!buf) {
        // Search other patterns as a fallback if the current pattern changed.
        for (auto& pat : patterns_) {
            for (auto& b : pat.buffers) {
                if (b.id.load(std::memory_order_acquire) == id) {
                    buf = &b;
                    break;
                }
            }
            if (buf) break;
        }
    }

    const bool prerollUnderrun =
        capturePrerollUnderrun_.load(std::memory_order_acquire);
    if (!discard && captured > 0 && clip) {
        clip->frames = captured;
        const std::size_t validFloats = captured * kStereoChannels;
        if (clip->samples.size() > validFloats) {
            // Shrinking a vector never allocates; it removes trailing zeros so
            // raw files / bufferAudio() see the exact recorded length.
            clip->samples.resize(validFloats);
        }
        AudioClipPtr constClip = clip;
        setAudioPoolClip(id, constClip);
        if (buf) {
            buf->state.store(BufferState::Playing, std::memory_order_release);
            buf->offsetMs.store(latencyComp, std::memory_order_release);
            buf->offsetTargetMs.store(latencyComp, std::memory_order_release);
            buf->peak.store(0.0f, std::memory_order_release);
            buf->playheadRatio.store(0.0f, std::memory_order_release);
        }
        // Dedicated queue: a full log queue can never drop a finalized clip.
        FinalizedEvent fe;
        fe.id = id;
        fe.clip = constClip;
        if (!finalizedEvents_.push(std::move(fe))) {
            if (finalizedOverflowCount_ < kFinalizedOverflowSlots) {
                finalizedOverflow_[finalizedOverflowCount_].id = id;
                finalizedOverflow_[finalizedOverflowCount_].clip = constClip;
                ++finalizedOverflowCount_;
            }
        }
        finalizedBufferId_.store(id, std::memory_order_release);
        finalizedCounter_.fetch_add(1, std::memory_order_release);
        logFormat("engine.finalizeRecording: buf=%d captured=%zu target=%zu "
                  "wallMs=%.3f latencyCompMs=%.3f prerollUnderrun=%d -> "
                  "PLAYING",
                  id, captured, target, elapsedMs, latencyComp,
                  prerollUnderrun ? 1 : 0);
    } else {
        if (buf) {
            const BufferState current =
                buf->state.load(std::memory_order_acquire);
            // pasteBuffer() may have replaced the recording buffer's state
            // (e.g. Stopped) before the discard command is processed. Only
            // clear states that still belong to the aborted recording.
            if (current == BufferState::Recording ||
                current == BufferState::Armed) {
                buf->state.store(BufferState::Empty,
                                 std::memory_order_release);
            }
        }
        if (clip) retireMutableClip(std::move(clip));
        logFormat("engine.finalizeRecording: buf=%d captured=%zu target=%zu "
                  "discard=%d prerollUnderrun=%d -> %s",
                  id, captured, target, discard ? 1 : 0,
                  prerollUnderrun ? 1 : 0,
                  discard ? "DISCARDED" : "EMPTY");
    }

    recordingTargetFrames_.store(0, std::memory_order_release);
    recordingCapturedFrames_.store(0, std::memory_order_release);
    captureDone_.store(false, std::memory_order_release);
    captureStopping_.store(false, std::memory_order_release);
    captureTimelineSet_ = false;
    captureStartFrame_ = 0;
    // Publish completion last so UI waiters see the finalized clip event.
    recordingBufferId_.store(-1, std::memory_order_release);
    return true;
}

// ---------------------------------------------------------------------------
// Playback snapshots and mixing
// ---------------------------------------------------------------------------

void LooperEngine::applyDownbeatTransitionsAudio() {
    const int patternIdx =
        currentPatternIndex_.load(std::memory_order_acquire);
    if (patternIdx < 0 ||
        patternIdx >= static_cast<int>(patterns_.size())) {
        return;
    }
    for (auto& buf : patterns_[static_cast<std::size_t>(patternIdx)].buffers) {
        const BufferState state = buf.state.load(std::memory_order_acquire);
        if (state == BufferState::QueuedPlay) {
            buf.state.store(BufferState::Playing, std::memory_order_release);
            buf.offsetMs.store(buf.offsetTargetMs.load(std::memory_order_acquire),
                               std::memory_order_release);
        } else if (state == BufferState::QueuedStop) {
            buf.state.store(BufferState::Stopped, std::memory_order_release);
        }
    }
}

int LooperEngine::buildTrackSnapshot(
    std::array<TrackSnapshot, kMaxBuffers>& out, int& count) {
    constexpr int kMaxSnapshotRetries = 8;
    int patternIdx = 0;
    for (int attempt = 0; attempt < kMaxSnapshotRetries; ++attempt) {
        const std::uint64_t s1 =
            structureSeq_.load(std::memory_order_acquire);
        if (s1 & 1u) continue; // UI structural edit in progress: bounded retry
        patternIdx = currentPatternIndex_.load(std::memory_order_acquire);
        if (patternIdx < 0 ||
            patternIdx >= static_cast<int>(patterns_.size())) {
            patternIdx = 0;
        }
        const auto& bufs =
            patterns_[static_cast<std::size_t>(patternIdx)].buffers;
        const int n = std::min(static_cast<int>(bufs.size()), kMaxBuffers);
        for (int i = 0; i < n; ++i) {
            const LoopBuffer& b = bufs[static_cast<std::size_t>(i)];
            TrackSnapshot& ts = out[static_cast<std::size_t>(i)];
            ts.slot = i;
            ts.id = b.id.load(std::memory_order_acquire);
            ts.state = b.state.load(std::memory_order_acquire);
            ts.lengthBeats = b.lengthBeats.load(std::memory_order_acquire);
            ts.volume = b.volume.load(std::memory_order_acquire);
            ts.recordedBpm = b.recordedBpm.load(std::memory_order_acquire);
            ts.offsetMs = b.offsetMs.load(std::memory_order_acquire);
            ts.offsetTargetMs =
                b.offsetTargetMs.load(std::memory_order_acquire);
            ts.syncBeat = b.syncBeat.load(std::memory_order_acquire);
            ts.muted = b.muted.load(std::memory_order_acquire);
            ts.soloed = b.soloed.load(std::memory_order_acquire);
        }
        if (structureSeq_.load(std::memory_order_acquire) == s1) {
            count = n;
            cachedTracks_ = out;
            cachedTrackCount_ = n;
            cachedPatternIdx_ = patternIdx;
            cachedSnapshotValid_ = true;
            return patternIdx;
        }
    }
    // The UI writer held the seqlock for longer than our realtime budget:
    // reuse the last coherent snapshot for this block instead of spinning.
    if (cachedSnapshotValid_) {
        out = cachedTracks_;
        count = cachedTrackCount_;
        return cachedPatternIdx_;
    }
    count = 0;
    patternIdx = currentPatternIndex_.load(std::memory_order_acquire);
    if (patternIdx < 0 ||
        patternIdx >= static_cast<int>(patterns_.size())) {
        patternIdx = 0;
    }
    return patternIdx;
}

void LooperEngine::mixTracks(
    float* output, unsigned int startFrame, unsigned int endFrame,
    double segmentStartBeat, int patternIdx,
    const std::array<TrackSnapshot, kMaxBuffers>& tracks, int trackCount) {
    if (!output || endFrame <= startFrame) return;
    const unsigned int frames = endFrame - startFrame;
    bool anySolo = false;
    for (int i = 0; i < trackCount; ++i) {
        const TrackSnapshot& t = tracks[static_cast<std::size_t>(i)];
        if (t.soloed && (t.state == BufferState::Playing ||
                         t.state == BufferState::QueuedStop)) {
            anySolo = true;
            break;
        }
    }
    const double sampleRate = static_cast<double>(clock_.sampleRate());
    const double currentBpm = clock_.effectiveBpm();
    const float interpFactor = offsetInterpFactor_.load(std::memory_order_acquire);
    const bool smooth = smoothInterpolation_.load(std::memory_order_acquire);
    auto& liveBuffers =
        patterns_[static_cast<std::size_t>(patternIdx)].buffers;

    for (int ti = 0; ti < trackCount; ++ti) {
        const TrackSnapshot& t = tracks[static_cast<std::size_t>(ti)];
        if (t.state != BufferState::Playing &&
            t.state != BufferState::QueuedStop) {
            continue;
        }
        if (t.id < 1 || t.id > kMaxBuffers) continue;
        const AudioClipPtr& clipPtr =
            audioPool_[static_cast<std::size_t>(t.id)];
        if (!clipPtr) continue;
        const std::vector<float>& data = clipPtr->samples;
        const std::size_t lengthFrames =
            std::min(clipPtr->frames, data.size() / kStereoChannels);
        if (lengthFrames == 0) continue;

        float effectiveVol = t.muted ? 0.0f : t.volume;
        if (anySolo && !t.soloed) effectiveVol = 0.0f;
        if (effectiveVol <= 0.0f) continue;

        double offset = t.offsetMs;
        if (std::abs(t.offsetTargetMs - offset) > 0.01) {
            offset += (t.offsetTargetMs - offset) * interpFactor;
        }

        const double recordedBpm =
            t.recordedBpm > 0.0 ? t.recordedBpm : currentBpm;
        const double ratio = currentBpm / recordedBpm;
        if (!(ratio > 0.0) || !std::isfinite(ratio)) continue;
        // Even in lofi mode, protect against sub-semitone BPM offsets from
        // MIDI slave estimation: nearest-neighbour on a ratio like
        // 119.98/120 produces broadband distortion (sample slips/duplicates)
        // while cubic interpolation is effectively transparent.
        const bool useCubic = smooth || std::abs(ratio - 1.0) <= 0.01;
        const double offsetFrames = (offset / 1000.0) * sampleRate;
        const double phStartFrames =
            (segmentStartBeat - t.syncBeat) *
            (sampleRate * 60.0 / recordedBpm);
        const double basePos = phStartFrames + offsetFrames;
        const double lenD = static_cast<double>(lengthFrames);
        double pos = positiveMod(basePos, lenD);
        double lastPos = pos;
        for (unsigned int frame = 0; frame < frames; ++frame) {
            const std::size_t i0 = static_cast<std::size_t>(pos);
            const std::size_t idx0 = (i0 < lengthFrames ? i0 : lengthFrames - 1);
            float l;
            float r;
            if (useCubic) {
                const std::size_t im1 =
                    idx0 == 0 ? lengthFrames - 1 : idx0 - 1;
                const std::size_t i1 =
                    (idx0 + 1 >= lengthFrames) ? 0 : idx0 + 1;
                const std::size_t i2 =
                    (i1 + 1 >= lengthFrames) ? 0 : i1 + 1;
                const float frac =
                    static_cast<float>(pos - static_cast<double>(idx0));
                l = cubicInterp(data[im1 * 2], data[idx0 * 2],
                                data[i1 * 2], data[i2 * 2], frac);
                r = cubicInterp(data[im1 * 2 + 1], data[idx0 * 2 + 1],
                                data[i1 * 2 + 1], data[i2 * 2 + 1], frac);
            } else {
                l = data[idx0 * 2];
                r = data[idx0 * 2 + 1];
            }
            const std::size_t outIdx =
                static_cast<std::size_t>(startFrame + frame) * 2;
            output[outIdx] += l * effectiveVol;
            output[outIdx + 1] += r * effectiveVol;
            lastPos = pos;
            pos += ratio;
            if (pos >= lenD) {
                if (ratio < lenD) {
                    pos -= lenD;
                } else {
                    pos = std::fmod(pos, lenD);
                }
            }
        }

        // Publish visual/runtime fields back to the live buffer if the slot
        // still belongs to this physical track.
        if (t.slot >= 0 &&
            t.slot < static_cast<int>(liveBuffers.size())) {
            LoopBuffer& live = liveBuffers[static_cast<std::size_t>(t.slot)];
            if (live.id.load(std::memory_order_relaxed) == t.id) {
                live.offsetMs.store(offset, std::memory_order_release);
                live.playheadRatio.store(
                    static_cast<float>(lastPos / lenD),
                    std::memory_order_release);
                const std::size_t lp =
                    std::min(static_cast<std::size_t>(lastPos), lengthFrames - 1);
                const float peak = std::max(std::abs(data[lp * 2]),
                                            std::abs(data[lp * 2 + 1]));
                const float decayed =
                    live.peak.load(std::memory_order_relaxed) * kTrackPeakDecay;
                live.peak.store(std::max(peak * effectiveVol, decayed),
                                std::memory_order_release);
            }
        }
    }
}

void LooperEngine::mixMetronome(float* output, unsigned int frames,
                                double blockStartBeat) {
    if (!playMetronome_.load(std::memory_order_acquire) ||
        metronomeMuted_.load(std::memory_order_acquire)) {
        return;
    }
    const std::vector<float>* dataPtr = metronomeData_.get();
    if (!dataPtr || dataPtr->empty()) return;
    const std::vector<float>& data = *dataPtr;
    const double bpm = metroBpm_ > 0.0 ? metroBpm_ : clock_.bpm();
    const int beatsPerMeasure = metroBeats_ > 0 ? metroBeats_
                                                : clock_.beatsPerMeasure();
    if (beatsPerMeasure <= 0 || bpm <= 0.0) return;
    const double framesPerBeat = clock_.framesPerBeat(bpm);
    // Positive clock compensation advances the rendered metronome/clock by
    // that many milliseconds so it is heard at the intended beat after the
    // audio output latency. Negative values delay it. Wrap smoothly modulo
    // the measure (no clamping/stutter at transport start).
    const double clockCompFrames =
        static_cast<double>(clock_.sampleRate()) *
        (clockCompMs_.load(std::memory_order_acquire) / 1000.0);
    const double shiftedBeat =
        blockStartBeat + clockCompFrames / framesPerBeat;
    const double measurePhase =
        positiveMod(shiftedBeat, static_cast<double>(beatsPerMeasure));
    const int metroLen = static_cast<int>(data.size() / kStereoChannels);
    if (metroLen <= 0) return;
    int ph = static_cast<int>(measurePhase * framesPerBeat) % metroLen;
    if (ph < 0) ph += metroLen;
    const float volume = metronomeVolume_.load(std::memory_order_acquire);
    int m = ph;
    for (unsigned int i = 0; i < frames; ++i) {
        const float l =
            data[static_cast<std::size_t>(m) * 2] * volume;
        const float r =
            data[static_cast<std::size_t>(m) * 2 + 1] * volume;
        output[static_cast<std::size_t>(i) * 2] += l;
        output[static_cast<std::size_t>(i) * 2 + 1] += r;
        if (++m >= metroLen) m = 0;
    }
}

// ---------------------------------------------------------------------------
// Realtime callback
// ---------------------------------------------------------------------------

void LooperEngine::process(float* output, const float* input,
                           unsigned int frames) {
    if (!output || frames == 0) {
        if (input && frames > 0) {
            processInputAudio(input, frames, steadyNowNs());
        }
        return;
    }
    flushAudioOverflow();
    drainCommandsAudio();
    const std::int64_t nowNs = steadyNowNs();

    if (!clock_.isPlaying()) {
        if (input) processInputAudio(input, frames, nowNs);
        tryFinalizeRecordingAudio();
        outputPeak_.store(
            outputPeak_.load(std::memory_order_relaxed) * kOutputMeterDecay,
            std::memory_order_relaxed);
        return;
    }

    const double blockStartBeat = clock_.exactBeat();
    const double framesPerBeat = clock_.framesPerBeat();
    const TempoClock::Events events = clock_.advance(frames);

    // Observe capture format changes (e.g. PipeWire async renegotiation) from
    // the output thread where logging is allowed.
    {
        const unsigned int capCh = inputChannels_.load(std::memory_order_acquire);
        const unsigned int capRate =
            captureSampleRate_.load(std::memory_order_acquire);
        const unsigned int lastCh =
            lastLoggedCaptureChannels_.load(std::memory_order_relaxed);
        const unsigned int lastRate =
            lastLoggedCaptureRate_.load(std::memory_order_relaxed);
        const bool channelsChanged = capCh > 0 && capCh != lastCh;
        const bool rateChanged = capRate > 0 && capRate != lastRate;
        if (channelsChanged || rateChanged) {
            logFormat("engine.captureFormat: channels=%u rate=%u outputRate=%u",
                      capCh, capRate, clock_.sampleRate());
            if (capCh > 0) {
                lastLoggedCaptureChannels_.store(capCh,
                                                 std::memory_order_relaxed);
            }
            if (capRate > 0) {
                lastLoggedCaptureRate_.store(capRate,
                                             std::memory_order_relaxed);
            }
        }
    }

    if (events.downbeat) {
        startRecordingAudio(events.frameOffset, frames, nowNs);
    }
    if (input) {
        processInputAudio(input, frames, nowNs);
    }
    tryFinalizeRecordingAudio();

    // Gather all downbeats inside this block and apply quantized play/stop
    // transitions at their exact sample offset (segment the mix at each
    // crossing) instead of at the start of the block.
    constexpr int kMaxTransitionOffsets = 16;
    unsigned int offsets[kMaxTransitionOffsets];
    int offsetCount = 0;
    for (int i = 0; i < events.crossingCount &&
                    offsetCount < kMaxTransitionOffsets;
         ++i) {
        const TempoClock::BeatCrossing& crossing =
            events.crossings[static_cast<std::size_t>(i)];
        if (!crossing.downbeat) continue;
        const unsigned int off =
            std::min(crossing.frameOffset, frames);
        offsets[offsetCount++] = off;
    }
    if (events.downbeat && offsetCount == 0 &&
        kMaxTransitionOffsets > 0) {
        offsets[offsetCount++] = std::min(events.frameOffset, frames);
    }

    auto mixSegment = [&](unsigned int start, unsigned int end) {
        if (end <= start) return;
        int trackCount = 0;
        std::array<TrackSnapshot, kMaxBuffers> tracks;
        const int patternIdx = buildTrackSnapshot(tracks, trackCount);
        const double segmentStartBeat =
            framesPerBeat > 0.0
                ? blockStartBeat + static_cast<double>(start) / framesPerBeat
                : blockStartBeat;
        mixTracks(output, start, end, segmentStartBeat, patternIdx, tracks,
                  trackCount);
    };

    if (offsetCount == 0) {
        mixSegment(0, frames);
    } else {
        unsigned int pos = 0;
        for (int i = 0; i < offsetCount; ++i) {
            const unsigned int off = offsets[i];
            if (off > pos) {
                mixSegment(pos, off);
                pos = off;
            }
            applyDownbeatTransitionsAudio();
        }
        if (pos < frames) mixSegment(pos, frames);
    }
    mixMetronome(output, frames, blockStartBeat);

    const float gain = outputGain_.load(std::memory_order_acquire);
    float blockPeak = 0.0f;
    const std::size_t samples =
        static_cast<std::size_t>(frames) * kStereoChannels;
    for (std::size_t i = 0; i < samples; ++i) {
        output[i] *= gain;
        blockPeak = std::max(blockPeak, std::abs(output[i]));
    }
    const float decayed =
        outputPeak_.load(std::memory_order_relaxed) * kOutputMeterDecay;
    outputPeak_.store(std::max(blockPeak, decayed), std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------
// Export
// ---------------------------------------------------------------------------

bool LooperEngine::exportMixWav(const std::string& filePath, int bars,
                                std::string& error) const {
    error.clear();
    drainAudioEvents();
    debugLog("engine.exportMixWav: file=" + filePath +
             " bars=" + std::to_string(bars));
    if (bars <= 0) bars = 4;
    if (bars > kMaxExportBars) {
        error = "too many bars (max " + std::to_string(kMaxExportBars) + ")";
        return false;
    }
    const double sampleRate = static_cast<double>(clock_.sampleRate());
    if (!(sampleRate > 0.0)) {
        error = "invalid sample rate";
        return false;
    }
    const double framesPerBeat = sampleRate * 60.0 / clock_.bpm();
    const double totalFramesD =
        static_cast<double>(bars) *
        static_cast<double>(clock_.beatsPerMeasure()) * framesPerBeat;
    if (!std::isfinite(totalFramesD) || totalFramesD <= 0.0 ||
        totalFramesD > sampleRate * kMaxExportSeconds) {
        error = "export too long (max " +
                std::to_string(static_cast<int>(kMaxExportSeconds)) + "s)";
        return false;
    }
    const std::size_t totalFrames =
        static_cast<std::size_t>(std::llround(totalFramesD));
    if (totalFrames == 0) {
        error = "nothing to export";
        return false;
    }

    try {
        std::vector<float> mix(totalFrames * kStereoChannels, 0.0f);
        bool anySolo = false;
        for (const auto& b : buffers()) {
            if (b.soloed.load(std::memory_order_acquire) &&
                b.state.load(std::memory_order_acquire) ==
                    BufferState::Playing) {
                anySolo = true;
                break;
            }
        }
        const double bpm = clock_.bpm();
        for (const auto& b : buffers()) {
            if (b.state.load(std::memory_order_acquire) !=
                BufferState::Playing) {
                continue;
            }
            const int id = b.id.load(std::memory_order_acquire);
            auto it = uiPool_.find(id);
            if (it == uiPool_.end() || !it->second) continue;
            const AudioClip& clip = *it->second;
            const std::vector<float>& data = clip.samples;
            const std::size_t length =
                std::min(clip.frames, data.size() / kStereoChannels);
            if (length == 0) continue;
            float vol = b.muted.load(std::memory_order_acquire)
                            ? 0.0f
                            : b.volume.load(std::memory_order_acquire);
            if (anySolo && !b.soloed.load(std::memory_order_acquire)) {
                vol = 0.0f;
            }
            if (vol == 0.0f) continue;
            const double recordedBpm =
                b.recordedBpm.load(std::memory_order_acquire) > 0.0
                    ? b.recordedBpm.load(std::memory_order_acquire)
                    : bpm;
            const double ratio = bpm / recordedBpm;
            const double offsetFrames =
                (b.offsetMs.load(std::memory_order_acquire) / 1000.0) *
                sampleRate;
            const double lenD = static_cast<double>(length);
            double pos = positiveMod(offsetFrames, lenD);
            for (std::size_t i = 0; i < totalFrames; ++i) {
                const std::size_t i0 = static_cast<std::size_t>(pos);
                const std::size_t idx0 = i0 < length ? i0 : length - 1;
                mix[i * 2] += data[idx0 * 2] * vol;
                mix[i * 2 + 1] += data[idx0 * 2 + 1] * vol;
                pos += ratio;
                if (pos >= lenD) {
                    if (ratio < lenD) {
                        pos -= lenD;
                    } else {
                        pos = std::fmod(pos, lenD);
                    }
                }
            }
        }

        float maxVal = 0.0f;
        for (float s : mix) maxVal = std::max(maxVal, std::abs(s));
        const float norm = maxVal > 1.0f ? (1.0f / maxVal) : 1.0f;

        // Write 16-bit stereo WAV.
        std::ofstream out(filePath, std::ios::binary | std::ios::trunc);
        if (!out) {
            error = "cannot open " + filePath;
            return false;
        }
        const std::uint32_t dataBytes = static_cast<std::uint32_t>(
            totalFrames * kStereoChannels * sizeof(std::int16_t));
        const std::uint32_t riffSize = 36 + dataBytes;
        const std::uint16_t audioFormat = 1;
        const std::uint16_t channels = 2;
        const std::uint32_t rate = static_cast<std::uint32_t>(sampleRate);
        const std::uint32_t byteRate =
            rate * channels * sizeof(std::int16_t);
        const std::uint16_t blockAlign = channels * sizeof(std::int16_t);
        const std::uint16_t bitsPerSample = 16;
        const std::uint32_t fmtSize = 16;
        out.write("RIFF", 4);
        out.write(reinterpret_cast<const char*>(&riffSize), 4);
        out.write("WAVEfmt ", 8);
        out.write(reinterpret_cast<const char*>(&fmtSize), 4);
        out.write(reinterpret_cast<const char*>(&audioFormat), 2);
        out.write(reinterpret_cast<const char*>(&channels), 2);
        out.write(reinterpret_cast<const char*>(&rate), 4);
        out.write(reinterpret_cast<const char*>(&byteRate), 4);
        out.write(reinterpret_cast<const char*>(&blockAlign), 2);
        out.write(reinterpret_cast<const char*>(&bitsPerSample), 2);
        out.write("data", 4);
        out.write(reinterpret_cast<const char*>(&dataBytes), 4);
        std::vector<std::int16_t> pcm(totalFrames * kStereoChannels);
        for (std::size_t i = 0; i < mix.size(); ++i) {
            pcm[i] = static_cast<std::int16_t>(
                std::lround(std::max(-1.0f, std::min(1.0f, mix[i] * norm)) *
                            32767.0f));
        }
        out.write(reinterpret_cast<const char*>(pcm.data()),
                  static_cast<std::streamsize>(pcm.size() *
                                               sizeof(std::int16_t)));
        if (!out) {
            error = "error writing " + filePath;
            return false;
        }
        return true;
    } catch (const std::bad_alloc&) {
        error = "export too large (out of memory)";
        return false;
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
}

} // namespace pl
