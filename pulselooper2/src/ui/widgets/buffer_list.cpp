#include "widgets/buffer_list.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <curses.h>

#include "ui/draw.hpp"
#include "ui/theme.hpp"

namespace pl {
namespace ui {

BufferListWidget::BufferListWidget(LooperEngine& engine) : engine_(engine) {}

void BufferListWidget::setSelectedIndex(int index) {
    const int rowCount = 1 + static_cast<int>(engine_.buffers().size());
    selected_ = std::max(0, std::min(index, rowCount - 1));
}

LoopBuffer* BufferListWidget::selectedBuffer() {
    if (selected_ <= 0) return nullptr;
    auto& bufs = engine_.buffers();
    const int idx = selected_ - 1;
    if (idx < 0 || idx >= static_cast<int>(bufs.size())) return nullptr;
    return &bufs[static_cast<std::size_t>(idx)];
}

void BufferListWidget::drawRow(int y, const Rect& area, int rowIndex,
                               bool isSel) {
    const int rowAttr = isSel ? (colorAttr(ColorRole::Primary) | A_BOLD)
                              : A_NORMAL;
    if (rowIndex == 0) {
        // Synthetic CLICK row (global metronome state).
        const bool muted = engine_.metronomeMuted();
        const char* state = engine_.metronomeEnabled() ? "METRO" : "OFF";
        putText(y, area.x + 2, isSel ? "> " : "  ", rowAttr);
        putText(y, area.x + 4, "[", rowAttr);
        putText(y, area.x + 5, muted ? "M" : "-",
                muted ? (colorAttr(ColorRole::Alert) | A_BOLD) : A_DIM);
        putText(y, area.x + 7, "-", A_DIM);
        putText(y, area.x + 8, "] ", rowAttr);
        char info[64];
        std::snprintf(info, sizeof(info), "CLICK      [%s %+5.1fms]",
                      engine_.clockCompAuto() ? "AUTO" : "MAN ",
                      engine_.clockCompMs());
        putText(y, area.x + 10, info, rowAttr);
        const std::string st = state;
        const int pad = std::max(0, (11 - static_cast<int>(st.size())) / 2);
        const std::string cell = std::string(static_cast<std::size_t>(pad), ' ') + st;
        putText(y, area.x + 36, "[" + padRight(cell, 11) + "]",
                colorAttr(ColorRole::Accent));
        putText(y, area.x + 50, "|----------|", A_DIM);
        const int barX = area.x + 63;
        const int barWidth = area.x + area.w - 2 - barX;
        if (barWidth > 8) {
            drawVolumeBar(y, barX, barWidth, engine_.metronomeVolume(), 0.0f,
                          muted);
        }
        return;
    }

    auto& bufs = engine_.buffers();
    const int idx = rowIndex - 1;
    if (idx < 0 || idx >= static_cast<int>(bufs.size())) return;
    const LoopBuffer& buf = bufs[static_cast<std::size_t>(idx)];

    int stateColor = A_DIM;
    switch (buf.state.load()) {
        case BufferState::Playing:
            stateColor = colorAttr(ColorRole::Active) | A_BOLD;
            break;
        case BufferState::Recording:
            stateColor = colorAttr(ColorRole::Alert) | A_BOLD;
            break;
        case BufferState::Armed:
            stateColor = colorAttr(ColorRole::Accent) | A_BOLD;
            break;
        case BufferState::QueuedPlay:
            stateColor = colorAttr(ColorRole::Active) | A_BLINK;
            break;
        case BufferState::QueuedStop:
            stateColor = colorAttr(ColorRole::Accent) | A_BLINK;
            break;
        case BufferState::Stopped:
            stateColor = colorAttr(ColorRole::Primary);
            break;
        case BufferState::Empty:
            stateColor = A_DIM;
            break;
    }

    putText(y, area.x + 2, isSel ? "> " : "  ", rowAttr);
    putText(y, area.x + 4, "[", rowAttr);
    const bool rowMuted = buf.muted.load();
    const bool rowSoloed = buf.soloed.load();
    putText(y, area.x + 5, rowMuted ? "M" : "-",
            rowMuted ? (colorAttr(ColorRole::Alert) | A_BOLD) : A_DIM);
    putText(y, area.x + 7, rowSoloed ? "S" : "-",
            rowSoloed ? (colorAttr(ColorRole::Accent) | A_BOLD) : A_DIM);
    putText(y, area.x + 8, "] ", rowAttr);

    const std::string name = marquee(buf.name, 10);
    char info[64];
    std::snprintf(info, sizeof(info), "[%02dB %+04.0fms]",
                  buf.lengthBeats.load(), buf.offsetMs.load());
    putText(y, area.x + 10, (name + " " + info + ": ").substr(0, 27), rowAttr);

    const BufferState bufState = buf.state.load();
    const std::string state = toString(bufState);
    const int pad = std::max(0, (11 - static_cast<int>(state.size())) / 2);
    const std::string stateCell =
        std::string(static_cast<std::size_t>(pad), ' ') + state;
    putText(y, area.x + 36, "[" + padRight(stateCell, 11) + "]", stateColor);

    if (bufState == BufferState::Recording &&
        engine_.recordingBufferId() == buf.id.load()) {
        putText(y, area.x + 50,
                progressBar(engine_.recordingProgress(), 10), stateColor);
    } else if (bufState == BufferState::Playing ||
               bufState == BufferState::QueuedStop) {
        putText(y, area.x + 50,
                progressBar(buf.playheadRatio.load(), 10), stateColor);
    } else {
        putText(y, area.x + 50, "|----------|", stateColor);
    }

    const int barX = area.x + 63;
    const int barWidth = area.x + area.w - 2 - barX;
    if (barWidth > 8) {
        drawVolumeBar(y, barX, barWidth, buf.volume.load(),
                      buf.peak.load(), rowMuted);
    }
}

void BufferListWidget::draw(const Rect& area) {
    const int rowCount = 1 + static_cast<int>(engine_.buffers().size());
    if (rowCount <= 1) return;
    setSelectedIndex(selected_);
    if (selected_ < scroll_) scroll_ = selected_;
    if (selected_ >= scroll_ + area.h) scroll_ = selected_ - area.h + 1;
    scroll_ = std::max(0, std::min(scroll_, std::max(0, rowCount - area.h)));

    for (int row = 0; row < area.h && scroll_ + row < rowCount; ++row) {
        const int idx = scroll_ + row;
        drawRow(area.y + row, area, idx, idx == selected_);
    }
}

void BufferListWidget::toggleClickMute() {
    engine_.setMetronomeMuted(!engine_.metronomeMuted());
    if (onStatus) {
        onStatus(engine_.metronomeMuted() ? "Metronome muted"
                                          : "Metronome unmuted");
    }
}

bool BufferListWidget::handleKey(int key) {
    const auto& bufs = engine_.buffers();
    if (bufs.empty()) return false;
    const int rowCount = 1 + static_cast<int>(bufs.size());
    setSelectedIndex(selected_);

    if (key == 'j' || key == KEY_DOWN) {
        if (selected_ < rowCount - 1) ++selected_;
        return true;
    }
    if (key == 'k' || key == KEY_UP) {
        if (selected_ > 0) --selected_;
        return true;
    }

    if (selected_ == 0) {
        // CLICK (clock) row controls: h/l metronome volume, m mute, and
        // < > / , . adjust the clock compensation by 1 ms (manual mode).
        if (key == 'm') {
            toggleClickMute();
            return true;
        }
        if (key == 'l' || key == KEY_RIGHT) {
            engine_.setMetronomeVolume(engine_.metronomeVolume() + 0.05f);
            return true;
        }
        if (key == 'h' || key == KEY_LEFT) {
            engine_.setMetronomeVolume(engine_.metronomeVolume() - 0.05f);
            return true;
        }
        if (key == '<' || key == ',' || key == '>' || key == '.') {
            const double delta = (key == '>' || key == '.') ? 1.0 : -1.0;
            engine_.setClockCompAuto(false);
            const double next =
                std::round((engine_.clockCompMs() + delta) * 10.0) / 10.0;
            engine_.setClockCompMs(next);
            const char* mode = engine_.clockCompAuto() ? "AUTO" : "MAN";
            char msg[64];
            std::snprintf(msg, sizeof(msg), "Clock comp: %s %+.1f ms", mode,
                          engine_.clockCompMs());
            if (onStatus) onStatus(msg);
            if (onSaveConfig) onSaveConfig();
            return true;
        }
        return false;
    }

    LoopBuffer* buf = selectedBuffer();
    if (!buf) return false;

    if (key == 'J' || key == KEY_SF) {
        if (selected_ < rowCount - 1) {
            engine_.swapSlots(selected_ - 1, selected_);
            ++selected_;
        }
        return true;
    }
    if (key == 'K' || key == KEY_SR) {
        if (selected_ > 1) {
            engine_.swapSlots(selected_ - 1, selected_ - 2);
            --selected_;
        }
        return true;
    }
    if (key == KEY_ENTER || key == 10 || key == 13) {
        engine_.togglePlay(buf->id.load());
        return true;
    }
    if (key == 'm') {
        buf->muted.store(!buf->muted.load());
        return true;
    }
    if (key == 's') {
        buf->soloed.store(!buf->soloed.load());
        return true;
    }
    if (key == 'l' || key == KEY_RIGHT) {
        buf->volume.store(std::min(1.5f, buf->volume.load() + 0.05f));
        return true;
    }
    if (key == 'h' || key == KEY_LEFT) {
        buf->volume.store(std::max(0.0f, buf->volume.load() - 0.05f));
        return true;
    }
    if (key == ']' || key == KEY_PPAGE) {
        const int step = engine_.clock().beatsPerMeasure();
        buf->lengthBeats.store(
            std::min(64, buf->lengthBeats.load() + step));
        return true;
    }
    if (key == '[' || key == KEY_NPAGE) {
        const int step = engine_.clock().beatsPerMeasure();
        buf->lengthBeats.store(
            std::max(step, buf->lengthBeats.load() - step));
        return true;
    }
    if (key == '>' || key == '.') {
        buf->offsetTargetMs.store(buf->offsetTargetMs.load() + 1.0);
        return true;
    }
    if (key == '<' || key == ',') {
        buf->offsetTargetMs.store(buf->offsetTargetMs.load() - 1.0);
        return true;
    }
    if (key == 'r') {
        if (onRecord) onRecord(buf->id.load());
        return true;
    }
    if (key == 'n') {
        if (onRename) onRename(buf->id.load());
        return true;
    }
    if (key == 'p') {
        if (onOpenPatterns) onOpenPatterns();
        return true;
    }
    if (key == 'e') {
        if (onExport) onExport();
        return true;
    }
    if (key == 'C') {
        engine_.copyBuffer(buf->id.load());
        if (onStatus) {
            onStatus("Copied Buf " + std::to_string(buf->id.load()));
        }
        return true;
    }
    if (key == 'V') {
        if (!engine_.hasBufferClipboard()) return true;
        const int dstId = buf->id.load();
        if (engine_.pasteBuffer(dstId)) {
            if (onStatus) {
                onStatus("Pasted to Buf " + std::to_string(dstId));
            }
        }
        return true;
    }
    if (key == KEY_BACKSPACE || key == KEY_DC || key == 127 || key == 8) {
        const int id = buf->id.load();
        engine_.clearBuffer(id);
        if (onStatus) onStatus("Cleared Buf " + std::to_string(id));
        return true;
    }
    return false;
}

} // namespace ui
} // namespace pl
