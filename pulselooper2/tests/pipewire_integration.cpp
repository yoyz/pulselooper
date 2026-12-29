// Real PipeWire integration checks for the native backend.
//
// Run with `make test-pipewire` while a PipeWire server is available. The test
// skips cleanly (exit 0) when no server/devices are present so the target is
// safe on machines without PipeWire.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "backend/pipewire_backend.hpp"

#ifdef PL_HAVE_PIPEWIRE
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/audio/raw.h>
#include <spa/param/audio/raw-utils.h>
#include <spa/pod/builder.h>
#endif

namespace {

int g_failures = 0;
#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__,     \
                         #cond);                                             \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

constexpr unsigned int kSampleRate = 48000;
constexpr unsigned int kBufferFrames = 256;
constexpr double kPi = 3.14159265358979323846;

#ifdef PL_HAVE_PIPEWIRE

// Small PipeWire playback stream used to exercise [APP] capture.
class TestPlaybackStream {
public:
    TestPlaybackStream(std::string appName, std::string nodeName)
        : appName_(std::move(appName)), nodeName_(std::move(nodeName)) {}

    ~TestPlaybackStream() { stopAndDestroy(); }

    bool start(double freq) {
        freq_ = freq;
        pw_init(nullptr, nullptr);
        loop_ = pw_thread_loop_new("pl-test-tone", nullptr);
        if (!loop_) return false;
        pw_thread_loop_lock(loop_);
        context_ = pw_context_new(pw_thread_loop_get_loop(loop_), nullptr, 0);
        if (!context_) {
            pw_thread_loop_unlock(loop_);
            return false;
        }
        core_ = pw_context_connect(context_, nullptr, 0);
        if (!core_) {
            pw_thread_loop_unlock(loop_);
            return false;
        }
        const char* latency = "256/48000";
        pw_properties* props = pw_properties_new(
            PW_KEY_MEDIA_TYPE, "Audio",
            PW_KEY_MEDIA_CATEGORY, "Playback",
            PW_KEY_MEDIA_ROLE, "Test",
            PW_KEY_APP_NAME, appName_.c_str(),
            PW_KEY_MEDIA_NAME, appName_.c_str(),
            PW_KEY_NODE_NAME, nodeName_.c_str(),
            PW_KEY_NODE_LATENCY, latency,
            nullptr);
        stream_ = pw_stream_new(core_, appName_.c_str(), props);
        if (!stream_) {
            pw_thread_loop_unlock(loop_);
            return false;
        }
        static const pw_stream_events events = []() {
            pw_stream_events ev{};
            ev.version = PW_VERSION_STREAM_EVENTS;
            ev.process = &TestPlaybackStream::onProcess;
            return ev;
        }();
        pw_stream_add_listener(stream_, &listener_, &events, this);

        std::uint8_t buffer[1024];
        spa_pod_builder builder =
            SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
        spa_audio_info_raw info{};
        info.format = SPA_AUDIO_FORMAT_F32_LE;
        info.rate = kSampleRate;
        info.channels = 2;
        info.position[0] = SPA_AUDIO_CHANNEL_FL;
        info.position[1] = SPA_AUDIO_CHANNEL_FR;
        const spa_pod* params[1] = {spa_format_audio_raw_build(
            &builder, SPA_PARAM_EnumFormat, &info)};
        const pw_stream_flags flags = static_cast<pw_stream_flags>(
            PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS |
            PW_STREAM_FLAG_RT_PROCESS);
        const int res = pw_stream_connect(
            stream_, PW_DIRECTION_OUTPUT, PW_ID_ANY, flags, params, 1);
        if (res < 0) {
            pw_thread_loop_unlock(loop_);
            return false;
        }
        pw_stream_set_active(stream_, true);
        pw_thread_loop_unlock(loop_);
        if (pw_thread_loop_start(loop_) < 0) return false;
        running_ = true;
        return true;
    }

    void stopAndDestroy() {
        if (!loop_) return;
        if (running_) {
            pw_thread_loop_lock(loop_);
            if (stream_) pw_stream_set_active(stream_, false);
            pw_thread_loop_unlock(loop_);
            pw_thread_loop_stop(loop_);
            running_ = false;
        }
        pw_thread_loop_lock(loop_);
        if (stream_) {
            spa_hook_remove(&listener_);
            pw_stream_destroy(stream_);
            stream_ = nullptr;
        }
        if (core_) {
            pw_core_disconnect(core_);
            core_ = nullptr;
        }
        if (context_) {
            pw_context_destroy(context_);
            context_ = nullptr;
        }
        pw_thread_loop_unlock(loop_);
        pw_thread_loop_destroy(loop_);
        loop_ = nullptr;
    }

private:
    static void onProcess(void* data) {
        auto* self = static_cast<TestPlaybackStream*>(data);
        if (!self || !self->stream_) return;
        pw_buffer* buffer = nullptr;
        while ((buffer = pw_stream_dequeue_buffer(self->stream_)) != nullptr) {
            if (buffer->buffer && buffer->buffer->n_datas > 0) {
                spa_data& d = buffer->buffer->datas[0];
                if (d.data) {
                    const unsigned int stride = 2 * sizeof(float);
                    const unsigned int maxFrames = d.maxsize / stride;
                    unsigned int frames = 0;
                    if (buffer->requested > 0) {
                        frames = std::min<unsigned int>(
                            static_cast<unsigned int>(buffer->requested),
                            maxFrames);
                    } else {
                        frames = maxFrames;
                    }
                    float* out = static_cast<float*>(d.data);
                    for (unsigned int i = 0; i < frames; ++i) {
                        const float s = static_cast<float>(
                            0.2 * std::sin(2.0 * kPi * self->freq_ *
                                           static_cast<double>(self->frame_) /
                                           static_cast<double>(kSampleRate)));
                        out[i * 2] = s;
                        out[i * 2 + 1] = s;
                        ++self->frame_;
                    }
                    if (d.chunk) {
                        d.chunk->offset = 0;
                        d.chunk->stride = static_cast<int32_t>(stride);
                        d.chunk->size = frames * stride;
                    }
                    buffer->size = frames;
                }
            }
            pw_stream_queue_buffer(self->stream_, buffer);
        }
    }

    std::string appName_;
    std::string nodeName_;
    pw_thread_loop* loop_ = nullptr;
    pw_context* context_ = nullptr;
    pw_core* core_ = nullptr;
    pw_stream* stream_ = nullptr;
    spa_hook listener_{};
    bool running_ = false;
    double freq_ = 880.0;
    unsigned long long frame_ = 0;
};

struct CaptureStats {
    std::vector<double> channelSums;
    unsigned long long frames = 0;
    unsigned int calls = 0;
};

bool runLoopback(const pl::AudioDeviceInfo& sinkDev,
                 const pl::AudioDeviceInfo& monitorDev) {
    const unsigned int outChannels = 2;
    const unsigned int firstOut = sinkDev.outputChannels >= 4 ? 2 : 0;
    const unsigned int monitorChannels =
        std::min<unsigned int>(monitorDev.inputChannels, 64);
    CHECK(monitorChannels >= 2);

    pl::PipeWireBackend out;
    pl::PipeWireBackend in;
    std::unique_ptr<pl::PipeWireBackend> inSubset;

    std::atomic<double> phase{0.0};
    std::atomic<unsigned int> outCalls{0};
    std::atomic<unsigned long long> outFrames{0};

    pl::AudioStreamConfig oc;
    oc.outputDeviceId = sinkDev.id;
    oc.outputChannels = outChannels;
    oc.outputFirstChannel = firstOut;
    oc.sampleRate = kSampleRate;
    oc.bufferFrames = kBufferFrames;
    std::string error;
    if (!out.openStream(
            oc,
            [&](float* o, const float* /*in*/, unsigned int frames) {
                double p = phase.load(std::memory_order_relaxed);
                for (unsigned int i = 0; i < frames; ++i) {
                    const float s =
                        static_cast<float>(0.25 * std::sin(p));
                    o[i * 2] = s;
                    o[i * 2 + 1] = s;
                    p += 2.0 * kPi * 440.0 / static_cast<double>(kSampleRate);
                }
                phase.store(p, std::memory_order_relaxed);
                outFrames.fetch_add(frames, std::memory_order_relaxed);
                outCalls.fetch_add(1, std::memory_order_relaxed);
            },
            error)) {
        std::fprintf(stderr, "output open failed: %s\n", error.c_str());
        return false;
    }

    CaptureStats fullStats;
    fullStats.channelSums.assign(monitorChannels, 0.0);
    pl::AudioStreamConfig ic;
    ic.outputChannels = 0;
    ic.inputDeviceId = monitorDev.id;
    ic.inputChannels = monitorChannels;
    ic.inputFirstChannel = 0;
    ic.sampleRate = kSampleRate;
    ic.bufferFrames = kBufferFrames;
    if (!in.openStream(
            ic,
            [&](float* /*out*/, const float* data, unsigned int frames) {
                for (unsigned int i = 0; i < frames; ++i) {
                    for (unsigned int c = 0; c < monitorChannels; ++c) {
                        const double v = data[i * monitorChannels + c];
                        fullStats.channelSums[c] += v * v;
                    }
                }
                fullStats.frames += frames;
                ++fullStats.calls;
            },
            error)) {
        std::fprintf(stderr, "full monitor open failed: %s\n",
                     error.c_str());
        out.closeStream();
        return false;
    }

    CaptureStats subsetStats;
    subsetStats.channelSums.assign(2, 0.0);
    if (monitorChannels >= 4 && firstOut + 1 < monitorChannels) {
        inSubset = std::make_unique<pl::PipeWireBackend>();
        pl::AudioStreamConfig sc = ic;
        sc.inputChannels = 2;
        sc.inputFirstChannel = firstOut;
        if (!inSubset->openStream(
                sc,
                [&](float* /*out*/, const float* data, unsigned int frames) {
                    for (unsigned int i = 0; i < frames; ++i) {
                        subsetStats.channelSums[0] +=
                            static_cast<double>(data[i * 2]) *
                            data[i * 2];
                        subsetStats.channelSums[1] +=
                            static_cast<double>(data[i * 2 + 1]) *
                            data[i * 2 + 1];
                    }
                    subsetStats.frames += frames;
                    ++subsetStats.calls;
                },
                error)) {
            std::fprintf(stderr, "subset monitor open failed: %s\n",
                         error.c_str());
            in.closeStream();
            out.closeStream();
            return false;
        }
    }

    out.startStream();
    in.startStream();
    if (inSubset) inSubset->startStream();
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    std::printf(
        "pipewire loopback: out calls=%u frames=%llu lat=%.2fms buf=%u; "
        "monitor in calls=%u frames=%llu ch=%u lat=%.2fms\n",
        outCalls.load(), outFrames.load(), out.outputLatencyMs(),
        out.bufferFrames(), fullStats.calls, fullStats.frames,
        in.inputChannelCount(), in.inputLatencyMs());

    const double outLat = out.outputLatencyMs();
    const double inLat = in.inputLatencyMs();
    CHECK(std::isfinite(outLat) && outLat >= 0.0);
    CHECK(std::isfinite(inLat) && inLat >= 0.0);
    CHECK(outCalls.load() > 0);
    CHECK(fullStats.calls > 0);
    CHECK(fullStats.frames > 0);
    CHECK(out.sampleRate() > 0);
    CHECK(in.sampleRate() > 0);
    CHECK(in.inputChannelCount() == monitorChannels);
    CHECK(out.bufferFrames() > 0);
    CHECK(in.bufferFrames() > 0);

    if (inSubset) {
        std::printf("pipewire subset capture: ch=%u calls=%u frames=%llu\n",
                    inSubset->inputChannelCount(), subsetStats.calls,
                    subsetStats.frames);
        CHECK(inSubset->inputChannelCount() == 2);
        CHECK(subsetStats.calls > 0);
        inSubset->stopStream();
    }
    in.stopStream();
    out.stopStream();

    const double fullDenom = fullStats.frames > 0
                                 ? static_cast<double>(fullStats.frames)
                                 : 1.0;
    double maxSelected = 0.0;
    double maxUnselected = 0.0;
    for (unsigned int c = 0; c < monitorChannels; ++c) {
        const double rms =
            std::sqrt(fullStats.channelSums[c] / fullDenom);
        std::printf("  monitor ch%u rms=%.4f%s\n", c + 1, rms,
                    (c == firstOut || c == firstOut + 1)
                        ? " (selected)"
                        : "");
        if (c == firstOut ||
            (c == firstOut + 1 && firstOut + 1 < monitorChannels)) {
            maxSelected = std::max(maxSelected, rms);
        } else {
            maxUnselected = std::max(maxUnselected, rms);
        }
    }
    CHECK(maxSelected > 0.05);
    CHECK(maxUnselected < 0.02);

    if (inSubset) {
        const double subsetDenom =
            subsetStats.frames > 0
                ? static_cast<double>(subsetStats.frames)
                : 1.0;
        const double r0 =
            std::sqrt(subsetStats.channelSums[0] / subsetDenom);
        const double r1 =
            std::sqrt(subsetStats.channelSums[1] / subsetDenom);
        std::printf("  subset rms L=%.4f R=%.4f\n", r0, r1);
        CHECK(r0 > 0.05);
        CHECK(r1 > 0.05);
    }

    if (inSubset) inSubset->closeStream();
    in.closeStream();
    out.closeStream();
    return true;
}

bool runAppCapture() {
    TestPlaybackStream source("PLTestTone", "pl_test_tone_stream");
    if (!source.start(660.0)) {
        std::fprintf(stderr, "failed to create test playback stream\n");
        return false;
    }

    pl::PipeWireBackend lister;
    int appId = 0;
    bool sawApp = false;
    bool aliasOnlyApps = true;
    for (int attempt = 0; attempt < 30 && !sawApp; ++attempt) {
        std::string error;
        auto devices = lister.listDevices(error);
        for (const auto& dev : devices) {
            if (!dev.isApplicationStream) continue;
            const bool match =
                dev.displayName.find("PLTestTone") != std::string::npos;
            if (match) {
                appId = dev.id;
                sawApp = true;
                break;
            }
        }
        if (!sawApp) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }
    CHECK(sawApp);
    if (!sawApp) {
        source.stopAndDestroy();
        return false;
    }

    pl::PipeWireBackend appsOnly(true);
    std::string error;
    auto appDevices = appsOnly.listDevices(error);
    for (const auto& dev : appDevices) {
        if (!dev.isApplicationStream) aliasOnlyApps = false;
    }
    CHECK(aliasOnlyApps);
    CHECK(!appDevices.empty());

    std::printf("pipewire app capture: id=%d alias devices=%zu\n", appId,
                appDevices.size());
    pl::PipeWireBackend in;
    std::unique_ptr<pl::PipeWireBackend> second;
    std::atomic<double> sum{0.0};
    std::atomic<unsigned long long> frames{0};
    std::atomic<unsigned int> calls{0};
    pl::AudioStreamConfig ic;
    ic.outputChannels = 0;
    ic.inputDeviceId = appId;
    ic.inputChannels = 2;
    ic.sampleRate = kSampleRate;
    ic.bufferFrames = kBufferFrames;
    if (!in.openStream(
            ic,
            [&](float* /*out*/, const float* data, unsigned int n) {
                double local = 0.0;
                for (unsigned int i = 0; i < n * 2; ++i) {
                    local += static_cast<double>(data[i]) * data[i];
                }
                double old = sum.load(std::memory_order_relaxed);
                while (!sum.compare_exchange_weak(
                    old, old + local, std::memory_order_relaxed)) {
                }
                frames.fetch_add(n, std::memory_order_relaxed);
                calls.fetch_add(1, std::memory_order_relaxed);
            },
            error)) {
        std::fprintf(stderr, "app capture open failed: %s\n", error.c_str());
        source.stopAndDestroy();
        return false;
    }
    std::printf("  app stream opened: rate=%u buf=%u ch=%u lat=%.2fms\n",
                in.sampleRate(), in.bufferFrames(), in.inputChannelCount(),
                in.inputLatencyMs());
    in.startStream();
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    in.stopStream();
    const double denom =
        frames.load() > 0 ? static_cast<double>(frames.load() * 2) : 1.0;
    const double rms = std::sqrt(sum.load() / denom);
    std::printf("  app capture calls=%u frames=%llu rms=%.4f\n", calls.load(),
                frames.load(), rms);
    CHECK(calls.load() > 0);
    CHECK(frames.load() > 0);
    CHECK(in.inputChannelCount() == 2);
    CHECK(rms > 0.03);
    in.closeStream();
    source.stopAndDestroy();
    return true;
}

#endif // PL_HAVE_PIPEWIRE

} // namespace

int main() {
#ifndef PL_HAVE_PIPEWIRE
    std::printf("pipewire integration: SKIP (compiled without libpipewire)\n");
    return 0;
#else
    std::string error;
    pl::PipeWireBackend unified;
    auto devices = unified.listDevices(error);
    std::printf("pipewire integration: backend=%s devices=%zu error='%s'\n",
                unified.name().c_str(), devices.size(), error.c_str());
    if (!error.empty() || devices.empty()) {
        std::printf("pipewire integration: SKIP (no server/devices)\n");
        return 0;
    }

    const pl::AudioDeviceInfo* sink = nullptr;
    for (const auto& dev : devices) {
        std::printf("  dev id=%d in=%u out=%u app=%d defIn=%d defOut=%d %s\n",
                    dev.id, dev.inputChannels, dev.outputChannels,
                    dev.isApplicationStream ? 1 : 0,
                    dev.isDefaultInput ? 1 : 0,
                    dev.isDefaultOutput ? 1 : 0,
                    dev.displayName.c_str());
    }
    for (const auto& dev : devices) {
        if (dev.outputChannels > 0 && dev.isDefaultOutput) {
            sink = &dev;
            break;
        }
    }
    if (!sink) {
        for (const auto& dev : devices) {
            if (dev.outputChannels > 0) {
                sink = &dev;
                break;
            }
        }
    }
    CHECK(sink != nullptr);
    if (sink) {
        const int monitorId =
            pl::encodeMonitorStreamId(static_cast<std::uint32_t>(sink->id));
        const pl::AudioDeviceInfo* monitor = nullptr;
        for (const auto& dev : devices) {
            if (dev.id == monitorId && dev.inputChannels > 0) {
                monitor = &dev;
                break;
            }
        }
        CHECK(monitor != nullptr);
        if (monitor) {
            runLoopback(*sink, *monitor);
        }
    }
    runAppCapture();

    if (g_failures == 0) {
        std::printf("pipewire integration: all checks passed\n");
        return 0;
    }
    std::fprintf(stderr, "pipewire integration: %d failure(s)\n", g_failures);
    return 1;
#endif
}
