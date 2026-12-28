#include "debug_log.hpp"

#include <chrono>
#include <cstdio>
#include <ctime>
#include <fcntl.h>
#include <mutex>
#include <unistd.h>

namespace pl {

namespace {
std::mutex g_logMutex;
FILE* g_logFile = nullptr;
bool g_initialized = false;

std::string timestamp() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        now.time_since_epoch())
                        .count() %
                    1000;
    std::tm tmBuf{};
    localtime_r(&t, &tmBuf);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d.%03lld",
                  tmBuf.tm_hour, tmBuf.tm_min, tmBuf.tm_sec,
                  static_cast<long long>(ms));
    return buf;
}

// Open the fixed log path without following symlinks and with owner-only
// permissions: the log is a shared-file / symlink hazard in /tmp otherwise.
FILE* openSecureLog(const std::string& path) {
    const int fd = ::open(path.c_str(),
                          O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW,
                          0600);
    if (fd < 0) return nullptr;
    FILE* f = ::fdopen(fd, "w");
    if (!f) {
        ::close(fd);
        return nullptr;
    }
    return f;
}

void writeHeaderLocked() {
    if (!g_logFile) return;
    std::fprintf(g_logFile, "=== PulseLooper 2 debug log %s ===\n",
                 timestamp().c_str());
    std::fflush(g_logFile);
}
} // namespace

void debugLogInit(const std::string& path) {
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (g_initialized) return;
    g_initialized = true;
    g_logFile = openSecureLog(path);
    writeHeaderLocked();
}

void debugLog(const std::string& message) {
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (!g_initialized) {
        g_initialized = true;
        g_logFile = openSecureLog("/tmp/pulselooper.debug.log");
        writeHeaderLocked();
    }
    if (!g_logFile) return;
    const std::string ts = timestamp();
    std::fprintf(g_logFile, "%s %s\n", ts.c_str(), message.c_str());
    std::fflush(g_logFile);
}

} // namespace pl
