#include "widgets/device_list.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <curses.h>

#include "ui/draw.hpp"
#include "ui/theme.hpp"

namespace pl {
namespace ui {

DeviceListWidget::DeviceListWidget(std::vector<AudioDeviceInfo>& devices,
                                   const std::set<int>& hiddenDevices,
                                   LooperEngine& engine)
    : devices_(devices), hiddenDevices_(hiddenDevices), engine_(engine) {}

void DeviceListWidget::setInputMode(bool input) {
    if (inputMode_ == input) return;
    inputMode_ = input;
    selected_ = 0;
    scroll_ = 0;
}

void DeviceListWidget::updateInputActivity(
    std::chrono::steady_clock::time_point now) {
    const bool captureOpen =
        engine_.captureStreamOpen() && activeInputId_ != -2;
    const unsigned int channels =
        captureOpen
            ? std::min<unsigned int>(engine_.captureChannelCount(), 64)
            : 0;
    if (!captureOpen || activeInputId_ != activityDeviceId_ ||
        channels != activityChannels_) {
        for (auto& state : inputActivity_) state.reset();
        activityDeviceId_ = activeInputId_;
        activityChannels_ = channels;
        if (!captureOpen) return;
    }
    for (unsigned int ch = 0; ch < channels; ++ch) {
        const float peak = engine_.inputChannelPeak(ch);
        const float db =
            peak > 1.0e-6f ? 20.0f * std::log10(peak) : -120.0f;
        inputActivity_[ch].update(db, now);
    }
}

bool DeviceListWidget::channelActive(unsigned int channel) const {
    return channel < inputActivity_.size() && inputActivity_[channel].active;
}

bool DeviceListWidget::anyChannelActive(unsigned int channels) const {
    const unsigned int count =
        std::min<unsigned int>(channels, inputActivity_.size());
    for (unsigned int ch = 0; ch < count; ++ch) {
        if (inputActivity_[ch].active) return true;
    }
    return false;
}

std::vector<DeviceListWidget::Row> DeviceListWidget::buildRows() const {
    std::vector<Row> rows;
    for (const auto& dev : devices_) {
        if (hiddenDevices_.count(dev.id)) continue;
        const unsigned int ch =
            inputMode_ ? dev.inputChannels : dev.outputChannels;
        if (ch == 0) continue;
        rows.push_back(Row{&dev, false, 0, ch > 1 ? 1u : 0u});
        if (expandedDevices_.count(dev.id)) {
            for (unsigned int i = 0; i < ch; i += 2) {
                const unsigned int second = std::min(i + 1, ch - 1);
                rows.push_back(Row{&dev, true, i, second});
            }
        }
    }
    return rows;
}

void DeviceListWidget::draw(const Rect& area) {
    const auto rows = buildRows();
    if (rows.empty()) {
        putText(area.y + 1, area.x + 2,
                inputMode_ ? "Waiting for input devices..." :
                             "Waiting for output devices...",
                A_DIM);
        return;
    }
    selected_ = std::max(0, std::min(selected_, static_cast<int>(rows.size()) - 1));
    if (selected_ < scroll_) scroll_ = selected_;
    if (selected_ >= scroll_ + area.h) scroll_ = selected_ - area.h + 1;
    scroll_ = std::max(0, scroll_);

    const float gain = inputMode_ ? engine_.inputGain() : engine_.outputGain();
    const float peak = inputMode_ ? engine_.inputPeak() : engine_.outputPeak();
    const int activeId = inputMode_ ? activeInputId_ : activeOutputId_;
    const unsigned int activeFirst =
        inputMode_ ? activeInputFirst_ : activeOutputFirst_;
    const auto now = std::chrono::steady_clock::now();
    updateInputActivity(now);

    for (int row = 0; row < area.h && scroll_ + row < static_cast<int>(rows.size());
         ++row) {
        const int idx = scroll_ + row;
        const Row& item = rows[static_cast<std::size_t>(idx)];
        const AudioDeviceInfo& dev = *item.dev;
        const bool isSel = (idx == selected_);
        const bool isDefault =
            inputMode_ ? dev.isDefaultInput : dev.isDefaultOutput;
        const bool onActiveDevice = (dev.id == activeId);
        const bool isActive = item.isPair
                                  ? (onActiveDevice &&
                                     item.ch0 == activeFirst)
                                  : onActiveDevice;
        int attr = item.isPair
                       ? A_DIM
                       : (isSel ? (colorAttr(ColorRole::Primary) | A_BOLD)
                                : A_NORMAL);
        if (isActive) attr = colorAttr(ColorRole::Active) | A_BOLD;
        const bool expanded = expandedDevices_.count(dev.id) > 0;

        const int barWidth = std::min(40, std::max(12, area.w / 3));
        const int descWidth = std::max(10, area.w - barWidth - 18);
        std::string prefix = std::string(isSel ? ">" : " ") +
                             (isActive ? "*" : " ") + " ";
        std::string ioTag =
            inputMode_ ? (dev.isApplicationStream ? "[APP] " : "[IN ] ")
                       : "[OUT] ";
        if (inputMode_ && onActiveDevice) {
            if (engine_.recordingBufferId() >= 0) {
                char recTag[16];
                std::snprintf(recTag, sizeof(recTag), "[R%3.0f%%]",
                              engine_.recordingProgress() * 100.0f);
                ioTag = recTag;
            } else if (engine_.armedBufferId() >= 0) {
                ioTag = "[ARM] ";
            }
        }
        bool showActivity = false;
        if (inputMode_ && onActiveDevice) {
            if (item.isPair) {
                showActivity = channelActive(item.ch0) ||
                               channelActive(item.ch1);
            } else {
                showActivity = anyChannelActive(dev.inputChannels);
            }
        }
        std::string line;
        if (item.isPair) {
            line = prefix + ioTag + "Ch " + std::to_string(item.ch0 + 1) + "/" +
                   std::to_string(item.ch1 + 1);
        } else {
            const char* icon = expanded ? "v " : "> ";
            int nameWidth = descWidth - (isDefault ? 4 : 0) -
                            (showActivity ? 4 : 0);
            if (nameWidth < 4) nameWidth = 4;
            line = prefix + ioTag + icon +
                   fitText(dev.displayName, nameWidth);
            if (isDefault) line += " [D]";
        }
        putText(area.y + row, area.x + 2, fitText(line, descWidth + 16), attr);
        if (showActivity) {
            const std::string activityTag = " [~]";
            const int tagX = area.x + 2 + static_cast<int>(line.size());
            if (tagX + static_cast<int>(activityTag.size()) <=
                area.x + area.w) {
                putText(area.y + row, tagX, activityTag,
                        colorAttr(ColorRole::Accent) | A_BOLD);
            }
        }

        // Only the active capture/playback device has real metering. For an
        // active multichannel input device, each unfolded stereo pair shows
        // its own channel-pair peak (all channels come from the same stream).
        float rowPeak = peak;
        bool showBar = false;
        if (onActiveDevice) {
            if (inputMode_) {
                showBar = true;
                if (item.isPair) {
                    rowPeak = std::max(engine_.inputChannelPeak(item.ch0),
                                       engine_.inputChannelPeak(item.ch1));
                } else {
                    float maxPeak = 0.0f;
                    const unsigned int n =
                        std::min<unsigned>(dev.inputChannels, 64);
                    for (unsigned int ch = 0; ch < n; ++ch) {
                        maxPeak = std::max(maxPeak,
                                           engine_.inputChannelPeak(ch));
                    }
                    rowPeak = maxPeak;
                }
            } else {
                showBar = !item.isPair || item.ch0 == activeFirst;
            }
        }
        const int barX = area.x + std::min(area.w - barWidth - 2,
                                          descWidth + 20);
        if (showBar && barX > area.x &&
            barX + barWidth < area.x + area.w && barWidth > 8) {
            drawVolumeBar(area.y + row, barX, barWidth, gain, rowPeak,
                          gain <= 0.0f);
        }
    }
}

bool DeviceListWidget::handleKey(int key) {
    const auto rows = buildRows();
    if (rows.empty()) return false;
    const int maxIdx = static_cast<int>(rows.size()) - 1;
    if (key == 'j' || key == KEY_DOWN) {
        selected_ = std::min(maxIdx, selected_ + 1);
        return true;
    }
    if (key == 'k' || key == KEY_UP) {
        selected_ = std::max(0, selected_ - 1);
        return true;
    }
    if (key == KEY_ENTER || key == 10 || key == 13) {
        const Row& row = rows[static_cast<std::size_t>(
            std::max(0, std::min(selected_, maxIdx)))];
        if (!row.isPair && row.dev) {
            if (expandedDevices_.count(row.dev->id)) {
                expandedDevices_.erase(row.dev->id);
            } else {
                expandedDevices_.insert(row.dev->id);
            }
        }
        return true;
    }
    if (key == 'l' || key == KEY_RIGHT) {
        if (inputMode_) engine_.setInputGain(engine_.inputGain() + 0.01f);
        else engine_.setOutputGain(engine_.outputGain() + 0.01f);
        return true;
    }
    if (key == 'h' || key == KEY_LEFT) {
        if (inputMode_) engine_.setInputGain(engine_.inputGain() - 0.01f);
        else engine_.setOutputGain(engine_.outputGain() - 0.01f);
        return true;
    }
    return false;
}

const AudioDeviceInfo* DeviceListWidget::selectedDevice() const {
    const auto rows = buildRows();
    if (rows.empty()) return nullptr;
    const int idx = std::max(0, std::min(selected_,
                                          static_cast<int>(rows.size()) - 1));
    return rows[static_cast<std::size_t>(idx)].dev;
}

bool DeviceListWidget::selectedIsPair() const {
    const auto rows = buildRows();
    if (rows.empty()) return false;
    const int idx = std::max(0, std::min(selected_,
                                          static_cast<int>(rows.size()) - 1));
    return rows[static_cast<std::size_t>(idx)].isPair;
}

unsigned int DeviceListWidget::selectedFirstChannel() const {
    const auto rows = buildRows();
    if (rows.empty()) return 0;
    const int idx = std::max(0, std::min(selected_,
                                          static_cast<int>(rows.size()) - 1));
    return rows[static_cast<std::size_t>(idx)].ch0;
}

CardsViewWidget::CardsViewWidget(std::vector<AudioDeviceInfo>& devices,
                                 std::set<int>& hiddenDevices)
    : devices_(devices), hiddenDevices_(hiddenDevices) {}

void CardsViewWidget::draw(const Rect& area) {
    putText(area.y, area.x + 4, "Hardware / Cards Configuration",
            colorAttr(ColorRole::Primary) | A_BOLD);
    putText(area.y + 1, area.x + 4,
            "Select which devices appear in F1/F2 menus (Space to toggle visibility):",
            A_DIM);
    if (devices_.empty()) {
        putText(area.y + 3, area.x + 4, "No audio devices found.", A_DIM);
        return;
    }
    const int listTop = area.y + 3;
    const int listHeight = std::max(1, area.h - 5);
    selected_ = std::max(0, std::min(selected_,
                                     static_cast<int>(devices_.size()) - 1));
    if (selected_ < scroll_) scroll_ = selected_;
    if (selected_ >= scroll_ + listHeight) scroll_ = selected_ - listHeight + 1;
    scroll_ = std::max(0, scroll_);

    for (int row = 0; row < listHeight &&
                      scroll_ + row < static_cast<int>(devices_.size());
         ++row) {
        const int idx = scroll_ + row;
        const AudioDeviceInfo& dev = devices_[static_cast<std::size_t>(idx)];
        const bool isSel = (idx == selected_);
        const bool hidden = hiddenDevices_.count(dev.id) > 0;
        const int attr = isSel ? (colorAttr(ColorRole::Primary) | A_BOLD)
                               : (hidden ? A_DIM : A_NORMAL);

        const std::string line =
            std::string(isSel ? "> " : "  ") + (hidden ? "[ ] " : "[X] ") +
            fitText(dev.displayName, std::max(8, area.w - 24)) +
            "  in:" + std::to_string(dev.inputChannels) +
            " out:" + std::to_string(dev.outputChannels);
        putText(listTop + row, area.x + 4, fitText(line, area.w - 5), attr);
    }
    putText(area.y + area.h - 1, area.x + 4,
            "Space/Enter: Show/Hide device in F1/F2", A_DIM);
}

bool CardsViewWidget::handleKey(int key) {
    if (devices_.empty()) return false;
    const int maxIdx = static_cast<int>(devices_.size()) - 1;
    selected_ = std::max(0, std::min(selected_, maxIdx));
    if (key == 'j' || key == KEY_DOWN) {
        selected_ = std::min(maxIdx, selected_ + 1);
        return true;
    }
    if (key == 'k' || key == KEY_UP) {
        selected_ = std::max(0, selected_ - 1);
        return true;
    }
    if (key == ' ' || key == KEY_ENTER || key == 10 || key == 13) {
        const int id =
            devices_[static_cast<std::size_t>(
                         std::max(0, std::min(selected_, maxIdx)))]
                .id;
        if (hiddenDevices_.count(id)) hiddenDevices_.erase(id);
        else hiddenDevices_.insert(id);
        return true;
    }
    return false;
}

} // namespace ui
} // namespace pl
