#include "widgets/transport_bar.hpp"

#include <cstdio>
#include <ctime>
#include <curses.h>

#include "ui/draw.hpp"
#include "ui/theme.hpp"

namespace pl {
namespace ui {

TabBar::TabBar(std::string version) : version_(std::move(version)) {}

void TabBar::draw(const Rect& area) {
    static const char* tabs[] = {" F1: Output ", " F2: Input ", " F3: Cards ",
                                 " F4: Looper "};
    for (int i = 0; i < 4; ++i) {
        const int attr = (activeMode_ == i + 1)
                             ? (colorAttr(ColorRole::Primary) | A_REVERSE)
                             : A_NORMAL;
        putText(area.y, area.x + i * 15, tabs[i], attr);
    }
    const std::string ver = " Ver: " + version_ + " ";
    const int vx = area.x + area.w - static_cast<int>(ver.size());
    if (vx > area.x + 60) {
        putText(area.y, vx, ver, colorAttr(ColorRole::Primary) | A_DIM);
    }
}

TransportBar::TransportBar(LooperEngine& engine) : engine_(engine) {}

void TransportBar::draw(const Rect& area) {
    const TempoClock& clock = engine_.clock();
    const std::string patternName =
        engine_.patterns()[engine_.currentPatternIndex()].name;
    const char* playIcon = clock.isPlaying() ? ">" : "#";
    const char* metroStatus = engine_.metronomeEnabled() ? "ON" : "OFF";

    std::string beatStr;
    for (int i = 1; i <= clock.beatsPerMeasure(); ++i) {
        if (i > 1) beatStr += ' ';
        if (i == clock.currentBeat() && clock.isPlaying()) {
            beatStr += "[" + std::to_string(i) + "]";
        } else {
            beatStr += " " + std::to_string(i) + " ";
        }
    }

    char bpmBuf[24];
    std::snprintf(bpmBuf, sizeof(bpmBuf), "%.2f", clock.bpm());
    const std::string text =
        std::string(" [") + playIcon + "] (Spc) | PAT: " + patternName +
        " | BPM: " + bpmBuf + " (+/- , . B) | SIG: " +
        clock.timeSignature() + " [t]" +
        " | BEAT: " + beatStr + " | MET: " + metroStatus + " [c]" +
        " | MIDI: " + midiStatus_;
    putText(area.y, area.x, fitText(text, area.w - 1),
            colorAttr(ColorRole::Primary) | A_BOLD);
}

void StatusBar::setMessage(std::string msg) {
    message_ = std::move(msg);
    messageTime_ = static_cast<double>(std::time(nullptr));
}

void StatusBar::draw(const Rect& area) {
    if (!hint_.empty()) {
        putText(area.y, area.x + 2, fitText(hint_, area.w - 4), A_DIM);
    }
    if (!message_.empty()) {
        const double now = static_cast<double>(std::time(nullptr));
        if (now - messageTime_ < 3.0) {
            const int mx = area.x + area.w - static_cast<int>(message_.size()) - 2;
            if (mx > area.x + 2) {
                putText(area.y, mx, message_,
                        colorAttr(ColorRole::Accent) | A_BOLD);
            }
        }
    }
}

} // namespace ui
} // namespace pl
