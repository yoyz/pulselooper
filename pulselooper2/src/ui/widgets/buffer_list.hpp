#pragma once

#include <functional>

#include "core/looper_engine.hpp"
#include "ui/widget.hpp"

namespace pl {
namespace ui {

// F4 looper rack view: draws the synthetic CLICK row followed by the 32
// buffers of the current pattern and handles all rack-local keys.
class BufferListWidget : public Widget {
public:
    explicit BufferListWidget(LooperEngine& engine);

    void draw(const Rect& area) override;
    bool handleKey(int key) override;

    int selectedIndex() const { return selected_; }
    void setSelectedIndex(int index);

    std::function<void(int)> onRename;
    std::function<void(int)> onRecord;
    std::function<void()> onOpenPatterns;
    std::function<void()> onExport;
    std::function<void()> onSaveConfig;
    std::function<void(const std::string&)> onStatus;

private:
    LoopBuffer* selectedBuffer();
    void drawRow(int y, const Rect& area, int rowIndex, bool isSel);
    void toggleClickMute();

    LooperEngine& engine_;
    int selected_ = 0; // 0 = CLICK, 1..32 = pattern buffers
    int scroll_ = 0;
};

} // namespace ui
} // namespace pl
