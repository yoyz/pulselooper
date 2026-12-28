#pragma once

#include <string>

namespace pl {

// Truncating debug log at a fixed path, rewritten on each launch, with one
// flushed timestamped line per event so crashes still leave context.
void debugLogInit(const std::string& path = "/tmp/pulselooper.debug.log");
void debugLog(const std::string& message);

} // namespace pl
