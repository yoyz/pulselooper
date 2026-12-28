#include "widgets/dropdown.hpp"

#include <algorithm>
#include <curses.h>

#include "ui/draw.hpp"
#include "ui/theme.hpp"

namespace pl {
namespace ui {

void DropdownWidget::open(std::string title,
                          std::vector<std::string> options,
                          int selected,
                          std::function<void(int)> onSelect,
                          std::function<void(int, int)> onAdjust,
                          std::function<void()> onClose) {
    title_ = std::move(title);
    options_ = std::move(options);
    selected_ = std::max(0, std::min(selected,
                                     std::max(0, static_cast<int>(options_.size()) - 1)));
    onSelect_ = std::move(onSelect);
    onAdjust_ = std::move(onAdjust);
    onClose_ = std::move(onClose);
    scroll_ = 0;
    open_ = true;
}

void DropdownWidget::setOptions(std::vector<std::string> options, int selected) {
    options_ = std::move(options);
    if (selected >= 0) selected_ = selected;
    selected_ = std::max(0, std::min(selected_,
                                     std::max(0, static_cast<int>(options_.size()) - 1)));
}

void DropdownWidget::close() {
    open_ = false;
    if (onClose_) onClose_();
}

void DropdownWidget::draw(const Rect& screen) {
    if (!open_) return;
    int maxLen = 0;
    for (const auto& o : options_) {
        maxLen = std::max(maxLen, static_cast<int>(o.size()));
    }
    const int boxW = std::max(36, maxLen + 6);
    const int boxH = std::min(screen.h - 4,
                              static_cast<int>(options_.size()) + 4);
    const Rect box = drawModalFrame(screen, boxW, boxH, title_);

    const int visible = std::max(1, box.h - 4);
    if (selected_ < scroll_) scroll_ = selected_;
    if (selected_ >= scroll_ + visible) scroll_ = selected_ - visible + 1;
    scroll_ = std::max(0, std::min(scroll_,
                                   std::max(0, static_cast<int>(options_.size()) - visible)));

    for (int i = 0; i < visible; ++i) {
        const int idx = scroll_ + i;
        if (idx >= static_cast<int>(options_.size())) break;
        const bool sel = (idx == selected_);
        const int attr = sel
                             ? (colorAttr(ColorRole::Alert) | A_REVERSE | A_BOLD)
                             : (colorAttr(ColorRole::Primary) | A_REVERSE);
        const std::string line =
            std::string(sel ? "> " : "  ") +
            options_[static_cast<std::size_t>(idx)];
        putText(box.y + 3 + i, box.x + 2,
                padRight(fitText(line, box.w - 4), box.w - 4), attr);
    }
}

bool DropdownWidget::handleKey(int key) {
    if (!open_) return false;
    const int count = static_cast<int>(options_.size());
    if (key == 'j' || key == KEY_DOWN) {
        if (count > 0) selected_ = std::min(count - 1, selected_ + 1);
    } else if (key == 'k' || key == KEY_UP) {
        selected_ = std::max(0, selected_ - 1);
    } else if (onAdjust_ && (key == 'l' || key == KEY_RIGHT)) {
        onAdjust_(+1, selected_);
    } else if (onAdjust_ && (key == 'h' || key == KEY_LEFT)) {
        onAdjust_(-1, selected_);
    } else if (key == KEY_ENTER || key == 10 || key == 13) {
        const int sel = selected_;
        open_ = false;
        if (onSelect_) onSelect_(sel);
    } else if (key == 'q' || key == 27) {
        close();
    }
    return true; // modal swallows every key
}

} // namespace ui
} // namespace pl
