#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

namespace pl {

// Sample-accurate global transport clock. It is driven from the audio
// callback by advance(). All transport state (phase, derived beat counters,
// downbeat history, MIDI tick counter and global frame counter) is updated
// atomically as one coherent unit under a tiny lock-free spin lock, so
// concurrent UI/MIDI corrections (setExactBeat, syncBeatTo, reset) can never
// leave derived fields out of sync with the phase.
class TempoClock {
public:
    struct BeatCrossing {
        int absoluteBeat = 0;
        bool downbeat = false;
        unsigned int frameOffset = 0;
    };
    static constexpr int kMaxCrossings = 32;

    struct Events {
        bool beat = false;      // at least one integer beat started in this block
        bool downbeat = false;  // at least one of those beats is beat 1
        int absoluteBeat = 0;   // first downbeat if any, else first crossing
        // Frame offset inside the block where the reported beat/downbeat
        // starts (clamped to [0, frames]).
        unsigned int frameOffset = 0;
        // Every integer beat crossed in this block, in chronological order.
        // A block may span more than one measure (large buffers / fast tempi);
        // all downbeats are kept here instead of silently dropping the ones
        // after the first.
        int crossingCount = 0;
        std::array<BeatCrossing, kMaxCrossings> crossings{};
    };

    TempoClock();

    void setSampleRate(unsigned int sampleRate);
    unsigned int sampleRate() const { return sampleRate_.load(); }

    void setBpm(double bpm);
    double bpm() const { return bpm_.load(); }

    // Tiny, smoothly varying tempo trim used by MIDI slave phase-locking.
    // It affects transport/playback rate without touching the user-visible
    // base BPM (and without rebuilding the metronome).
    void setBpmTrim(double trimBpm);
    double bpmTrim() const { return trimBpm_.load(); }
    double effectiveBpm() const;

    // Accepts the v1 time signature labels: "1/8", "1/4", "2/4", "3/4",
    // "4/4", "8/4", "16/4", "32/4".
    void setTimeSignature(const std::string& sig);
    std::string timeSignature() const;
    int beatsPerMeasure() const { return beatsPerMeasureInt_.load(); }

    double framesPerBeat(double bpm) const;
    double framesPerBeat() const { return framesPerBeat(effectiveBpm()); }

    // Playback transport (false = stopped, time frozen).
    void setPlaying(bool playing) { playing_.store(playing); }
    bool isPlaying() const { return playing_.load(); }

    // Rewind transport to beat 0 and clear beat-history state.
    void reset();

    // Reset/snap helpers still available for explicit transport rewind;
    // MIDI slave sync uses setBpmTrim() for click-free phase-locking.
    void setExactBeat(double beat);
    void syncBeatTo(double targetBeat, double gain);

    // Advance the clock by `frames` audio frames and report beat events.
    // The caller should read exactBeat() before calling advance() when it
    // needs the block start position for playhead alignment.
    Events advance(unsigned int frames);

    double exactBeat() const { return exactBeat_.load(); }
    int absoluteBeat() const { return absoluteBeat_.load(); }
    int currentBeat() const { return currentBeat_.load(); } // 1-based
    double lastDownbeatBeat() const { return lastDownbeatBeat_.load(); }
    std::uint64_t globalFrames() const { return globalFrames_.load(); }
    // 24 PPQN tick counter derived from the sample clock (atomic, updated by
    // advance()/phase setters). Used by MIDI master sync.
    std::int64_t midiTicks() const { return midiTicks_.load(); }

    static int beatsPerMeasureFor(const std::string& sig);

private:
    void lockState() const;
    void unlockState() const;
    // Caller must hold stateLock_.
    void publishBeatDerived(double exact);

    std::atomic<double> bpm_{120.0};
    std::atomic<double> trimBpm_{0.0};
    std::atomic<int> beatsPerMeasureInt_{4};
    mutable std::mutex timeSigMutex_;
    std::string timeSig_ = "4/4";
    std::atomic<unsigned int> sampleRate_{44100};
    std::atomic<bool> playing_{true};

    mutable std::atomic_flag stateLock_ = ATOMIC_FLAG_INIT;
    std::atomic<double> exactBeat_{0.0};
    std::atomic<int> absoluteBeat_{0};
    std::atomic<int> currentBeat_{1};
    std::atomic<int> lastTotalBeats_{-1};
    std::atomic<double> lastDownbeatBeat_{0.0};
    std::atomic<std::uint64_t> globalFrames_{0};
    std::atomic<std::int64_t> midiTicks_{0};
};

} // namespace pl
