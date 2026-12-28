#pragma once

namespace pl {
namespace ui {

enum class ColorRole {
    Primary = 1,
    Active = 2,
    Alert = 3,
    Accent = 4,
    Peak = 5,
};

int colorAttr(ColorRole role, int extraAttr = 0);

void initCursesColors();
void applyTheme(int index);
int themeCount();
const char* themeName(int index);

} // namespace ui
} // namespace pl
