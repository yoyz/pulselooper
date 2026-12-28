#include "session.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "core/config.hpp"
#include "core/json.hpp"

namespace pl {

namespace {

std::string bufferFileName(int id) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "buffer_%02d.raw", id);
    return buf;
}

bool parseState(const std::string& text, BufferState& out) {
    if (text == "EMPTY") { out = BufferState::Empty; return true; }
    if (text == "STOPPED") { out = BufferState::Stopped; return true; }
    if (text == "RECORDING") { out = BufferState::Recording; return true; }
    if (text == "ARMED") { out = BufferState::Armed; return true; }
    if (text == "PLAYING") { out = BufferState::Playing; return true; }
    if (text == "QUEUED_PLAY") { out = BufferState::QueuedPlay; return true; }
    if (text == "QUEUED_STOP") { out = BufferState::QueuedStop; return true; }
    return false;
}

bool readRawFile(const std::string& path, std::vector<float>& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    in.seekg(0, std::ios::end);
    const std::streamoff bytes = in.tellg();
    if (bytes < 0 || (bytes % static_cast<std::streamoff>(sizeof(float))) != 0) {
        return false;
    }
    in.seekg(0, std::ios::beg);
    std::vector<float> samples(static_cast<std::size_t>(bytes) / sizeof(float));
    if (!samples.empty()) {
        in.read(reinterpret_cast<char*>(samples.data()),
                static_cast<std::streamsize>(bytes));
        if (!in) return false;
    }
    // Ensure stereo interleaved layout (drop a dangling sample if any).
    if (samples.size() % 2 != 0) samples.pop_back();
    out = std::move(samples);
    return true;
}

// Write raw float samples via a temporary file then rename, so a crash or
// full disk cannot truncate an existing buffer file.
bool writeRawAtomic(const std::string& path, const float* data,
                    std::size_t floatCount, std::string& error) {
    const std::string tmpPath = path + ".tmp";
    {
        std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
        if (!out) {
            error = "cannot write " + tmpPath;
            return false;
        }
        if (floatCount > 0 && data) {
            out.write(reinterpret_cast<const char*>(data),
                      static_cast<std::streamsize>(floatCount * sizeof(float)));
        }
        out.flush();
        if (!out) {
            error = "error writing " + tmpPath;
            out.close();
            std::error_code removeEc;
            std::filesystem::remove(tmpPath, removeEc);
            return false;
        }
    }
    std::error_code ec;
    std::filesystem::rename(tmpPath, path, ec);
    if (ec) {
        std::filesystem::remove(tmpPath, ec);
        error = "cannot replace " + path;
        return false;
    }
    return true;
}

json::Value bufferToJson(const LoopBuffer& b) {
    json::Value obj = json::Value::makeObject();
    obj.object["id"] = json::Value::makeNumber(b.id.load());
    obj.object["name"] = json::Value::makeString(b.name);
    BufferState state = b.state.load();
    if (state == BufferState::Recording || state == BufferState::Armed) {
        state = BufferState::Empty;
    }
    obj.object["state"] = json::Value::makeString(toString(state));
    obj.object["length"] = json::Value::makeNumber(b.lengthBeats.load());
    obj.object["vol"] = json::Value::makeNumber(b.volume.load());
    obj.object["recorded_bpm"] =
        json::Value::makeNumber(b.recordedBpm.load());
    obj.object["offset_ms"] = json::Value::makeNumber(b.offsetMs.load());
    obj.object["offset_target_ms"] =
        json::Value::makeNumber(b.offsetTargetMs.load());
    obj.object["sync_beat"] = json::Value::makeNumber(b.syncBeat.load());
    obj.object["muted"] = json::Value::makeBool(b.muted.load());
    obj.object["soloed"] = json::Value::makeBool(b.soloed.load());
    return obj;
}

double clampFinite(double v, double lo, double hi, double fallback) {
    if (!std::isfinite(v)) return fallback;
    return std::max(lo, std::min(hi, v));
}

} // namespace

bool writeRawBuffer(const std::string& workspaceDir, int bufferId,
                    const std::vector<float>& samples, std::string& error) {
    error.clear();
    std::error_code ec;
    std::filesystem::create_directories(workspaceDir, ec);
    if (ec) {
        error = "cannot create session directory: " + ec.message();
        return false;
    }
    const std::string path =
        (std::filesystem::path(workspaceDir) / bufferFileName(bufferId)).string();
    return writeRawAtomic(path, samples.data(), samples.size(), error);
}

bool saveSessionMetadata(const LooperEngine& engine,
                         const std::string& workspaceDir,
                         std::string& error) {
    error.clear();
    std::error_code ec;
    std::filesystem::create_directories(workspaceDir, ec);
    if (ec) {
        error = "cannot create session directory: " + ec.message();
        return false;
    }
    json::Value root = json::Value::makeObject();
    json::Value global = json::Value::makeObject();
    global.object["bpm"] = json::Value::makeNumber(engine.clock().bpm());
    global.object["time_sig"] =
        json::Value::makeString(engine.clock().timeSignature());
    root.object["global"] = std::move(global);
    root.object["current_pattern_idx"] =
        json::Value::makeNumber(engine.currentPatternIndex());

    json::Value patterns = json::Value::makeArray();
    for (const auto& pat : engine.patterns()) {
        json::Value p = json::Value::makeObject();
        p.object["id"] = json::Value::makeNumber(pat.id);
        p.object["name"] = json::Value::makeString(pat.name);
        json::Value bufs = json::Value::makeArray();
        for (const auto& b : pat.buffers) {
            bufs.array.push_back(bufferToJson(b));
        }
        p.object["buffers"] = std::move(bufs);
        patterns.array.push_back(std::move(p));
    }
    root.object["patterns"] = std::move(patterns);

    const std::string sessionPath =
        (std::filesystem::path(workspaceDir) / "session.json").string();
    return writeFileAtomic(sessionPath, json::serialize(root, 2), error);
}

bool saveSession(const LooperEngine& engine,
                 const std::string& workspaceDir,
                 std::string& error) {
    error.clear();
    std::error_code ec;
    std::filesystem::create_directories(workspaceDir, ec);
    if (ec) {
        error = "cannot create session directory: " + ec.message();
        return false;
    }
    // Write raw audio for every physical buffer currently in the UI-owned
    // shared clip pool.
    for (const auto& kv : engine.audioPool()) {
        const AudioClipPtr& clip = kv.second;
        if (!clip || clip->frames == 0) continue;
        const std::size_t validFloats =
            std::min(clip->samples.size(), clip->frames * 2);
        const std::string path =
            (std::filesystem::path(workspaceDir) /
             bufferFileName(kv.first))
                .string();
        if (!writeRawAtomic(path, clip->samples.data(), validFloats, error)) {
            return false;
        }
    }
    return saveSessionMetadata(engine, workspaceDir, error);
}

bool loadSession(LooperEngine& engine,
                 const std::string& workspaceDir,
                 std::string& error) {
    error.clear();
    const std::string sessionPath =
        (std::filesystem::path(workspaceDir) / "session.json").string();
    std::ifstream in(sessionPath);
    if (!in) {
        error = "cannot open " + sessionPath;
        return false;
    }
    std::stringstream ss;
    ss << in.rdbuf();

    json::Value root;
    std::string parseError;
    if (!json::parse(ss.str(), root, parseError)) {
        error = "invalid session.json: " + parseError;
        return false;
    }
    if (!root.isObject()) {
        error = "session.json root is not an object";
        return false;
    }

    // Global transport settings.
    if (const json::Value* global = root.get("global")) {
        const double bpm = clampFinite(
            global->getNumber("bpm", engine.clock().bpm()), 30.0, 300.0,
            engine.clock().bpm());
        engine.clock().setBpm(bpm);
        engine.clock().setTimeSignature(
            global->getString("time_sig", engine.clock().timeSignature()));
    }

    // Load patterns and their buffers. Audio files are shared by buffer id.
    engine.clearAudio();
    engine.resetPatterns();
    std::vector<Pattern> loaded;
    if (const json::Value* patterns = root.get("patterns")) {
        if (patterns->isArray()) {
            for (const json::Value& pv : patterns->array) {
                if (!pv.isObject()) continue;
                if (static_cast<int>(loaded.size()) >= kPatternCount) break;
                Pattern pat;
                pat.id = pv.getInt("id", static_cast<int>(loaded.size()) + 1);
                pat.name = pv.getString("name", "Pattern");
                if (const json::Value* bufs = pv.get("buffers")) {
                    if (bufs->isArray()) {
                        for (const json::Value& bv : bufs->array) {
                            if (!bv.isObject()) continue;
                            LoopBuffer b;
                            const int id = bv.getInt("id", 0);
                            if (id <= 0 || id > kMaxBuffers) continue;
                            b.id = id;
                            b.name = bv.getString("name", "Buf");
                            BufferState state = BufferState::Empty;
                            if (!parseState(bv.getString("state", "EMPTY"),
                                            state)) {
                                state = BufferState::Empty;
                            }
                            if (state == BufferState::Recording ||
                                state == BufferState::Armed) {
                                state = BufferState::Empty;
                            }
                            b.state = state;
                            b.lengthBeats = std::max(
                                1, std::min(64, bv.getInt("length", 4)));
                            b.volume = static_cast<float>(clampFinite(
                                bv.getNumber("vol", 1.0), 0.0, 1.5, 1.0));
                            b.recordedBpm = clampFinite(
                                bv.getNumber("recorded_bpm", 120.0), 30.0, 300.0,
                                120.0);
                            b.offsetMs = clampFinite(
                                bv.getNumber("offset_ms", 0.0), -60000.0,
                                60000.0, 0.0);
                            b.offsetTargetMs = clampFinite(
                                bv.getNumber("offset_target_ms",
                                             bv.getNumber("offset_ms", 0.0)),
                                -60000.0, 60000.0, b.offsetMs.load());
                            b.syncBeat = clampFinite(
                                bv.getNumber("sync_beat", 0.0), 0.0, 1.0e7, 0.0);
                            b.muted = bv.getBool("muted", false);
                            b.soloed = bv.getBool("soloed", false);

                            if (b.state.load() != BufferState::Empty) {
                                const std::string rawPath =
                                    (std::filesystem::path(workspaceDir) /
                                     bufferFileName(id))
                                        .string();
                                std::vector<float> samples;
                                if (engine.bufferAudio(id) != nullptr) {
                                    // Already loaded for this physical id.
                                } else if (std::filesystem::exists(rawPath) &&
                                           readRawFile(rawPath, samples)) {
                                    engine.setBufferAudio(id,
                                                          std::move(samples));
                                } else {
                                    b.state = BufferState::Empty;
                                }
                            }
                            pat.buffers.push_back(std::move(b));
                        }
                    }
                }
                loaded.push_back(std::move(pat));
            }
        }
    }

    // setPatterns always replaces the in-place default layout (even when the
    // JSON had no valid pattern) so stale tracks from a previous session
    // cannot survive a partial/failed load.
    engine.setPatterns(std::move(loaded));
    const int currentIdx = root.getInt("current_pattern_idx", 0);
    engine.setCurrentPatternIndex(currentIdx);
    return true;
}

} // namespace pl
