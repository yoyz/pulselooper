#pragma once

#include <memory>

#include "audio_backend.hpp"

namespace pl {

// AudioBackend implementation on top of the vendored RtAudio library.
// `apiName` is empty for the library default API, or one of "alsa",
// "pulse", "jack", "pipe" (only APIs compiled into RtAudio are valid).
class RtAudioBackend : public AudioBackend {
public:
    explicit RtAudioBackend(const std::string& apiName = "");
    ~RtAudioBackend() override;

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
    std::shared_ptr<Impl> impl_;
};

} // namespace pl
