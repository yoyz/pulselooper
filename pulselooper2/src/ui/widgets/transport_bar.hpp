#pragma once

#include <string>

#include "core/looper_engine.hpp"
#include "ui/widget.hpp"

namespace pl {
namespace ui {

class TabBar : public Widget {
public:
    explicit TabBar(std::string version);
    void setActiveMode(int mode) { activeMode_ = mode; }
    void draw(const Rect& area) override;

private:
    std::string version_;
    int activeMode_ = 1;
};

class TransportBar : public Widget {
public:
    explicit TransportBar(LooperEngine& engine);
    void setMidiStatus(std::string status) { midiStatus_ = std::move(status); }
    void draw(const Rect& area) override;

private:
    LooperEngine& engine_;
    std::string midiStatus_ = "OFF";
};

class StatusBar : public Widget {
public:
    void setHint(std::string hint) { hint_ = std::move(hint); }
    void setMessage(std::string msg);
    void draw(const Rect& area) override;

private:
    std::string hint_;
    std::string message_;
    double messageTime_ = -1.0;
};

} // namespace ui
} // namespace pl
