#pragma once

#include <functional>
#include <string>

#include "ui/widget.hpp"

namespace pl {
namespace ui {

// Generic modal single-line text input (rename buffer/pattern, filenames...).
class TextInputWidget : public ModalWidget {
public:
    void open(std::string prompt,
              std::string initialValue,
              std::function<void(const std::string&)> onCommit);
    void close() { open_ = false; }
    bool isOpen() const { return open_; }
    const std::string& value() const { return value_; }

    void draw(const Rect& screen) override;
    bool handleKey(int key) override;

private:
    bool open_ = false;
    std::string prompt_;
    std::string value_;
    std::function<void(const std::string&)> onCommit_;
};

} // namespace ui
} // namespace pl
