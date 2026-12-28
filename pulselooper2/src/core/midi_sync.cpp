#include "midi_sync.hpp"

#include <algorithm>
#include <cmath>

namespace pl {

namespace {
constexpr std::uint8_t kMidiClock = 0xF8;
constexpr std::uint8_t kMidiStart = 0xFA;
constexpr std::uint8_t kMidiContinue = 0xFB;
constexpr std::uint8_t kMidiStop = 0xFC;

// Slave sync constants. Incoming MIDI clock timestamps carry a few ms of
// transport/USB jitter; regressing over a ~1 s window and applying a deadband
// keeps the transport/track playback BPM stable instead of continuously
// resampling tracks up and down on every clock tick.
constexpr double kMidiDriftResetBeats = 0.25;
constexpr double kSlavePhaseEmaTauSec = 2.0;
constexpr double kSlavePhaseKp = 20.0;
constexpr double kSlavePhaseTrimMaxBpm = 0.5;
constexpr double kSlaveBpmDeadband = 0.10;
constexpr int kSlaveBpmMinSamples = 17;
constexpr double kSlaveBpmMinUpdateInterval = 0.5;

using SteadyClock = std::chrono::steady_clock;
using SteadyDuration = SteadyClock::duration;

SteadyDuration midiTickInterval(double bpm) {
    const double clampedBpm = std::max(30.0, std::min(300.0, bpm));
    const double seconds = 60.0 / (clampedBpm * 24.0);
    return std::chrono::duration_cast<SteadyDuration>(
        std::chrono::duration<double>(seconds));
}

double steadySeconds() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}
} // namespace

MidiSync::MidiSync(LooperEngine& engine, std::unique_ptr<MidiBackend> backend)
    : engine_(engine), backend_(std::move(backend)) {}

MidiSync::~MidiSync() { stop(); }

const char* MidiSync::modeName() const {
    switch (mode_.load()) {
        case MidiSyncMode::Master: return "MASTER";
        case MidiSyncMode::Slave: return "SLAVE";
        case MidiSyncMode::Off: break;
    }
    return "OFF";
}

void MidiSync::joinMasterThread() {
    masterRunning_.store(false);
    if (masterThread_.joinable()) masterThread_.join();
}

void MidiSync::resetSlaveTickHistoryLocked() {
    slaveTickWrite_ = 0;
    slaveTickCount_ = 0;
    lastTickTime_ = 0.0;
}

double MidiSync::estimateSlaveBpmLocked() const {
    const int n = slaveTickCount_;
    if (n < 2) return 0.0;
    const int oldest =
        (slaveTickWrite_ - n + kSlaveBpmSamples) % kSlaveBpmSamples;
    // Least-squares slope of tick arrival time vs tick index.
    double sumX = 0.0;
    double sumY = 0.0;
    double sumXX = 0.0;
    double sumXY = 0.0;
    for (int i = 0; i < n; ++i) {
        const int idx = (oldest + i) % kSlaveBpmSamples;
        const double x = static_cast<double>(i);
        const double y = slaveTickTimes_[static_cast<std::size_t>(idx)];
        sumX += x;
        sumY += y;
        sumXX += x * x;
        sumXY += x * y;
    }
    const double count = static_cast<double>(n);
    const double denom = count * sumXX - sumX * sumX;
    if (!(denom > 0.0)) return 0.0;
    const double slope = (count * sumXY - sumX * sumY) / denom;
    if (!(slope > 0.0) || !std::isfinite(slope)) return 0.0;
    const double bpm = 60.0 / (slope * 24.0);
    if (!std::isfinite(bpm) || bpm < 30.0 || bpm > 300.0) return 0.0;
    return std::round(bpm * 100.0) / 100.0;
}

void MidiSync::stop() {
    const MidiSyncMode previous = mode_.load();
    joinMasterThread();
    if (backend_ && previous == MidiSyncMode::Master) {
        std::string err;
        backend_->sendMessage(MidiMessage{kMidiStop}, err);
        backend_->closeOutputPort();
    }
    if (backend_ && previous == MidiSyncMode::Slave) {
        backend_->closeInputPort();
    }
    mode_.store(MidiSyncMode::Off);
    activePort_.store(-1);
    std::lock_guard<std::mutex> lock(slaveMutex_);
    slaveStarted_ = false;
    ignoreClocksUntilStart_ = false;
    resetSlaveTickHistoryLocked();
    slaveBpmLocked_ = false;
    lastSlaveBpmUpdateTime_ = 0.0;
    smoothedBpm_ = 0.0;
    slavePhaseRef_ = 0.0;
    slavePhaseError_ = 0.0;
    slavePhaseRefSet_ = false;
    ticksSinceStart_ = 0;
    engine_.clock().setBpmTrim(0.0);
}

bool MidiSync::startMaster(unsigned int outputPortIndex, std::string& error) {
    error.clear();
    if (!backend_) {
        error = "no MIDI backend";
        return false;
    }
    stop();
    if (!backend_->openOutputPort(outputPortIndex, error)) return false;
    activePort_.store(static_cast<int>(outputPortIndex));
    mode_.store(MidiSyncMode::Master);
    masterRunning_.store(true);
    masterThread_ = std::thread(&MidiSync::masterLoop, this);
    return true;
}

bool MidiSync::startMasterVirtual(std::string& error) {
    error.clear();
    if (!backend_) {
        error = "no MIDI backend";
        return false;
    }
    stop();
    if (!backend_->openVirtualOutputPort(kVirtualOutputName, error)) {
        return false;
    }
    activePort_.store(-1);
    mode_.store(MidiSyncMode::Master);
    masterRunning_.store(true);
    masterThread_ = std::thread(&MidiSync::masterLoop, this);
    return true;
}

bool MidiSync::startSlaveVirtual(std::string& error) {
    error.clear();
    if (!backend_) {
        error = "no MIDI backend";
        return false;
    }
    stop();
    if (!backend_->openVirtualInputPort(
            kVirtualInputName,
            [this](const MidiMessage& message) { handleMidiMessage(message); },
            error)) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(slaveMutex_);
        slaveStarted_ = false;
        ignoreClocksUntilStart_ = false;
        resetSlaveTickHistoryLocked();
        slaveBpmLocked_ = false;
        lastSlaveBpmUpdateTime_ = 0.0;
        smoothedBpm_ = 0.0;
        slavePhaseRef_ = 0.0;
        slavePhaseError_ = 0.0;
        slavePhaseRefSet_ = false;
        ticksSinceStart_ = 0;
        engine_.clock().setBpmTrim(0.0);
    }
    activePort_.store(-1);
    mode_.store(MidiSyncMode::Slave);
    return true;
}

bool MidiSync::startSlave(unsigned int inputPortIndex, std::string& error) {
    error.clear();
    if (!backend_) {
        error = "no MIDI backend";
        return false;
    }
    stop();
    if (!backend_->openInputPort(
            inputPortIndex,
            [this](const MidiMessage& message) { handleMidiMessage(message); },
            error)) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(slaveMutex_);
        slaveStarted_ = false;
        ignoreClocksUntilStart_ = false;
        resetSlaveTickHistoryLocked();
        slaveBpmLocked_ = false;
        lastSlaveBpmUpdateTime_ = 0.0;
        smoothedBpm_ = 0.0;
        slavePhaseRef_ = 0.0;
        slavePhaseError_ = 0.0;
        slavePhaseRefSet_ = false;
        ticksSinceStart_ = 0;
        engine_.clock().setBpmTrim(0.0);
    }
    activePort_.store(static_cast<int>(inputPortIndex));
    mode_.store(MidiSyncMode::Slave);
    return true;
}

void MidiSync::masterLoop() {
    // Timing source: absolute steady-clock deadlines at the 24 PPQN period
    // (60 / (bpm * 24) seconds). The audio callback advances TempoClock in
    // whole buffer quanta (e.g. 256 frames = 5.33 ms at 48 kHz); polling its
    // integer midiTicks() directly quantised every clock interval to buffer
    // boundaries and periodically emitted two ticks together, making slaves
    // read an oscillating BPM. Scheduling against absolute deadlines keeps
    // each interval constant and independent of the audio buffer period.
    bool wasPlaying = false;
    SteadyClock::time_point nextDeadline{};

    while (masterRunning_.load(std::memory_order_acquire)) {
        const bool playing = engine_.clock().isPlaying();
        std::string err;

        if (playing && !wasPlaying) {
            backend_->sendMessage(MidiMessage{kMidiStart}, err);
            wasPlaying = true;
            const auto startTime = SteadyClock::now();
            // Start message is followed by the first clock (tick 0).
            backend_->sendMessage(MidiMessage{kMidiClock}, err);
            nextDeadline = startTime + midiTickInterval(engine_.clock().bpm());
            continue;
        }
        if (!playing && wasPlaying) {
            backend_->sendMessage(MidiMessage{kMidiStop}, err);
            wasPlaying = false;
            continue;
        }
        if (!playing) {
            // Poll transport start at 1 ms (no timing constraint while
            // stopped).
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }

        // Wait for the next tick deadline while staying responsive to
        // transport stop / shutdown (2 ms slices, exact sleep at the end).
        for (;;) {
            if (!masterRunning_.load(std::memory_order_acquire)) break;
            if (!engine_.clock().isPlaying()) break;
            const auto now = SteadyClock::now();
            if (now >= nextDeadline) break;
            const auto remaining = nextDeadline - now;
            if (remaining > std::chrono::milliseconds(2)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            } else {
                std::this_thread::sleep_until(nextDeadline);
                break;
            }
        }
        if (!masterRunning_.load(std::memory_order_acquire)) break;
        if (!engine_.clock().isPlaying()) {
            backend_->sendMessage(MidiMessage{kMidiStop}, err);
            wasPlaying = false;
            continue;
        }

        const auto now = SteadyClock::now();
        const SteadyDuration interval =
            midiTickInterval(engine_.clock().bpm());
        // After a long system stall, resynchronise instead of flooding the
        // wire with a burst of catch-up clocks (which slaved devices read as
        // a massive tempo spike).
        if (now - nextDeadline > interval + interval / 2) {
            nextDeadline = now;
        }
        backend_->sendMessage(MidiMessage{kMidiClock}, err);
        nextDeadline += interval;
        if (nextDeadline <= now) {
            nextDeadline = now + interval;
        }
    }
}

void MidiSync::handleMidiMessage(const MidiMessage& message) {
    if (mode_.load() != MidiSyncMode::Slave) return;
    for (std::uint8_t byte : message) {
        if (byte == kMidiStart) {
            std::lock_guard<std::mutex> lock(slaveMutex_);
            ticksSinceStart_ = 0;
            resetSlaveTickHistoryLocked();
            slaveBpmLocked_ = false;
            lastSlaveBpmUpdateTime_ = 0.0;
            smoothedBpm_ = 0.0;
            slavePhaseRef_ = 0.0;
            slavePhaseError_ = 0.0;
            slavePhaseRefSet_ = false;
            slaveStarted_ = true;
            ignoreClocksUntilStart_ = false;
            engine_.clock().reset();
            engine_.clock().setPlaying(true);
        } else if (byte == kMidiContinue) {
            std::lock_guard<std::mutex> lock(slaveMutex_);
            // Continue resumes the current song position: do not reset the
            // beat/ticks/BPM lock, only restart timestamp acquisition/phase
            // regulation.
            resetSlaveTickHistoryLocked();
            slavePhaseRef_ = 0.0;
            slavePhaseError_ = 0.0;
            slavePhaseRefSet_ = false;
            engine_.clock().setBpmTrim(0.0);
            slaveStarted_ = true;
            ignoreClocksUntilStart_ = false;
            engine_.clock().setPlaying(true);
        } else if (byte == kMidiStop) {
            std::lock_guard<std::mutex> lock(slaveMutex_);
            slaveStarted_ = false;
            ignoreClocksUntilStart_ = true;
            resetSlaveTickHistoryLocked();
            slavePhaseRef_ = 0.0;
            slavePhaseError_ = 0.0;
            slavePhaseRefSet_ = false;
            engine_.clock().setBpmTrim(0.0);
            engine_.clock().setPlaying(false);
        } else if (byte == kMidiClock) {
            std::lock_guard<std::mutex> lock(slaveMutex_);
            if (!slaveStarted_) {
                if (ignoreClocksUntilStart_) {
                    // MIDI Stop already received: ignore clocks that keep
                    // arriving until an explicit Start/Continue. Otherwise a
                    // slaved device that emits clocks while stopped would
                    // restart our transport/BPM/click.
                    continue;
                }
                // Tolerate masters already running when sync is enabled.
                ticksSinceStart_ = 0;
                resetSlaveTickHistoryLocked();
                slaveBpmLocked_ = false;
                lastSlaveBpmUpdateTime_ = 0.0;
                smoothedBpm_ = 0.0;
                slavePhaseRef_ = 0.0;
                slavePhaseError_ = 0.0;
                slavePhaseRefSet_ = false;
                slaveStarted_ = true;
                engine_.clock().reset();
            }
            const double now = steadySeconds();
            double tickDt = 0.0;
            if (lastTickTime_ > 0.0) {
                tickDt = now - lastTickTime_;
                if (!(tickDt > 0.0005 && tickDt < 0.5)) {
                    // Clock gap/stall: discard stale window and phase
                    // regulator before recording the new tick.
                    resetSlaveTickHistoryLocked();
                    slavePhaseError_ = 0.0;
                    slavePhaseRefSet_ = false;
                    engine_.clock().setBpmTrim(0.0);
                    tickDt = 0.0;
                }
            }
            slaveTickTimes_[static_cast<std::size_t>(slaveTickWrite_)] = now;
            slaveTickWrite_ = (slaveTickWrite_ + 1) % kSlaveBpmSamples;
            if (slaveTickCount_ < kSlaveBpmSamples) ++slaveTickCount_;
            lastTickTime_ = now;

            if (slaveTickCount_ >= kSlaveBpmMinSamples) {
                const double estimate = estimateSlaveBpmLocked();
                if (estimate > 0.0) {
                    if (!slaveBpmLocked_) {
                        smoothedBpm_ = estimate;
                        slaveBpmLocked_ = true;
                        lastSlaveBpmUpdateTime_ = now;
                        engine_.clock().setBpm(smoothedBpm_);
                    } else if (std::abs(estimate - smoothedBpm_) >=
                                   kSlaveBpmDeadband &&
                               now - lastSlaveBpmUpdateTime_ >=
                                   kSlaveBpmMinUpdateInterval) {
                        smoothedBpm_ = estimate;
                        lastSlaveBpmUpdateTime_ = now;
                        engine_.clock().setBpm(smoothedBpm_);
                    }
                }
            }
            ++ticksSinceStart_;
            const double expectedBeat =
                static_cast<double>(ticksSinceStart_) / 24.0;
            const double current = engine_.clock().exactBeat();
            const double drift = expectedBeat - current;
            if (std::abs(drift) > kMidiDriftResetBeats) {
                // Only a gross desync (lost clocks/restart) snaps phase.
                engine_.clock().setExactBeat(expectedBeat);
                slavePhaseRefSet_ = false;
                slavePhaseError_ = 0.0;
                engine_.clock().setBpmTrim(0.0);
            } else if (!slavePhaseRefSet_) {
                // Preserve the initial render/output-latency phase offset as
                // the lock reference.
                slavePhaseRef_ = drift;
                slavePhaseRefSet_ = true;
                slavePhaseError_ = 0.0;
                engine_.clock().setBpmTrim(0.0);
            } else {
                // Click-free phase-lock: filter the phase drift and apply a
                // tiny tempo trim instead of jumping exactBeat (jumping
                // exactBeat every tick audibly resampled/dislocated tracks).
                const double rel = drift - slavePhaseRef_;
                const double alpha =
                    tickDt > 0.0
                        ? std::min(0.25, tickDt / kSlavePhaseEmaTauSec)
                        : 0.0;
                slavePhaseError_ += alpha * (rel - slavePhaseError_);
                double trim = -kSlavePhaseKp * slavePhaseError_;
                trim = std::max(-kSlavePhaseTrimMaxBpm,
                                std::min(kSlavePhaseTrimMaxBpm, trim));
                engine_.clock().setBpmTrim(trim);
            }
            engine_.clock().setPlaying(true);
        }
    }
}

} // namespace pl
