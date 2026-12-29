#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "backend/audio_backend.hpp"
#include "core/looper_types.hpp"
#include "core/spsc_queue.hpp"
#include "core/tempo_clock.hpp"

namespace pl {

inline constexpr double kEngineDefaultLatencyCompMs = 60.0;

// Stream/device configuration used to open the engine's audio stream.
struct EngineStreamConfig {
    int outputDeviceId = kDefaultDevice;
    int inputDeviceId = kDefaultDevice;
    unsigned int outputChannels = 2;
    unsigned int outputFirstChannel = 0;
    unsigned int inputChannels = 0; // 0 = output-only stream
    unsigned int inputFirstChannel = 0;
    unsigned int sampleRate = 44100;
    unsigned int bufferFrames = 1024;
    unsigned int inputLeftChannel = 0;
    unsigned int inputRightChannel = 1;
    double latencyCompMs = kEngineDefaultLatencyCompMs;
};

// Separate capture stream configuration (input-only backend stream).
struct CaptureStreamConfig {
    int inputDeviceId = kDefaultDevice;
    unsigned int inputChannels = 2;
    unsigned int inputFirstChannel = 0;
    unsigned int sampleRate = 44100;
    unsigned int bufferFrames = 1024;
    unsigned int inputLeftChannel = 0;
    unsigned int inputRightChannel = 1;
    double latencyCompMs = kEngineDefaultLatencyCompMs;
};

enum class RecordAction {
    None,
    Armed,
    Disarmed,
    Stopped,
};

// Commands posted by the UI thread and applied by the audio (output) thread.
struct EngineCommand {
    enum class Type {
        SetPoolClip,
        RemovePoolClip,
        ClearPool,
        TogglePlay,
        ArmRecording,
        CancelArm,
        StopRecording,
        SetMetronome,
    };
    Type type = Type::ClearPool;
    int id = 0;
    bool discard = false;
    std::size_t targetFrames = 0;
    AudioClipPtr clip;
    std::shared_ptr<AudioClip> recordingClip;
    std::shared_ptr<const std::vector<float>> metronomeData;
    double metronomeBpm = 0.0;
    int metronomeBeats = 0;
    unsigned int metronomeSampleRate = 0;
};

// Events posted by the audio thread to the UI thread (finalized recordings,
// deferred destruction of retired clips, and log lines so the audio thread
// never performs file I/O or allocates a std::string).
struct EngineEvent {
    enum class Type { FinalizedClip, Retired, Log };
    Type type = Type::Log;
    int id = 0;
    AudioClipPtr clip;
    std::shared_ptr<const void> retired;
    char message[256] = {};
};

// Core audio looper / pattern sequencer. Backend-agnostic: it only talks to
// AudioBackend and processes interleaved stereo float32 buffers.
//
// Threading model:
//  - The audio callback owns all routing/mixing/pool state and drains UI
//    commands from a lock-free SPSC queue.
//  - Audio buffers are immutable shared clips; the UI keeps its own mirror for
//    persistence/export and receives finalized clips through an SPSC event
//    queue.
//  - Scalar LoopBuffer metadata is atomic so UI/MIDI readers never race with
//    audio updates. Structural edits use a seqlock read by the audio callback.
class LooperEngine {
public:
    explicit LooperEngine(std::unique_ptr<AudioBackend> backend = nullptr);
    ~LooperEngine();

    LooperEngine(const LooperEngine&) = delete;
    LooperEngine& operator=(const LooperEngine&) = delete;

    AudioBackend* backend() { return backend_.get(); }
    const AudioBackend* backend() const { return backend_.get(); }

    // Open the backend stream with the engine's process() callback.
    bool openStream(const EngineStreamConfig& config, std::string& error);
    // Convenience output-only stream opener.
    bool openOutput(unsigned int sampleRate,
                    unsigned int bufferFrames,
                    std::string& error);
    // Open an independent input-only stream (separate backend instance so
    // backends that do not support duplex still allow recording).
    bool openCaptureStream(std::unique_ptr<AudioBackend> captureBackend,
                           const CaptureStreamConfig& config,
                           std::string& error);
    void closeCaptureStream();
    bool captureStreamOpen() const {
        return captureStreamOpen_.load(std::memory_order_acquire);
    }
    const CaptureStreamConfig& lastCaptureConfig() const {
        return lastCaptureConfig_;
    }
    void start();
    void stop();
    void close();
    // Reopen output and capture streams with a different buffer size.
    bool reconfigureBufferFrames(unsigned int bufferFrames, std::string& error);
    const EngineStreamConfig& lastStreamConfig() const { return lastStreamConfig_; }

    TempoClock& clock() { return clock_; }
    const TempoClock& clock() const { return clock_; }

    // --- Buffers / patterns (UI thread) ---
    std::vector<LoopBuffer>& buffers();
    const std::vector<LoopBuffer>& buffers() const;
    LoopBuffer* findBuffer(int id);

    int currentPatternIndex() const {
        return currentPatternIndex_.load(std::memory_order_acquire);
    }
    const std::vector<Pattern>& patterns() const { return patterns_; }
    std::vector<Pattern>& patterns() { return patterns_; }

    // Switch pattern with v1-style quantized transitions: tracks that should
    // play are queued to the next downbeat, tracks that should stop are
    // queued-stop and preserve the old track's recorded_bpm/offsets.
    bool switchPattern(int index);

    // Quantized play/stop toggle for a buffer, same state machine as v1.
    void togglePlay(int bufferId);

    // Rack helpers.
    void swapSlots(int slotA, int slotB);
    void clearBuffer(int bufferId);
    void movePattern(int fromIndex, int delta);
    bool replacePattern(int index, const Pattern& pattern);

    // Buffer copy/paste (F4 C/V in v1).
    void copyBuffer(int bufferId);
    bool pasteBuffer(int bufferId);
    bool hasBufferClipboard() const { return bufferClipboard_.has_value(); }

    // Shared stereo interleaved float audio clips keyed by physical buffer id.
    void setBufferAudio(int bufferId, std::vector<float> stereoAudio);
    const std::vector<float>* bufferAudio(int bufferId) const;
    void removeBufferAudio(int bufferId);
    void clearAudio() { clearAudioPool(); }
    // Read-only view of the UI-side clip mirror (also drains audio events first
    // so freshly finalized recordings are visible).
    const std::unordered_map<int, AudioClipPtr>& audioPool() const;
    AudioClipPtr bufferClip(int bufferId) const;

    // Used by session loading.
    void resetPatterns();
    void setPatterns(std::vector<Pattern> patterns);
    void setCurrentPatternIndex(int index);

    // --- Recording ---
    void setInputLayout(unsigned int inputChannels,
                        unsigned int leftChannel = 0,
                        unsigned int rightChannel = 1);
    void setLatencyCompMs(double ms);
    double latencyCompMs() const {
        return latencyCompMs_.load(std::memory_order_acquire);
    }
    void setLatencyCompAuto(bool automatic);
    bool latencyCompAuto() const {
        return latencyCompAuto_.load(std::memory_order_acquire);
    }
    void setClockCompMs(double ms);
    double clockCompMs() const {
        return clockCompMs_.load(std::memory_order_acquire);
    }
    void setClockCompAuto(bool automatic);
    bool clockCompAuto() const {
        return clockCompAuto_.load(std::memory_order_acquire);
    }

    // Arm a buffer for quantized recording (starts on next downbeat), cancel
    // an armed buffer, or stop/finalize an active recording.
    RecordAction toggleRecord(int bufferId);
    int armedBufferId() const {
        return armedBufferId_.load(std::memory_order_acquire);
    }
    int recordingBufferId() const {
        return recordingBufferId_.load(std::memory_order_acquire);
    }
    bool isRecording() const { return recordingBufferId() >= 0; }
    float recordingProgress() const;
    void finalizeActiveRecording();
    unsigned int finalizedCounter() const {
        return finalizedCounter_.load(std::memory_order_acquire);
    }
    int finalizedBufferId() const {
        return finalizedBufferId_.load(std::memory_order_acquire);
    }
    // UI-thread helper: drain audio->UI events and return every buffer id
    // whose recording was finalized since the previous call (handles several
    // finalizations arriving before the UI polls).
    std::vector<int> takeFinalizedBufferIds();
    // True if the last/active recording missed part of the capture pre-roll
    // window (separate capture stream lagged behind the output downbeat).
    bool capturePrerollUnderrun() const {
        return capturePrerollUnderrun_.load(std::memory_order_acquire);
    }

    // --- Mix parameters ---
    void setOffsetInterpFactor(float factor);
    float offsetInterpFactor() const {
        return offsetInterpFactor_.load(std::memory_order_acquire);
    }
    void setSmoothInterpolation(bool smooth) {
        smoothInterpolation_.store(smooth, std::memory_order_release);
    }
    bool smoothInterpolation() const {
        return smoothInterpolation_.load(std::memory_order_acquire);
    }

    void setMetronomeEnabled(bool enabled) {
        playMetronome_.store(enabled, std::memory_order_release);
    }
    bool metronomeEnabled() const {
        return playMetronome_.load(std::memory_order_acquire);
    }
    void setMetronomeMuted(bool muted) {
        metronomeMuted_.store(muted, std::memory_order_release);
    }
    bool metronomeMuted() const {
        return metronomeMuted_.load(std::memory_order_acquire);
    }
    void setMetronomeVolume(float volume);
    float metronomeVolume() const {
        return metronomeVolume_.load(std::memory_order_acquire);
    }

    // Software input/output gain and level meters (backend-agnostic mix
    // controls for F1/F2).
    void setOutputGain(float gain);
    float outputGain() const {
        return outputGain_.load(std::memory_order_acquire);
    }
    void setInputGain(float gain);
    float inputGain() const {
        return inputGain_.load(std::memory_order_acquire);
    }
    float inputPeak() const {
        return inputPeak_.load(std::memory_order_acquire);
    }
    float outputPeak() const {
        return outputPeak_.load(std::memory_order_acquire);
    }
    float inputChannelPeak(unsigned int channel) const;
    unsigned int captureChannelCount() const {
        return inputChannels_.load(std::memory_order_acquire);
    }
    // Re-target the stereo pair used for metering/recording inside the
    // currently open multichannel capture stream (no stream reopen).
    void setCaptureChannelPair(unsigned int left, unsigned int right);

    // Offline WAV export of the currently playing buffers.
    bool exportMixWav(const std::string& filePath, int bars,
                      std::string& error) const;

    // UI thread maintenance: rebuild the precomputed metronome waveform when
    // tempo/signature/rate changed, and drain audio->UI events/log lines.
    void syncControlState();
    void drainAudioEvents() const;

    // --- Audio rendering ---
    // Realtime callback body; public so it can be driven offline (tests,
    // export). `output` receives frames * 2 interleaved samples and must be
    // zeroed by the backend before the call (the mix is added into it).
    // `input` carries duplex input, or nullptr when a separate capture stream
    // is used.
    void process(float* output, const float* input, unsigned int frames);

private:
    struct TrackSnapshot {
        int slot = 0;
        int id = 0;
        BufferState state = BufferState::Empty;
        int lengthBeats = 4;
        float volume = 1.0f;
        double recordedBpm = 120.0;
        double offsetMs = 0.0;
        double offsetTargetMs = 0.0;
        double syncBeat = 0.0;
        bool muted = false;
        bool soloed = false;
    };

    struct FinalizedEvent {
        int id = 0;
        AudioClipPtr clip;
    };

    bool openCaptureWithBackend(const CaptureStreamConfig& config,
                                std::string& error);
    void initPatternsInPlace();
    void writeStructureBegin();
    void writeStructureEnd();
    bool pushCommand(EngineCommand&& command);

    // UI helpers.
    void clearAudioPool();
    void pushPoolClip(int id, AudioClipPtr clip);
    void pushRemovePoolClip(int id);
    void setLiveBufferState(int bufferId, BufferState state);

    // Audio-thread command/queue handling.
    void drainCommandsAudio();
    void flushAudioOverflow();
    void retireClip(AudioClipPtr clip);
    void retireMutableClip(std::shared_ptr<AudioClip> clip);
    void retireVoid(std::shared_ptr<const void> ptr);
    void logEvent(const char* line);
    void logFormat(const char* fmt, ...)
#if defined(__GNUC__)
        __attribute__((format(printf, 2, 3)))
#endif
        ;
    void setAudioPoolClip(int id, AudioClipPtr clip);
    void processAudioCommands(EngineCommand& cmd);

    // Audio rendering helpers (output thread).
    void processInputAudio(const float* input, unsigned int frames,
                           std::int64_t callbackTimeNs);
    void updateInputMeter(const float* input, unsigned int frames);
    void startRecordingAudio(unsigned int frameOffset, unsigned int frames,
                             std::int64_t callbackTimeNs);
    bool tryFinalizeRecordingAudio();
    void applyDownbeatTransitionsAudio();
    int buildTrackSnapshot(std::array<TrackSnapshot, kMaxBuffers>& out,
                           int& count);
    void mixTracks(float* output, unsigned int startFrame,
                   unsigned int endFrame, double segmentStartBeat,
                   int patternIdx,
                   const std::array<TrackSnapshot, kMaxBuffers>& tracks,
                   int trackCount);
    void mixMetronome(float* output, unsigned int frames,
                      double blockStartBeat);
    std::shared_ptr<const std::vector<float>> buildMetronomeData(
        double bpm, int beatsPerMeasure, unsigned int sampleRate) const;

    std::unique_ptr<AudioBackend> backend_;
    std::unique_ptr<AudioBackend> captureBackend_;
    CaptureStreamConfig lastCaptureConfig_;
    std::atomic<bool> captureStreamOpen_{false};
    TempoClock clock_;

    std::vector<Pattern> patterns_; // fixed 16 x 32 layout, never reallocated
    std::atomic<int> currentPatternIndex_{0};
    mutable std::atomic<std::uint64_t> structureSeq_{0};

    // UI-side clip mirror and clipboard.
    mutable std::unordered_map<int, AudioClipPtr> uiPool_;
    std::optional<LoopBuffer> bufferClipboard_;
    AudioClipPtr bufferClipboardClip_;

    // Audio-side pool (indexed by physical buffer id 1..kMaxBuffers).
    std::array<AudioClipPtr, kMaxBuffers + 1> audioPool_;

    // UI -> audio commands and audio -> UI events. Finalized clips and
    // retired buffers have dedicated queues so a full log queue can never
    // drop a recording or force clip destruction on the audio thread.
    SpscQueue<EngineCommand, 256> commands_;
    mutable SpscQueue<EngineEvent, 256> events_;
    mutable SpscQueue<FinalizedEvent, 128> finalizedEvents_;
    mutable SpscQueue<std::shared_ptr<const void>, 1024> retiredQueue_;
    mutable std::vector<int> finalizedIdsUi_;
    static constexpr std::size_t kRetiredOverflowSlots = 256;
    std::array<std::shared_ptr<const void>, kRetiredOverflowSlots>
        retiredOverflow_{};
    std::size_t retiredOverflowCount_ = 0;
    static constexpr std::size_t kEmergencyRetiredSlots = 128;
    std::array<std::shared_ptr<const void>, kEmergencyRetiredSlots>
        emergencyRetired_{};
    std::size_t emergencyRetiredCount_ = 0;
    static constexpr std::size_t kFinalizedOverflowSlots = 32;
    std::array<FinalizedEvent, kFinalizedOverflowSlots>
        finalizedOverflow_{};
    std::size_t finalizedOverflowCount_ = 0;

    std::atomic<float> offsetInterpFactor_{0.05f};
    std::atomic<bool> smoothInterpolation_{false};

    std::atomic<bool> playMetronome_{false};
    std::atomic<bool> metronomeMuted_{false};
    std::atomic<float> metronomeVolume_{0.5f};
    std::atomic<float> outputGain_{1.0f};
    std::atomic<float> inputGain_{1.0f};
    std::atomic<float> inputPeak_{0.0f};
    static constexpr unsigned int kMaxMeterChannels = 64;
    std::array<std::atomic<float>, kMaxMeterChannels> inputChannelPeaks_;
    std::atomic<float> outputPeak_{0.0f};

    // Audio-owned metronome waveform (updated through SetMetronome command).
    std::shared_ptr<const std::vector<float>> metronomeData_;
    double metroBpm_ = 0.0;
    int metroBeats_ = 0;
    unsigned int metroSampleRate_ = 0;
    // UI-side generation cache (detects tempo/signature/rate changes).
    double generatedMetroBpm_ = -1.0;
    int generatedMetroBeats_ = -1;
    unsigned int generatedMetroSampleRate_ = 0;

    std::atomic<double> clockCompMs_{0.0};
    std::atomic<bool> clockCompAuto_{true};
    std::atomic<double> latencyCompMs_{kEngineDefaultLatencyCompMs};
    std::atomic<bool> latencyCompAuto_{true};
    std::atomic<double> measuredInputLatencyMs_{0.0};
    std::atomic<double> measuredOutputLatencyMs_{0.0};
    std::atomic<unsigned int> captureSampleRate_{0};
    std::atomic<bool> capturePrerollUnderrun_{false};
    // Capture format logging state: reset by the UI when a capture stream is
    // reopened (openCaptureOnly keeps the output stream running) and updated
    // by the output audio thread when it logs format changes.
    std::atomic<unsigned int> lastLoggedCaptureChannels_{0};
    std::atomic<unsigned int> lastLoggedCaptureRate_{0};

    // Audio-thread cache for seqlock snapshot reads (bounded retry, no spin).
    std::array<TrackSnapshot, kMaxBuffers> cachedTracks_{};
    int cachedTrackCount_ = 0;
    int cachedPatternIdx_ = 0;
    bool cachedSnapshotValid_ = false;

    // Input/recording state.
    std::atomic<unsigned int> inputChannels_{0};
    std::atomic<unsigned int> inputLeftChannel_{0};
    std::atomic<unsigned int> inputRightChannel_{1};
    std::atomic<int> armedBufferId_{-1};
    std::atomic<int> recordingBufferId_{-1};
    std::atomic<std::size_t> recordingTargetFrames_{0};
    std::atomic<std::size_t> recordingCapturedFrames_{0};
    std::atomic<std::int64_t> recordingStartTimeNs_{0};
    std::atomic<std::int64_t> recordingStartWallNs_{0};
    std::atomic<bool> captureActive_{false};
    std::atomic<bool> captureStopping_{false};
    std::atomic<bool> captureInProgress_{false};
    std::atomic<bool> captureDone_{false};
    std::atomic<std::uint64_t> captureGeneration_{0};
    std::atomic<float*> captureTargetSamples_{nullptr};
    std::atomic<unsigned int> finalizedCounter_{0};
    std::atomic<int> finalizedBufferId_{-1};

    // Audio-thread recording ownership (moved in/out without allocating).
    std::shared_ptr<AudioClip> armedRecordingClip_;
    int armedRecordingSlotId_ = -1;
    std::size_t armedRecordingTargetFrames_ = 0;
    std::shared_ptr<AudioClip> recordingClip_;
    bool finalizeRequested_ = false;
    bool finalizeDiscard_ = false;

    // Capture-thread pre-roll ring / timeline alignment.
    static constexpr std::size_t kPreRollFrames = 16384;
    std::unique_ptr<float[]> captureRing_;
    std::uint64_t captureGlobalFrame_ = 0;
    bool captureTimelineSet_ = false;
    std::uint64_t captureStartFrame_ = 0;

    EngineStreamConfig lastStreamConfig_;
    std::atomic<bool> streamOpen_{false};
};

} // namespace pl
