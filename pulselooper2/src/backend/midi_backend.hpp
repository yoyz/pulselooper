#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace pl {

struct MidiPortInfo {
    unsigned int index = 0;
    std::string name;
};

// A complete MIDI message, raw bytes (status + data, or SysEx payload).
using MidiMessage = std::vector<uint8_t>;

// Delivered from the backend's MIDI thread; avoid blocking work here.
using MidiMessageCallback = std::function<void(const MidiMessage& message)>;

// Abstract MIDI backend. Concrete implementations live in separate
// translation units; the rest of the application only sees this interface.
class MidiBackend {
public:
    virtual ~MidiBackend() = default;

    // Identifier used by the factory and CLIs (e.g. "rtmidi").
    virtual std::string name() const = 0;

    virtual std::vector<MidiPortInfo> listInputPorts(std::string& error) = 0;
    virtual std::vector<MidiPortInfo> listOutputPorts(std::string& error) = 0;

    // Physical port opening; `portIndex` refers to list*Ports() indices.
    virtual bool openInputPort(unsigned int portIndex,
                               MidiMessageCallback callback,
                               std::string& error) = 0;
    virtual bool openOutputPort(unsigned int portIndex, std::string& error) = 0;

    // Virtual (application-created) ports, used to expose a clock/control
    // port to other software.
    virtual bool openVirtualInputPort(const std::string& portName,
                                      MidiMessageCallback callback,
                                      std::string& error) = 0;
    virtual bool openVirtualOutputPort(const std::string& portName,
                                       std::string& error) = 0;

    virtual void closeInputPort() = 0;
    virtual void closeOutputPort() = 0;

    virtual bool isInputOpen() const = 0;
    virtual bool isOutputOpen() const = 0;

    virtual bool sendMessage(const MidiMessage& message, std::string& error) = 0;
};

} // namespace pl
