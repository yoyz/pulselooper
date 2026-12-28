#pragma once

#include <string>

#include "core/looper_engine.hpp"

namespace pl {

// Session persistence: <workspace>/session.json (same schema family as v1,
// so old v1 session folders can be opened) plus <workspace>/buffer_XX.raw
// files (interleaved float32 stereo, host endianness).
bool saveSession(const LooperEngine& engine,
                 const std::string& workspaceDir,
                 std::string& error);
// Write only one raw buffer file / only session.json (fast auto-save).
bool writeRawBuffer(const std::string& workspaceDir, int bufferId,
                    const std::vector<float>& samples, std::string& error);
bool saveSessionMetadata(const LooperEngine& engine,
                         const std::string& workspaceDir,
                         std::string& error);

bool loadSession(LooperEngine& engine,
                 const std::string& workspaceDir,
                 std::string& error);

} // namespace pl
