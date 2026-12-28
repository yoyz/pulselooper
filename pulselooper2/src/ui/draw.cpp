#include "draw.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <curses.h>

#include "ui/theme.hpp"

namespace pl {
namespace ui {

namespace {
void putTextWithSize(int rows, int cols, int y, int x,
                     const std::string& text, int attr) {
    if (text.empty()) return;
    if (y < 0 || y >= rows || x < 0 || x >= cols) return;
    int available = cols - x;
    // Writing the very last cell of the terminal makes curses scroll/wrap.
    if (y == rows - 1) {
        available -= 1;
        if (available <= 0) return;
    }
    const int len = std::min(static_cast<int>(text.size()), available);
    if (len <= 0) return;
    if (attr != 0) attron(attr);
    mvaddnstr(y, x, text.c_str(), len);
    if (attr != 0) attroff(attr);
}
} // namespace

void putText(int y, int x, const std::string& text, int attr) {
    if (text.empty()) return;
    int rows = 0;
    int cols = 0;
    getmaxyx(stdscr, rows, cols);
    putTextWithSize(rows, cols, y, x, text, attr);
}

void fillRow(int y, int x, int width) {
    if (width <= 0) return;
    std::string spaces(static_cast<std::size_t>(width), ' ');
    putText(y, x, spaces, colorAttr(ColorRole::Primary) | A_REVERSE);
}

void drawRule(int y, int width) {
    int rows = 0;
    int cols = 0;
    getmaxyx(stdscr, rows, cols);
    if (width <= 0 || y < 0 || y >= rows) return;
    const int len = std::min(width, cols);
    mvhline(y, 0, ACS_HLINE, len);
}

std::string fitText(const std::string& text, int width) {
    if (width <= 0) return "";
    if (static_cast<int>(text.size()) <= width) return text;
    return text.substr(0, static_cast<std::size_t>(width));
}

std::string padRight(const std::string& text, int width) {
    if (width <= 0) return "";
    std::string s = fitText(text, width);
    if (static_cast<int>(s.size()) < width) {
        s.append(static_cast<std::size_t>(width - s.size()), ' ');
    }
    return s;
}

std::string marquee(const std::string& text, int width) {
    if (width <= 0) return "";
    if (static_cast<int>(text.size()) <= width) return padRight(text, width);
    const std::string padded = text + " *** ";
    // Monotonic clock: avoids 1 Hz time() jumps and NTP clock steps.
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count();
    const std::size_t step = (ms / 100) % 1000000;
    const std::size_t pos = (step * 3) % padded.size();
    const std::string rotated = padded.substr(pos) + padded.substr(0, pos);
    return fitText(rotated, width);
}

std::string formatSigned(double value, int decimals) {
    char buf[64];
    if (decimals <= 0) {
        std::snprintf(buf, sizeof(buf), "%+04.0f", value);
    } else {
        std::snprintf(buf, sizeof(buf), "%+.*f", decimals, value);
    }
    return buf;
}

Rect drawModalFrame(const Rect& screen, int boxW, int boxH,
                    const std::string& title) {
    boxW = std::min(boxW, std::max(4, screen.w - 2));
    boxH = std::min(boxH, std::max(3, screen.h - 2));
    if (boxW < 4) boxW = 4;
    if (boxH < 3) boxH = 3;
    const int y = screen.y + std::max(0, (screen.h - boxH) / 2);
    const int x = screen.x + std::max(0, (screen.w - boxW) / 2);

    for (int row = y; row < y + boxH; ++row) {
        fillRow(row, x, boxW);
    }
    const int attr = colorAttr(ColorRole::Primary) | A_REVERSE | A_BOLD;
    putText(y + 1, x + 2, fitText(title, boxW - 4), attr);
    if (!title.empty() && boxH > 2) {
        putText(y + 2, x + 2,
                std::string(static_cast<std::size_t>(boxW - 4), '-'), attr | A_DIM);
    }
    return Rect{y, x, boxH, boxW};
}

void drawVolumeBar(int y, int x, int width, float volume, float peak,
                   bool muted, float maxVolume) {
    // Total width includes '[' + barWidth + ']' + "100%" (5 chars after bar).
    if (width <= 8) return;
    int rows = 0;
    int cols = 0;
    getmaxyx(stdscr, rows, cols);
    const int barWidth = width - 6;
    const int stop100 = static_cast<int>(barWidth * (1.0f / maxVolume));
    const int vPos = static_cast<int>(
        barWidth * (std::min(volume, maxVolume) / maxVolume));
    const float visualPeak =
        peak > 0.0f ? std::pow(peak, 0.45f) : 0.0f;
    const int pPos = static_cast<int>(
        barWidth * (std::min(visualPeak, maxVolume) / maxVolume));

    std::string bar;
    bar.reserve(static_cast<std::size_t>(barWidth));
    for (int i = 0; i < barWidth; ++i) {
        if (i == stop100) bar.push_back('|');
        else if (i < pPos) bar.push_back('*');
        else if (i < vPos) bar.push_back('#');
        else bar.push_back('-');
    }

    putTextWithSize(rows, cols, y, x, "[", 0);
    for (int i = 0; i < barWidth; ++i) {
        const char c = bar[static_cast<std::size_t>(i)];
        int attr = A_DIM;
        if (c == '|') attr = A_BOLD;
        else if (c == '*') attr = colorAttr(ColorRole::Peak) | A_BOLD;
        else if (c == '#') {
            if (muted) attr = colorAttr(ColorRole::Alert);
            else if (i >= stop100) attr = colorAttr(ColorRole::Accent);
            else attr = colorAttr(ColorRole::Active);
        }
        putTextWithSize(rows, cols, y, x + 1 + i, std::string(1, c), attr);
    }
    char pct[8];
    std::snprintf(pct, sizeof(pct), "]%3d%%", static_cast<int>(volume * 100));
    putTextWithSize(rows, cols, y, x + 1 + barWidth, pct, 0);
}

std::string progressBar(float ratio, int width) {
    const float clamped = std::max(0.0f, std::min(1.0f, ratio));
    const int pos = static_cast<int>(clamped * width);
    std::string s = "|";
    for (int i = 0; i <= width; ++i) s.push_back(i == pos ? '>' : '-');
    s.push_back('|');
    return s;
}

} // namespace ui
} // namespace pl
