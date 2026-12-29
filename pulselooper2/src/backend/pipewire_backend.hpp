#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "backend/audio_backend.hpp"

namespace pl {

// Synthetic negative device ids for PipeWire nodes that are not plain
// playback/capture devices.
//
//   app stream:  -nodeId - 2                    (range [-0x40000001, -2])
//   sink monitor: -kMonitorStreamIdFlag - nodeId - 2  (< -0x40000000)
//
// kMonitorStreamIdFlag keeps the two ranges disjoint so application streams
// and sink monitors can be listed together without ever colliding.
inline constexpr int kMonitorStreamIdFlag = 0x40000000;

inline bool isAppStreamId(int id) {
    return id <= -2 && id > -kMonitorStreamIdFlag;
}
inline int encodeAppStreamId(std::uint32_t nodeId) {
    return -static_cast<int>(nodeId) - 2;
}
inline std::uint32_t decodeAppStreamId(int id) {
    return static_cast<std::uint32_t>(-(id + 2));
}
inline bool isMonitorStreamId(int id) {
    return id <= -kMonitorStreamIdFlag;
}
inline int encodeMonitorStreamId(std::uint32_t nodeId) {
    return -kMonitorStreamIdFlag - static_cast<int>(nodeId) - 2;
}
inline std::uint32_t decodeMonitorStreamId(int id) {
    return static_cast<std::uint32_t>(-kMonitorStreamIdFlag - (id + 2));
}

// Native PipeWire backend using libpipewire directly (pw_stream).
//
// Unified mode (default, spec "pipewire") lists:
//   - Audio/Sink nodes as outputs,
//   - Audio/Source nodes as inputs,
//   - sink monitor ports as "(monitor)" inputs,
//   - application playback streams (Stream/Output/Audio) as "[APP]" inputs.
// Applications-only mode (spec "pipewire-app") keeps the former behaviour:
// only application playback streams are listed.
//
// Each stream is unidirectional, matching the engine's separate output stream
// and capture stream architecture. Multichannel devices are opened at their
// full channel count for capture/monitoring; output uses channel positions to
// select the requested pair, falling back to full-channel mapping when the
// node does not expose channel positions.
class PipeWireBackend : public AudioBackend {
public:
    explicit PipeWireBackend(bool applicationsOnly = false);
    ~PipeWireBackend() override;

    std::string name() const override;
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
    double outputLatencyMs() const override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pl
