#include "rtaudio_backend.hpp"

#include <algorithm>
#include <atomic>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "RtAudio.h"
#include "core/debug_log.hpp"

namespace pl {

struct RtAudioBackend::Impl {
    std::unique_ptr<RtAudio> rt;
    AudioProcessCallback callback;
    AudioStreamConfig config;
    bool streamOpen = false;
    bool streamRunning = false;
    unsigned int actualSampleRate = 0;
    unsigned int actualBufferFrames = 0;
    double inputLatencyMsValue = 0.0;
    double outputLatencyMsValue = 0.0;
    std::string apiName;
    // Callback lifetime guard: detachCallback() flips this flag and waits for
    // in-flight callbacks, so an asynchronously torn-down Pulse stream can
    // never call into a destroyed LooperEngine.
    std::atomic<bool> callbackEnabled{false};
    std::atomic<int> activeCallbacks{0};
    std::string lastError;

    explicit Impl(const std::string& apiRequested)
        : apiName(apiRequested) {
        RtAudioErrorCallback errorCb =
            [this](RtAudioErrorType /*type*/, const std::string& message) {
                lastError = message;
            };

        if (apiName.empty()) {
            rt = std::make_unique<RtAudio>(RtAudio::UNSPECIFIED, std::move(errorCb));
            return;
        }

        // Validate the requested API against the compiled-in APIs.
        std::vector<RtAudio::Api> compiled;
        RtAudio::getCompiledApi(compiled);
        for (RtAudio::Api api : compiled) {
            if (RtAudio::getApiName(api) == apiName) {
                rt = std::make_unique<RtAudio>(api, std::move(errorCb));
                return;
            }
        }
        lastError = "RtAudio API '" + apiName + "' is not compiled in";
    }

    void detachCallbackInternal() {
        callbackEnabled.store(false, std::memory_order_release);
        int spins = 0;
        while (activeCallbacks.load(std::memory_order_acquire) > 0) {
            if (++spins < 1000) {
                std::this_thread::yield();
            } else {
                std::this_thread::sleep_for(std::chrono::microseconds(100));
            }
        }
        callback = nullptr;
    }

    static int rtCallback(void* outputBuffer, void* inputBuffer,
                          unsigned int nBufferFrames,
                          double /*streamTime*/,
                          RtAudioStreamStatus /*status*/,
                          void* userData) {
        auto* self = static_cast<Impl*>(userData);
        auto* out = static_cast<float*>(outputBuffer);
        const auto* in = static_cast<const float*>(inputBuffer);

        if (out && self->config.outputChannels > 0) {
            std::fill(out,
                      out + static_cast<size_t>(nBufferFrames) *
                                self->config.outputChannels,
                      0.0f);
        }
        self->activeCallbacks.fetch_add(1, std::memory_order_acq_rel);
        if (self->callbackEnabled.load(std::memory_order_acquire) &&
            self->callback) {
            try {
                self->callback(out, in, nBufferFrames);
            } catch (...) {
                // Never let an exception escape into the audio thread.
            }
        }
        self->activeCallbacks.fetch_sub(1, std::memory_order_release);
        return 0; // paContinue-equivalent for RtAudio
    }
};

RtAudioBackend::RtAudioBackend(const std::string& apiName)
    : impl_(std::make_shared<Impl>(apiName)) {}

RtAudioBackend::~RtAudioBackend() {
    detachCallback();
    stopStream();
    closeStream();
}

std::string RtAudioBackend::name() const {
    return impl_->apiName.empty() ? "rtaudio" : "rtaudio:" + impl_->apiName;
}

void RtAudioBackend::detachCallback() {
    if (impl_) impl_->detachCallbackInternal();
}

std::vector<AudioDeviceInfo> RtAudioBackend::listDevices(std::string& error) {
    std::vector<AudioDeviceInfo> result;
    error.clear();
    if (!impl_->rt) {
        error = impl_->lastError.empty() ? "RtAudio not initialized"
                                         : impl_->lastError;
        return result;
    }
    try {
        impl_->lastError.clear();
        std::vector<unsigned int> ids = impl_->rt->getDeviceIds();
        result.reserve(ids.size());
        for (unsigned int id : ids) {
            RtAudio::DeviceInfo info = impl_->rt->getDeviceInfo(id);
            AudioDeviceInfo dev;
            dev.id = static_cast<int>(info.ID);
            dev.name = info.name;
            dev.displayName = info.name;
            dev.inputChannels = info.inputChannels;
            dev.outputChannels = info.outputChannels;
            dev.defaultSampleRate =
                info.preferredSampleRate > 0
                    ? static_cast<double>(info.preferredSampleRate)
                    : static_cast<double>(info.currentSampleRate);
            dev.preferredBufferFrames = 0;
            dev.isDefaultInput = info.isDefaultInput;
            dev.isDefaultOutput = info.isDefaultOutput;
            dev.sampleRates.reserve(info.sampleRates.size());
            for (unsigned int rate : info.sampleRates) {
                dev.sampleRates.push_back(static_cast<double>(rate));
            }
            result.push_back(std::move(dev));
        }
        if (!impl_->lastError.empty()) {
            error = impl_->lastError;
        }
    } catch (const std::exception& e) {
        error = e.what();
        result.clear();
    }
    return result;
}

bool RtAudioBackend::openStream(const AudioStreamConfig& config,
                                AudioProcessCallback callback,
                                std::string& error) {
    error.clear();
    if (!impl_->rt) {
        error = impl_->lastError.empty() ? "RtAudio not initialized"
                                         : impl_->lastError;
        return false;
    }
    if (impl_->streamOpen) {
        closeStream();
    }
    if (config.outputChannels == 0 && config.inputChannels == 0) {
        error = "stream must request at least one input or output channel";
        return false;
    }

    try {
        impl_->lastError.clear();
        impl_->config = config;
        impl_->callback = std::move(callback);
        impl_->callbackEnabled.store(true, std::memory_order_release);
        impl_->activeCallbacks.store(0, std::memory_order_release);

        RtAudio::StreamParameters outputParams;
        RtAudio::StreamParameters inputParams;
        RtAudio::StreamParameters* outPtr = nullptr;
        RtAudio::StreamParameters* inPtr = nullptr;

        if (config.outputChannels > 0) {
            unsigned int deviceId = 0;
            if (config.outputDeviceId == kDefaultDevice) {
                deviceId = impl_->rt->getDefaultOutputDevice();
            } else {
                deviceId = static_cast<unsigned int>(config.outputDeviceId);
            }
            if (deviceId == 0) {
                error = "no default output device available";
                impl_->callbackEnabled.store(false);
                impl_->callback = nullptr;
                return false;
            }
            outputParams.deviceId = deviceId;
            outputParams.nChannels = config.outputChannels;
            outputParams.firstChannel = config.outputFirstChannel;
            outPtr = &outputParams;
        }

        if (config.inputChannels > 0) {
            unsigned int deviceId = 0;
            if (config.inputDeviceId == kDefaultDevice) {
                deviceId = impl_->rt->getDefaultInputDevice();
            } else {
                deviceId = static_cast<unsigned int>(config.inputDeviceId);
            }
            if (deviceId == 0) {
                error = "no default input device available";
                impl_->callbackEnabled.store(false);
                impl_->callback = nullptr;
                return false;
            }
            inputParams.deviceId = deviceId;
            inputParams.nChannels = config.inputChannels;
            inputParams.firstChannel = config.inputFirstChannel;
            inPtr = &inputParams;
        }

        unsigned int sampleRate = config.sampleRate;
        unsigned int bufferFrames = config.bufferFrames;

        RtAudio::StreamOptions options;
        options.flags = RTAUDIO_SCHEDULE_REALTIME;
        options.numberOfBuffers = 0;
        options.streamName = "PulseLooper";

        RtAudioErrorType status = impl_->rt->openStream(
            outPtr, inPtr, RTAUDIO_FLOAT32, sampleRate, &bufferFrames,
            &Impl::rtCallback, impl_.get(), &options);
        if (status != RTAUDIO_NO_ERROR) {
            error = impl_->lastError.empty() ? impl_->rt->getErrorText()
                                             : impl_->lastError;
            impl_->callbackEnabled.store(false);
            impl_->callback = nullptr;
            return false;
        }

        const unsigned int negotiatedRate = impl_->rt->getStreamSampleRate();
        impl_->actualSampleRate = negotiatedRate > 0 ? negotiatedRate : sampleRate;
        impl_->actualBufferFrames = bufferFrames;

        // RtAudio getStreamLatency() reports frames (output + input for a
        // duplex stream). PulseAudio's simple backend leaves it at 0, so fall
        // back to one buffer period which is the minimum pipeline latency.
        unsigned int latencyFrames = 0;
        const long rtLatency = impl_->rt->getStreamLatency();
        if (rtLatency > 0) latencyFrames = static_cast<unsigned int>(rtLatency);
        if (latencyFrames == 0) latencyFrames = impl_->actualBufferFrames;
        const double latencyMs =
            impl_->actualSampleRate > 0
                ? static_cast<double>(latencyFrames) * 1000.0 /
                      static_cast<double>(impl_->actualSampleRate)
                : 0.0;
        if (config.inputChannels > 0 && config.outputChannels == 0) {
            impl_->inputLatencyMsValue = latencyMs;
            impl_->outputLatencyMsValue = 0.0;
        } else if (config.outputChannels > 0 && config.inputChannels == 0) {
            impl_->inputLatencyMsValue = 0.0;
            impl_->outputLatencyMsValue = latencyMs;
        } else {
            // Duplex: getStreamLatency() is the total; split it in half.
            impl_->inputLatencyMsValue = latencyMs * 0.5;
            impl_->outputLatencyMsValue = latencyMs * 0.5;
        }

        impl_->streamOpen = true;
        impl_->streamRunning = false;
        return true;
    } catch (const std::exception& e) {
        error = e.what();
        impl_->callbackEnabled.store(false);
        impl_->callback = nullptr;
        return false;
    }
}

void RtAudioBackend::startStream() {
    if (!impl_->rt || !impl_->streamOpen || impl_->streamRunning) {
        return;
    }
    if (impl_->rt->startStream() == RTAUDIO_NO_ERROR) {
        impl_->streamRunning = true;
    }
}

void RtAudioBackend::stopStream() {
    if (!impl_->rt || !impl_->streamOpen || !impl_->streamRunning) {
        return;
    }
    // Workaround for RtAudio PulseAudio input-only streams: its callback
    // thread holds stream_.mutex while blocked in pa_simple_read(), so a
    // synchronous stopStream() can deadlock the UI thread forever if the
    // source stops delivering data. Hand the stop/close to a detached
    // cleanup thread that keeps the Impl alive, and mark the backend closed
    // immediately so the UI stays responsive and can open another device.
    const bool pulseInput =
        impl_->rt->getCurrentApi() == RtAudio::LINUX_PULSE &&
        impl_->config.outputChannels == 0 &&
        impl_->config.inputChannels > 0;
    if (pulseInput) {
        auto rt = std::move(impl_->rt);
        std::shared_ptr<Impl> keepAlive = impl_;
        impl_->streamOpen = false;
        impl_->streamRunning = false;
        impl_->actualSampleRate = 0;
        impl_->actualBufferFrames = 0;
        debugLog("RtAudioBackend: async Pulse input stop/close");
        std::thread([rt = std::move(rt), keepAlive]() mutable {
            rt->stopStream();
            rt->closeStream();
            rt.reset();
        }).detach();
        return;
    }
    impl_->rt->stopStream();
    impl_->streamRunning = false;
}

void RtAudioBackend::closeStream() {
    // Prevent any further callback into the engine before tearing down.
    detachCallback();
    if (!impl_->rt) {
        impl_->streamOpen = false;
        impl_->streamRunning = false;
        impl_->callbackEnabled.store(false);
        impl_->actualSampleRate = 0;
        impl_->actualBufferFrames = 0;
        return;
    }
    if (impl_->streamOpen) {
        if (impl_->streamRunning) {
            stopStream();
            if (!impl_->rt) {
                // Async Pulse teardown took ownership of the RtAudio object.
                return;
            }
        }
        impl_->rt->closeStream();
    }
    impl_->streamOpen = false;
    impl_->streamRunning = false;
    impl_->callbackEnabled.store(false);
    impl_->callback = nullptr;
    impl_->actualSampleRate = 0;
    impl_->actualBufferFrames = 0;
    impl_->inputLatencyMsValue = 0.0;
    impl_->outputLatencyMsValue = 0.0;
}

bool RtAudioBackend::isStreamOpen() const { return impl_->streamOpen; }
bool RtAudioBackend::isStreamRunning() const { return impl_->streamRunning; }
unsigned int RtAudioBackend::sampleRate() const { return impl_->actualSampleRate; }
unsigned int RtAudioBackend::bufferFrames() const {
    return impl_->actualBufferFrames;
}
unsigned int RtAudioBackend::inputChannelCount() const {
    return impl_->streamOpen && impl_->config.inputChannels > 0
               ? impl_->config.inputChannels
               : 0;
}
double RtAudioBackend::inputLatencyMs() const {
    return impl_->inputLatencyMsValue;
}
double RtAudioBackend::outputLatencyMs() const {
    return impl_->outputLatencyMsValue;
}

} // namespace pl
