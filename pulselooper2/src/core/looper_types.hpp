#pragma once

#include <atomic>
#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace pl {

inline constexpr int kMaxBuffers = 32;
inline constexpr int kPatternCount = 16;

// Small atomic wrapper that keeps value semantics (copy/assign/convert) so
// buffer metadata can be read from the UI/MIDI threads and the audio thread
// without data races. The existing widgets can keep using assignment and
// comparisons naturally.
template <typename T>
class AtomicValue {
public:
    AtomicValue() = default;
    AtomicValue(T value) : value_(value) {}
    AtomicValue(const AtomicValue& other) : value_(other.load()) {}
    AtomicValue& operator=(const AtomicValue& other) {
        store(other.load());
        return *this;
    }
    AtomicValue& operator=(T value) {
        store(value);
        return *this;
    }
    operator T() const { return load(); }
    T load(std::memory_order order = std::memory_order_seq_cst) const {
        return value_.load(order);
    }
    void store(T value,
               std::memory_order order = std::memory_order_seq_cst) {
        value_.store(value, order);
    }
    T exchange(T value,
               std::memory_order order = std::memory_order_seq_cst) {
        return value_.exchange(value, order);
    }
    bool compare_exchange_strong(T& expected, T desired,
                                 std::memory_order success =
                                     std::memory_order_seq_cst,
                                 std::memory_order failure =
                                     std::memory_order_seq_cst) {
        return value_.compare_exchange_strong(expected, desired, success,
                                              failure);
    }

private:
    std::atomic<T> value_{};
};

using AtomicInt = AtomicValue<int>;
using AtomicBool = AtomicValue<bool>;
using AtomicFloat = AtomicValue<float>;
using AtomicDouble = AtomicValue<double>;

enum class BufferState {
    Empty,
    Stopped,
    Recording,
    Armed,
    Playing,
    QueuedPlay,
    QueuedStop,
};

inline const char* toString(BufferState state) {
    switch (state) {
        case BufferState::Empty: return "EMPTY";
        case BufferState::Stopped: return "STOPPED";
        case BufferState::Recording: return "RECORDING";
        case BufferState::Armed: return "ARMED";
        case BufferState::Playing: return "PLAYING";
        case BufferState::QueuedPlay: return "QUEUED_PLAY";
        case BufferState::QueuedStop: return "QUEUED_STOP";
    }
    return "EMPTY";
}

// Immutable shared stereo interleaved float32 clip. All fields except `name`
// are atomic so the audio thread can update runtime state while the UI renders
// and edits metadata without locks.
struct LoopBuffer {
    AtomicInt id{0};
    std::string name; // UI-only
    AtomicValue<BufferState> state{BufferState::Empty};
    AtomicInt lengthBeats{4};
    AtomicFloat volume{1.0f};
    AtomicDouble recordedBpm{120.0};
    AtomicDouble offsetMs{0.0};
    AtomicDouble offsetTargetMs{0.0};
    AtomicDouble syncBeat{0.0};
    AtomicBool muted{false};
    AtomicBool soloed{false};
    AtomicFloat peak{0.0f};
    AtomicFloat playheadRatio{0.0f};
};

struct Pattern {
    int id = 1;
    std::string name;
    std::vector<LoopBuffer> buffers;
};

// Audio clip shared between the audio callback and the UI. `samples` is
// interleaved stereo and `frames` is the number of valid frames (samples.size()
// is expected to equal frames * 2; recordings are trimmed on finalize).
struct AudioClip {
    std::vector<float> samples;
    std::size_t frames = 0;
};
using AudioClipPtr = std::shared_ptr<const AudioClip>;

} // namespace pl
