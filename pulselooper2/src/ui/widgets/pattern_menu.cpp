#include "widgets/pattern_menu.hpp"

#include <algorithm>
#include <cstdio>
#include <curses.h>

#include "ui/draw.hpp"
#include "ui/theme.hpp"

namespace pl {
namespace ui {

PatternMenuWidget::PatternMenuWidget(LooperEngine& engine) : engine_(engine) {}

void PatternMenuWidget::open(int selectedIndex) {
    open_ = true;
    selected_ = selectedIndex;
}

void PatternMenuWidget::draw(const Rect& screen) {
    if (!open_) return;
    const int boxW = 44;
    const int boxH = 23;
    const Rect box = drawModalFrame(screen, boxW, boxH, "SESSION PATTERNS");

    const int attrBase = colorAttr(ColorRole::Primary) | A_REVERSE;
    putText(box.y + 2, box.x + 2,
            "Enter: Load | c/v: Copy/Paste", attrBase | A_DIM);

    const auto& patterns = engine_.patterns();
    const int count = std::min(16, static_cast<int>(patterns.size()));
    for (int i = 0; i < count; ++i) {
        const Pattern& pat = patterns[static_cast<std::size_t>(i)];
        const int y = box.y + 4 + i;
        const bool isSel = (i == selected_);
        const bool isCur = (i == engine_.currentPatternIndex());
        int attr = isSel ? (colorAttr(ColorRole::Active) | A_REVERSE | A_BOLD)
                         : attrBase;
        if (isCur) attr |= A_UNDERLINE;
        char line[128];
        std::snprintf(line, sizeof(line), "%s%s%02d: %s",
                      isSel ? "> " : "  ", isCur ? "* " : "  ", pat.id,
                      pat.name.c_str());
        putText(y, box.x + 2, fitText(line, boxW - 4), attr);
    }
    putText(box.y + boxH - 2, box.x + 2,
            "J/K: Move | r: Rename | p: Close", attrBase | A_DIM);
}

bool PatternMenuWidget::handleKey(int key) {
    if (!open_) return false;
    const int count = static_cast<int>(engine_.patterns().size());
    const int maxIdx = std::max(0, std::min(15, count - 1));

    if (key == 'p' || key == 27) {
        open_ = false;
        if (onClosed) onClosed();
        return true;
    }
    if (key == 'j' || key == KEY_DOWN) {
        selected_ = std::min(maxIdx, selected_ + 1);
        return true;
    }
    if (key == 'k' || key == KEY_UP) {
        selected_ = std::max(0, selected_ - 1);
        return true;
    }
    if (key == 'J' || key == KEY_SF) {
        if (selected_ < maxIdx) {
            engine_.movePattern(selected_, +1);
            ++selected_;
        }
        return true;
    }
    if (key == 'K' || key == KEY_SR) {
        if (selected_ > 0) {
            engine_.movePattern(selected_, -1);
            --selected_;
        }
        return true;
    }
    if (key == 'c') {
        clipboard_ = engine_.patterns()[static_cast<std::size_t>(selected_)];
        if (onStatus) {
            onStatus("Copied Pattern " +
                     std::to_string(engine_.patterns()[static_cast<std::size_t>(selected_)].id));
        }
        return true;
    }
    if (key == 'v') {
        if (clipboard_) {
            const int targetId =
                engine_.patterns()[static_cast<std::size_t>(selected_)].id;
            engine_.replacePattern(selected_, *clipboard_);
            if (onStatus) {
                onStatus("Pasted to Pattern " + std::to_string(targetId));
            }
        }
        return true;
    }
    if (key == 'r') {
        if (onRenamePattern) onRenamePattern(selected_);
        return true;
    }
    if (key == KEY_ENTER || key == 10 || key == 13) {
        engine_.switchPattern(selected_);
        open_ = false;
        if (onClosed) onClosed();
        return true;
    }
    return true; // modal swallows every key
}

} // namespace ui
} // namespace pl
