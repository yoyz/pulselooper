#include "theme.hpp"

#include <curses.h>

namespace pl {
namespace ui {

namespace {
struct Theme {
    const char* name;
    short primary, active, alert, accent, peak;
};

constexpr Theme kThemes[] = {
    {"Default", COLOR_CYAN, COLOR_GREEN, COLOR_RED, COLOR_YELLOW, COLOR_MAGENTA},
    {"Tango", COLOR_BLUE, COLOR_CYAN, COLOR_RED, COLOR_YELLOW, COLOR_GREEN},
    {"Zenburn", COLOR_MAGENTA, COLOR_GREEN, COLOR_RED, COLOR_BLUE, COLOR_YELLOW},
    {"Classic", COLOR_WHITE, COLOR_GREEN, COLOR_RED, COLOR_YELLOW, COLOR_CYAN},
};
} // namespace

int colorAttr(ColorRole role, int extraAttr) {
    return COLOR_PAIR(static_cast<int>(role)) | extraAttr;
}

void initCursesColors() {
    start_color();
    use_default_colors();
}

int themeCount() {
    return static_cast<int>(sizeof(kThemes) / sizeof(kThemes[0]));
}

const char* themeName(int index) {
    const int n = themeCount();
    if (index < 0 || index >= n) index = 0;
    return kThemes[index].name;
}

void applyTheme(int index) {
    const int n = themeCount();
    if (index < 0 || index >= n) index = 0;
    const Theme& t = kThemes[index];
    init_pair(1, t.primary, -1);
    init_pair(2, t.active, -1);
    init_pair(3, t.alert, -1);
    init_pair(4, t.accent, -1);
    init_pair(5, t.peak, -1);
}

} // namespace ui
} // namespace pl
