#pragma once

#include <string>

#include "ui/widget.hpp"

namespace pl {
namespace ui {

// Safe curses wrappers (never throw on out-of-bounds draws).
void putText(int y, int x, const std::string& text, int attr = 0);
void fillRow(int y, int x, int width);
void drawRule(int y, int width);

// String helpers.
std::string fitText(const std::string& text, int width);
std::string padRight(const std::string& text, int width);
std::string marquee(const std::string& text, int width);
std::string formatSigned(double value, int decimals = 0);

// Centered modal box frame; returns its Rect and leaves the cursor free for
// widget content. Draws a title in the top border area.
Rect drawModalFrame(const Rect& screen, int boxW, int boxH,
                    const std::string& title);

// Volume/peak bar used by devices and looper rows.
void drawVolumeBar(int y, int x, int width, float volume, float peak,
                   bool muted, float maxVolume = 1.5f);

std::string progressBar(float ratio, int width = 10);

} // namespace ui
} // namespace pl
