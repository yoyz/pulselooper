#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "backend/audio_backend.hpp"
#include "core/config.hpp"
#include "core/looper_engine.hpp"
#include "core/midi_sync.hpp"
#include "ui/widgets/buffer_list.hpp"
#include "ui/widgets/device_list.hpp"
#include "ui/widgets/dropdown.hpp"
#include "ui/widgets/pattern_menu.hpp"
#include "ui/widgets/text_input.hpp"
#include "ui/widgets/transport_bar.hpp"

namespace pl {
namespace ui {

// TUI application: owns the engine, the MIDI sync manager, the widget set
// and the modal stack. Layout and key routing live here; rendering and
// interaction details live in the widgets.
class App {
public:
    App(std::string workspaceDir,
        std::string backendSpec,
        std::unique_ptr<AudioBackend> backend);
    ~App();

    int run();

private:
    void refreshDevices();
    void startDeviceRefreshWorker();
    void stopDeviceRefreshWorker();
    void applyPendingDevices();
    std::vector<AudioDeviceInfo> collectDevicesLocked();
    void resolveStoredOutputDevice();
    void resolveStoredInputDevice();
    bool openAudio();
    bool openCapture(double sampleRate, std::string& error);
    bool openCaptureOnly();
    void showStatus(const std::string& msg);
    void setMode(int mode);
    void draw();
    void handleInput(int key);
    bool handleGlobalKey(int key);
    void writeWorkspaceReadme();

    void openTimeSigMenu();
    void openBufferSelect();
    void promptBpm();
    void openOptionsMenu();
    void openMidiMenu();
    void adjustOption(int delta, int optionIndex);
    std::vector<std::string> buildOptionsList() const;

    void promptRenameBuffer(int bufferId);
    void promptRenamePattern(int patternIndex);
    void startExport();
    void toggleRecordTarget();
    void useSelectedDevice();
    void refreshMidiStatus();
    void saveConfig();
    void persistPendingRecording();
    LoopBuffer* findCurrentBuffer(int id);
    const AudioDeviceInfo* findDevice(int id, bool input) const;

    std::string workspace_;
    std::string backendSpec_;
    std::unique_ptr<LooperEngine> engine_;
    std::unique_ptr<MidiSync> midiSync_;
    GlobalConfig config_;

    std::vector<AudioDeviceInfo> devices_;
    std::set<int> hiddenDevices_;
    int mode_ = 1;
    int themeIdx_ = 0;
    int targetBufferId_ = 1;
    int outputDeviceId_ = kDefaultDevice;
    int inputDeviceId_ = kDefaultDevice;
    unsigned int outputFirstChannel_ = 0;
    unsigned int inputFirstChannel_ = 0;
    unsigned int bufferFrames_ = 1024;
    bool running_ = true;
    bool captureReady_ = false;
    int activeInputDeviceId_ = -2;
    unsigned int activeInputFirstChannel_ = 0;
    int activeOutputDeviceId_ = -2;
    unsigned int activeOutputFirstChannel_ = 0;
    int lastW_ = -1;
    int lastH_ = -1;
    std::set<int> dirtyRawBuffers_;
    bool metadataDirty_ = false;
    std::chrono::steady_clock::time_point nextPersistRetry_{};
    std::string initialStatus_;

    // Background device enumeration (keeps PipeWire app-stream context
    // connects off the TUI thread).
    std::thread deviceRefreshThread_;
    std::atomic<bool> deviceRefreshStop_{false};
    std::mutex deviceRefreshWaitMutex_;
    std::condition_variable deviceRefreshCv_;
    std::recursive_mutex deviceQueryMutex_;
    std::mutex deviceSnapshotMutex_;
    std::vector<AudioDeviceInfo> pendingDevices_;
    bool pendingDevicesDirty_ = false;
    std::atomic<bool> hasDeviceList_{false};
    bool deviceRefreshStarted_ = false;

    std::unique_ptr<TabBar> tabBar_;
    std::unique_ptr<TransportBar> transportBar_;
    std::unique_ptr<StatusBar> statusBar_;
    std::unique_ptr<DeviceListWidget> deviceList_;
    std::unique_ptr<CardsViewWidget> cardsView_;
    std::unique_ptr<BufferListWidget> bufferList_;
    std::unique_ptr<PatternMenuWidget> patternMenu_;
    std::unique_ptr<DropdownWidget> dropdown_;
    std::unique_ptr<TextInputWidget> textInput_;
};

} // namespace ui
} // namespace pl
