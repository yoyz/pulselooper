#pragma once

#include <array>
#include <chrono>
#include <deque>
#include <set>
#include <vector>

#include "backend/audio_backend.hpp"
#include "core/looper_engine.hpp"
#include "ui/widget.hpp"

namespace pl {
namespace ui {

// F1 / F2 device browser. Filters devices by direction and hidden set,
// supports multichannel stereo-pair unfolding (Space), software gain
// adjustment (h/l) with live meters, and scrolls when needed.
class DeviceListWidget : public Widget {
public:
    struct Row {
        const AudioDeviceInfo* dev = nullptr;
        bool isPair = false;
        unsigned int ch0 = 0;
        unsigned int ch1 = 1;
    };

    DeviceListWidget(std::vector<AudioDeviceInfo>& devices,
                     const std::set<int>& hiddenDevices,
                     LooperEngine& engine);

    void setInputMode(bool input);
    void setActiveInput(int deviceId, unsigned int firstChannel) {
        activeInputId_ = deviceId;
        activeInputFirst_ = firstChannel;
    }
    void setActiveOutput(int deviceId, unsigned int firstChannel) {
        activeOutputId_ = deviceId;
        activeOutputFirst_ = firstChannel;
    }

    void draw(const Rect& area) override;
    bool handleKey(int key) override;

    const AudioDeviceInfo* selectedDevice() const;
    bool selectedIsPair() const;
    unsigned int selectedFirstChannel() const;
    int selectedIndex() const { return selected_; }

private:
    // Per-channel peak history used by the small "[~]" activity indicator
    // shown next to active input names/pairs. It lights up when the smoothed
    // peak level moves by at least 9 dB within a ~1 s sliding window, with a
    // short hold so it does not flicker, and fades out when the input becomes
    // stable/silent again.
    struct ActivityState {
        struct Sample {
            std::chrono::steady_clock::time_point time;
            float db = -120.0f;
        };
        static constexpr std::chrono::milliseconds kWindow{1000};
        static constexpr std::chrono::milliseconds kSamplePeriod{20};
        static constexpr std::chrono::milliseconds kHold{350};
        static constexpr float kRunThresholdDb = 9.0f;
        static constexpr float kNoiseFloorDb = -75.0f;

        std::deque<Sample> history;
        std::chrono::steady_clock::time_point lastSample{};
        std::chrono::steady_clock::time_point activeUntil{};
        bool active = false;

        void reset() {
            history.clear();
            lastSample = {};
            activeUntil = {};
            active = false;
        }

        void update(float db, std::chrono::steady_clock::time_point now) {
            const bool first = (lastSample.time_since_epoch().count() == 0);
            if (first ||
                now - lastSample > std::chrono::milliseconds(250)) {
                history.clear();
            }
            if (first || now - lastSample >= kSamplePeriod) {
                history.push_back(Sample{now, db});
                lastSample = now;
            }
            while (!history.empty() && now - history.front().time > kWindow) {
                history.pop_front();
            }
            if (history.size() >= 5) {
                float minDb = history.front().db;
                float maxDb = history.front().db;
                for (const auto& sample : history) {
                    if (sample.db < minDb) minDb = sample.db;
                    if (sample.db > maxDb) maxDb = sample.db;
                }
                if (maxDb > kNoiseFloorDb &&
                    (maxDb - minDb) >= kRunThresholdDb) {
                    activeUntil = now + kHold;
                }
            }
            active = now < activeUntil;
        }
    };

    std::vector<Row> buildRows() const;
    void updateInputActivity(std::chrono::steady_clock::time_point now);
    bool channelActive(unsigned int channel) const;
    bool anyChannelActive(unsigned int channels) const;

    std::vector<AudioDeviceInfo>& devices_;
    const std::set<int>& hiddenDevices_;
    LooperEngine& engine_;
    bool inputMode_ = false;
    int selected_ = 0;
    int scroll_ = 0;
    std::set<int> expandedDevices_;
    int activeInputId_ = -2;
    unsigned int activeInputFirst_ = 0;
    int activeOutputId_ = -2;
    unsigned int activeOutputFirst_ = 0;
    std::array<ActivityState, 64> inputActivity_;
    int activityDeviceId_ = -2;
    unsigned int activityChannels_ = 0;
};

// F3 cards configuration view: toggle visibility of each device in F1/F2.
class CardsViewWidget : public Widget {
public:
    CardsViewWidget(std::vector<AudioDeviceInfo>& devices,
                    std::set<int>& hiddenDevices);

    void draw(const Rect& area) override;
    bool handleKey(int key) override;

private:
    std::vector<AudioDeviceInfo>& devices_;
    std::set<int>& hiddenDevices_;
    int selected_ = 0;
    int scroll_ = 0;
};

} // namespace ui
} // namespace pl
