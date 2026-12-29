#include "tempo_clock.hpp"

#include <algorithm>
#include <cmath>

namespace pl {

TempoClock::TempoClock() = default;

void TempoClock::lockState() const {
    while (stateLock_.test_and_set(std::memory_order_acquire)) {
        // Critical sections only update a handful of primitive fields; spin
        // briefly without yielding so the audio callback stays deterministic.
#if defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#elif defined(__aarch64__)
        asm volatile("yield" ::: "memory");
#endif
    }
}

void TempoClock::unlockState() const {
    stateLock_.clear(std::memory_order_release);
}

void TempoClock::setSampleRate(unsigned int sampleRate) {
    if (sampleRate > 0) sampleRate_.store(sampleRate);
}

void TempoClock::setBpm(double bpm) {
    bpm_.store(std::max(30.0, std::min(300.0, bpm)));
}

void TempoClock::setBpmTrim(double trimBpm) {
    if (!std::isfinite(trimBpm)) trimBpm = 0.0;
    trimBpm_.store(std::max(-2.0, std::min(2.0, trimBpm)));
}

double TempoClock::effectiveBpm() const {
    const double base = bpm_.load();
    const double effective = base + trimBpm_.load();
    if (!std::isfinite(effective) || effective <= 0.0) return base;
    return effective;
}

int TempoClock::beatsPerMeasureFor(const std::string& sig) {
    if (sig == "1/8" || sig == "1/4") return 1;
    if (sig == "2/4") return 2;
    if (sig == "3/4") return 3;
    if (sig == "4/4") return 4;
    if (sig == "8/4") return 8;
    if (sig == "16/4") return 16;
    if (sig == "32/4") return 32;
    return 4;
}

void TempoClock::setTimeSignature(const std::string& sig) {
    const int beats = beatsPerMeasureFor(sig);
    {
        std::lock_guard<std::mutex> lock(timeSigMutex_);
        timeSig_ = sig;
    }
    lockState();
    beatsPerMeasureInt_.store(beats);
    unlockState();
}

std::string TempoClock::timeSignature() const {
    std::lock_guard<std::mutex> lock(timeSigMutex_);
    return timeSig_;
}

double TempoClock::framesPerBeat(double bpm) const {
    return static_cast<double>(sampleRate_.load()) * 60.0 / bpm;
}

void TempoClock::publishBeatDerived(double exact) {
    const int measure = std::max(1, beatsPerMeasureInt_.load());
    const int total = static_cast<int>(std::floor(std::max(0.0, exact)));
    absoluteBeat_.store(total);
    currentBeat_.store((total % measure) + 1);
    midiTicks_.store(static_cast<std::int64_t>(
        std::floor(std::max(0.0, exact) * 24.0)));
}

void TempoClock::reset() {
    lockState();
    exactBeat_.store(0.0);
    absoluteBeat_.store(0);
    currentBeat_.store(1);
    lastTotalBeats_.store(-1);
    lastDownbeatBeat_.store(0.0);
    globalFrames_.store(0);
    midiTicks_.store(0);
    trimBpm_.store(0.0);
    unlockState();
}

void TempoClock::setExactBeat(double beat) {
    const double clamped = std::isfinite(beat) ? std::max(0.0, beat) : 0.0;
    lockState();
    exactBeat_.store(clamped);
    publishBeatDerived(clamped);
    const int floorBeat = static_cast<int>(std::floor(clamped));
    lastTotalBeats_.store(floorBeat);
    const int measure = std::max(1, beatsPerMeasureInt_.load());
    lastDownbeatBeat_.store(
        static_cast<double>((floorBeat / measure) * measure));
    unlockState();
}

void TempoClock::syncBeatTo(double targetBeat, double gain) {
    if (!std::isfinite(targetBeat) || !std::isfinite(gain)) return;
    const double g = std::max(0.0, std::min(1.0, gain));
    const double t = std::max(0.0, targetBeat);
    lockState();
    const double cur = exactBeat_.load();
    double next = cur + (t - cur) * g;
    if (!std::isfinite(next) || next < 0.0) next = std::max(0.0, t);
    exactBeat_.store(next);
    publishBeatDerived(next);
    // Keep beat-crossing history coherent with the corrected phase so the
    // next advance() only reports beats crossed after this correction (same
    // invariant as setExactBeat()).
    lastTotalBeats_.store(static_cast<int>(std::floor(next)));
    unlockState();
}

TempoClock::Events TempoClock::advance(unsigned int frames) {
    Events events;
    if (frames == 0) return events;

    lockState();
    if (!playing_.load()) {
        unlockState();
        return events;
    }

    const double bpm = effectiveBpm();
    const double fpb = framesPerBeat(bpm);
    if (!(fpb > 0.0)) {
        unlockState();
        return events;
    }
    const double delta = static_cast<double>(frames) / fpb;

    const double blockStartExact = exactBeat_.load();
    const double next = blockStartExact + delta;
    exactBeat_.store(next);
    const std::uint64_t frameTotal = globalFrames_.load() + frames;
    globalFrames_.store(frameTotal);

    const int measure = std::max(1, beatsPerMeasureInt_.load());
    const int newTotal = static_cast<int>(std::floor(std::max(0.0, next)));
    absoluteBeat_.store(newTotal);
    currentBeat_.store((newTotal % measure) + 1);
    midiTicks_.store(static_cast<std::int64_t>(
        std::floor(std::max(0.0, next) * 24.0)));

    const int lastTotal = lastTotalBeats_.load();
    // Report every integer beat crossed in this block since the previous
    // reported beat. Starting from lastTotal = -1 emits beat 0 on the first
    // block after reset.
    int firstBeat = lastTotal + 1;
    if (lastTotal < 0) firstBeat = 0;
    if (firstBeat < 0) firstBeat = 0;

    auto offsetForBeat = [&](int b) -> unsigned int {
        const double offset =
            (static_cast<double>(b) - blockStartExact) * fpb;
        if (offset <= 0.0) return 0;
        if (offset >= static_cast<double>(frames)) return frames;
        const long rounded = std::lround(offset);
        if (rounded <= 0) return 0;
        if (rounded >= static_cast<long>(frames)) return frames;
        return static_cast<unsigned int>(rounded);
    };

    int count = 0;
    for (int b = firstBeat; b <= newTotal; ++b) {
        if (count >= kMaxCrossings) break;
        BeatCrossing& crossing =
            events.crossings[static_cast<std::size_t>(count)];
        crossing.absoluteBeat = b;
        crossing.downbeat = (b % measure) == 0;
        crossing.frameOffset = offsetForBeat(b);
        ++count;
    }
    events.crossingCount = count;

    int lastDownbeat = -1;
    if (newTotal >= firstBeat) {
        const int firstDownbeat = ((firstBeat + measure - 1) / measure) * measure;
        if (firstDownbeat <= newTotal) {
            lastDownbeat = (newTotal / measure) * measure;
            lastDownbeatBeat_.store(static_cast<double>(lastDownbeat));
        }
    }

    if (count > 0) {
        events.beat = true;
        const BeatCrossing* chosen = &events.crossings[0];
        for (int i = 0; i < count; ++i) {
            if (events.crossings[static_cast<std::size_t>(i)].downbeat) {
                chosen = &events.crossings[static_cast<std::size_t>(i)];
                events.downbeat = true;
                break;
            }
        }
        events.absoluteBeat = chosen->absoluteBeat;
        events.frameOffset = chosen->frameOffset;
    }
    (void)lastDownbeat;
    lastTotalBeats_.store(newTotal);
    unlockState();
    return events;
}

} // namespace pl
