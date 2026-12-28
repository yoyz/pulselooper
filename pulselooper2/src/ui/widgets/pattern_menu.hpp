#pragma once

#include <functional>
#include <optional>

#include "core/looper_engine.hpp"
#include "ui/widget.hpp"

namespace pl {
namespace ui {

// Modal pattern manager (p in F4): load, reorder, copy/paste, rename.
class PatternMenuWidget : public ModalWidget {
public:
    explicit PatternMenuWidget(LooperEngine& engine);

    void open(int selectedIndex);
    void close() { open_ = false; }
    bool isOpen() const { return open_; }

    void draw(const Rect& screen) override;
    bool handleKey(int key) override;

    std::function<void(int)> onRenamePattern;
    std::function<void()> onClosed;
    std::function<void(const std::string&)> onStatus;

private:
    LooperEngine& engine_;
    bool open_ = false;
    int selected_ = 0;
    std::optional<Pattern> clipboard_;
};

} // namespace ui
} // namespace pl
