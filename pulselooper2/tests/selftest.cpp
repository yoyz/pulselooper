#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#include "core/config.hpp"
#include "core/looper_engine.hpp"
#include "core/midi_sync.hpp"
#include "core/session.hpp"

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

#define CHECK_NEAR(a, b, eps) CHECK(std::abs((a) - (b)) <= (eps))

std::string makeTempDir(const std::string& tag) {
    std::error_code ec;
    std::filesystem::path base = std::filesystem::temp_directory_path(ec);
    if (ec || base.empty()) base = "/tmp";
    std::string dir =
        (base / ("pulselooper2_selftest_" + tag + "_" +
                 std::to_string(static_cast<long long>(::getpid()))))
            .string();
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    return dir;
}

void render(pl::LooperEngine& engine, std::vector<float>& out,
            const float* input, unsigned int frames) {
    std::fill(out.begin(), out.end(), 0.0f);
    engine.process(out.data(), input, frames);
}

void testClock() {
    pl::TempoClock clock;
    clock.setSampleRate(44100);
    clock.setBpm(120.0);
    clock.setTimeSignature("4/4");

    CHECK_NEAR(clock.framesPerBeat(), 22050.0, 1e-6);

    // Advance in small blocks; first block starts at beat 0 -> downbeat.
    const unsigned int block = 512;
    int downbeats = 0;
    int beats = 0;
    for (int i = 0; i < 200; ++i) {
        auto ev = clock.advance(block);
        if (ev.beat) ++beats;
        if (ev.downbeat) ++downbeats;
    }
    // 200 * 512 = 102400 frames = 4.64 beats at 120 bpm.
    CHECK(beats == 5);
    CHECK(downbeats == 2); // beat 0 and beat 4

    clock.setTimeSignature("3/4");
    CHECK(clock.beatsPerMeasure() == 3);
    clock.setTimeSignature("1/4");
    CHECK(clock.beatsPerMeasure() == 1);
    clock.setBpm(500.0);
    CHECK_NEAR(clock.bpm(), 300.0, 1e-9);
    clock.setBpm(10.0);
    CHECK_NEAR(clock.bpm(), 30.0, 1e-9);
}

void testMixingAndSolo() {
    pl::LooperEngine engine;
    engine.clock().setSampleRate(44100);
    engine.clock().setBpm(120.0);

    const std::size_t frames = 22050;
    std::vector<float> toneA(frames * 2, 0.5f);
    std::vector<float> toneB(frames * 2, 0.25f);
    engine.setBufferAudio(1, toneA);
    engine.setBufferAudio(2, toneB);

    auto& bufs = engine.buffers();
    bufs[0].state.store(pl::BufferState::Playing); // id 1
    bufs[0].recordedBpm.store(120.0);
    bufs[1].state.store(pl::BufferState::Playing); // id 2
    bufs[1].recordedBpm.store(120.0);

    const unsigned int block = 512;
    std::vector<float> out(block * 2);

    render(engine, out, nullptr, block);
    CHECK_NEAR(out[0], 0.75f, 1e-5f);
    CHECK_NEAR(out[1], 0.75f, 1e-5f);

    // Mute track 2 -> only track 1 remains.
    bufs[1].muted.store(true);
    render(engine, out, nullptr, block);
    CHECK_NEAR(out[0], 0.5f, 1e-5f);

    // Solo track 2 while muted: a muted solo track stays silent, and because
    // it is soloed it silences track 1 -> output zero.
    bufs[0].muted.store(false);
    bufs[1].soloed.store(true);
    render(engine, out, nullptr, block);
    CHECK_NEAR(out[0], 0.0f, 1e-6f);

    // Unmute track 2: only the soloed track plays.
    bufs[1].muted.store(false);
    render(engine, out, nullptr, block);
    CHECK_NEAR(out[0], 0.25f, 1e-5f);
}

void testQuantizedPlayStop() {
    pl::LooperEngine engine;
    engine.clock().setSampleRate(44100);
    engine.clock().setBpm(240.0); // 1 beat = 11025 frames
    engine.clock().setTimeSignature("4/4");

    std::vector<float> tone(22050 * 2, 0.5f);
    engine.setBufferAudio(1, tone);

    auto* buf = engine.findBuffer(1);
    CHECK(buf != nullptr);
    buf->state.store(pl::BufferState::Stopped);

    // Render one block so the transport's initial downbeat is consumed.
    const unsigned int block = 512;
    std::vector<float> out(block * 2);
    render(engine, out, nullptr, block);

    engine.togglePlay(1);
    CHECK(buf->state.load() == pl::BufferState::Stopped);
    render(engine, out, nullptr, block); // drain TogglePlay command
    CHECK(buf->state.load() == pl::BufferState::QueuedPlay);

    // Next downbeat is at beat 4 = 44100 frames from start. Already consumed
    // 1024; run until the transition happens.
    bool becamePlaying = false;
    for (int i = 0; i < 400 && !becamePlaying; ++i) {
        render(engine, out, nullptr, block);
        becamePlaying = (buf->state.load() == pl::BufferState::Playing);
    }
    CHECK(becamePlaying);

    engine.togglePlay(1);
    render(engine, out, nullptr, block);
    CHECK(buf->state.load() == pl::BufferState::QueuedStop);
    bool becameStopped = false;
    for (int i = 0; i < 400 && !becameStopped; ++i) {
        render(engine, out, nullptr, block);
        becameStopped = (buf->state.load() == pl::BufferState::Stopped);
    }
    CHECK(becameStopped);
}

void testPatternSwitchPreservesMetadata() {
    pl::LooperEngine engine;
    auto& p0 = engine.patterns()[0].buffers[0];
    p0.state.store(pl::BufferState::Playing);
    p0.recordedBpm.store(128.0);
    p0.offsetMs.store(12.5);
    p0.offsetTargetMs.store(20.0);

    CHECK(engine.switchPattern(1));
    CHECK(engine.currentPatternIndex() == 1);
    auto& p1 = engine.buffers()[0];
    CHECK(p1.state.load() == pl::BufferState::QueuedStop);
    CHECK_NEAR(p1.recordedBpm.load(), 128.0, 1e-9);
    CHECK_NEAR(p1.offsetMs.load(), 12.5, 1e-9);
    CHECK_NEAR(p1.offsetTargetMs.load(), 20.0, 1e-9);

    // Invalid index is rejected.
    CHECK(!engine.switchPattern(99));
}

void testResamplingQualityNearUnity() {
    // A tiny BPM mismatch (as seen in MIDI slave mode, e.g. 119.98 vs 120)
    // must not distort high-frequency content even in lofi mode: cubic
    // interpolation is used near unity instead of nearest-neighbour.
    pl::LooperEngine engine;
    const unsigned int sr = 48000;
    const double recordedBpm = 120.0;
    const double currentBpm = 119.98;
    engine.clock().setSampleRate(sr);
    engine.clock().setBpm(currentBpm);
    engine.setSmoothInterpolation(false); // lofi mode
    const std::size_t clipFrames = 96000;
    const double freq = 5000.0;
    const double pi = 3.14159265358979323846;
    std::vector<float> clip(clipFrames * 2);
    for (std::size_t i = 0; i < clipFrames; ++i) {
        const float s = static_cast<float>(
            0.5 * std::sin(2.0 * pi * freq * static_cast<double>(i) / sr));
        clip[i * 2] = s;
        clip[i * 2 + 1] = s;
    }
    engine.setBufferAudio(1, clip);
    auto& buf = engine.buffers()[0];
    buf.state.store(pl::BufferState::Playing);
    buf.recordedBpm.store(recordedBpm);
    buf.syncBeat.store(0.0);
    buf.offsetMs.store(0.0);
    buf.offsetTargetMs.store(0.0);
    buf.volume.store(1.0f);
    buf.lengthBeats.store(4);

    const unsigned int renderFrames = 48000;
    std::vector<float> out(renderFrames * 2, 0.0f);
    engine.process(out.data(), nullptr, renderFrames);
    const double ratio = currentBpm / recordedBpm;
    double errSum = 0.0;
    double sigSum = 0.0;
    for (unsigned int n = 0; n < renderFrames; ++n) {
        const double pos = static_cast<double>(n) * ratio;
        const double ideal =
            0.5 * std::sin(2.0 * pi * freq * pos / static_cast<double>(sr));
        const double got = static_cast<double>(out[n * 2]);
        const double e = got - ideal;
        errSum += e * e;
        sigSum += ideal * ideal;
    }
    const double errRms = std::sqrt(errSum / renderFrames);
    const double sigRms = std::sqrt(sigSum / renderFrames);
    const double relErr = errRms / std::max(sigRms, 1e-12);
    CHECK(relErr < 0.02); // cubic ~0.4%, nearest ~37% at 5 kHz
}

void testMetronome() {
    pl::LooperEngine engine;
    engine.clock().setSampleRate(44100);
    engine.clock().setBpm(120.0);
    engine.clock().setTimeSignature("4/4");
    engine.setMetronomeEnabled(true);
    engine.setMetronomeVolume(1.0f);

    const unsigned int block = 1024;
    std::vector<float> out(block * 2);
    render(engine, out, nullptr, block);

    float peak = 0.0f;
    for (float s : out) peak = std::max(peak, std::abs(s));
    CHECK(peak > 0.1f);
}

void testRecording() {
    pl::LooperEngine engine;
    engine.clock().setSampleRate(44100);
    engine.clock().setBpm(120.0); // 22050 frames/beat
    engine.clock().setTimeSignature("4/4");
    engine.setInputLayout(2, 0, 1);
    engine.setLatencyCompMs(60.0);

    auto* buf = engine.findBuffer(1);
    CHECK(buf != nullptr);
    buf->lengthBeats.store(4); // target = 4 * 22050 = 88200 frames

    CHECK(engine.toggleRecord(1) == pl::RecordAction::Armed);
    CHECK(engine.armedBufferId() == 1);
    CHECK(buf->state.load() == pl::BufferState::Armed);

    const unsigned int block = 512;
    std::vector<float> out(block * 2);
    std::vector<float> in(block * 2, 0.5f);

    // First process() hits the initial downbeat and starts recording.
    bool finished = false;
    for (int i = 0; i < 300 && !finished; ++i) {
        render(engine, out, in.data(), block);
        finished = (buf->state.load() == pl::BufferState::Playing);
    }
    CHECK(finished);
    CHECK(!engine.isRecording());
    CHECK(engine.armedBufferId() == -1);

    const auto* audio = engine.bufferAudio(1);
    CHECK(audio != nullptr);
    if (audio) {
        CHECK(audio->size() == static_cast<std::size_t>(88200 * 2));
        CHECK_NEAR((*audio)[0], 0.5f, 1e-6f);
        CHECK_NEAR((*audio)[100], 0.5f, 1e-6f);
    }
    CHECK_NEAR(buf->recordedBpm.load(), 120.0, 1e-9);
    CHECK_NEAR(buf->offsetMs.load(), 60.0, 1e-9);
    CHECK_NEAR(buf->offsetTargetMs.load(), 60.0, 1e-9);
    CHECK_NEAR(buf->syncBeat.load(), 0.0, 1e-9);

    // Cancel an armed buffer before the downbeat: back to EMPTY.
    CHECK(engine.toggleRecord(2) == pl::RecordAction::Armed);
    CHECK(engine.findBuffer(2)->state.load() == pl::BufferState::Armed);
    CHECK(engine.toggleRecord(2) == pl::RecordAction::Disarmed);
    CHECK(engine.armedBufferId() == -1);
    CHECK(engine.findBuffer(2)->state.load() == pl::BufferState::Empty);
}

void testPartialFinalizeAndSessionSave() {
    const std::string dir = makeTempDir("partial");
    pl::LooperEngine engine;
    engine.clock().setSampleRate(44100);
    engine.clock().setBpm(120.0);
    engine.setInputLayout(2, 0, 1);
    engine.setLatencyCompMs(60.0);

    const unsigned int block = 512;
    std::vector<float> out(block * 2);
    std::vector<float> in(block * 2, 0.3f);
    CHECK(engine.toggleRecord(1) == pl::RecordAction::Armed);
    render(engine, out, in.data(), block);
    CHECK(engine.recordingBufferId() == 1);
    engine.finalizeActiveRecording();
    CHECK(engine.recordingBufferId() == -1);

    const auto* buf = engine.findBuffer(1);
    CHECK(buf != nullptr);
    CHECK(buf->state.load() == pl::BufferState::Playing);
    const auto* audio = engine.bufferAudio(1);
    CHECK(audio != nullptr);
    if (audio) {
        CHECK(audio->size() == static_cast<std::size_t>(block * 2));
        CHECK_NEAR((*audio)[0], 0.3f, 1e-6f);
    }

    std::string error;
    CHECK(pl::saveSession(engine, dir, error));
    CHECK(std::filesystem::exists(std::filesystem::path(dir) / "buffer_01.raw"));
    CHECK(std::filesystem::exists(std::filesystem::path(dir) / "session.json"));
    CHECK(!std::filesystem::exists(std::filesystem::path(dir) / "session.json.tmp"));
    const auto rawSize =
        std::filesystem::file_size(std::filesystem::path(dir) / "buffer_01.raw");
    CHECK(rawSize == static_cast<std::uintmax_t>(block) * 2 * sizeof(float));
    CHECK(pl::writeRawBuffer(dir, 2, {0.25f, 0.75f}, error));
    CHECK(std::filesystem::file_size(std::filesystem::path(dir) / "buffer_02.raw") ==
          2u * sizeof(float));
    CHECK(!std::filesystem::exists(
        std::filesystem::path(dir) / "buffer_02.raw.tmp"));
    CHECK(pl::saveSessionMetadata(engine, dir, error));
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

void testSessionPersistence() {
    const std::string dir = makeTempDir("session");

    pl::LooperEngine engine;
    engine.clock().setBpm(128.25);
    engine.clock().setTimeSignature("3/4");
    auto& b = engine.buffers()[0];
    b.name = "Kick";
    b.state.store(pl::BufferState::Playing);
    b.lengthBeats.store(8);
    b.volume.store(0.75f);
    b.recordedBpm.store(128.25);
    b.offsetMs.store(12.0);
    b.offsetTargetMs.store(14.0);
    b.syncBeat.store(4.0);
    b.muted.store(true);
    b.soloed.store(true);
    engine.setBufferAudio(1, {0.1f, 0.2f, 0.3f, 0.4f});

    std::string error;
    CHECK(pl::saveSession(engine, dir, error));

    pl::LooperEngine loaded;
    CHECK(pl::loadSession(loaded, dir, error));
    CHECK_NEAR(loaded.clock().bpm(), 128.25, 1e-9);
    CHECK(loaded.clock().timeSignature() == "3/4");
    CHECK(loaded.clock().beatsPerMeasure() == 3);

    const auto* lb = loaded.findBuffer(1);
    CHECK(lb != nullptr);
    if (lb) {
        CHECK(lb->name == "Kick");
        CHECK(lb->state.load() == pl::BufferState::Playing);
        CHECK(lb->lengthBeats.load() == 8);
        CHECK_NEAR(lb->volume.load(), 0.75f, 1e-6f);
        CHECK_NEAR(lb->recordedBpm.load(), 128.25, 1e-9);
        CHECK_NEAR(lb->offsetMs.load(), 12.0, 1e-9);
        CHECK_NEAR(lb->offsetTargetMs.load(), 14.0, 1e-9);
        CHECK_NEAR(lb->syncBeat.load(), 4.0, 1e-9);
        CHECK(lb->muted.load());
        CHECK(lb->soloed.load());
    }
    const auto* audio = loaded.bufferAudio(1);
    CHECK(audio != nullptr);
    if (audio) {
        CHECK(audio->size() == 4);
        CHECK_NEAR((*audio)[0], 0.1f, 1e-6f);
        CHECK_NEAR((*audio)[3], 0.4f, 1e-6f);
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

void testSessionLoadValidationAndReset() {
    const std::string dir = makeTempDir("session_validation");
    std::string error;
    CHECK(pl::writeRawBuffer(dir, 1, {0.2f, 0.4f}, error));
    {
        std::ofstream out(std::filesystem::path(dir) / "session.json");
        out << R"({
  "global": {"bpm": 9999, "time_sig": "4/4"},
  "current_pattern_idx": 99,
  "patterns": [
    {"id": 1, "name": "Bad", "buffers": [
      {"id": 1, "name": "X", "state": "PLAYING", "length": 9999,
       "vol": 99.0, "recorded_bpm": -10, "offset_ms": 1e30,
       "offset_target_ms": -1e30, "sync_beat": -5, "muted": true,
       "soloed": false}
    ]}
  ]
})";
    }
    pl::LooperEngine engine;
    CHECK(pl::loadSession(engine, dir, error));
    CHECK_NEAR(engine.clock().bpm(), 300.0, 1e-9);
    CHECK(engine.currentPatternIndex() >= 0 &&
          engine.currentPatternIndex() < pl::kPatternCount);
    const auto* b = engine.findBuffer(1);
    CHECK(b != nullptr);
    if (b) {
        CHECK(b->lengthBeats.load() == 64);
        CHECK_NEAR(b->volume.load(), 1.5f, 1e-6f);
        CHECK_NEAR(b->recordedBpm.load(), 30.0, 1e-9);
        CHECK(b->offsetMs.load() <= 60000.0);
        CHECK(b->syncBeat.load() >= 0.0);
    }
    // Reloading a session with no patterns resets to defaults (no stale state).
    {
        std::ofstream out(std::filesystem::path(dir) / "session.json");
        out << R"({"global":{"bpm":120,"time_sig":"4/4"},"patterns":[]})";
    }
    pl::LooperEngine engine2;
    engine2.buffers()[0].name = "Stale";
    engine2.buffers()[0].state.store(pl::BufferState::Playing);
    CHECK(pl::loadSession(engine2, dir, error));
    CHECK(engine2.findBuffer(1)->name == "Buf 01");
    CHECK(engine2.findBuffer(1)->state.load() == pl::BufferState::Empty);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

void testBufferCopyPaste() {
    pl::LooperEngine engine;
    engine.clock().setBpm(120.0);
    engine.setBufferAudio(1, {0.1f, 0.2f, 0.3f, 0.4f});
    engine.buffers()[0].name = "Kick";
    engine.buffers()[0].state.store(pl::BufferState::Stopped);
    engine.buffers()[0].volume.store(0.75f);
    engine.buffers()[0].lengthBeats.store(8);
    engine.buffers()[0].muted.store(true);

    engine.copyBuffer(1);
    CHECK(engine.hasBufferClipboard());
    CHECK(engine.pasteBuffer(2));
    const auto& b2 = engine.buffers()[1];
    CHECK(b2.name == "Kick");
    CHECK(b2.state.load() == pl::BufferState::Stopped);
    CHECK_NEAR(b2.volume.load(), 0.75f, 1e-6f);
    CHECK(b2.lengthBeats.load() == 8);
    CHECK(b2.muted.load());
    const auto* audio = engine.bufferAudio(2);
    CHECK(audio != nullptr && audio->size() == 4);
    if (audio) CHECK_NEAR((*audio)[0], 0.1f, 1e-6f);
    // Name propagated to all patterns for the same physical id.
    CHECK(engine.patterns()[1].buffers[1].name == "Kick");
}

void testExportWav() {
    const std::string dir = makeTempDir("export");
    const std::string path = (std::filesystem::path(dir) / "export.wav").string();
    pl::LooperEngine engine;
    engine.clock().setSampleRate(44100);
    engine.clock().setBpm(120.0);
    engine.clock().setTimeSignature("4/4");
    engine.setBufferAudio(1, std::vector<float>(22050 * 2, 0.25f));
    engine.buffers()[0].state.store(pl::BufferState::Playing);
    engine.buffers()[0].recordedBpm.store(120.0);

    std::string error;
    CHECK(engine.exportMixWav(path, 1, error));
    std::ifstream in(path, std::ios::binary);
    CHECK(in.good());
    if (in) {
        char header[44];
        in.read(header, 44);
        CHECK(std::memcmp(header, "RIFF", 4) == 0);
        CHECK(std::memcmp(header + 8, "WAVE", 4) == 0);
        std::uint32_t dataSize = 0;
        std::memcpy(&dataSize, header + 40, 4);
        // 1 bar at 120 bpm 4/4 = 88200 frames * 2 ch * 2 bytes.
        CHECK(dataSize == 88200u * 2u * 2u);
    }
    // Bounds check: absurd bar count must fail cleanly without allocating.
    std::string boundsError;
    CHECK(!engine.exportMixWav(path, 100000, boundsError));
    CHECK(!boundsError.empty());
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

void testGlobalConfig() {
    const std::string dir = makeTempDir("config");
    const char* oldHome = std::getenv("HOME");
    const std::string savedHome = oldHome ? oldHome : "";
    setenv("HOME", dir.c_str(), 1);

    pl::GlobalConfig cfg;
    cfg.audioBackend = "pipewire";
    cfg.interpolationMode = "smooth";
    cfg.latencyCompMs = 75.0;
    cfg.clockCompMs = -12.0;
    cfg.latencyCompAuto = false;
    cfg.clockCompAuto = false;
    cfg.playMetronome = true;
    cfg.theme = 2;
    cfg.framesPerBuffer = 512;
    cfg.offsetInterpFactor = 0.07f;
    cfg.metronomeVolume = 0.8f;
    cfg.outputGain = 1.1f;
    cfg.inputGain = 0.9f;
    cfg.outputDeviceName = "Dummy Output";
    cfg.outputDeviceId = 40;
    cfg.outputFirstChannel = 2;
    cfg.inputDeviceName = "UMC1820";
    cfg.inputDeviceId = 130;
    cfg.inputFirstChannel = 4;
    cfg.hiddenDevices = {3, 7};

    std::string error;
    CHECK(pl::saveGlobalConfig(cfg, error));
    CHECK(std::filesystem::exists(std::filesystem::path(dir) / ".pulselooper2"));
    CHECK(!std::filesystem::exists(
        std::filesystem::path(dir) / ".pulselooper2.tmp"));
    auto readConfigRaw = [&]() {
        std::ifstream in(std::filesystem::path(dir) / ".pulselooper2");
        std::ostringstream ss;
        ss << in.rdbuf();
        return ss.str();
    };
    {
        const std::string raw = readConfigRaw();
        const auto posAudio = raw.find("\"audio_backend\"");
        const auto posClockAuto = raw.find("\"clock_comp_auto\"");
        const auto posClockMs = raw.find("\"clock_comp_ms\"");
        const auto posVersion = raw.find("\"config_version\"");
        CHECK(posAudio != std::string::npos);
        CHECK(posClockAuto != std::string::npos);
        CHECK(posClockMs != std::string::npos);
        CHECK(posVersion != std::string::npos);
        CHECK(posAudio < posClockAuto);
        CHECK(posClockAuto < posClockMs);
        CHECK(posClockMs < posVersion);
        // Nested arrays keep the same pretty-printed JSON layout.
        CHECK(raw.find("\"hidden_devices\": [\n    3,\n    7\n  ]") !=
              std::string::npos);
    }
    {
        // Auto-calibration markers must not split the visible auto/ms pair;
        // they are emitted at the end of the file.
        pl::GlobalConfig autoCfg;
        autoCfg.clockCompAuto = true;
        autoCfg.clockCompAutoValueValid = true;
        autoCfg.clockCompAutoValueMs = 12.5;
        autoCfg.clockCompMs = 12.5;
        autoCfg.latencyCompAuto = true;
        autoCfg.latencyCompAutoValueValid = true;
        autoCfg.latencyCompAutoValueMs = 34.5;
        autoCfg.latencyCompMs = 34.5;
        CHECK(pl::saveGlobalConfig(autoCfg, error));
        const std::string raw = readConfigRaw();
        const auto posClockAuto = raw.find("\"clock_comp_auto\"");
        const auto posClockMs = raw.find("\"clock_comp_ms\"");
        const auto posClockMarker = raw.find("\"clock_comp_auto_value_ms\"");
        const auto posTheme = raw.find("\"theme\"");
        CHECK(posClockAuto != std::string::npos);
        CHECK(posClockMs != std::string::npos);
        CHECK(posClockMarker != std::string::npos);
        CHECK(posTheme != std::string::npos);
        CHECK(posClockAuto < posClockMs);
        CHECK(posClockMs < posClockMarker);
        CHECK(posTheme < posClockMarker);
        pl::GlobalConfig autoLoaded;
        CHECK(pl::loadGlobalConfig(autoLoaded, error));
        CHECK(autoLoaded.clockCompAuto);
        CHECK_NEAR(autoLoaded.clockCompAutoValueMs, 12.5, 1e-9);
        CHECK_NEAR(autoLoaded.latencyCompAutoValueMs, 34.5, 1e-9);
        // Restore the main fixture for the rest of the test.
        CHECK(pl::saveGlobalConfig(cfg, error));
    }
    pl::GlobalConfig loaded;
    CHECK(pl::loadGlobalConfig(loaded, error));
    CHECK(loaded.audioBackend == "pipewire");
    CHECK(loaded.interpolationMode == "smooth");
    CHECK_NEAR(loaded.latencyCompMs, 75.0, 1e-9);
    CHECK_NEAR(loaded.clockCompMs, -12.0, 1e-9);
    CHECK(!loaded.latencyCompAuto);
    CHECK(!loaded.clockCompAuto);
    CHECK(loaded.playMetronome);
    CHECK(loaded.theme == 2);
    CHECK(loaded.framesPerBuffer == 512);
    CHECK_NEAR(loaded.offsetInterpFactor, 0.07f, 1e-6f);
    CHECK_NEAR(loaded.metronomeVolume, 0.8f, 1e-6f);
    CHECK_NEAR(loaded.outputGain, 1.1f, 1e-6f);
    CHECK_NEAR(loaded.inputGain, 0.9f, 1e-6f);
    CHECK(loaded.outputDeviceName == "Dummy Output");
    CHECK(loaded.outputDeviceId == 40);
    CHECK(loaded.outputFirstChannel == 2);
    CHECK(loaded.inputDeviceName == "UMC1820");
    CHECK(loaded.inputDeviceId == 130);
    CHECK(loaded.inputFirstChannel == 4);
    CHECK(loaded.hiddenDevices.size() == 2 && loaded.hiddenDevices[0] == 3 &&
          loaded.hiddenDevices[1] == 7);

    // Hand-editing clock_comp_ms while clock_comp_auto stays true must win
    // (detected via the persisted auto-calibration marker), and low buffer
    // sizes such as 64/128 frames must be preserved.
    {
        std::ofstream out(std::filesystem::path(dir) / ".pulselooper2",
                          std::ios::trunc);
        out << "{\n"
               "  \"config_version\": 2,\n"
               "  \"clock_comp_ms\": 42.0,\n"
               "  \"clock_comp_auto\": true,\n"
               "  \"clock_comp_auto_value_ms\": 5.333333333,\n"
               "  \"latency_comp_ms\": 15.0,\n"
               "  \"latency_comp_auto\": false,\n"
               "  \"frames_per_buffer\": 128\n"
               "}\n";
    }
    pl::GlobalConfig edited;
    CHECK(pl::loadGlobalConfig(edited, error));
    CHECK(edited.audioBackend == "auto");
    CHECK_NEAR(edited.clockCompMs, 42.0, 1e-9);
    CHECK(!edited.clockCompAuto);
    CHECK(edited.framesPerBuffer == 128);

    // Legacy configs (no version/marker) also preserve explicit values as
    // manual, and out-of-range buffer sizes clamp to the supported floor.
    {
        std::ofstream out(std::filesystem::path(dir) / ".pulselooper2",
                          std::ios::trunc);
        out << "{\n"
               "  \"clock_comp_ms\": 33.0,\n"
               "  \"clock_comp_auto\": true,\n"
               "  \"frames_per_buffer\": 32\n"
               "}\n";
    }
    pl::GlobalConfig legacy;
    CHECK(pl::loadGlobalConfig(legacy, error));
    CHECK_NEAR(legacy.clockCompMs, 33.0, 1e-9);
    CHECK(!legacy.clockCompAuto);
    CHECK(legacy.framesPerBuffer == pl::kMinFramesPerBuffer);

    if (oldHome) setenv("HOME", savedHome.c_str(), 1);
    else unsetenv("HOME");
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

class FakeAudioBackend : public pl::AudioBackend {
public:
    std::string name() const override { return "fake-audio"; }
    std::vector<pl::AudioDeviceInfo> listDevices(std::string&) override {
        return {};
    }
    bool openStream(const pl::AudioStreamConfig& config,
                    pl::AudioProcessCallback cb, std::string&) override {
        config_ = config;
        callback = std::move(cb);
        open = true;
        running = false;
        return true;
    }
    void startStream() override { running = true; }
    void stopStream() override { running = false; }
    void closeStream() override {
        open = false;
        running = false;
        callback = nullptr;
    }
    void detachCallback() override { callback = nullptr; }
    bool isStreamOpen() const override { return open; }
    bool isStreamRunning() const override { return running; }
    unsigned int sampleRate() const override {
        return sampleRateOverride > 0 ? sampleRateOverride : config_.sampleRate;
    }
    unsigned int bufferFrames() const override { return config_.bufferFrames; }
    unsigned int inputChannelCount() const override {
        return channelCountOverride > 0 ? channelCountOverride : 0;
    }
    double inputLatencyMs() const override { return inputLatencyMsValue; }
    double outputLatencyMs() const override { return outputLatencyMsValue; }

    void feedOutput(unsigned int frames) {
        if (!callback) return;
        out.assign(frames * 2, 0.0f);
        callback(out.data(), nullptr, frames);
    }
    void feedInput(const std::vector<float>& input, unsigned int frames) {
        if (!callback) return;
        callback(nullptr, input.data(), frames);
    }

    pl::AudioStreamConfig config_;
    pl::AudioProcessCallback callback;
    bool open = false;
    bool running = false;
    std::vector<float> out;
    double inputLatencyMsValue = 0.0;
    double outputLatencyMsValue = 0.0;
    unsigned int channelCountOverride = 0;
    unsigned int sampleRateOverride = 0;
};

void testSeparateCaptureStream() {
    auto outBackend = std::make_unique<FakeAudioBackend>();
    FakeAudioBackend* outRaw = outBackend.get();
    outRaw->outputLatencyMsValue = 10.0;
    pl::LooperEngine engine(std::move(outBackend));
    engine.clock().setSampleRate(44100);
    engine.clock().setBpm(240.0); // 1 beat = 11025 frames
    engine.clock().setTimeSignature("4/4");

    pl::EngineStreamConfig outCfg;
    outCfg.outputChannels = 2;
    outCfg.inputChannels = 0;
    outCfg.sampleRate = 44100;
    outCfg.bufferFrames = 512;
    std::string error;
    CHECK(engine.openStream(outCfg, error));

    auto capBackend = std::make_unique<FakeAudioBackend>();
    FakeAudioBackend* capRaw = capBackend.get();
    capRaw->inputLatencyMsValue = 5.0;
    pl::CaptureStreamConfig capCfg;
    capCfg.inputChannels = 2;
    capCfg.sampleRate = 44100;
    capCfg.bufferFrames = 512;
    CHECK(engine.openCaptureStream(std::move(capBackend), capCfg, error));
    CHECK(engine.captureStreamOpen());
    engine.start();
    CHECK(outRaw->running);
    CHECK(capRaw->running);
    // Auto calibration: output 10ms + input 5ms = 15ms.
    CHECK_NEAR(engine.clockCompMs(), 10.0, 1e-6);
    CHECK_NEAR(engine.latencyCompMs(), 15.0, 1e-6);

    auto* buf = engine.findBuffer(1);
    CHECK(buf != nullptr);
    buf->lengthBeats.store(1);
    CHECK(engine.toggleRecord(1) == pl::RecordAction::Armed);

    const unsigned int block = 512;
    std::vector<float> input(block * 2, 0.4f);
    // First output block triggers downbeat and starts recording.
    outRaw->feedOutput(block);
    CHECK(buf->state.load() == pl::BufferState::Recording);
    for (int i = 0; i < 30; ++i) {
        capRaw->feedInput(input, block);
        outRaw->feedOutput(block);
        if (buf->state.load() == pl::BufferState::Playing) break;
    }
    CHECK(buf->state.load() == pl::BufferState::Playing);
    const auto* audio = engine.bufferAudio(1);
    CHECK(audio != nullptr);
    if (audio) {
        CHECK(audio->size() == static_cast<std::size_t>(11025 * 2));
        CHECK_NEAR((*audio)[0], 0.4f, 1e-6f);
    }
    CHECK_NEAR(buf->offsetMs.load(), 15.0, 1e-6);
    CHECK(engine.inputPeak() > 0.0f);
    engine.stop();
    CHECK(!outRaw->running);
    CHECK(!capRaw->running);
}

class FakeMidiBackend : public pl::MidiBackend {
public:
    std::string name() const override { return "fake"; }
    std::vector<pl::MidiPortInfo> listInputPorts(std::string&) override {
        return {{0, "Fake In"}};
    }
    std::vector<pl::MidiPortInfo> listOutputPorts(std::string&) override {
        return {{0, "Fake Out"}};
    }
    bool openInputPort(unsigned int, pl::MidiMessageCallback cb,
                       std::string&) override {
        inCallback = std::move(cb);
        inputOpen = true;
        return true;
    }
    bool openOutputPort(unsigned int, std::string&) override {
        outputOpen = true;
        return true;
    }
    bool openVirtualInputPort(const std::string& name,
                              pl::MidiMessageCallback cb,
                              std::string&) override {
        virtualInputName = name;
        inCallback = std::move(cb);
        inputOpen = true;
        return true;
    }
    bool openVirtualOutputPort(const std::string& name,
                               std::string&) override {
        virtualOutputName = name;
        outputOpen = true;
        return true;
    }
    void closeInputPort() override {
        inputOpen = false;
        inCallback = nullptr;
    }
    void closeOutputPort() override { outputOpen = false; }
    bool isInputOpen() const override { return inputOpen; }
    bool isOutputOpen() const override { return outputOpen; }
    bool sendMessage(const pl::MidiMessage& msg, std::string&) override {
        sent.push_back(msg);
        sentAt.push_back(std::chrono::steady_clock::now());
        return true;
    }
    void inject(const pl::MidiMessage& msg) {
        if (inCallback) inCallback(msg);
    }
    pl::MidiMessageCallback inCallback;
    bool inputOpen = false;
    bool outputOpen = false;
    std::string virtualInputName;
    std::string virtualOutputName;
    std::vector<pl::MidiMessage> sent;
    std::vector<std::chrono::steady_clock::time_point> sentAt;
};

void testAutoLatencyRefresh() {
    auto outBackend = std::make_unique<FakeAudioBackend>();
    FakeAudioBackend* outRaw = outBackend.get();
    outRaw->outputLatencyMsValue = 12.0;
    pl::LooperEngine engine(std::move(outBackend));
    engine.clock().setSampleRate(48000);
    engine.clock().setBpm(120.0);

    pl::EngineStreamConfig outCfg;
    outCfg.outputChannels = 2;
    outCfg.inputChannels = 0;
    outCfg.sampleRate = 48000;
    outCfg.bufferFrames = 256;
    std::string error;
    CHECK(engine.openStream(outCfg, error));
    CHECK_NEAR(engine.clockCompMs(), 12.0, 1e-6);
    CHECK_NEAR(engine.latencyCompMs(), 12.0, 1e-6);

    auto capBackend = std::make_unique<FakeAudioBackend>();
    FakeAudioBackend* capRaw = capBackend.get();
    capRaw->inputLatencyMsValue = 4.0;
    pl::CaptureStreamConfig capCfg;
    capCfg.inputChannels = 2;
    capCfg.sampleRate = 48000;
    capCfg.bufferFrames = 256;
    CHECK(engine.openCaptureStream(std::move(capBackend), capCfg, error));
    CHECK_NEAR(engine.latencyCompMs(), 16.0, 1e-6);

    // Live stream latency becomes known after streaming starts (PipeWire
    // graph delay) and must keep auto compensation in sync.
    outRaw->outputLatencyMsValue = 21.5;
    capRaw->inputLatencyMsValue = 6.5;
    engine.syncControlState();
    CHECK_NEAR(engine.clockCompMs(), 21.5, 1e-6);
    CHECK_NEAR(engine.latencyCompMs(), 28.0, 1e-6);

    // A manual clock compensation must not be overwritten by auto refresh.
    engine.setClockCompAuto(false);
    engine.setClockCompMs(3.0);
    outRaw->outputLatencyMsValue = 33.0;
    engine.syncControlState();
    CHECK_NEAR(engine.clockCompMs(), 3.0, 1e-6);
    CHECK_NEAR(engine.latencyCompMs(), 39.5, 1e-6);
}

void testMidiSync() {
    // Slave: start/stop follow incoming real-time messages.
    {
        pl::LooperEngine engine;
        engine.clock().setSampleRate(48000);
        engine.clock().setBpm(120.0);
        auto fake = std::make_unique<FakeMidiBackend>();
        FakeMidiBackend* raw = fake.get();
        pl::MidiSync sync(engine, std::move(fake));
        std::string error;
        CHECK(sync.startSlave(0, error));
        CHECK(sync.mode() == pl::MidiSyncMode::Slave);
        engine.clock().setPlaying(false);
        raw->inject({0xFC});
        CHECK(!engine.clock().isPlaying());
        raw->inject({0xFA});
        CHECK(engine.clock().isPlaying());
        CHECK_NEAR(engine.clock().exactBeat(), 0.0, 1e-9);
        // At 120 BPM / 48 kHz one 24-PPQN tick is exactly 1000 frames.
        engine.clock().advance(1000);
        raw->inject({0xF8});
        CHECK_NEAR(engine.clock().exactBeat(), 1.0 / 24.0, 1e-6);

        // MIDI Stop must latch: continuous/stray Clock bytes from the master
        // after Stop must not restart transport, BPM estimation or click.
        engine.clock().advance(1000);
        raw->inject({0xF8});
        const double beatBeforeStop = engine.clock().exactBeat();
        raw->inject({0xFC});
        CHECK(!engine.clock().isPlaying());
        engine.clock().setBpm(90.0);
        for (int i = 0; i < 4; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(12));
            raw->inject({0xF8});
            CHECK(!engine.clock().isPlaying());
            CHECK_NEAR(engine.clock().exactBeat(), beatBeforeStop, 1e-9);
            CHECK_NEAR(engine.clock().bpm(), 90.0, 1e-9);
        }

        // Continue resumes from the frozen position; Start rewinds to 0.
        raw->inject({0xFB});
        CHECK(engine.clock().isPlaying());
        CHECK_NEAR(engine.clock().exactBeat(), beatBeforeStop, 1e-9);
        engine.clock().advance(1000);
        raw->inject({0xF8});
        CHECK(engine.clock().exactBeat() > beatBeforeStop);
        raw->inject({0xFC});
        CHECK(!engine.clock().isPlaying());
        raw->inject({0xFA});
        CHECK(engine.clock().isPlaying());
        CHECK_NEAR(engine.clock().exactBeat(), 0.0, 1e-9);

        sync.stop();
        CHECK(sync.mode() == pl::MidiSyncMode::Off);
    }
    // Slave enabled while the master is already running: first clock may
    // auto-start once, but a later Stop still latches until Start/Continue.
    {
        pl::LooperEngine engine;
        engine.clock().setBpm(120.0);
        engine.clock().setPlaying(false);
        auto fake = std::make_unique<FakeMidiBackend>();
        FakeMidiBackend* raw = fake.get();
        pl::MidiSync sync(engine, std::move(fake));
        std::string error;
        CHECK(sync.startSlave(0, error));
        raw->inject({0xF8});
        CHECK(engine.clock().isPlaying());
        raw->inject({0xFC});
        CHECK(!engine.clock().isPlaying());
        raw->inject({0xF8});
        CHECK(!engine.clock().isPlaying());
        sync.stop();
    }
    // Slave phase-lock must not jump exactBeat: callback/clock phase jitter is
    // absorbed by the tiny tempo trim, keeping track playback continuous.
    {
        pl::LooperEngine engine;
        engine.clock().setSampleRate(48000);
        engine.clock().setBpm(120.0);
        auto fake = std::make_unique<FakeMidiBackend>();
        FakeMidiBackend* raw = fake.get();
        pl::MidiSync sync(engine, std::move(fake));
        std::string error;
        CHECK(sync.startSlave(0, error));
        raw->inject({0xFA});
        double previous = engine.clock().exactBeat();
        for (int i = 0; i < 40; ++i) {
            // Simulate audio callback phase jitter around the 1000-frame tick.
            const unsigned int frames =
                1000u + ((i % 2) == 0 ? 220u : -0u) -
                ((i % 2) == 0 ? 0u : 220u);
            engine.clock().advance(frames);
            raw->inject({0xF8});
            const double nowBeat = engine.clock().exactBeat();
            CHECK(nowBeat > previous);
            // No phase snap: step differs from nominal by at most the tiny
            // tempo-trim effect (a syncBeatTo jump would be ~1e-3+ beats).
            const double nominalStep =
                static_cast<double>(frames) / 24000.0;
            CHECK(std::abs((nowBeat - previous) - nominalStep) < 5e-4);
            previous = nowBeat;
        }
        CHECK(std::abs(engine.clock().bpmTrim()) <= 0.5001);
        sync.stop();
    }
    // Virtual application-visible ports: master broadcasts clock to any
    // external subscriber; slave receives clock/transport from connected apps.
    {
        pl::LooperEngine engine;
        engine.clock().setSampleRate(48000);
        engine.clock().setBpm(120.0);
        engine.clock().setPlaying(true);
        auto fake = std::make_unique<FakeMidiBackend>();
        FakeMidiBackend* raw = fake.get();
        pl::MidiSync sync(engine, std::move(fake));
        std::string error;
        CHECK(sync.startMasterVirtual(error));
        CHECK(sync.mode() == pl::MidiSyncMode::Master);
        CHECK(raw->outputOpen);
        CHECK(raw->virtualOutputName == pl::MidiSync::kVirtualOutputName);
        CHECK(sync.activePortIndex() == -1);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        sync.stop();
        CHECK(!raw->outputOpen);
        bool sawStart = false, sawClock = false, sawStop = false;
        for (const auto& m : raw->sent) {
            if (m.empty()) continue;
            if (m[0] == 0xFA) sawStart = true;
            if (m[0] == 0xF8) sawClock = true;
            if (m[0] == 0xFC) sawStop = true;
        }
        CHECK(sawStart);
        CHECK(sawClock);
        CHECK(sawStop);
    }
    {
        pl::LooperEngine engine;
        engine.clock().setSampleRate(48000);
        engine.clock().setBpm(120.0);
        engine.clock().setPlaying(false);
        auto fake = std::make_unique<FakeMidiBackend>();
        FakeMidiBackend* raw = fake.get();
        pl::MidiSync sync(engine, std::move(fake));
        std::string error;
        CHECK(sync.startSlaveVirtual(error));
        CHECK(sync.mode() == pl::MidiSyncMode::Slave);
        CHECK(raw->inputOpen);
        CHECK(raw->virtualInputName == pl::MidiSync::kVirtualInputName);
        CHECK(sync.activePortIndex() == -1);
        raw->inject({0xFA});
        CHECK(engine.clock().isPlaying());
        engine.clock().advance(1000);
        raw->inject({0xF8});
        CHECK(engine.clock().exactBeat() > 0.0);
        sync.stop();
        CHECK(!raw->inputOpen);
    }
    // Slave BPM estimation: jittered incoming clocks must be regressed over a
    // window and deadbanded instead of re-scaling track playback at every tick.
    {
        pl::LooperEngine engine;
        engine.clock().setSampleRate(48000);
        engine.clock().setBpm(120.0);
        auto fake = std::make_unique<FakeMidiBackend>();
        FakeMidiBackend* raw = fake.get();
        pl::MidiSync sync(engine, std::move(fake));
        std::string error;
        CHECK(sync.startSlave(0, error));
        raw->inject({0xFA});
        const auto start = std::chrono::steady_clock::now();
        const double tickMs = 60.0 / (120.0 * 24.0) * 1000.0;
        double lastBpm = engine.clock().bpm();
        int bpmChanges = 0;
        for (int i = 1; i <= 55; ++i) {
            const double jitterMs =
                static_cast<double>((i % 3) - 1) * 1.2;
            const auto target =
                start + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                            std::chrono::duration<double, std::milli>(
                                i * tickMs + jitterMs));
            std::this_thread::sleep_until(target);
            engine.clock().advance(1000);
            raw->inject({0xF8});
            const double bpm = engine.clock().bpm();
            if (std::abs(bpm - lastBpm) > 1e-9) {
                ++bpmChanges;
                lastBpm = bpm;
            }
        }
        CHECK_NEAR(engine.clock().bpm(), 120.0, 2.0);
        CHECK(bpmChanges <= 6);
        sync.stop();
    }
    // Master: sends Start and timing clocks on fixed steady-clock deadlines.
    // The old implementation polled the buffer-quantised TempoClock ticks,
    // producing alternating 17/23 ms intervals and occasional bursts. Verify
    // that real send timestamps now stay tightly locked to the 20.833 ms
    // 24-PPQN period at 120 BPM.
    {
        pl::LooperEngine engine;
        engine.clock().setSampleRate(44100);
        engine.clock().setBpm(120.0);
        engine.clock().setPlaying(true);
        auto fake = std::make_unique<FakeMidiBackend>();
        FakeMidiBackend* raw = fake.get();
        pl::MidiSync sync(engine, std::move(fake));
        std::string error;
        CHECK(sync.startMaster(0, error));
        std::this_thread::sleep_for(std::chrono::milliseconds(1200));
        sync.stop();

        bool sawStart = false;
        bool sawStop = false;
        std::vector<std::chrono::steady_clock::time_point> clockTimes;
        for (std::size_t i = 0; i < raw->sent.size(); ++i) {
            const auto& m = raw->sent[i];
            if (m.empty()) continue;
            if (m[0] == 0xFA) sawStart = true;
            if (m[0] == 0xFC) sawStop = true;
            if (m[0] == 0xF8 && i < raw->sentAt.size()) {
                clockTimes.push_back(raw->sentAt[i]);
            }
        }
        CHECK(sawStart);
        CHECK(sawStop);
        CHECK(clockTimes.size() >= 30);
        if (clockTimes.size() >= 2) {
            const double idealMs = 60.0 / (120.0 * 24.0) * 1000.0;
            double minMs = 1e9;
            double maxMs = 0.0;
            double sumMs = 0.0;
            double maxDevMs = 0.0;
            for (std::size_t i = 1; i < clockTimes.size(); ++i) {
                const double dtMs =
                    std::chrono::duration<double, std::milli>(
                        clockTimes[i] - clockTimes[i - 1])
                        .count();
                minMs = std::min(minMs, dtMs);
                maxMs = std::max(maxMs, dtMs);
                sumMs += dtMs;
                maxDevMs = std::max(maxDevMs, std::abs(dtMs - idealMs));
            }
            const double meanMs =
                sumMs / static_cast<double>(clockTimes.size() - 1);
            std::printf(
                "midi master clock: %zu ticks, interval mean=%.3f ms "
                "min=%.3f max=%.3f maxDev=%.3f ms\n",
                clockTimes.size(), meanMs, minMs, maxMs, maxDevMs);
            // No bunched/double ticks and stable period regardless of audio
            // buffer size (the old code emitted 0 ms intervals on catch-up).
            CHECK(minMs > 12.0);
            CHECK(maxMs < 35.0);
            CHECK(maxDevMs < 4.0);
            CHECK_NEAR(meanMs, idealMs, idealMs * 0.02);
        }
    }
}

void testClockMultipleDownbeatsAndCoherence() {
    pl::TempoClock clock;
    clock.setSampleRate(44100);
    clock.setBpm(120.0);
    clock.setTimeSignature("1/4");
    // 1/4 => every beat is a downbeat; 100000 frames = 4.535 beats.
    auto ev = clock.advance(100000);
    CHECK(ev.beat);
    CHECK(ev.downbeat);
    CHECK(ev.crossingCount == 5);
    int downbeats = 0;
    for (int i = 0; i < ev.crossingCount; ++i) {
        if (ev.crossings[static_cast<std::size_t>(i)].downbeat) ++downbeats;
    }
    CHECK(downbeats == 5);
    CHECK(ev.crossings[0].frameOffset == 0);
    CHECK(ev.crossings[4].frameOffset == 88200);

    // Concurrent phase corrections vs audio-thread advance must keep derived
    // counters coherent (TSan also verifies no data race).
    pl::TempoClock clock2;
    clock2.setSampleRate(44100);
    clock2.setBpm(240.0);
    clock2.setTimeSignature("4/4");
    std::atomic<bool> stop{false};
    std::thread audio([&]() {
        while (!stop.load(std::memory_order_acquire)) {
            clock2.advance(256);
        }
    });
    for (int i = 0; i < 400; ++i) {
        if (i % 5 == 0) clock2.reset();
        if (i % 7 == 0) clock2.setExactBeat(3.5);
        if (i % 11 == 0) clock2.syncBeatTo(2.0, 0.2);
        (void)clock2.absoluteBeat();
        (void)clock2.currentBeat();
        (void)clock2.midiTicks();
        (void)clock2.lastDownbeatBeat();
        (void)clock2.globalFrames();
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    stop.store(true, std::memory_order_release);
    audio.join();
    // Quiescent consistency invariant.
    CHECK(clock2.absoluteBeat() ==
          static_cast<int>(std::floor(clock2.exactBeat())));
    CHECK(clock2.midiTicks() ==
          static_cast<std::int64_t>(std::floor(clock2.exactBeat() * 24.0)));

    // syncBeatTo must also resynchronise lastTotalBeats_ so the next advance
    // does not replay beats that were already crossed by the phase jump.
    pl::TempoClock syncClock;
    syncClock.setSampleRate(44100);
    syncClock.setBpm(240.0); // 1 beat = 11025 frames
    syncClock.setTimeSignature("4/4");
    syncClock.setExactBeat(0.0);
    syncClock.syncBeatTo(3.5, 1.0);
    const auto syncEvents = syncClock.advance(64);
    CHECK(!syncEvents.beat);
    CHECK(syncEvents.crossingCount == 0);
}

void testPasteDuringRecordingPreservesState() {
    pl::LooperEngine engine;
    engine.clock().setSampleRate(44100);
    engine.clock().setBpm(120.0);
    engine.clock().setTimeSignature("4/4");
    engine.setInputLayout(2, 0, 1);

    engine.setBufferAudio(1, {0.1f, 0.2f, 0.3f, 0.4f});
    engine.buffers()[0].name = "Loop";
    engine.buffers()[0].state.store(pl::BufferState::Stopped);
    engine.copyBuffer(1);

    auto* target = engine.findBuffer(2);
    CHECK(target != nullptr);
    target->lengthBeats.store(1);
    CHECK(engine.toggleRecord(2) == pl::RecordAction::Armed);
    const unsigned int block = 256;
    std::vector<float> out(block * 2, 0.0f);
    std::vector<float> in(block * 2, 0.25f);
    render(engine, out, in.data(), block);
    CHECK(engine.recordingBufferId() == 2);
    CHECK(target->state.load() == pl::BufferState::Recording);

    CHECK(engine.pasteBuffer(2));
    render(engine, out, in.data(), block);
    CHECK(engine.recordingBufferId() == -1);
    CHECK(target->state.load() == pl::BufferState::Stopped);
    CHECK(target->name == "Loop");
}

void testRecordRateMismatchRejected() {
    auto outBackend = std::make_unique<FakeAudioBackend>();
    pl::LooperEngine engine(std::move(outBackend));
    engine.clock().setSampleRate(44100);
    engine.clock().setBpm(120.0);
    engine.clock().setTimeSignature("4/4");
    engine.setInputLayout(2, 0, 1);

    std::string error;
    pl::EngineStreamConfig outCfg;
    outCfg.outputChannels = 2;
    outCfg.inputChannels = 0;
    outCfg.sampleRate = 44100;
    outCfg.bufferFrames = 512;
    CHECK(engine.openStream(outCfg, error));

    auto capBackend = std::make_unique<FakeAudioBackend>();
    capBackend->sampleRateOverride = 48000;
    pl::CaptureStreamConfig capCfg;
    capCfg.inputChannels = 2;
    capCfg.sampleRate = 44100;
    capCfg.bufferFrames = 512;
    CHECK(engine.openCaptureStream(std::move(capBackend), capCfg, error));

    // The capture stream negotiates 48 kHz while the output clock runs at
    // 44.1 kHz: arming would create a clip with the wrong frame count.
    CHECK(engine.toggleRecord(1) == pl::RecordAction::None);
    CHECK(engine.armedBufferId() == -1);
    CHECK(engine.findBuffer(1)->state.load() == pl::BufferState::Empty);
}

void testMeterBoundsAndChannelPairClamp() {
    pl::LooperEngine engine;
    engine.clock().setSampleRate(44100);
    engine.clock().setBpm(120.0);
    // 80-channel device with pair indices beyond kMaxMeterChannels (64).
    engine.setInputLayout(80, 70, 71);
    const unsigned int frames = 4;
    const unsigned int channels = 80;
    std::vector<float> in(frames * channels, 0.1f);
    for (unsigned int f = 0; f < frames; ++f) {
        in[f * channels + 63] = 0.9f; // meter-clamped pair index
    }
    std::vector<float> out(frames * 2, 0.0f);
    engine.process(out.data(), in.data(), frames);
    CHECK_NEAR(engine.inputPeak(), 0.9f, 1e-5f);
    CHECK_NEAR(engine.inputChannelPeak(63), 0.9f, 1e-5f);

    engine.setCaptureChannelPair(200, 300);
    std::fill(in.begin(), in.end(), 0.0f);
    for (unsigned int f = 0; f < frames; ++f) {
        in[f * channels + 63] = 0.95f;
    }
    render(engine, out, in.data(), frames);
    CHECK_NEAR(engine.inputPeak(), 0.95f, 1e-5f);
}

void testQuantizedTransitionExactOffset() {
    pl::LooperEngine engine;
    engine.clock().setSampleRate(44100);
    engine.clock().setBpm(120.0); // 22050 frames/beat; downbeat beat4=88200
    engine.clock().setTimeSignature("4/4");
    engine.setBufferAudio(1, std::vector<float>(22050 * 2, 0.5f));
    auto* buf = engine.findBuffer(1);
    CHECK(buf != nullptr);
    buf->state.store(pl::BufferState::Stopped);
    buf->recordedBpm.store(120.0);
    buf->syncBeat.store(0.0);

    const unsigned int block = 1000;
    std::vector<float> out(block * 2, 0.0f);
    render(engine, out, nullptr, block); // consume initial downbeat beat0
    engine.togglePlay(1);
    bool transitioned = false;
    unsigned int transitionOffset = 0;
    bool silenceBefore = true;
    for (int i = 0; i < 200 && !transitioned; ++i) {
        const double startBeat = engine.clock().exactBeat();
        render(engine, out, nullptr, block);
        if (buf->state.load() == pl::BufferState::Playing) {
            transitioned = true;
            const double expected =
                (4.0 - startBeat) * engine.clock().framesPerBeat();
            transitionOffset = static_cast<unsigned int>(std::llround(expected));
            for (unsigned int f = 0; f < transitionOffset && f < block; ++f) {
                if (std::abs(out[f * 2]) > 1e-6f) silenceBefore = false;
            }
            CHECK(silenceBefore);
            CHECK(transitionOffset > 0 && transitionOffset < block);
            CHECK_NEAR(out[transitionOffset * 2], 0.5f, 1e-5f);
        }
    }
    CHECK(transitioned);
}

void testRetiredQueueBackpressure() {
    pl::LooperEngine engine;
    engine.clock().setSampleRate(44100);
    engine.clock().setBpm(120.0);
    std::vector<float> out(64 * 2, 0.0f);
    // Replace buffer 1 many times without ever draining audio->UI events:
    // retired clips pile up in the UI hand-off queue and command processing
    // must back-pressure instead of overflowing/freeing on the audio thread.
    for (int i = 0; i < 1300; ++i) {
        engine.setBufferAudio(1, std::vector<float>(4, 0.01f * (i % 7)));
        render(engine, out, nullptr, 64);
    }
    for (int i = 0; i < 100; ++i) {
        engine.drainAudioEvents();
        render(engine, out, nullptr, 64);
    }
    engine.drainAudioEvents();
    CHECK(engine.bufferAudio(1) != nullptr);
}

void testCommandQueueFullNoGhostArmed() {
    pl::LooperEngine engine;
    engine.clock().setSampleRate(8000);
    engine.clock().setBpm(300.0);
    engine.setInputLayout(2, 0, 1);
    auto* buf = engine.findBuffer(1);
    CHECK(buf != nullptr);
    buf->lengthBeats.store(1);
    for (int i = 0; i < 400; ++i) engine.togglePlay(1); // saturate queue
    CHECK(engine.toggleRecord(1) == pl::RecordAction::None);
    CHECK(engine.armedBufferId() == -1);
    CHECK(buf->state.load() == pl::BufferState::Empty);
}

void testMultipleFinalizationsDrained() {
    pl::LooperEngine engine;
    engine.clock().setSampleRate(44100);
    engine.clock().setBpm(240.0);
    engine.clock().setTimeSignature("1/4"); // downbeat every beat
    engine.setInputLayout(2, 0, 1);
    const unsigned int block = 512;
    std::vector<float> out(block * 2);
    std::vector<float> in(block * 2, 0.25f);
    auto* b1 = engine.findBuffer(1);
    auto* b2 = engine.findBuffer(2);
    CHECK(b1 && b2);
    b1->lengthBeats.store(1);
    b2->lengthBeats.store(1);

    CHECK(engine.toggleRecord(1) == pl::RecordAction::Armed);
    for (int i = 0; i < 400 && b1->state.load() != pl::BufferState::Playing;
         ++i) {
        render(engine, out, in.data(), block);
    }
    CHECK(b1->state.load() == pl::BufferState::Playing);
    CHECK(engine.toggleRecord(2) == pl::RecordAction::Armed);
    for (int i = 0; i < 400 && b2->state.load() != pl::BufferState::Playing;
         ++i) {
        render(engine, out, in.data(), block);
    }
    CHECK(b2->state.load() == pl::BufferState::Playing);
    CHECK(engine.finalizedCounter() >= 2);
    const std::vector<int> ids = engine.takeFinalizedBufferIds();
    CHECK(ids.size() == 2);
    if (ids.size() == 2) {
        CHECK(ids[0] == 1);
        CHECK(ids[1] == 2);
    }
    CHECK(engine.bufferAudio(1) != nullptr);
    CHECK(engine.bufferAudio(2) != nullptr);
}

void testCaptureChannelRenegotiation() {
    auto outBackend = std::make_unique<FakeAudioBackend>();
    pl::LooperEngine engine(std::move(outBackend));
    engine.clock().setSampleRate(44100);
    engine.clock().setBpm(240.0);
    std::string error;
    pl::EngineStreamConfig outCfg;
    outCfg.outputChannels = 2;
    outCfg.inputChannels = 0;
    outCfg.sampleRate = 44100;
    outCfg.bufferFrames = 512;
    CHECK(engine.openStream(outCfg, error));

    auto capBackend = std::make_unique<FakeAudioBackend>();
    FakeAudioBackend* capRaw = capBackend.get();
    capRaw->channelCountOverride = 2;
    capRaw->sampleRateOverride = 44100;
    pl::CaptureStreamConfig capCfg;
    capCfg.inputChannels = 2;
    capCfg.sampleRate = 44100;
    capCfg.bufferFrames = 512;
    CHECK(engine.openCaptureStream(std::move(capBackend), capCfg, error));
    CHECK(engine.captureChannelCount() == 2);

    // Simulate PipeWire renegotiating to 4 channels / 48000 Hz at runtime.
    capRaw->channelCountOverride = 4;
    capRaw->sampleRateOverride = 48000;
    const unsigned int frames = 256;
    std::vector<float> input(frames * 4, 0.1f);
    for (unsigned int f = 0; f < frames; ++f) input[f * 4] = 0.7f;
    std::vector<float> out(frames * 2, 0.0f);
    capRaw->feedInput(input, frames);
    CHECK(engine.captureChannelCount() == 4);
    CHECK_NEAR(engine.inputPeak(), 0.7f, 1e-5f);
    (void)out;
}

void testCapturePrerollUnderrunFlag() {
    auto outBackend = std::make_unique<FakeAudioBackend>();
    pl::LooperEngine engine(std::move(outBackend));
    engine.clock().setSampleRate(192000);
    engine.clock().setBpm(120.0);
    engine.clock().setTimeSignature("1/4");
    std::string error;
    pl::EngineStreamConfig outCfg;
    outCfg.outputChannels = 2;
    outCfg.inputChannels = 0;
    outCfg.sampleRate = 192000;
    outCfg.bufferFrames = 512;
    CHECK(engine.openStream(outCfg, error));

    auto capBackend = std::make_unique<FakeAudioBackend>();
    FakeAudioBackend* capRaw = capBackend.get();
    capRaw->channelCountOverride = 2;
    capRaw->sampleRateOverride = 192000;
    pl::CaptureStreamConfig capCfg;
    capCfg.inputChannels = 2;
    capCfg.sampleRate = 192000;
    capCfg.bufferFrames = 512;
    CHECK(engine.openCaptureStream(std::move(capBackend), capCfg, error));

    auto* buf = engine.findBuffer(1);
    CHECK(buf != nullptr);
    buf->lengthBeats.store(4);
    CHECK(engine.toggleRecord(1) == pl::RecordAction::Armed);

    // Fill the pre-roll ring beyond its 16384-frame capacity before the
    // output downbeat starts the recording.
    const unsigned int block = 512;
    std::vector<float> input(block * 2, 0.3f);
    for (int i = 0; i < 80; ++i) capRaw->feedInput(input, block);

    std::vector<float> out(block * 2, 0.0f);
    render(engine, out, nullptr, block); // downbeat -> start recording
    CHECK(engine.recordingBufferId() == 1);

    // Capture callback arrives much later than the output downbeat: the
    // desired start is older than the pre-roll window and must be flagged.
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    capRaw->feedInput(input, block);
    CHECK(engine.capturePrerollUnderrun());
    engine.finalizeActiveRecording();
}

void testConcurrentAudioUiAndCapture() {
    auto outBackend = std::make_unique<FakeAudioBackend>();
    pl::LooperEngine engine(std::move(outBackend));
    engine.clock().setSampleRate(44100);
    engine.clock().setBpm(240.0);
    engine.clock().setTimeSignature("4/4");
    engine.clock().setPlaying(true);
    engine.setInputLayout(2, 0, 1);
    std::vector<float> tone(22050 * 2, 0.2f);
    engine.setBufferAudio(1, tone);
    engine.setBufferAudio(2, tone);
    engine.buffers()[0].state.store(pl::BufferState::Playing);
    engine.buffers()[0].recordedBpm.store(240.0);
    engine.buffers()[1].state.store(pl::BufferState::Playing);
    engine.buffers()[1].recordedBpm.store(240.0);
    for (int id = 3; id <= 6; ++id) {
        if (auto* b = engine.findBuffer(id)) b->lengthBeats.store(1);
    }

    std::string error;
    pl::EngineStreamConfig outCfg;
    outCfg.outputChannels = 2;
    outCfg.inputChannels = 0;
    outCfg.sampleRate = 44100;
    outCfg.bufferFrames = 512;
    CHECK(engine.openStream(outCfg, error));
    engine.start();
    auto capBackend = std::make_unique<FakeAudioBackend>();
    FakeAudioBackend* capRaw = capBackend.get();
    capRaw->channelCountOverride = 2;
    pl::CaptureStreamConfig capCfg;
    capCfg.inputChannels = 2;
    capCfg.sampleRate = 44100;
    capCfg.bufferFrames = 512;
    // Keep the capture backend alive for feedInput after ownership moves.
    auto* capKeep = capBackend.get();
    std::unique_ptr<pl::AudioBackend> capHolder(std::move(capBackend));
    CHECK(engine.openCaptureStream(std::move(capHolder), capCfg, error));
    (void)capRaw;

    std::atomic<bool> stop{false};
    std::thread audioThread([&]() {
        std::vector<float> out(512 * 2, 0.0f);
        while (!stop.load(std::memory_order_acquire)) {
            std::fill(out.begin(), out.end(), 0.0f);
            engine.process(out.data(), nullptr, 512);
        }
    });
    std::thread capThread([&]() {
        std::vector<float> input(512 * 2, 0.25f);
        while (!stop.load(std::memory_order_acquire)) {
            capKeep->feedInput(input, 512);
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
    });

    for (int i = 0; i < 400; ++i) {
        if (i % 5 == 0) {
            engine.setBufferAudio(1, std::vector<float>(1024, 0.1f));
        }
        if (i % 7 == 0) {
            engine.setBufferAudio(3, std::vector<float>(512, 0.15f));
        }
        if (i % 11 == 0) engine.clearBuffer(3);
        if (i % 13 == 0) engine.togglePlay(2);
        if (i % 17 == 0) engine.copyBuffer(1);
        if (i % 19 == 0) engine.pasteBuffer(2);
        if (i % 23 == 0) engine.swapSlots(0, 1);
        if (i % 29 == 0) engine.movePattern(0, 1);
        if (i % 31 == 0) engine.switchPattern(i % pl::kPatternCount);
        if (i % 37 == 0) {
            const int id = 3 + (i / 37) % 4;
            engine.toggleRecord(id);
        }
        if (i % 41 == 0) engine.finalizeActiveRecording();
        if (i % 43 == 0) {
            if (pl::LoopBuffer* b = engine.findBuffer(2)) {
                b->volume.store(0.5f + 0.001f * static_cast<float>(i % 10));
                b->offsetTargetMs.store(1.0);
                b->muted.store((i % 2) == 0);
            }
        }
        if (i % 47 == 0) {
            engine.clock().syncBeatTo(engine.clock().exactBeat(), 0.1);
        }
        engine.drainAudioEvents();
        (void)engine.takeFinalizedBufferIds();
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    stop.store(true, std::memory_order_release);
    audioThread.join();
    capThread.join();
    engine.drainAudioEvents();
}

void testConcurrentAudioUi() {
    pl::LooperEngine engine;
    engine.clock().setSampleRate(44100);
    engine.clock().setBpm(240.0);
    engine.clock().setTimeSignature("4/4");
    engine.clock().setPlaying(true);
    engine.setInputLayout(2, 0, 1);
    std::vector<float> tone(22050 * 2, 0.2f);
    engine.setBufferAudio(1, tone);
    engine.setBufferAudio(2, tone);
    engine.buffers()[0].state.store(pl::BufferState::Playing);
    engine.buffers()[0].recordedBpm.store(240.0);
    engine.buffers()[1].state.store(pl::BufferState::Playing);
    engine.buffers()[1].recordedBpm.store(240.0);

    std::atomic<bool> stop{false};
    std::thread audioThread([&]() {
        std::vector<float> out(512 * 2, 0.0f);
        while (!stop.load(std::memory_order_acquire)) {
            std::fill(out.begin(), out.end(), 0.0f);
            engine.process(out.data(), nullptr, 512);
        }
    });

    for (int i = 0; i < 300; ++i) {
        if (i % 5 == 0) {
            engine.setBufferAudio(1, std::vector<float>(1024, 0.1f));
        }
        if (i % 7 == 0) {
            engine.setBufferAudio(3, std::vector<float>(512, 0.15f));
        }
        if (i % 11 == 0) engine.clearBuffer(3);
        if (i % 13 == 0) engine.togglePlay(2);
        if (i % 17 == 0) engine.copyBuffer(1);
        if (i % 19 == 0) engine.pasteBuffer(2);
        if (i % 23 == 0) engine.swapSlots(0, 1);
        if (i % 29 == 0) engine.movePattern(0, 1);
        if (i % 31 == 0) {
            if (pl::LoopBuffer* b = engine.findBuffer(2)) {
                b->volume.store(0.5f + 0.001f * static_cast<float>(i % 10));
                b->offsetTargetMs.store(1.0);
                b->muted.store((i % 2) == 0);
            }
        }
        if (i % 33 == 0) {
            engine.clock().syncBeatTo(engine.clock().exactBeat(), 0.1);
        }
        engine.drainAudioEvents();
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    stop.store(true, std::memory_order_release);
    audioThread.join();
    engine.drainAudioEvents();
}

} // namespace

int main() {
    testClock();
    testMixingAndSolo();
    testResamplingQualityNearUnity();
    testQuantizedPlayStop();
    testPatternSwitchPreservesMetadata();
    testMetronome();
    testRecording();
    testPartialFinalizeAndSessionSave();
    testSessionPersistence();
    testSessionLoadValidationAndReset();
    testBufferCopyPaste();
    testPasteDuringRecordingPreservesState();
    testRecordRateMismatchRejected();
    testExportWav();
    testGlobalConfig();
    testSeparateCaptureStream();
    testAutoLatencyRefresh();
    testMidiSync();
    testClockMultipleDownbeatsAndCoherence();
    testMeterBoundsAndChannelPairClamp();
    testQuantizedTransitionExactOffset();
    testRetiredQueueBackpressure();
    testCommandQueueFullNoGhostArmed();
    testMultipleFinalizationsDrained();
    testCaptureChannelRenegotiation();
    testCapturePrerollUnderrunFlag();
    testConcurrentAudioUiAndCapture();
    testConcurrentAudioUi();

    if (g_failures == 0) {
        std::printf("selftest: all checks passed\n");
        return 0;
    }
    std::fprintf(stderr, "selftest: %d failure(s)\n", g_failures);
    return 1;
}
