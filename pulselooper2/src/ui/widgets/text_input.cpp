#include "widgets/text_input.hpp"

#include <algorithm>
#include <curses.h>

#include "ui/draw.hpp"
#include "ui/theme.hpp"

namespace pl {
namespace ui {

void TextInputWidget::open(std::string prompt,
                           std::string initialValue,
                           std::function<void(const std::string&)> onCommit) {
    prompt_ = std::move(prompt);
    value_ = std::move(initialValue);
    onCommit_ = std::move(onCommit);
    open_ = true;
}

void TextInputWidget::draw(const Rect& screen) {
    if (!open_) return;
    const std::string display = prompt_ + " " + value_ + "_";
    const int boxW = std::max(40, static_cast<int>(display.size()) + 6);
    const int y = screen.y + screen.h / 2;
    const int x = std::max(0, screen.x + (screen.w - boxW) / 2);
    const int w = std::min(boxW, screen.w - 2);
    for (int row = y - 1; row <= y + 1; ++row) {
        fillRow(row, x, w);
    }
    putText(y, x + 2, fitText(display, w - 4),
            colorAttr(ColorRole::Accent) | A_REVERSE | A_BOLD);
}

bool TextInputWidget::handleKey(int key) {
    if (!open_) return false;
    if (key == KEY_ENTER || key == 10 || key == 13) {
        std::string v = value_;
        // trim spaces like v1
        const auto begin = v.find_first_not_of(" \t");
        if (begin == std::string::npos) {
            v.clear();
        } else {
            const auto end = v.find_last_not_of(" \t");
            v = v.substr(begin, end - begin + 1);
        }
        open_ = false;
        if (!v.empty() && onCommit_) onCommit_(v);
        return true;
    }
    if (key == 27) {
        open_ = false;
        return true;
    }
    if (key == KEY_BACKSPACE || key == KEY_DC || key == 127 || key == 8) {
        if (!value_.empty()) value_.pop_back();
        return true;
    }
    if (key >= 32 && key <= 126) {
        if (value_.size() < 30) value_.push_back(static_cast<char>(key));
        return true;
    }
    return true; // modal
}

} // namespace ui
} // namespace pl
