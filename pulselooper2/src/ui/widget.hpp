#pragma once

namespace pl {
namespace ui {

// Rectangle in terminal cells (y/x are 0-based screen coordinates).
struct Rect {
    int y = 0;
    int x = 0;
    int h = 0;
    int w = 0;
};

// Base class for every TUI element. Widgets draw themselves inside the rect
// they are given and optionally consume key presses. This keeps the App
// focused on layout, focus/modal dispatch and engine actions.
class Widget {
public:
    virtual ~Widget() = default;
    virtual void draw(const Rect& area) = 0;
    virtual bool handleKey(int /*key*/) { return false; }
    virtual bool isModal() const { return false; }
};

// Modal overlays (dropdowns, text inputs, pattern menu) draw on top of the
// normal screen and receive keys before the active view.
class ModalWidget : public Widget {
public:
    bool isModal() const override { return true; }
};

} // namespace ui
} // namespace pl
