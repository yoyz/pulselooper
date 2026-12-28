#pragma once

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
    std::vector<Row> buildRows() const;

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
