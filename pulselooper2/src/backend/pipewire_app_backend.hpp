#pragma once

#include <cstdint>
#include <memory>

#include "backend/audio_backend.hpp"

namespace pl {

// Synthetic device ids for PipeWire application playback streams (negative
// so they never collide with RtAudio device ids or kDefaultDevice == -1).
inline bool isAppStreamId(int id) { return id <= -2; }
inline int encodeAppStreamId(std::uint32_t nodeId) {
    return -static_cast<int>(nodeId) - 2;
}
inline std::uint32_t decodeAppStreamId(int id) {
    return static_cast<std::uint32_t>(-(id + 2));
}

// Capture backend targeting PipeWire application playback nodes directly
// (Stream/Output/Audio), without rerouting/moving the application stream.
class PipeWireAppBackend : public AudioBackend {
public:
    PipeWireAppBackend();
    ~PipeWireAppBackend() override;

    std::vector<AudioDeviceInfo> listDevices(std::string& error) override;
    bool openStream(const AudioStreamConfig& config,
                    AudioProcessCallback callback,
                    std::string& error) override;
    void startStream() override;
    void stopStream() override;
    void closeStream() override;
    void detachCallback() override;
    bool isStreamOpen() const override;
    bool isStreamRunning() const override;
    unsigned int sampleRate() const override;
    unsigned int bufferFrames() const override;
    unsigned int inputChannelCount() const override;
    double inputLatencyMs() const override;
    double outputLatencyMs() const override { return 0.0; }
    std::string name() const override { return "pipewire-app"; }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pl
