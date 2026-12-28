#include "pipewire_app_backend.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/debug_log.hpp"

#ifdef PL_HAVE_PIPEWIRE
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/audio/raw-utils.h>
#include <spa/param/audio/raw.h>
#include <spa/pod/builder.h>
#include <spa/utils/result.h>
#endif

namespace pl {

#ifdef PL_HAVE_PIPEWIRE

namespace {

struct AppStreamEnum;
struct BoundNode {
    AppStreamEnum* owner = nullptr;
    std::uint32_t id = 0;
    pw_node* node = nullptr;
    spa_hook listener{};
};

struct AppStreamEnum {
    pw_main_loop* loop = nullptr;
    pw_core* core = nullptr;
    pw_registry* registry = nullptr;
    int seq = 0;
    std::vector<std::unique_ptr<BoundNode>> boundNodes;
    std::vector<AudioDeviceInfo> devices;
};

std::string propOrEmpty(const spa_dict* props, const char* key) {
    if (!props) return "";
    const char* value = spa_dict_lookup(props, key);
    return value ? std::string(value) : std::string();
}

void appNodeInfo(void* data, const pw_node_info* info) {
    auto* bound = static_cast<BoundNode*>(data);
    AppStreamEnum* st = bound->owner;
    if (!info || !info->props) return;
    const std::string mediaClass =
        propOrEmpty(info->props, PW_KEY_MEDIA_CLASS);
    if (mediaClass != "Stream/Output/Audio") return;

    const std::string appName = propOrEmpty(info->props, PW_KEY_APP_NAME);
    const std::string mediaName = propOrEmpty(info->props, "media.name");
    const std::string nodeName = propOrEmpty(info->props, PW_KEY_NODE_NAME);
    const std::string nodeDesc =
        propOrEmpty(info->props, PW_KEY_NODE_DESCRIPTION);

    // Ignore our own loopback/application streams to avoid feedback entries.
    const std::string all = appName + "|" + mediaName + "|" + nodeName + "|" +
                            nodeDesc + "|" +
                            propOrEmpty(info->props, "application.name");
    if (all.find("PulseLooper") != std::string::npos ||
        all.find("pulselooper") != std::string::npos ||
        all.find("rtaudio-") != std::string::npos ||
        nodeName == "rtaudio-output" || nodeName == "rtaudio-input") {
        return;
    }

    std::string label;
    if (!appName.empty() && !mediaName.empty() && appName != mediaName) {
        label = appName + " - " + mediaName;
    } else if (!mediaName.empty()) {
        label = mediaName;
    } else if (!appName.empty()) {
        label = appName;
    } else if (!nodeDesc.empty()) {
        label = nodeDesc;
    } else if (!nodeName.empty()) {
        label = nodeName;
    } else {
        label = "Stream " + std::to_string(bound->id);
    }

    const int encoded = encodeAppStreamId(bound->id);
    for (const auto& d : st->devices) {
        if (d.id == encoded) return;
    }
    AudioDeviceInfo dev;
    dev.id = encoded;
    dev.name = "app:" + std::to_string(bound->id);
    dev.displayName = "App: " + label;
    dev.inputChannels = 2;
    dev.outputChannels = 0;
    dev.defaultSampleRate = 48000.0;
    dev.sampleRates.push_back(48000.0);
    dev.isApplicationStream = true;
    st->devices.push_back(std::move(dev));
}

void enumCoreDone(void* data, std::uint32_t id, int seq) {
    auto* st = static_cast<AppStreamEnum*>(data);
    if (id == PW_ID_CORE && seq == st->seq && st->loop) {
        pw_main_loop_quit(st->loop);
    }
}

void enumRegistryGlobal(void* data, std::uint32_t id, std::uint32_t /*perms*/,
                        const char* type, std::uint32_t /*version*/,
                        const spa_dict* /*props*/) {
    auto* st = static_cast<AppStreamEnum*>(data);
    if (!type || std::strcmp(type, PW_TYPE_INTERFACE_Node) != 0) return;
    pw_node* node = static_cast<pw_node*>(pw_registry_bind(
        st->registry, id, PW_TYPE_INTERFACE_Node, PW_VERSION_NODE, 0));
    if (!node) return;
    auto bound = std::make_unique<BoundNode>();
    bound->owner = st;
    bound->id = id;
    bound->node = node;
    static const pw_node_events nodeEvents = [] {
        pw_node_events ev{};
        ev.version = PW_VERSION_NODE;
        ev.info = appNodeInfo;
        return ev;
    }();
    pw_node_add_listener(node, &bound->listener, &nodeEvents, bound.get());
    st->boundNodes.push_back(std::move(bound));
    st->seq = pw_core_sync(st->core, PW_ID_CORE, st->seq);
}

std::vector<AudioDeviceInfo> listPipeWireAppStreams() {
    std::vector<AudioDeviceInfo> result;
    pw_init(nullptr, nullptr);
    AppStreamEnum st;
    st.loop = pw_main_loop_new(nullptr);
    if (!st.loop) return result;
    pw_context* context =
        pw_context_new(pw_main_loop_get_loop(st.loop), nullptr, 0);
    if (!context) {
        pw_main_loop_destroy(st.loop);
        return result;
    }
    st.core = pw_context_connect(context, nullptr, 0);
    if (!st.core) {
        pw_context_destroy(context);
        pw_main_loop_destroy(st.loop);
        return result;
    }
    pw_core_events coreEvents{};
    coreEvents.version = PW_VERSION_CORE_EVENTS;
    coreEvents.done = enumCoreDone;
    spa_hook coreHook{};
    pw_core_add_listener(st.core, &coreHook, &coreEvents, &st);

    st.registry = pw_core_get_registry(st.core, PW_VERSION_REGISTRY, 0);
    if (st.registry) {
        pw_registry_events registryEvents{};
        registryEvents.version = PW_VERSION_REGISTRY_EVENTS;
        registryEvents.global = enumRegistryGlobal;
        spa_hook registryHook{};
        pw_registry_add_listener(st.registry, &registryHook, &registryEvents,
                                 &st);
        st.seq = pw_core_sync(st.core, PW_ID_CORE, 0);
        pw_main_loop_run(st.loop);
        spa_hook_remove(&registryHook);
        pw_proxy_destroy(reinterpret_cast<pw_proxy*>(st.registry));
    }
    spa_hook_remove(&coreHook);
    pw_core_disconnect(st.core);
    pw_context_destroy(context);
    pw_main_loop_destroy(st.loop);
    for (auto& b : st.boundNodes) {
        if (b->node) {
            pw_proxy_destroy(reinterpret_cast<pw_proxy*>(b->node));
            b->node = nullptr;
        }
    }
    result = std::move(st.devices);
    return result;
}

} // namespace

struct PipeWireAppBackend::Impl {
    pw_thread_loop* loop = nullptr;
    pw_context* context = nullptr;
    pw_core* core = nullptr;
    pw_stream* stream = nullptr;
    spa_hook streamListener{};
    AudioProcessCallback callback;
    AudioStreamConfig config;
    bool streamOpen = false;
    bool streamRunning = false;
    std::atomic<unsigned int> actualSampleRate{0};
    std::atomic<unsigned int> actualBufferFrames{0};
    std::atomic<unsigned int> negotiatedRate{0};
    std::atomic<unsigned int> negotiatedChannels{0};
    // Exact format used by the current onProcess callback (published before
    // invoking the engine callback so the engine can query the matching
    // stride/rate for this buffer even if PipeWire renegotiates later).
    std::atomic<unsigned int> callbackRate{0};
    std::atomic<unsigned int> callbackChannels{0};
    std::atomic<unsigned int> lastBufferFrames{0};
    std::atomic<double> latencyMs{0.0};
    std::atomic<bool> callbackEnabled{false};
    std::atomic<int> activeCallbacks{0};
    std::string lastError;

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

    static void onProcess(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (!self || !self->stream) return;
        self->activeCallbacks.fetch_add(1, std::memory_order_acq_rel);
        if (!self->callbackEnabled.load(std::memory_order_acquire) ||
            !self->callback) {
            self->activeCallbacks.fetch_sub(1, std::memory_order_release);
            return;
        }
        pw_buffer* buffer = nullptr;
        while ((buffer = pw_stream_dequeue_buffer(self->stream)) != nullptr) {
            if (buffer->buffer && buffer->buffer->n_datas > 0) {
                spa_data& d = buffer->buffer->datas[0];
                if (d.data && self->callback) {
                    // Use the actually negotiated channel count, not just the
                    // requested config (PipeWire may negotiate a different
                    // layout when the target node has constraints).
                    unsigned int channels =
                        self->negotiatedChannels.load(std::memory_order_acquire);
                    if (channels == 0) channels = self->config.inputChannels;
                    const unsigned int rate =
                        self->negotiatedRate.load(std::memory_order_acquire) > 0
                            ? self->negotiatedRate.load(std::memory_order_acquire)
                            : self->config.sampleRate;
                    const std::size_t stride =
                        static_cast<std::size_t>(channels) * sizeof(float);
                    std::uint32_t frames = 0;
                    const std::uint8_t* base =
                        static_cast<const std::uint8_t*>(d.data);
                    if (d.chunk) {
                        std::uint32_t byteSize = d.chunk->size;
                        if (d.maxsize > 0) {
                            if (d.chunk->offset > d.maxsize) {
                                byteSize = 0;
                            } else {
                                const std::uint32_t avail =
                                    d.maxsize - d.chunk->offset;
                                if (byteSize > avail) byteSize = avail;
                            }
                        }
                        frames = stride > 0
                                     ? static_cast<std::uint32_t>(
                                           byteSize / stride)
                                     : 0;
                        base += d.chunk->offset;
                    }
                    if (frames > 0) {
                        self->lastBufferFrames.store(frames,
                                                     std::memory_order_relaxed);
                        self->callbackChannels.store(
                            channels, std::memory_order_release);
                        self->callbackRate.store(rate,
                                                 std::memory_order_release);
                        // Update measured latency from the PipeWire graph time.
                        pw_time t{};
                        if (pw_stream_get_time(self->stream, &t) == 0 &&
                            t.rate.num > 0 && t.rate.denom > 0) {
                            const double rate =
                                static_cast<double>(t.rate.num) /
                                static_cast<double>(t.rate.denom);
                            if (rate > 0.0) {
                                double delayFrames = static_cast<double>(t.delay);
                                if (delayFrames < 0.0) delayFrames = -delayFrames;
                                if (delayFrames > 0.0) {
                                    self->latencyMs.store(delayFrames * 1000.0 / rate,
                                                          std::memory_order_relaxed);
                                }
                            }
                        }
                        try {
                            self->callback(nullptr,
                                           reinterpret_cast<const float*>(base),
                                           frames);
                        } catch (...) {
                        }
                    }
                }
            }
            pw_stream_queue_buffer(self->stream, buffer);
        }
        self->activeCallbacks.fetch_sub(1, std::memory_order_release);
    }

    static void onParamChanged(void* data, std::uint32_t id,
                               const spa_pod* param) {
        auto* self = static_cast<Impl*>(data);
        if (!self || !param) return;
        if (id != SPA_PARAM_Format) return;
        spa_audio_info_raw info{};
        if (spa_format_audio_raw_parse(param, &info) < 0) return;
        if (info.rate > 0) {
            self->negotiatedRate.store(info.rate, std::memory_order_release);
            self->actualSampleRate.store(info.rate, std::memory_order_release);
        }
        if (info.channels > 0) {
            self->negotiatedChannels.store(info.channels,
                                           std::memory_order_release);
            // Keep the pipeline latency estimate in sync with the negotiated
            // rate until a real stream time is available.
            const double rate = static_cast<double>(info.rate > 0 ? info.rate
                                                                  : self->config.sampleRate);
            if (rate > 0.0) {
                self->latencyMs.store(
                    static_cast<double>(self->config.bufferFrames) * 1000.0 / rate,
                    std::memory_order_relaxed);
            }
        }
    }

    static void onStateChanged(void* data, pw_stream_state /*oldState*/,
                               pw_stream_state state, const char* error) {
        auto* self = static_cast<Impl*>(data);
        if (!self) return;
        if (error && *error) {
            debugLog(std::string("PipeWireAppBackend state error: ") + error);
        }
        if (state == PW_STREAM_STATE_ERROR) {
            debugLog("PipeWireAppBackend stream entered ERROR state");
        }
    }
};

#else // !PL_HAVE_PIPEWIRE

struct PipeWireAppBackend::Impl {};

#endif

PipeWireAppBackend::PipeWireAppBackend() : impl_(std::make_unique<Impl>()) {}
PipeWireAppBackend::~PipeWireAppBackend() {
    detachCallback();
    stopStream();
    closeStream();
}

void PipeWireAppBackend::detachCallback() {
#ifdef PL_HAVE_PIPEWIRE
    if (impl_) impl_->detachCallbackInternal();
#endif
}

std::vector<AudioDeviceInfo> PipeWireAppBackend::listDevices(
    std::string& error) {
    error.clear();
#ifdef PL_HAVE_PIPEWIRE
    return listPipeWireAppStreams();
#else
    return {};
#endif
}

bool PipeWireAppBackend::openStream(const AudioStreamConfig& config,
                                    AudioProcessCallback callback,
                                    std::string& error) {
    error.clear();
#ifdef PL_HAVE_PIPEWIRE
    if (config.outputChannels != 0 || config.inputChannels == 0) {
        error = "pipewire-app only supports input-only streams";
        return false;
    }
    if (!isAppStreamId(config.inputDeviceId)) {
        error = "invalid application stream device id";
        return false;
    }
    closeStream();
    const std::uint32_t targetNode = decodeAppStreamId(config.inputDeviceId);
    Impl& self = *impl_;
    self.config = config;
    self.callback = std::move(callback);
    self.lastError.clear();
    self.negotiatedRate.store(0);
    self.negotiatedChannels.store(0);
    self.callbackRate.store(0);
    self.callbackChannels.store(0);
    self.lastBufferFrames.store(0);
    self.latencyMs.store(config.sampleRate > 0
                             ? static_cast<double>(config.bufferFrames) *
                                   1000.0 /
                                   static_cast<double>(config.sampleRate)
                             : 0.0);
    self.callbackEnabled.store(true, std::memory_order_release);
    self.activeCallbacks.store(0, std::memory_order_release);
    pw_init(nullptr, nullptr);

    self.loop = pw_thread_loop_new("pulselooper-app-capture", nullptr);
    if (!self.loop) {
        self.callbackEnabled.store(false);
        self.callback = nullptr;
        error = "pw_thread_loop_new failed";
        return false;
    }
    pw_thread_loop_lock(self.loop);
    self.context =
        pw_context_new(pw_thread_loop_get_loop(self.loop), nullptr, 0);
    if (!self.context) {
        pw_thread_loop_unlock(self.loop);
        pw_thread_loop_destroy(self.loop);
        self.loop = nullptr;
        self.callbackEnabled.store(false);
        self.callback = nullptr;
        error = "pw_context_new failed";
        return false;
    }
    self.core = pw_context_connect(self.context, nullptr, 0);
    if (!self.core) {
        pw_context_destroy(self.context);
        self.context = nullptr;
        pw_thread_loop_unlock(self.loop);
        pw_thread_loop_destroy(self.loop);
        self.loop = nullptr;
        self.callbackEnabled.store(false);
        self.callback = nullptr;
        error = "pw_context_connect failed (is PipeWire running?)";
        return false;
    }

    const std::string latencyStr =
        std::to_string(config.bufferFrames) + "/" +
        std::to_string(config.sampleRate);
    pw_properties* props = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Audio",
        PW_KEY_MEDIA_CATEGORY, "Capture",
        PW_KEY_MEDIA_ROLE, "DSP",
        PW_KEY_NODE_NAME, "pulselooper-app-capture",
        PW_KEY_NODE_LATENCY, latencyStr.c_str(),
        nullptr);
    self.stream = pw_stream_new(self.core, "PulseLooper App Capture", props);
    if (!self.stream) {
        pw_core_disconnect(self.core);
        self.core = nullptr;
        pw_context_destroy(self.context);
        self.context = nullptr;
        pw_thread_loop_unlock(self.loop);
        pw_thread_loop_destroy(self.loop);
        self.loop = nullptr;
        self.callbackEnabled.store(false);
        self.callback = nullptr;
        error = "pw_stream_new failed";
        return false;
    }
    static const pw_stream_events streamEvents = [] {
        pw_stream_events ev{};
        ev.version = PW_VERSION_STREAM_EVENTS;
        ev.process = &Impl::onProcess;
        ev.param_changed = &Impl::onParamChanged;
        ev.state_changed = &Impl::onStateChanged;
        return ev;
    }();
    pw_stream_add_listener(self.stream, &self.streamListener, &streamEvents,
                           &self);

    std::uint8_t buffer[1024];
    spa_pod_builder builder = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
    spa_audio_info_raw info{};
    info.format = SPA_AUDIO_FORMAT_F32_LE;
    info.rate = config.sampleRate;
    info.channels = config.inputChannels;
    const spa_pod* params[1] = {
        spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &info)};
    pw_stream_flags flags = static_cast<pw_stream_flags>(
        PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS |
        PW_STREAM_FLAG_RT_PROCESS);
    const int res = pw_stream_connect(self.stream, PW_DIRECTION_INPUT,
                                      targetNode, flags, params, 1);
    pw_thread_loop_unlock(self.loop);
    if (res < 0) {
        debugLog("PipeWireAppBackend connect failed target=" +
                 std::to_string(targetNode) + ": " + spa_strerror(res));
        pw_thread_loop_lock(self.loop);
        spa_hook_remove(&self.streamListener);
        pw_stream_destroy(self.stream);
        self.stream = nullptr;
        pw_core_disconnect(self.core);
        self.core = nullptr;
        pw_context_destroy(self.context);
        self.context = nullptr;
        pw_thread_loop_unlock(self.loop);
        pw_thread_loop_destroy(self.loop);
        self.loop = nullptr;
        self.callbackEnabled.store(false);
        self.callback = nullptr;
        error = std::string("pw_stream_connect failed: ") + spa_strerror(res);
        return false;
    }
    self.streamOpen = true;
    self.streamRunning = false;
    self.actualSampleRate.store(config.sampleRate);
    self.actualBufferFrames.store(config.bufferFrames);
    debugLog("PipeWireAppBackend open ok targetNode=" +
             std::to_string(targetNode) + " rate=" +
             std::to_string(config.sampleRate) + " ch=" +
             std::to_string(config.inputChannels) + " buf=" +
             std::to_string(config.bufferFrames));
    return true;
#else
    (void)config;
    (void)callback;
    error = "PipeWire support not compiled";
    return false;
#endif
}

void PipeWireAppBackend::startStream() {
#ifdef PL_HAVE_PIPEWIRE
    Impl& self = *impl_;
    if (!self.stream || !self.streamOpen || self.streamRunning) return;
    pw_thread_loop_lock(self.loop);
    const int res = pw_stream_set_active(self.stream, true);
    pw_thread_loop_unlock(self.loop);
    if (res < 0) {
        self.lastError = spa_strerror(res);
        return;
    }
    pw_thread_loop_start(self.loop);
    self.streamRunning = true;
#endif
}

void PipeWireAppBackend::stopStream() {
#ifdef PL_HAVE_PIPEWIRE
    Impl& self = *impl_;
    if (!self.stream || !self.streamOpen || !self.streamRunning) return;
    pw_thread_loop_lock(self.loop);
    pw_stream_set_active(self.stream, false);
    pw_thread_loop_unlock(self.loop);
    pw_thread_loop_stop(self.loop);
    self.streamRunning = false;
#endif
}

void PipeWireAppBackend::closeStream() {
#ifdef PL_HAVE_PIPEWIRE
    Impl& self = *impl_;
    self.detachCallbackInternal();
    if (self.stream && self.streamRunning) stopStream();
    if (!self.loop) return;
    pw_thread_loop_lock(self.loop);
    if (self.stream) {
        spa_hook_remove(&self.streamListener);
        pw_stream_destroy(self.stream);
        self.stream = nullptr;
    }
    if (self.core) {
        pw_core_disconnect(self.core);
        self.core = nullptr;
    }
    if (self.context) {
        pw_context_destroy(self.context);
        self.context = nullptr;
    }
    pw_thread_loop_unlock(self.loop);
    pw_thread_loop_destroy(self.loop);
    self.loop = nullptr;
    self.streamOpen = false;
    self.streamRunning = false;
    self.callbackEnabled.store(false);
    self.callback = nullptr;
    self.actualSampleRate.store(0);
    self.actualBufferFrames.store(0);
    self.negotiatedRate.store(0);
    self.negotiatedChannels.store(0);
    self.callbackRate.store(0);
    self.callbackChannels.store(0);
    self.lastBufferFrames.store(0);
    self.latencyMs.store(0.0);
#endif
}

bool PipeWireAppBackend::isStreamOpen() const { return impl_->streamOpen; }
bool PipeWireAppBackend::isStreamRunning() const {
    return impl_->streamRunning;
}
unsigned int PipeWireAppBackend::sampleRate() const {
#ifdef PL_HAVE_PIPEWIRE
    const unsigned int callback =
        impl_->callbackRate.load(std::memory_order_acquire);
    if (callback > 0) return callback;
    const unsigned int negotiated =
        impl_->negotiatedRate.load(std::memory_order_acquire);
    return negotiated > 0 ? negotiated
                          : impl_->actualSampleRate.load(std::memory_order_acquire);
#else
    return 0;
#endif
}
unsigned int PipeWireAppBackend::bufferFrames() const {
#ifdef PL_HAVE_PIPEWIRE
    const unsigned int last =
        impl_->lastBufferFrames.load(std::memory_order_relaxed);
    return last > 0 ? last
                    : impl_->actualBufferFrames.load(std::memory_order_acquire);
#else
    return 0;
#endif
}
unsigned int PipeWireAppBackend::inputChannelCount() const {
#ifdef PL_HAVE_PIPEWIRE
    if (!impl_->streamOpen) return 0;
    const unsigned int callback =
        impl_->callbackChannels.load(std::memory_order_acquire);
    if (callback > 0) return callback;
    const unsigned int negotiated =
        impl_->negotiatedChannels.load(std::memory_order_acquire);
    return negotiated > 0 ? negotiated : impl_->config.inputChannels;
#else
    return 0;
#endif
}
double PipeWireAppBackend::inputLatencyMs() const {
#ifdef PL_HAVE_PIPEWIRE
    return impl_->latencyMs.load(std::memory_order_acquire);
#else
    return 0.0;
#endif
}

} // namespace pl
