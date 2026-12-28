#pragma once

#include <functional>
#include <string>
#include <vector>

#include "ui/widget.hpp"

namespace pl {
namespace ui {

// Generic modal option list. Used for time signature selection, target
// buffer selection and the options menu. Left/Right can adjust entries when
// an onAdjust callback is provided.
class DropdownWidget : public ModalWidget {
public:
    void open(std::string title,
              std::vector<std::string> options,
              int selected,
              std::function<void(int)> onSelect,
              std::function<void(int, int)> onAdjust = nullptr,
              std::function<void()> onClose = nullptr);
    void setOptions(std::vector<std::string> options, int selected = -1);
    int selectedIndex() const { return selected_; }
    void close();
    bool isOpen() const { return open_; }

    void draw(const Rect& screen) override;
    bool handleKey(int key) override;

private:
    bool open_ = false;
    std::string title_;
    std::vector<std::string> options_;
    int selected_ = 0;
    int scroll_ = 0;
    std::function<void(int)> onSelect_;
    std::function<void(int, int)> onAdjust_;
    std::function<void()> onClose_;
};

} // namespace ui
} // namespace pl
