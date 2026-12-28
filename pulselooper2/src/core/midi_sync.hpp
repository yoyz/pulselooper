#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "backend/midi_backend.hpp"
#include "core/looper_engine.hpp"

namespace pl {

enum class MidiSyncMode { Off, Master, Slave };

// MIDI clock synchronization:
//  - Master: sends 24 PPQN timing clocks (0xF8) plus Start (0xFA) / Stop
//    (0xFC) following the engine transport. Ticks are scheduled against
//    absolute steady-clock deadlines at the exact BPM period (not polled from
//    buffer-quantised audio callback ticks), so each interval is constant and
//    does not jitter with the audio buffer size.
//  - Slave: follows incoming Start/Continue/Stop/Clock messages, estimates
//    the tempo from clock intervals and phase-locks the transport clock.
class MidiSync {
public:
    MidiSync(LooperEngine& engine, std::unique_ptr<MidiBackend> backend);
    ~MidiSync();

    MidiSync(const MidiSync&) = delete;
    MidiSync& operator=(const MidiSync&) = delete;

    MidiBackend* backend() { return backend_.get(); }
    MidiSyncMode mode() const { return mode_.load(); }
    int activePortIndex() const { return activePort_.load(); }
    const char* modeName() const;

    bool startMaster(unsigned int outputPortIndex, std::string& error);
    bool startSlave(unsigned int inputPortIndex, std::string& error);
    // Expose/consume a virtual ALSA/PipeWire-visible MIDI port so any PC
    // application (DAW, sequencer, synth...) can subscribe to PulseLooper's
    // clock output or send clock/transport into it.
    bool startMasterVirtual(std::string& error);
    bool startSlaveVirtual(std::string& error);
    void stop();

    static constexpr const char* kVirtualOutputName = "PulseLooper Clock Out";
    static constexpr const char* kVirtualInputName = "PulseLooper Clock In";

    // Called by the MIDI input callback (slave mode).
    void handleMidiMessage(const MidiMessage& message);

private:
    void masterLoop();
    void joinMasterThread();
    void resetSlaveTickHistoryLocked();
    double estimateSlaveBpmLocked() const;

    LooperEngine& engine_;
    std::unique_ptr<MidiBackend> backend_;
    std::atomic<MidiSyncMode> mode_{MidiSyncMode::Off};
    std::atomic<int> activePort_{-1};
    std::thread masterThread_;
    std::atomic<bool> masterRunning_{false};

    std::mutex slaveMutex_;
    static constexpr int kSlaveBpmSamples = 49;
    std::array<double, kSlaveBpmSamples> slaveTickTimes_{};
    int slaveTickWrite_ = 0;
    int slaveTickCount_ = 0;
    bool slaveBpmLocked_ = false;
    double lastSlaveBpmUpdateTime_ = 0.0;
    double lastTickTime_ = 0.0;
    double smoothedBpm_ = 0.0;
    double slavePhaseRef_ = 0.0;
    double slavePhaseError_ = 0.0;
    bool slavePhaseRefSet_ = false;
    int ticksSinceStart_ = 0;
    bool slaveStarted_ = false;
    // After an explicit MIDI Stop, stray/continuous Clock bytes from the
    // master must not restart the transport (and thus BPM/click). Clocks are
    // ignored until the next Start or Continue.
    bool ignoreClocksUntilStart_ = false;
};

} // namespace pl
