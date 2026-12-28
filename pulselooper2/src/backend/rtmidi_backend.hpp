#pragma once

#include <memory>

#include "midi_backend.hpp"

namespace pl {

// MidiBackend implementation on top of the vendored RtMidi library.
class RtMidiBackend : public MidiBackend {
public:
    RtMidiBackend();
    ~RtMidiBackend() override;

    std::string name() const override;
    std::vector<MidiPortInfo> listInputPorts(std::string& error) override;
    std::vector<MidiPortInfo> listOutputPorts(std::string& error) override;

    bool openInputPort(unsigned int portIndex,
                       MidiMessageCallback callback,
                       std::string& error) override;
    bool openOutputPort(unsigned int portIndex, std::string& error) override;
    bool openVirtualInputPort(const std::string& portName,
                              MidiMessageCallback callback,
                              std::string& error) override;
    bool openVirtualOutputPort(const std::string& portName,
                               std::string& error) override;

    void closeInputPort() override;
    void closeOutputPort() override;

    bool isInputOpen() const override;
    bool isOutputOpen() const override;

    bool sendMessage(const MidiMessage& message, std::string& error) override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pl
