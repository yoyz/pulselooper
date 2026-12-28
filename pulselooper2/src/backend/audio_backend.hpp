#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace pl {

// Sentinel device id meaning "let the backend pick the default device".
inline constexpr int kDefaultDevice = -1;

// Backend-agnostic description of an audio device.
struct AudioDeviceInfo {
    int id = -1;                       // backend-native device id
    std::string name;                  // stable internal name
    std::string displayName;           // human-readable label
    unsigned int inputChannels = 0;
    unsigned int outputChannels = 0;
    double defaultSampleRate = 0.0;
    unsigned int preferredBufferFrames = 0;
    bool isDefaultInput = false;
    bool isDefaultOutput = false;
    bool isApplicationStream = false; // PipeWire app playback stream (capture target)
    std::vector<double> sampleRates;
};

// Configuration for opening a duplex or playback-only / capture-only stream.
struct AudioStreamConfig {
    int outputDeviceId = kDefaultDevice;
    unsigned int outputChannels = 2;
    unsigned int outputFirstChannel = 0;
    int inputDeviceId = kDefaultDevice;
    unsigned int inputChannels = 0;    // 0 = output-only stream
    unsigned int inputFirstChannel = 0;
    unsigned int sampleRate = 44100;
    unsigned int bufferFrames = 1024;
};

// Realtime audio callback contract:
//   output: interleaved float32, frames * outputChannels samples, zeroed
//           by the backend before the call.
//   input:  interleaved float32, frames * inputChannels samples, or nullptr.
// The callback runs on the audio thread: it must not block or allocate.
using AudioProcessCallback =
    std::function<void(float* output, const float* input, unsigned int frames)>;

// Abstract realtime audio backend. Concrete implementations live in
// separate translation units; the rest of the application only sees this
// interface.
class AudioBackend {
public:
    virtual ~AudioBackend() = default;

    // Identifier used by the factory and CLIs (e.g. "rtaudio", "rtaudio:pulse").
    virtual std::string name() const = 0;

    // Enumerate devices. On failure returns an empty vector and fills
    // `error` (when non-null).
    virtual std::vector<AudioDeviceInfo> listDevices(std::string& error) = 0;

    // Open a stream with the given configuration. The stream is opened in
    // stopped state; call startStream() afterwards.
    virtual bool openStream(const AudioStreamConfig& config,
                            AudioProcessCallback callback,
                            std::string& error) = 0;

    virtual void startStream() = 0;
    virtual void stopStream() = 0;
    virtual void closeStream() = 0;

    // Disable the process callback and wait for any in-flight invocation to
    // return. Must be called before destroying the callback owner, especially
    // when a backend tears down a stream asynchronously (Pulse input stop).
    virtual void detachCallback() {}

    virtual bool isStreamOpen() const = 0;
    virtual bool isStreamRunning() const = 0;

    // Actual values negotiated when the stream was opened (0 if closed).
    virtual unsigned int sampleRate() const = 0;
    virtual unsigned int bufferFrames() const = 0;
    // Actual input channel count negotiated for the open input stream (0 if
    // unknown/closed); callers fall back to the requested count when 0.
    virtual unsigned int inputChannelCount() const { return 0; }

    // Estimated stream latency in milliseconds (0 when unknown/closed), used
    // for automatic recording/clock latency compensation.
    virtual double inputLatencyMs() const { return 0.0; }
    virtual double outputLatencyMs() const { return 0.0; }
};

} // namespace pl
