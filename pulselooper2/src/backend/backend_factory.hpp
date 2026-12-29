#pragma once

#include <memory>
#include <string>
#include <vector>

#include "audio_backend.hpp"
#include "midi_backend.hpp"

namespace pl {

// Backend names understood by the factory. For the RtAudio backend the
// name may be suffixed with a compiled API: "rtaudio:alsa", "rtaudio:pulse",
// "rtaudio:jack", "rtaudio:pipe", ... Plain "rtaudio" uses the library's
// default API.
std::vector<std::string> availableAudioBackends();
std::vector<std::string> availableMidiBackends();
bool isApplicationStreamDeviceId(int id);
// True when the backend's own device list already includes PipeWire
// application playback streams ([APP]); the UI must not append a second
// pipewire-app pass in that case.
bool audioBackendHandlesApplicationStreams(const std::string& spec);

std::unique_ptr<AudioBackend> createAudioBackend(const std::string& spec,
                                                 std::string& error);
std::unique_ptr<MidiBackend> createMidiBackend(const std::string& spec,
                                               std::string& error);

} // namespace pl
