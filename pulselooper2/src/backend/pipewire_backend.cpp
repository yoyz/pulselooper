#include "pipewire_backend.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "core/debug_log.hpp"
#include "core/json.hpp"

#ifdef PL_HAVE_PIPEWIRE
#include <pipewire/extensions/metadata.h>
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/audio/raw-types.h>
#include <spa/param/audio/raw-utils.h>
#include <spa/param/audio/raw.h>
#include <spa/pod/builder.h>
#include <spa/utils/dict.h>
#include <spa/utils/result.h>
#endif

namespace pl {

#ifdef PL_HAVE_PIPEWIRE

namespace {

// ---------------------------------------------------------------------------
// Shared PipeWire helpers
// ---------------------------------------------------------------------------

void ensurePipeWireInit() {
    static std::once_flag once;
    std::call_once(once, []() { pw_init(nullptr, nullptr); });
}

std::string trimCopy(std::string s) {
    while (!s.empty() &&
           std::isspace(static_cast<unsigned char>(s.front()))) {
        s.erase(s.begin());
    }
    while (!s.empty() &&
           std::isspace(static_cast<unsigned char>(s.back()))) {
        s.pop_back();
    }
    return s;
}

std::string toLowerCopy(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

std::string propOrEmpty(const spa_dict* props, const char* key) {
    if (!props) return {};
    const char* value = spa_dict_lookup(props, key);
    return value ? std::string(value) : std::string();
}

uint32_t parseUIntString(const std::string& text, uint32_t fallback) {
    const std::string s = trimCopy(text);
    if (s.empty()) return fallback;
    char* end = nullptr;
    const unsigned long value = std::strtoul(s.c_str(), &end, 10);
    if (end == s.c_str() || *end != '\0' || value > 0xffffffffUL) {
        return fallback;
    }
    return static_cast<uint32_t>(value);
}

std::vector<uint32_t> parseChannelPositions(const std::string& text) {
    std::vector<uint32_t> positions;
    if (text.empty()) return positions;
    // Node properties appear both as "FL,FR" and as "[FL,FR,AUX0]".
    std::string cleaned = trimCopy(text);
    if (!cleaned.empty() && (cleaned.front() == '[' || cleaned.front() == '"')) {
        cleaned.erase(cleaned.begin());
    }
    if (!cleaned.empty() && (cleaned.back() == ']' || cleaned.back() == '"')) {
        cleaned.pop_back();
    }
    cleaned = trimCopy(cleaned);
    if (cleaned.empty()) return positions;
    std::stringstream ss(cleaned);
    std::string token;
    while (std::getline(ss, token, ',')) {
        token = trimCopy(token);
        if (!token.empty() && (token.front() == '"' || token.front() == '[')) {
            token.erase(token.begin());
        }
        if (!token.empty() && (token.back() == '"' || token.back() == ']')) {
            token.pop_back();
        }
        token = trimCopy(token);
        if (token.empty()) continue;
        const uint32_t pos =
            spa_type_audio_channel_from_short_name(token.c_str());
        if (pos == SPA_AUDIO_CHANNEL_UNKNOWN) {
            positions.clear();
            return positions;
        }
        positions.push_back(pos);
    }
    return positions;
}

std::vector<uint32_t> fallbackPositionsForChannels(unsigned int channels) {
    if (channels == 1) return {SPA_AUDIO_CHANNEL_MONO};
    if (channels == 2) {
        return {SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR};
    }
    return {};
}

bool positionsUsableForStream(const std::vector<uint32_t>& positions,
                              unsigned int channels) {
    if (positions.size() != channels || channels == 0) return false;
    for (uint32_t pos : positions) {
        if (pos == SPA_AUDIO_CHANNEL_UNKNOWN ||
            SPA_AUDIO_CHANNEL_IS_AUX(pos)) {
            // PipeWire's stream converter/mixer currently drops auxiliary
            // channels when an explicit AUX position is present in the stream
            // format (observed with FL,FR,AUX0...: only FL/FR pass through).
            // Leaving the stream unpositioned keeps all channels intact and
            // WirePlumber links the ports in device order.
            return false;
        }
    }
    return true;
}

std::string parseDefaultMetadataName(const char* value) {
    if (!value || !*value) return {};
    json::Value root;
    std::string parseError;
    if (json::parse(value, root, parseError) && root.isObject()) {
        return root.getString("name", "");
    }
    // Be tolerant of simple unquoted payloads just in case.
    return trimCopy(value);
}

struct NodeInfo {
    uint32_t id = 0;
    std::string serial;
    std::string nodeName;
    std::string description;
    std::string mediaClass;
    std::string appName;
    std::string mediaName;
    std::string nodeDesc;
    std::string nodeNick;
    uint32_t channels = 0;
    std::vector<uint32_t> positions;
    bool ownStream = false;
    bool isSink = false;
    bool isSource = false;
    bool isDuplex = false;
    bool isAppStream = false;
};

struct Snapshot {
    std::vector<NodeInfo> nodes;
    std::string defaultSink;
    std::string defaultSource;
    uint32_t defaultRate = 48000;
};

// Last successfully enumerated graph. Async UI operations (openStream for a
// device that was just listed, capture backend creation, ...) can resolve
// their target from this cache without doing a blocking PipeWire round-trip.
struct SnapshotCache {
    std::mutex mutex;
    bool valid = false;
    Snapshot snapshot;
};

SnapshotCache& snapshotCache() {
    static SnapshotCache cache;
    return cache;
}

void storeSnapshotCache(const Snapshot& snapshot) {
    SnapshotCache& cache = snapshotCache();
    std::lock_guard<std::mutex> lock(cache.mutex);
    cache.snapshot = snapshot;
    cache.valid = true;
}

bool loadSnapshotCache(Snapshot& out) {
    SnapshotCache& cache = snapshotCache();
    std::lock_guard<std::mutex> lock(cache.mutex);
    if (!cache.valid) return false;
    out = cache.snapshot;
    return true;
}

NodeInfo parseNodeInfo(uint32_t id, const pw_node_info* info) {
    NodeInfo node;
    node.id = id;
    if (!info) return node;
    const spa_dict* props = info->props;
    node.serial = propOrEmpty(props, PW_KEY_OBJECT_SERIAL);
    node.nodeName = propOrEmpty(props, PW_KEY_NODE_NAME);
    node.nodeDesc = propOrEmpty(props, PW_KEY_NODE_DESCRIPTION);
    node.nodeNick = propOrEmpty(props, PW_KEY_NODE_NICK);
    node.mediaClass = propOrEmpty(props, PW_KEY_MEDIA_CLASS);
    node.appName = propOrEmpty(props, PW_KEY_APP_NAME);
    node.mediaName = propOrEmpty(props, PW_KEY_MEDIA_NAME);
    if (!node.nodeDesc.empty()) {
        node.description = node.nodeDesc;
    } else if (!node.nodeNick.empty()) {
        node.description = node.nodeNick;
    } else if (!node.nodeName.empty()) {
        node.description = node.nodeName;
    } else {
        node.description = "Node " + std::to_string(id);
    }

    node.isSink = node.mediaClass == "Audio/Sink";
    node.isSource = node.mediaClass == "Audio/Source";
    node.isDuplex = node.mediaClass == "Audio/Duplex";
    node.isAppStream = node.mediaClass == "Stream/Output/Audio";

    const std::string combinedLower = toLowerCopy(
        node.appName + "|" + node.mediaName + "|" + node.nodeName + "|" +
        node.description + "|" + node.nodeDesc + "|" + node.nodeNick);
    if (combinedLower.find("pulselooper") != std::string::npos ||
        combinedLower.find("rtaudio-") != std::string::npos ||
        node.nodeName == "rtaudio-output" ||
        node.nodeName == "rtaudio-input") {
        node.ownStream = true;
    }

    uint32_t channels = parseUIntString(
        propOrEmpty(props, PW_KEY_AUDIO_CHANNELS), 0);
    node.positions = parseChannelPositions(
        propOrEmpty(props, "audio.position"));
    if (channels == 0 && !node.positions.empty()) {
        channels = static_cast<uint32_t>(node.positions.size());
    }
    if (channels == 0) {
        if (node.isSink && info->n_input_ports > 0) {
            channels = info->n_input_ports;
        } else if (node.isSource && info->n_output_ports > 0) {
            channels = info->n_output_ports;
        } else if (node.isAppStream) {
            channels = 2;
        } else if (node.isDuplex) {
            channels = std::max(info->n_input_ports, info->n_output_ports);
        }
    }
    if (channels == 0) channels = 2;
    channels = std::min<uint32_t>(channels, SPA_AUDIO_MAX_CHANNELS);
    node.channels = channels;
    if (node.positions.size() != channels) node.positions.clear();
    return node;
}

struct EnumState;

struct BoundNode {
    EnumState* owner = nullptr;
    uint32_t id = 0;
    pw_node* node = nullptr;
    spa_hook listener{};
};

struct BoundMeta {
    EnumState* owner = nullptr;
    std::string name;
    pw_metadata* meta = nullptr;
    spa_hook listener{};
};

struct EnumState {
    enum class Phase { InitialSync, BindSync, Done };
    pw_main_loop* loop = nullptr;
    pw_context* context = nullptr;
    pw_core* core = nullptr;
    pw_registry* registry = nullptr;
    int seq = 0;
    Phase phase = Phase::InitialSync;
    bool completed = false;
    bool timedOut = false;
    std::string failure;
    std::vector<std::unique_ptr<BoundNode>> nodes;
    std::vector<std::unique_ptr<BoundMeta>> metas;
    std::map<uint32_t, NodeInfo> nodeInfos;
    std::string defaultSink;
    std::string defaultSource;
    uint32_t clockRate = 48000;
    uint32_t forceRate = 0;
};

void onNodeInfo(void* data, const pw_node_info* info) {
    auto* bound = static_cast<BoundNode*>(data);
    if (!bound || !bound->owner || !info) return;
    bound->owner->nodeInfos[bound->id] = parseNodeInfo(bound->id, info);
}

const pw_node_events& nodeEvents() {
    static const pw_node_events events = []() {
        pw_node_events ev{};
        ev.version = PW_VERSION_NODE_EVENTS;
        ev.info = &onNodeInfo;
        return ev;
    }();
    return events;
}

int onMetaProperty(void* data, uint32_t subject, const char* key,
                   const char* /*type*/, const char* value) {
    auto* bound = static_cast<BoundMeta*>(data);
    if (!bound || !bound->owner || !key || !value) return 0;
    if (subject != 0) return 0;
    EnumState* st = bound->owner;
    if (bound->name == "default") {
        if (std::strcmp(key, "default.audio.sink") == 0) {
            st->defaultSink = parseDefaultMetadataName(value);
        } else if (std::strcmp(key, "default.audio.source") == 0) {
            st->defaultSource = parseDefaultMetadataName(value);
        }
    } else if (bound->name == "settings") {
        if (std::strcmp(key, "clock.rate") == 0) {
            const uint32_t rate = parseUIntString(value, 0);
            if (rate >= 8000 && rate <= 384000) st->clockRate = rate;
        } else if (std::strcmp(key, "clock.force-rate") == 0) {
            st->forceRate = parseUIntString(value, 0);
        }
    }
    return 0;
}

const pw_metadata_events& metadataEvents() {
    static const pw_metadata_events events = []() {
        pw_metadata_events ev{};
        ev.version = PW_VERSION_METADATA_EVENTS;
        ev.property = &onMetaProperty;
        return ev;
    }();
    return events;
}

void finishEnumerationWithError(EnumState& st, const char* message) {
    if (st.failure.empty()) st.failure = message;
    if (st.loop) pw_main_loop_quit(st.loop);
}

void onCoreDone(void* data, uint32_t id, int seq) {
    auto* st = static_cast<EnumState*>(data);
    if (!st || !st->loop) return;
    if (id != PW_ID_CORE || seq != st->seq) return;
    if (st->phase == EnumState::Phase::InitialSync) {
        // Initial registry burst is complete and all Node/Metadata binds have
        // been queued. Issue a second sync after them so every node info and
        // metadata property event is delivered before we finish.
        st->phase = EnumState::Phase::BindSync;
        const int next = pw_core_sync(st->core, PW_ID_CORE, st->seq);
        if (next < 0) {
            finishEnumerationWithError(*st, "pw_core_sync failed");
            return;
        }
        st->seq = next;
    } else if (st->phase == EnumState::Phase::BindSync) {
        st->phase = EnumState::Phase::Done;
        st->completed = true;
        pw_main_loop_quit(st->loop);
    }
}

void onSnapshotTimeout(void* data, uint64_t /*expirations*/) {
    auto* st = static_cast<EnumState*>(data);
    if (!st || !st->loop || st->completed) return;
    st->timedOut = true;
    pw_main_loop_quit(st->loop);
}

void onRegistryGlobal(void* data, uint32_t id, uint32_t /*permissions*/,
                      const char* type, uint32_t /*version*/,
                      const spa_dict* props) {
    auto* st = static_cast<EnumState*>(data);
    if (!st || !st->registry || !type) return;
    if (st->phase == EnumState::Phase::Done) return;

    if (std::strcmp(type, PW_TYPE_INTERFACE_Node) == 0) {
        pw_node* node = static_cast<pw_node*>(pw_registry_bind(
            st->registry, id, PW_TYPE_INTERFACE_Node, PW_VERSION_NODE, 0));
        if (!node) return;
        auto bound = std::make_unique<BoundNode>();
        bound->owner = st;
        bound->id = id;
        bound->node = node;
        pw_node_add_listener(node, &bound->listener, &nodeEvents(),
                             bound.get());
        st->nodes.push_back(std::move(bound));
        if (st->phase == EnumState::Phase::BindSync) {
            // Late hotplug global; extend the bind sync so its info arrives.
            const int next = pw_core_sync(st->core, PW_ID_CORE, st->seq);
            if (next >= 0) st->seq = next;
        }
        return;
    }

    if (std::strcmp(type, PW_TYPE_INTERFACE_Metadata) == 0) {
        const std::string name = propOrEmpty(props, PW_KEY_METADATA_NAME);
        if (name != "default" && name != "settings") return;
        pw_metadata* meta = static_cast<pw_metadata*>(pw_registry_bind(
            st->registry, id, PW_TYPE_INTERFACE_Metadata,
            PW_VERSION_METADATA, 0));
        if (!meta) return;
        auto bound = std::make_unique<BoundMeta>();
        bound->owner = st;
        bound->name = name;
        bound->meta = meta;
        pw_metadata_add_listener(meta, &bound->listener, &metadataEvents(),
                                 bound.get());
        st->metas.push_back(std::move(bound));
        if (st->phase == EnumState::Phase::BindSync) {
            const int next = pw_core_sync(st->core, PW_ID_CORE, st->seq);
            if (next >= 0) st->seq = next;
        }
    }
}

bool queryPipeWireSnapshot(Snapshot& out, std::string& error) {
    error.clear();
    ensurePipeWireInit();
    EnumState st;
    st.loop = pw_main_loop_new(nullptr);
    if (!st.loop) {
        error = "pw_main_loop_new failed";
        return false;
    }
    st.context = pw_context_new(pw_main_loop_get_loop(st.loop), nullptr, 0);
    if (!st.context) {
        pw_main_loop_destroy(st.loop);
        error = "pw_context_new failed";
        return false;
    }
    st.core = pw_context_connect(st.context, nullptr, 0);
    if (!st.core) {
        pw_context_destroy(st.context);
        pw_main_loop_destroy(st.loop);
        error = "cannot connect to PipeWire server (is it running?)";
        return false;
    }

    spa_hook coreHook{};
    pw_core_events coreEvents{};
    coreEvents.version = PW_VERSION_CORE_EVENTS;
    coreEvents.done = &onCoreDone;
    pw_core_add_listener(st.core, &coreHook, &coreEvents, &st);

    st.registry = pw_core_get_registry(st.core, PW_VERSION_REGISTRY, 0);
    if (!st.registry) {
        spa_hook_remove(&coreHook);
        pw_core_disconnect(st.core);
        pw_context_destroy(st.context);
        pw_main_loop_destroy(st.loop);
        error = "pw_core_get_registry failed";
        return false;
    }

    spa_hook registryHook{};
    pw_registry_events registryEvents{};
    registryEvents.version = PW_VERSION_REGISTRY_EVENTS;
    registryEvents.global = &onRegistryGlobal;
    pw_registry_add_listener(st.registry, &registryHook, &registryEvents, &st);

    // Bound the enumeration: the UI thread must never freeze forever if the
    // PipeWire daemon/session manager is busy, restarting, or stuck while a
    // device is being reconfigured.
    struct spa_source* timer = pw_loop_add_timer(
        pw_main_loop_get_loop(st.loop), &onSnapshotTimeout, &st);
    if (timer) {
        struct timespec value {};
        value.tv_nsec = 500 * 1000 * 1000;  // 500 ms
        struct timespec interval {};
        pw_loop_update_timer(pw_main_loop_get_loop(st.loop), timer, &value,
                             &interval, false);
    }

    st.seq = pw_core_sync(st.core, PW_ID_CORE, 0);
    if (st.seq < 0) {
        finishEnumerationWithError(st, "pw_core_sync failed");
    }
    if (st.failure.empty()) {
        pw_main_loop_run(st.loop);
    }
    if (timer) {
        pw_loop_destroy_source(pw_main_loop_get_loop(st.loop), timer);
    }

    spa_hook_remove(&registryHook);
    pw_proxy_destroy(reinterpret_cast<pw_proxy*>(st.registry));
    for (auto& meta : st.metas) {
        if (meta && meta->meta) {
            spa_hook_remove(&meta->listener);
            pw_proxy_destroy(reinterpret_cast<pw_proxy*>(meta->meta));
        }
    }
    for (auto& node : st.nodes) {
        if (node && node->node) {
            spa_hook_remove(&node->listener);
            pw_proxy_destroy(reinterpret_cast<pw_proxy*>(node->node));
        }
    }
    spa_hook_remove(&coreHook);
    pw_core_disconnect(st.core);
    pw_context_destroy(st.context);
    pw_main_loop_destroy(st.loop);

    if (!st.failure.empty()) {
        error = st.failure;
        return false;
    }
    if (st.timedOut || !st.completed) {
        error = "timed out while enumerating PipeWire devices";
        return false;
    }

    out.nodes.clear();
    out.nodes.reserve(st.nodeInfos.size());
    for (auto& entry : st.nodeInfos) {
        out.nodes.push_back(std::move(entry.second));
    }
    out.defaultSink = std::move(st.defaultSink);
    out.defaultSource = std::move(st.defaultSource);
    out.defaultRate = st.forceRate > 0 ? st.forceRate : st.clockRate;
    if (out.defaultRate < 8000 || out.defaultRate > 384000) {
        out.defaultRate = 48000;
    }
    storeSnapshotCache(out);
    return true;
}

std::string appStreamLabel(const NodeInfo& node) {
    if (!node.appName.empty() && !node.mediaName.empty() &&
        node.appName != node.mediaName) {
        return node.appName + " - " + node.mediaName;
    }
    if (!node.mediaName.empty()) return node.mediaName;
    if (!node.appName.empty()) return node.appName;
    if (!node.nodeDesc.empty()) return node.nodeDesc;
    if (!node.nodeName.empty()) return node.nodeName;
    return "Stream " + std::to_string(node.id);
}

std::vector<AudioDeviceInfo> buildDeviceList(const Snapshot& snap,
                                             bool applicationsOnly) {
    std::vector<AudioDeviceInfo> devices;
    if (applicationsOnly) {
        for (const auto& node : snap.nodes) {
            if (!node.isAppStream || node.ownStream) continue;
            AudioDeviceInfo dev;
            dev.id = encodeAppStreamId(node.id);
            dev.name = "app:" + std::to_string(node.id);
            dev.displayName = "App: " + appStreamLabel(node);
            dev.inputChannels = 2;
            dev.outputChannels = 0;
            dev.defaultSampleRate = static_cast<double>(snap.defaultRate);
            dev.sampleRates.push_back(static_cast<double>(snap.defaultRate));
            dev.isApplicationStream = true;
            devices.push_back(std::move(dev));
        }
        std::sort(devices.begin(), devices.end(),
                  [](const AudioDeviceInfo& a, const AudioDeviceInfo& b) {
                      return a.displayName < b.displayName;
                  });
        return devices;
    }

    // Resolve default output/input node ids (metadata names -> node ids),
    // falling back to the first usable node when metadata is missing.
    uint32_t defaultSinkId = 0;
    uint32_t defaultSourceId = 0;
    uint32_t defaultMonitorSinkId = 0;
    if (!snap.defaultSink.empty()) {
        for (const auto& node : snap.nodes) {
            if ((node.isSink || node.isDuplex) && !node.ownStream &&
                node.nodeName == snap.defaultSink) {
                defaultSinkId = node.id;
                break;
            }
        }
    }
    if (defaultSinkId == 0) {
        for (const auto& node : snap.nodes) {
            if ((node.isSink || node.isDuplex) && !node.ownStream) {
                defaultSinkId = node.id;
                break;
            }
        }
    }
    if (!snap.defaultSource.empty()) {
        for (const auto& node : snap.nodes) {
            if (node.isSource && !node.ownStream &&
                node.nodeName == snap.defaultSource) {
                defaultSourceId = node.id;
                break;
            }
        }
        if (defaultSourceId == 0) {
            for (const auto& node : snap.nodes) {
                if (node.isSink && !node.ownStream &&
                    node.nodeName == snap.defaultSource) {
                    defaultMonitorSinkId = node.id;
                    break;
                }
            }
        }
    }
    if (defaultSourceId == 0 && defaultMonitorSinkId == 0) {
        for (const auto& node : snap.nodes) {
            if (node.isSource && !node.ownStream) {
                defaultSourceId = node.id;
                break;
            }
        }
    }
    if (defaultSourceId == 0 && defaultMonitorSinkId == 0) {
        // No physical source: use the default sink monitor as default input.
        for (const auto& node : snap.nodes) {
            if (node.isSink && !node.ownStream &&
                node.id == defaultSinkId) {
                defaultMonitorSinkId = node.id;
                break;
            }
        }
        if (defaultMonitorSinkId == 0) {
            for (const auto& node : snap.nodes) {
                if (node.isSink && !node.ownStream) {
                    defaultMonitorSinkId = node.id;
                    break;
                }
            }
        }
    }

    for (const auto& node : snap.nodes) {
        if (node.ownStream) continue;
        if (node.isAppStream) {
            AudioDeviceInfo dev;
            dev.id = encodeAppStreamId(node.id);
            dev.name = "app:" + std::to_string(node.id);
            dev.displayName = "App: " + appStreamLabel(node);
            dev.inputChannels = 2;
            dev.outputChannels = 0;
            dev.defaultSampleRate = static_cast<double>(snap.defaultRate);
            dev.sampleRates.push_back(static_cast<double>(snap.defaultRate));
            dev.isApplicationStream = true;
            devices.push_back(std::move(dev));
            continue;
        }
        if (node.isDuplex) {
            AudioDeviceInfo dev;
            dev.id = static_cast<int>(node.id);
            dev.name = node.nodeName;
            dev.displayName = node.description;
            dev.inputChannels = node.channels;
            dev.outputChannels = node.channels;
            dev.defaultSampleRate = static_cast<double>(snap.defaultRate);
            dev.sampleRates.push_back(static_cast<double>(snap.defaultRate));
            dev.isDefaultOutput = node.id == defaultSinkId;
            dev.isDefaultInput =
                node.id == defaultSourceId && defaultSourceId != 0;
            devices.push_back(std::move(dev));
            continue;
        }
        if (node.isSink) {
            AudioDeviceInfo dev;
            dev.id = static_cast<int>(node.id);
            dev.name = node.nodeName;
            dev.displayName = node.description;
            dev.inputChannels = 0;
            dev.outputChannels = node.channels;
            dev.defaultSampleRate = static_cast<double>(snap.defaultRate);
            dev.sampleRates.push_back(static_cast<double>(snap.defaultRate));
            dev.isDefaultOutput = node.id == defaultSinkId;
            devices.push_back(std::move(dev));
            continue;
        }
        if (node.isSource) {
            AudioDeviceInfo dev;
            dev.id = static_cast<int>(node.id);
            dev.name = node.nodeName;
            dev.displayName = node.description;
            dev.inputChannels = node.channels;
            dev.outputChannels = 0;
            dev.defaultSampleRate = static_cast<double>(snap.defaultRate);
            dev.sampleRates.push_back(static_cast<double>(snap.defaultRate));
            dev.isDefaultInput = node.id == defaultSourceId;
            devices.push_back(std::move(dev));
            continue;
        }
    }

    // Expose sink monitor ports as capture inputs ("<sink> (monitor)").
    if (!applicationsOnly) {
        for (const auto& node : snap.nodes) {
            if (node.ownStream || (!node.isSink && !node.isDuplex)) continue;
            AudioDeviceInfo dev;
            dev.id = encodeMonitorStreamId(node.id);
            dev.name = "monitor:" + node.nodeName;
            dev.displayName = node.description + " (monitor)";
            dev.inputChannels = node.channels;
            dev.outputChannels = 0;
            dev.defaultSampleRate = static_cast<double>(snap.defaultRate);
            dev.sampleRates.push_back(static_cast<double>(snap.defaultRate));
            dev.isDefaultInput = node.id == defaultMonitorSinkId;
            devices.push_back(std::move(dev));
        }
    }

    std::sort(devices.begin(), devices.end(),
              [](const AudioDeviceInfo& a, const AudioDeviceInfo& b) {
                  if (a.displayName != b.displayName) {
                      return a.displayName < b.displayName;
                  }
                  return a.id < b.id;
              });
    return devices;
}

const NodeInfo* findNodeById(const Snapshot& snap, uint32_t id) {
    for (const auto& node : snap.nodes) {
        if (node.id == id) return &node;
    }
    return nullptr;
}

const NodeInfo* findDefaultSinkNode(const Snapshot& snap) {
    if (!snap.defaultSink.empty()) {
        for (const auto& node : snap.nodes) {
            if ((node.isSink || node.isDuplex) && !node.ownStream &&
                node.nodeName == snap.defaultSink) {
                return &node;
            }
        }
    }
    for (const auto& node : snap.nodes) {
        if ((node.isSink || node.isDuplex) && !node.ownStream) return &node;
    }
    return nullptr;
}

const NodeInfo* findDefaultSourceNode(const Snapshot& snap,
                                      bool& monitorOut) {
    monitorOut = false;
    if (!snap.defaultSource.empty()) {
        for (const auto& node : snap.nodes) {
            if (node.isSource && !node.ownStream &&
                node.nodeName == snap.defaultSource) {
                return &node;
            }
        }
        for (const auto& node : snap.nodes) {
            if (node.isSink && !node.ownStream &&
                node.nodeName == snap.defaultSource) {
                monitorOut = true;
                return &node;
            }
        }
    }
    for (const auto& node : snap.nodes) {
        if (node.isSource && !node.ownStream) return &node;
    }
    const NodeInfo* sink = findDefaultSinkNode(snap);
    if (sink) {
        monitorOut = true;
        return sink;
    }
    return nullptr;
}

std::string targetObjectForNode(const NodeInfo& node) {
    if (!node.nodeName.empty()) return node.nodeName;
    if (!node.serial.empty()) return node.serial;
    return std::to_string(node.id);
}

} // namespace

// ---------------------------------------------------------------------------
// Stream implementation
// ---------------------------------------------------------------------------

struct PipeWireBackend::Impl {
    explicit Impl(bool appsOnly) : applicationsOnly(appsOnly) {}

    bool applicationsOnly = false;
    pw_thread_loop* loop = nullptr;
    pw_context* context = nullptr;
    pw_core* core = nullptr;
    pw_stream* stream = nullptr;
    spa_hook streamListener{};
    AudioProcessCallback callback;
    AudioStreamConfig config;
    bool streamOpen = false;
    bool streamRunning = false;
    bool isOutput = false;
    unsigned int requestedRate = 48000;
    unsigned int streamChannels = 0;
    unsigned int outputMapFirst = 0;
    bool outputScatter = false;
    unsigned int inputPackFirst = 0;
    unsigned int inputPackChannels = 0;
    bool inputPack = false;
    std::vector<float> scratch;
    std::string modeName;

    std::atomic<unsigned int> actualSampleRate{0};
    std::atomic<unsigned int> actualBufferFrames{0};
    std::atomic<unsigned int> negotiatedRate{0};
    std::atomic<unsigned int> negotiatedChannels{0};
    std::atomic<unsigned int> callbackRate{0};
    std::atomic<unsigned int> callbackChannels{0};
    std::atomic<unsigned int> lastBufferFrames{0};
    std::atomic<double> latencyMs{0.0};
    std::atomic<bool> callbackEnabled{false};
    std::atomic<int> activeCallbacks{0};

    static constexpr unsigned int kChunkFrames = 512;

    void waitActiveCallbacks() {
        // Deliberate teardown barrier: detachCallbackInternal() clears
        // callbackEnabled before calling this, so no new user callback can
        // start. We wait until every in-flight process callback has returned
        // before clearing callback/destroying the stream. A bounded timeout
        // that continued teardown would let an in-flight callback observe a
        // destroyed callback target (use-after-free).
        int spins = 0;
        while (activeCallbacks.load(std::memory_order_acquire) > 0) {
            if (++spins < 1000) {
                std::this_thread::yield();
            } else {
                std::this_thread::sleep_for(std::chrono::microseconds(100));
            }
        }
    }

    void detachCallbackInternal() {
        callbackEnabled.store(false, std::memory_order_release);
        waitActiveCallbacks();
        callback = nullptr;
    }

    void resetAtomicState() {
        negotiatedRate.store(0, std::memory_order_release);
        negotiatedChannels.store(0, std::memory_order_release);
        callbackRate.store(0, std::memory_order_release);
        callbackChannels.store(0, std::memory_order_release);
        lastBufferFrames.store(0, std::memory_order_release);
        latencyMs.store(0.0, std::memory_order_release);
    }

    void destroyPipelineLocked() {
        if (stream) {
            spa_hook_remove(&streamListener);
            pw_stream_destroy(stream);
            stream = nullptr;
        }
        streamListener = {};
        if (core) {
            pw_core_disconnect(core);
            core = nullptr;
        }
        if (context) {
            pw_context_destroy(context);
            context = nullptr;
        }
    }

    static void updateLatency(Impl& self) {
        // pw_stream_get_time_n() is documented RT-safe in libpipewire and is
        // read from the process callback.
        pw_time t{};
        if (pw_stream_get_time_n(self.stream, &t, sizeof(t)) != 0) return;
        if (t.rate.num == 0 || t.rate.denom == 0) return;
        double seconds = 0.0;
        // pw_time.delay (like ticks) is in the graph clock domain given by
        // t.rate (normally 1/graph sample rate).
        if (t.delay > 0) {
            seconds = static_cast<double>(t.delay) *
                      static_cast<double>(t.rate.num) /
                      static_cast<double>(t.rate.denom);
        }
        // pw_time.queued sums our pw_buffer.size values and pw_time.buffered
        // counts resampler frames. Both are in the stream buffer format
        // domain (frames at the negotiated client format rate), not in the
        // graph domain t.rate. Convert them with the negotiated client rate,
        // falling back to the requested rate before format negotiation.
        const double queuedFrames =
            static_cast<double>(t.queued) + static_cast<double>(t.buffered);
        const unsigned int negotiated =
            self.negotiatedRate.load(std::memory_order_acquire);
        const unsigned int effectiveRate =
            negotiated > 0 ? negotiated : self.requestedRate;
        const double streamRate =
            effectiveRate > 0 ? static_cast<double>(effectiveRate) : 48000.0;
        if (queuedFrames > 0.0 && streamRate > 0.0) {
            seconds += queuedFrames / streamRate;
        }
        if (!std::isfinite(seconds) || seconds < 0.0 || seconds > 10.0) return;
        self.latencyMs.store(seconds * 1000.0, std::memory_order_relaxed);
    }

    static void onProcess(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (!self || !self->stream) return;
        self->activeCallbacks.fetch_add(1, std::memory_order_acq_rel);
        const bool enabled =
            self->callbackEnabled.load(std::memory_order_acquire) &&
            static_cast<bool>(self->callback);
        pw_buffer* buffer = nullptr;
        while ((buffer = pw_stream_dequeue_buffer(self->stream)) != nullptr) {
            if (buffer->buffer && buffer->buffer->n_datas > 0) {
                spa_data& d = buffer->buffer->datas[0];
                if (d.data) {
                    if (self->isOutput) {
                        // PipeWire buffers are interleaved at the fixed client
                        // stream width (streamChannels). The engine callback
                        // produces config.outputChannels channels; when
                        // outputScatter is enabled, render into scratch and
                        // copy that window to outputMapFirst in the stream
                        // buffer. frame count comes from the buffer/requested
                        // quantum, not from the requested bufferFrames value.
                        const unsigned int channels =
                            self->streamChannels > 0 ? self->streamChannels : 1;
                        const unsigned int stride =
                            channels * static_cast<unsigned int>(sizeof(float));
                        const unsigned int maxFrames =
                            stride > 0 ? d.maxsize / stride : 0;
                        unsigned int frames = 0;
                        if (buffer->requested > 0) {
                            frames = std::min<unsigned int>(
                                static_cast<unsigned int>(buffer->requested),
                                maxFrames);
                        } else {
                            frames = maxFrames;
                        }
                        float* out = static_cast<float*>(d.data);
                        if (frames > 0) {
                            std::fill(out, out + static_cast<std::size_t>(frames) *
                                                     channels,
                                      0.0f);
                            if (enabled) {
                                const unsigned int outCh =
                                    self->config.outputChannels;
                                if (!self->outputScatter) {
                                    try {
                                        self->callback(out, nullptr, frames);
                                    } catch (...) {
                                    }
                                } else {
                                    unsigned int done = 0;
                                    float* scratch = self->scratch.data();
                                    while (done < frames) {
                                        const unsigned int n = std::min(
                                            kChunkFrames, frames - done);
                                        std::fill(
                                            scratch,
                                            scratch +
                                                static_cast<std::size_t>(n) *
                                                    outCh,
                                            0.0f);
                                        try {
                                            self->callback(scratch, nullptr, n);
                                        } catch (...) {
                                        }
                                        for (unsigned int i = 0; i < n; ++i) {
                                            const float* src =
                                                scratch +
                                                static_cast<std::size_t>(i) *
                                                    outCh;
                                            float* dst =
                                                out +
                                                static_cast<std::size_t>(
                                                    done + i) *
                                                    channels;
                                            for (unsigned int c = 0; c < outCh;
                                                 ++c) {
                                                const unsigned int dc =
                                                    self->outputMapFirst + c;
                                                if (dc < channels) {
                                                    dst[dc] = src[c];
                                                }
                                            }
                                        }
                                        done += n;
                                    }
                                }
                            }
                            if (d.chunk) {
                                d.chunk->offset = 0;
                                d.chunk->stride =
                                    static_cast<int32_t>(stride);
                                d.chunk->size = frames * stride;
                            }
                            buffer->size = frames;
                            const unsigned int rate =
                                self->negotiatedRate.load(
                                    std::memory_order_acquire) > 0
                                    ? self->negotiatedRate.load(
                                          std::memory_order_acquire)
                                    : self->requestedRate;
                            self->lastBufferFrames.store(
                                frames, std::memory_order_relaxed);
                            self->callbackRate.store(
                                rate, std::memory_order_release);
                            self->callbackChannels.store(
                                channels, std::memory_order_release);
                            updateLatency(*self);
                        } else if (d.chunk) {
                            d.chunk->offset = 0;
                            d.chunk->stride =
                                static_cast<int32_t>(stride);
                            d.chunk->size = 0;
                            buffer->size = 0;
                        }
                    } else {
                        // Capture uses the negotiated client format. PipeWire
                        // may call process with a variable frame count (graph
                        // quantum); those frames are still at the negotiated
                        // sample rate exposed by sampleRate(), not at a
                        // guessed rate derived from bufferFrames. The engine
                        // consumes the frame count it is given and timestamps
                        // capture in seconds using sampleRate().
                        unsigned int channels =
                            self->negotiatedChannels.load(
                                std::memory_order_acquire);
                        if (channels == 0) channels = self->streamChannels;
                        if (channels == 0) channels = 1;
                        const unsigned int rate =
                            self->negotiatedRate.load(
                                std::memory_order_acquire) > 0
                                ? self->negotiatedRate.load(
                                      std::memory_order_acquire)
                                : self->requestedRate;
                        const std::size_t packedStride =
                            static_cast<std::size_t>(channels) * sizeof(float);
                        std::uint32_t byteSize =
                            d.chunk ? d.chunk->size : 0;
                        const std::uint8_t* base =
                            static_cast<const std::uint8_t*>(d.data);
                        if (d.chunk) {
                            if (d.maxsize > 0) {
                                if (d.chunk->offset > d.maxsize) {
                                    byteSize = 0;
                                } else {
                                    const std::uint32_t avail =
                                        d.maxsize - d.chunk->offset;
                                    if (byteSize > avail) byteSize = avail;
                                }
                            }
                            base += d.chunk->offset;
                        }
                        const unsigned int frames =
                            packedStride > 0
                                ? static_cast<unsigned int>(
                                      byteSize / packedStride)
                                : 0;
                        if (frames > 0 && enabled) {
                            const float* in =
                                reinterpret_cast<const float*>(base);
                            updateLatency(*self);
                            self->lastBufferFrames.store(
                                frames, std::memory_order_relaxed);
                            self->callbackRate.store(
                                rate, std::memory_order_release);
                            if (!self->inputPack) {
                                self->callbackChannels.store(
                                    channels, std::memory_order_release);
                                try {
                                    self->callback(nullptr, in, frames);
                                } catch (...) {
                                }
                            } else {
                                const unsigned int outCh =
                                    self->inputPackChannels;
                                const unsigned int first =
                                    self->inputPackFirst;
                                self->callbackChannels.store(
                                    outCh, std::memory_order_release);
                                unsigned int done = 0;
                                float* scratch = self->scratch.data();
                                while (done < frames) {
                                    const unsigned int n = std::min(
                                        kChunkFrames, frames - done);
                                    const float* src =
                                        in +
                                        static_cast<std::size_t>(done) *
                                            channels;
                                    for (unsigned int i = 0; i < n; ++i) {
                                        for (unsigned int c = 0; c < outCh;
                                             ++c) {
                                            const unsigned int sc = first + c;
                                            scratch[static_cast<std::size_t>(
                                                        i) *
                                                        outCh +
                                                    c] =
                                                sc < channels
                                                    ? src[static_cast<std::size_t>(
                                                          i) *
                                                              channels +
                                                      sc]
                                                    : 0.0f;
                                        }
                                    }
                                    try {
                                        self->callback(nullptr, scratch, n);
                                    } catch (...) {
                                    }
                                    done += n;
                                }
                            }
                        }
                    }
                }
            }
            pw_stream_queue_buffer(self->stream, buffer);
        }
        self->activeCallbacks.fetch_sub(1, std::memory_order_release);
    }

    static void onParamChanged(void* data, uint32_t id,
                               const spa_pod* param) {
        auto* self = static_cast<Impl*>(data);
        if (!self || id != SPA_PARAM_Format || !param) return;
        spa_audio_info_raw info{};
        if (spa_format_audio_raw_parse(param, &info) < 0) return;
        // EnumFormat advertises one fixed client format (rate and channel
        // count). The stream adapter converts between that client format and
        // the graph format, so the negotiated client rate/channels reported
        // here are what the process callback buffers use. Input processing
        // reads negotiatedChannels for its stride; output keeps the fixed
        // interleaved layout computed at open time (streamChannels,
        // outputMapFirst, scratch) because the client format was constrained
        // to that layout.
        if (info.rate > 0) {
            self->negotiatedRate.store(info.rate, std::memory_order_release);
            self->actualSampleRate.store(info.rate, std::memory_order_release);
        }
        if (info.channels > 0) {
            self->negotiatedChannels.store(info.channels,
                                           std::memory_order_release);
        }
    }

    static void onStateChanged(void* data, pw_stream_state oldState,
                               pw_stream_state state, const char* error) {
        auto* self = static_cast<Impl*>(data);
        if (!self) return;
        // Only log errors/transitions here: this event is not the RT path.
        if (state == PW_STREAM_STATE_ERROR) {
            debugLog(std::string("PipeWireBackend(") + self->modeName +
                     ") stream ERROR: " + (error && *error ? error : "?"));
        } else if (state == PW_STREAM_STATE_STREAMING ||
                   oldState == PW_STREAM_STATE_STREAMING) {
            char line[128];
            std::snprintf(line, sizeof(line),
                          "PipeWireBackend(%s) stream %s -> %s",
                          self->modeName.c_str(),
                          pw_stream_state_as_string(oldState),
                          pw_stream_state_as_string(state));
            debugLog(line);
        }
    }

    static const pw_stream_events& events() {
        static const pw_stream_events ev = []() {
            pw_stream_events e{};
            e.version = PW_VERSION_STREAM_EVENTS;
            e.process = &Impl::onProcess;
            e.param_changed = &Impl::onParamChanged;
            e.state_changed = &Impl::onStateChanged;
            return e;
        }();
        return ev;
    }
};

// ---------------------------------------------------------------------------
// PipeWireBackend public interface
// ---------------------------------------------------------------------------

PipeWireBackend::PipeWireBackend(bool applicationsOnly)
    : impl_(std::make_unique<Impl>(applicationsOnly)) {}

PipeWireBackend::~PipeWireBackend() {
    detachCallback();
    stopStream();
    closeStream();
}

std::string PipeWireBackend::name() const {
    return impl_->applicationsOnly ? "pipewire-app" : "pipewire";
}

std::vector<AudioDeviceInfo> PipeWireBackend::listDevices(std::string& error) {
    error.clear();
    Snapshot snapshot;
    std::string snapshotError;
    if (!queryPipeWireSnapshot(snapshot, snapshotError)) {
        error = "PipeWire: " + snapshotError;
        return {};
    }
    return buildDeviceList(snapshot, impl_->applicationsOnly);
}

bool PipeWireBackend::openStream(const AudioStreamConfig& config,
                                 AudioProcessCallback callback,
                                 std::string& error) {
    error.clear();
    Impl& self = *impl_;

    if (self.streamOpen || self.streamRunning || self.stream) {
        closeStream();
    }

    const bool wantOutput = config.outputChannels > 0;
    const bool wantInput = config.inputChannels > 0;
    if (wantOutput == wantInput) {
        error = wantOutput
                    ? "pipewire backend uses separate one-direction streams "
                      "(output and capture are opened independently)"
                    : "stream must request at least one input or output "
                      "channel";
        return false;
    }

    Snapshot snapshot;
    bool fromCache = loadSnapshotCache(snapshot);
    if (!fromCache) {
        std::string snapshotError;
        if (!queryPipeWireSnapshot(snapshot, snapshotError)) {
            error = "PipeWire: " + snapshotError;
            return false;
        }
    }

    const NodeInfo* target = nullptr;
    bool targetIsMonitor = false;
    bool targetIsApp = false;
    bool captureSink = false;

    auto resolveTarget = [&](const Snapshot& snap, const NodeInfo*& outTarget,
                             bool& outIsMonitor, bool& outIsApp,
                             bool& outCaptureSink,
                             std::string& resolveError) -> bool {
        outTarget = nullptr;
        outIsMonitor = false;
        outIsApp = false;
        outCaptureSink = false;
        if (wantOutput) {
            if (config.outputDeviceId == kDefaultDevice) {
                outTarget = findDefaultSinkNode(snap);
                if (!outTarget) {
                    resolveError = "PipeWire: no output sink available";
                    return false;
                }
            } else if (config.outputDeviceId > 0) {
                outTarget = findNodeById(
                    snap, static_cast<uint32_t>(config.outputDeviceId));
                if (!outTarget ||
                    (!outTarget->isSink && !outTarget->isDuplex) ||
                    outTarget->ownStream) {
                    resolveError = "PipeWire: output node " +
                                   std::to_string(config.outputDeviceId) +
                                   " not found";
                    return false;
                }
            } else {
                resolveError = "PipeWire: invalid output device id " +
                               std::to_string(config.outputDeviceId);
                return false;
            }
        } else {
            if (config.inputDeviceId == kDefaultDevice) {
                outTarget = findDefaultSourceNode(snap, outIsMonitor);
                if (!outTarget) {
                    resolveError = "PipeWire: no input source available";
                    return false;
                }
                outCaptureSink = outIsMonitor;
            } else if (isAppStreamId(config.inputDeviceId)) {
                const uint32_t nodeId =
                    decodeAppStreamId(config.inputDeviceId);
                outTarget = findNodeById(snap, nodeId);
                if (!outTarget || !outTarget->isAppStream ||
                    outTarget->ownStream) {
                    resolveError = "PipeWire: application stream " +
                                   std::to_string(nodeId) + " not found";
                    return false;
                }
                outIsApp = true;
            } else if (isMonitorStreamId(config.inputDeviceId)) {
                const uint32_t nodeId =
                    decodeMonitorStreamId(config.inputDeviceId);
                outTarget = findNodeById(snap, nodeId);
                if (!outTarget ||
                    (!outTarget->isSink && !outTarget->isDuplex) ||
                    outTarget->ownStream) {
                    resolveError = "PipeWire: monitor stream " +
                                   std::to_string(nodeId) + " not found";
                    return false;
                }
                outIsMonitor = true;
                outCaptureSink = true;
            } else if (config.inputDeviceId > 0) {
                outTarget = findNodeById(
                    snap, static_cast<uint32_t>(config.inputDeviceId));
                if (!outTarget ||
                    (!outTarget->isSource && !outTarget->isDuplex) ||
                    outTarget->ownStream) {
                    resolveError = "PipeWire: input node " +
                                   std::to_string(config.inputDeviceId) +
                                   " not found";
                    return false;
                }
            } else {
                resolveError = "PipeWire: invalid input device id " +
                               std::to_string(config.inputDeviceId);
                return false;
            }
        }
        return true;
    };

    std::string resolveError;
    if (!resolveTarget(snapshot, target, targetIsMonitor, targetIsApp,
                       captureSink, resolveError)) {
        if (fromCache) {
            // Cache may be stale (app stream just appeared, node replaced);
            // confirm with one bounded live query before failing.
            Snapshot fresh;
            std::string freshError;
            if (!queryPipeWireSnapshot(fresh, freshError)) {
                error = resolveError + " (PipeWire query: " + freshError + ")";
                return false;
            }
            snapshot = std::move(fresh);
            fromCache = false;
            if (!resolveTarget(snapshot, target, targetIsMonitor,
                               targetIsApp, captureSink, resolveError)) {
                error = resolveError;
                return false;
            }
        } else {
            error = resolveError;
            return false;
        }
    }

    const unsigned int requestedRate =
        config.sampleRate > 0 ? config.sampleRate : 48000;
    const unsigned int requestedBuffer = std::max(1u, config.bufferFrames);

    unsigned int streamChannels = 0;
    std::vector<uint32_t> streamPositions;
    bool outputScatter = false;
    unsigned int outputMapFirst = 0;
    bool inputPack = false;
    unsigned int inputPackFirst = 0;
    unsigned int inputPackChannels = 0;

    // Channel layout model:
    // - streamChannels is the interleaved client format exchanged with
    //   PipeWire (bounded by min(device channels, SPA_AUDIO_MAX_CHANNELS)).
    // - config.outputChannels/config.inputChannels are the engine callback
    //   widths (2 for stereo output; full device width or requested pair for
    //   capture).
    // - outputScatter maps the callback pair to outputFirstChannel inside
    //   the wider device layout; inputPack extracts requested channels from
    //   the device layout into a compact callback buffer.
    // The scatter/pack scratch below is deliberately sized with the callback
    // width, not with streamChannels; copy loops bound the stream index
    // against `channels` before writing.
    if (wantOutput) {
        const unsigned int outCh = config.outputChannels;
        const unsigned int first = config.outputFirstChannel;
        const unsigned int devCh =
            target ? std::min<unsigned int>(target->channels,
                                            SPA_AUDIO_MAX_CHANNELS)
                   : outCh;
        const auto devPos = target ? target->positions
                                   : std::vector<uint32_t>{};
        const bool haveDevicePositions = devPos.size() == devCh;
        if (first >= devCh) {
            error = "PipeWire: output channel pair out of range (device has " +
                    std::to_string(devCh) + " channels, requested first=" +
                    std::to_string(first) + " count=" +
                    std::to_string(outCh) + ")";
            return false;
        }
        if (devCh == outCh && first == 0) {
            // Plain stereo device: direct passthrough.
            streamChannels = outCh;
            streamPositions = haveDevicePositions
                                  ? devPos
                                  : fallbackPositionsForChannels(outCh);
        } else {
            // Multichannel device: keep the full device channel layout linked
            // (reliable on all session managers) and scatter the engine's
            // stereo pair into the selected channel offset in the callback.
            streamChannels = devCh;
            streamPositions = devPos;
            outputScatter = true;
            outputMapFirst = first;
        }
        if (streamChannels == 0) streamChannels = outCh;
        if (streamChannels == outCh && first == 0) outputScatter = false;
    } else {
        const unsigned int reqCh = config.inputChannels;
        const unsigned int first = config.inputFirstChannel;
        const unsigned int devCh =
            target ? std::min<unsigned int>(target->channels,
                                            SPA_AUDIO_MAX_CHANNELS)
                   : reqCh;
        const auto devPos = target ? target->positions
                                   : std::vector<uint32_t>{};
        const bool haveDevicePositions = devPos.size() == devCh;

        if (targetIsApp) {
            streamChannels = reqCh;
            if (haveDevicePositions && reqCh <= devCh) {
                streamPositions.assign(devPos.begin(), devPos.begin() + reqCh);
            } else {
                streamPositions = fallbackPositionsForChannels(reqCh);
            }
        } else {
            if (first >= devCh || first + reqCh > devCh) {
                error = "PipeWire: input channel range out of range (device "
                        "has " +
                        std::to_string(devCh) + " channels, requested first=" +
                        std::to_string(first) + " count=" +
                        std::to_string(reqCh) + ")";
                return false;
            }
            if (first == 0 && reqCh >= devCh) {
                streamChannels = devCh;
                if (haveDevicePositions) {
                    streamPositions = devPos;
                } else {
                    streamPositions = fallbackPositionsForChannels(devCh);
                }
            } else {
                // Subset request (inputFirstChannel/pair fallback): keep the
                // full device stream linked and pack the requested channels
                // into a compact callback buffer. This does not rely on
                // partial channel-position linking.
                streamChannels = devCh;
                streamPositions = devPos;
                inputPack = true;
                inputPackFirst = first;
                inputPackChannels = reqCh;
            }
        }
        if (streamChannels == 0) streamChannels = std::max(1u, reqCh);
    }

    self.config = config;
    self.callback = std::move(callback);
    self.isOutput = wantOutput;
    self.requestedRate = requestedRate;
    self.streamChannels = streamChannels;
    self.outputMapFirst = outputMapFirst;
    self.outputScatter = outputScatter;
    self.inputPack = inputPack;
    self.inputPackFirst = inputPackFirst;
    self.inputPackChannels = inputPackChannels;
    self.modeName = wantOutput ? "output" : (targetIsApp ? "app-capture"
                                                         : "input");
    self.callbackEnabled.store(true, std::memory_order_release);
    self.activeCallbacks.store(0, std::memory_order_release);
    self.actualSampleRate.store(requestedRate, std::memory_order_release);
    self.actualBufferFrames.store(requestedBuffer, std::memory_order_release);
    self.negotiatedRate.store(0, std::memory_order_release);
    self.negotiatedChannels.store(0, std::memory_order_release);
    self.callbackRate.store(0, std::memory_order_release);
    self.callbackChannels.store(0, std::memory_order_release);
    self.lastBufferFrames.store(0, std::memory_order_release);
    const double fallbackLatency =
        requestedRate > 0
            ? static_cast<double>(requestedBuffer) * 1000.0 /
                  static_cast<double>(requestedRate)
            : 0.0;
    self.latencyMs.store(fallbackLatency, std::memory_order_release);
    // Scratch holds interleaved callback-width frames (config.outputChannels
    // for scatter output, inputPackChannels for packed input). It is
    // preallocated on the UI thread; the audio callback only fills/copies it.
    // The stream layout may have more channels (streamChannels), which is why
    // scatter/pack loops perform explicit bounds checks.
    self.scratch.clear();
    if (wantOutput && outputScatter) {
        self.scratch.assign(
            static_cast<std::size_t>(Impl::kChunkFrames) *
                config.outputChannels,
            0.0f);
    } else if (wantInput && inputPack) {
        self.scratch.assign(
            static_cast<std::size_t>(Impl::kChunkFrames) * inputPackChannels,
            0.0f);
    }

    ensurePipeWireInit();
    self.loop = pw_thread_loop_new("pulselooper-audio", nullptr);
    if (!self.loop) {
        error = "PipeWire: pw_thread_loop_new failed";
        self.callbackEnabled.store(false);
        self.callback = nullptr;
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
        error = "PipeWire: pw_context_new failed";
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
        error = "PipeWire: cannot connect to server (is it running?)";
        return false;
    }

    // Request the node latency as a node property before connecting. This is
    // the libpipewire mechanism for stream latency: there is no separate
    // post-connect "update timing params" call (pw_stream_get_time_n() only
    // reads timing back). The graph may still run a different quantum/frame
    // count per process callback depending on the device and other nodes;
    // callbacks handle the frame count they receive at the negotiated rate.
    char latencyStr[64];
    std::snprintf(latencyStr, sizeof(latencyStr), "%u/%u", requestedBuffer,
                  requestedRate);
    const char* nodeName =
        wantOutput ? "pulselooper-output" : "pulselooper-input";
    const char* nodeDescription =
        wantOutput ? "PulseLooper Playback" : "PulseLooper Capture";
    const char* mediaCategory = wantOutput ? "Playback" : "Capture";
    pw_properties* props = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Audio",
        PW_KEY_MEDIA_CATEGORY, mediaCategory,
        PW_KEY_MEDIA_ROLE, "DSP",
        PW_KEY_APP_NAME, "PulseLooper",
        PW_KEY_NODE_NAME, nodeName,
        PW_KEY_NODE_DESCRIPTION, nodeDescription,
        PW_KEY_MEDIA_NAME, nodeDescription,
        PW_KEY_NODE_LATENCY, latencyStr,
        nullptr);
    if (!props) {
        self.destroyPipelineLocked();
        pw_thread_loop_unlock(self.loop);
        pw_thread_loop_destroy(self.loop);
        self.loop = nullptr;
        self.callbackEnabled.store(false);
        self.callback = nullptr;
        error = "PipeWire: pw_properties_new failed";
        return false;
    }
    if (target) {
        const std::string targetObject = targetObjectForNode(*target);
        if (!targetObject.empty()) {
            pw_properties_set(props, PW_KEY_TARGET_OBJECT,
                              targetObject.c_str());
        }
    }
    if (captureSink) {
        pw_properties_set(props, PW_KEY_STREAM_CAPTURE_SINK, "true");
    }
    self.stream =
        pw_stream_new(self.core, nodeDescription, props); // takes props
    if (!self.stream) {
        self.destroyPipelineLocked();
        pw_thread_loop_unlock(self.loop);
        pw_thread_loop_destroy(self.loop);
        self.loop = nullptr;
        self.callbackEnabled.store(false);
        self.callback = nullptr;
        error = "PipeWire: pw_stream_new failed";
        return false;
    }
    self.streamListener = {};
    pw_stream_add_listener(self.stream, &self.streamListener, &Impl::events(),
                           &self);

    // Raw audio format pod: fixed header plus at most
    // SPA_AUDIO_MAX_CHANNELS (64) 4-byte position values (~256 bytes plus
    // small overhead), well under 1024 bytes. positionsUsableForStream()
    // rejects mismatched/AUX position lists before info.position is filled.
    std::uint8_t podBuffer[1024];
    spa_pod_builder builder = SPA_POD_BUILDER_INIT(podBuffer, sizeof(podBuffer));
    spa_audio_info_raw info{};
    info.format = SPA_AUDIO_FORMAT_F32_LE;
    info.rate = requestedRate;
    info.channels = streamChannels;
    if (positionsUsableForStream(streamPositions, streamChannels)) {
        for (unsigned int i = 0; i < streamChannels; ++i) {
            info.position[i] = streamPositions[i];
        }
        streamPositions.resize(streamChannels);
    } else {
        // Also avoid sending explicit AUX positions (see helper above).
        streamPositions.clear();
        info.flags |= SPA_AUDIO_FLAG_UNPOSITIONED;
    }
    const spa_pod* params[1] = {
        spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &info)};
    const pw_stream_flags flags = static_cast<pw_stream_flags>(
        PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS |
        PW_STREAM_FLAG_RT_PROCESS);
    const int res = pw_stream_connect(
        self.stream, wantOutput ? PW_DIRECTION_OUTPUT : PW_DIRECTION_INPUT,
        PW_ID_ANY, flags, params, 1);
    if (res < 0) {
        self.destroyPipelineLocked();
        pw_thread_loop_unlock(self.loop);
        pw_thread_loop_destroy(self.loop);
        self.loop = nullptr;
        self.callbackEnabled.store(false);
        self.callback = nullptr;
        error = std::string("PipeWire: pw_stream_connect failed: ") +
                spa_strerror(res);
        return false;
    }
    pw_thread_loop_unlock(self.loop);

    self.streamOpen = true;
    self.streamRunning = false;

    const NodeInfo* targetForLog = target;
    debugLog("PipeWireBackend open ok: mode=" + self.modeName +
             " target=" +
             (targetForLog ? targetForLog->nodeName : std::string("?")) +
             " targetCh=" +
             std::to_string(targetForLog ? targetForLog->channels : 0) +
             " streamCh=" + std::to_string(streamChannels) +
             " outCh=" + std::to_string(config.outputChannels) +
             " reqCh=" + std::to_string(config.inputChannels) +
             " first=" +
             std::to_string(wantOutput ? config.outputFirstChannel
                                       : config.inputFirstChannel) +
             " outScatter=" + (outputScatter ? "1" : "0") +
             " inPack=" + (inputPack ? "1" : "0") +
             " captureSink=" + (captureSink ? "1" : "0") +
             " rate=" + std::to_string(requestedRate) +
             " buf=" + std::to_string(requestedBuffer) +
             " positions=" + std::to_string(streamPositions.size()));
    return true;
}

void PipeWireBackend::startStream() {
    Impl& self = *impl_;
    if (!self.stream || !self.streamOpen || self.streamRunning) return;
    pw_thread_loop_lock(self.loop);
    const int res = pw_stream_set_active(self.stream, true);
    pw_thread_loop_unlock(self.loop);
    if (res < 0) {
        debugLog(std::string("PipeWireBackend start failed: ") +
                 spa_strerror(res));
        return;
    }
    const int started = pw_thread_loop_start(self.loop);
    if (started < 0) {
        debugLog(std::string("PipeWireBackend thread_loop_start failed: ") +
                 spa_strerror(started));
        // Roll back the activation: otherwise the stream stays active on the
        // server while streamRunning is false and no loop thread drains it.
        pw_thread_loop_lock(self.loop);
        pw_stream_set_active(self.stream, false);
        pw_thread_loop_unlock(self.loop);
        return;
    }
    self.streamRunning = true;
}

void PipeWireBackend::stopStream() {
    Impl& self = *impl_;
    if (!self.loop || !self.stream || !self.streamOpen || !self.streamRunning) {
        return;
    }
    pw_thread_loop_lock(self.loop);
    pw_stream_set_active(self.stream, false);
    pw_thread_loop_unlock(self.loop);
    pw_thread_loop_stop(self.loop);
    self.waitActiveCallbacks();
    self.streamRunning = false;
}

void PipeWireBackend::closeStream() {
    Impl& self = *impl_;
    self.detachCallbackInternal();
    if (self.loop && self.stream && self.streamOpen && self.streamRunning) {
        stopStream();
    }
    if (self.loop) {
        pw_thread_loop_lock(self.loop);
        self.destroyPipelineLocked();
        pw_thread_loop_unlock(self.loop);
        pw_thread_loop_destroy(self.loop);
        self.loop = nullptr;
    } else if (self.stream || self.core || self.context) {
        self.destroyPipelineLocked();
    }
    self.streamOpen = false;
    self.streamRunning = false;
    self.callbackEnabled.store(false, std::memory_order_release);
    self.callback = nullptr;
    self.actualSampleRate.store(0, std::memory_order_release);
    self.actualBufferFrames.store(0, std::memory_order_release);
    self.resetAtomicState();
    self.scratch.clear();
    self.streamChannels = 0;
    self.outputMapFirst = 0;
    self.outputScatter = false;
    self.inputPack = false;
    self.inputPackFirst = 0;
    self.inputPackChannels = 0;
}

void PipeWireBackend::detachCallback() {
    if (impl_) impl_->detachCallbackInternal();
}

bool PipeWireBackend::isStreamOpen() const { return impl_->streamOpen; }
bool PipeWireBackend::isStreamRunning() const { return impl_->streamRunning; }

unsigned int PipeWireBackend::sampleRate() const {
    const Impl& self = *impl_;
    const unsigned int cb =
        self.callbackRate.load(std::memory_order_acquire);
    if (cb > 0) return cb;
    const unsigned int negotiated =
        self.negotiatedRate.load(std::memory_order_acquire);
    if (negotiated > 0) return negotiated;
    return self.actualSampleRate.load(std::memory_order_acquire);
}

unsigned int PipeWireBackend::bufferFrames() const {
    const Impl& self = *impl_;
    const unsigned int last =
        self.lastBufferFrames.load(std::memory_order_relaxed);
    if (last > 0) return last;
    return self.actualBufferFrames.load(std::memory_order_acquire);
}

unsigned int PipeWireBackend::inputChannelCount() const {
    const Impl& self = *impl_;
    if (!self.streamOpen || self.isOutput) return 0;
    const unsigned int cb =
        self.callbackChannels.load(std::memory_order_acquire);
    if (cb > 0) return cb;
    const unsigned int negotiated =
        self.negotiatedChannels.load(std::memory_order_acquire);
    if (negotiated > 0) return negotiated;
    return self.config.inputChannels;
}

double PipeWireBackend::inputLatencyMs() const {
    const Impl& self = *impl_;
    if (!self.streamOpen || self.isOutput) return 0.0;
    return self.latencyMs.load(std::memory_order_relaxed);
}

double PipeWireBackend::outputLatencyMs() const {
    const Impl& self = *impl_;
    if (!self.streamOpen || !self.isOutput) return 0.0;
    return self.latencyMs.load(std::memory_order_relaxed);
}

#else // !PL_HAVE_PIPEWIRE

struct PipeWireBackend::Impl {
    explicit Impl(bool appsOnly) : applicationsOnly(appsOnly) {}
    bool applicationsOnly = false;
    bool streamOpen = false;
    bool streamRunning = false;
    unsigned int sampleRateValue = 0;
    unsigned int bufferFramesValue = 0;
    unsigned int inputChannelCountValue = 0;
    double inputLatency = 0.0;
    double outputLatency = 0.0;
    AudioProcessCallback callback;
    std::vector<float> scratch;
};

PipeWireBackend::PipeWireBackend(bool applicationsOnly)
    : impl_(std::make_unique<Impl>(applicationsOnly)) {}
PipeWireBackend::~PipeWireBackend() = default;

std::string PipeWireBackend::name() const {
    return impl_->applicationsOnly ? "pipewire-app" : "pipewire";
}
std::vector<AudioDeviceInfo> PipeWireBackend::listDevices(std::string& error) {
    error = "PipeWire support not compiled (install libpipewire-0.3-dev)";
    return {};
}
bool PipeWireBackend::openStream(const AudioStreamConfig&, AudioProcessCallback,
                                 std::string& error) {
    error = "PipeWire support not compiled (install libpipewire-0.3-dev)";
    return false;
}
void PipeWireBackend::startStream() {}
void PipeWireBackend::stopStream() {}
void PipeWireBackend::closeStream() {
    impl_->streamOpen = false;
    impl_->streamRunning = false;
    impl_->callback = nullptr;
    impl_->scratch.clear();
}
void PipeWireBackend::detachCallback() { impl_->callback = nullptr; }
bool PipeWireBackend::isStreamOpen() const { return impl_->streamOpen; }
bool PipeWireBackend::isStreamRunning() const { return impl_->streamRunning; }
unsigned int PipeWireBackend::sampleRate() const {
    return impl_->sampleRateValue;
}
unsigned int PipeWireBackend::bufferFrames() const {
    return impl_->bufferFramesValue;
}
unsigned int PipeWireBackend::inputChannelCount() const {
    return impl_->inputChannelCountValue;
}
double PipeWireBackend::inputLatencyMs() const { return impl_->inputLatency; }
double PipeWireBackend::outputLatencyMs() const { return impl_->outputLatency; }

#endif // PL_HAVE_PIPEWIRE

} // namespace pl
