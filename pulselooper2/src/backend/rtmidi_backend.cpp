#include "rtmidi_backend.hpp"

#include <memory>
#include <string>
#include <vector>

#include "RtMidi.h"

namespace pl {

struct RtMidiBackend::Impl {
    std::unique_ptr<RtMidiIn> in;
    std::unique_ptr<RtMidiOut> out;
    MidiMessageCallback callback;
};

namespace {

template <typename Port>
std::vector<MidiPortInfo> enumeratePorts(std::unique_ptr<Port> port,
                                         std::string& error) {
    std::vector<MidiPortInfo> ports;
    error.clear();
    try {
        unsigned int count = port->getPortCount();
        ports.reserve(count);
        for (unsigned int i = 0; i < count; ++i) {
            MidiPortInfo info;
            info.index = i;
            info.name = port->getPortName(i);
            ports.push_back(std::move(info));
        }
    } catch (const RtMidiError& e) {
        error = e.getMessage();
        ports.clear();
    } catch (const std::exception& e) {
        error = e.what();
        ports.clear();
    }
    return ports;
}

} // namespace

RtMidiBackend::RtMidiBackend() : impl_(std::make_unique<Impl>()) {}
RtMidiBackend::~RtMidiBackend() {
    closeInputPort();
    closeOutputPort();
}

std::string RtMidiBackend::name() const { return "rtmidi"; }

std::vector<MidiPortInfo> RtMidiBackend::listInputPorts(std::string& error) {
    std::unique_ptr<RtMidiIn> port;
    try {
        port = std::make_unique<RtMidiIn>(RtMidi::UNSPECIFIED, "PulseLooper");
    } catch (const std::exception& e) {
        error = e.what();
        return {};
    }
    return enumeratePorts(std::move(port), error);
}

std::vector<MidiPortInfo> RtMidiBackend::listOutputPorts(std::string& error) {
    std::unique_ptr<RtMidiOut> port;
    try {
        port = std::make_unique<RtMidiOut>(RtMidi::UNSPECIFIED, "PulseLooper");
    } catch (const std::exception& e) {
        error = e.what();
        return {};
    }
    return enumeratePorts(std::move(port), error);
}

bool RtMidiBackend::openInputPort(unsigned int portIndex,
                                  MidiMessageCallback callback,
                                  std::string& error) {
    error.clear();
    closeInputPort();
    // Publish the callback before openPort() starts RtMidi's own callback
    // thread, otherwise early messages could observe an empty std::function.
    impl_->callback = std::move(callback);
    try {
        auto port = std::make_unique<RtMidiIn>(RtMidi::UNSPECIFIED, "PulseLooper");
        // ignoreTypes(sysex=true, time=false, sense=false): keep timing clock
        // (0xF8) and active sensing (0xFE), drop only SysEx.
        port->ignoreTypes(true, false, false);
        port->setCallback(
            [](double /*deltatime*/, std::vector<unsigned char>* message,
               void* userData) {
                auto* self = static_cast<Impl*>(userData);
                if (self->callback && message) {
                    try {
                        self->callback(*message);
                    } catch (...) {
                        // Never let application exceptions cross RtMidi.
                    }
                }
            },
            impl_.get());
        port->openPort(portIndex, "PulseLooper Input");
        impl_->in = std::move(port);
        return true;
    } catch (const RtMidiError& e) {
        impl_->callback = nullptr;
        error = e.getMessage();
        return false;
    } catch (const std::exception& e) {
        impl_->callback = nullptr;
        error = e.what();
        return false;
    }
}

bool RtMidiBackend::openOutputPort(unsigned int portIndex, std::string& error) {
    error.clear();
    closeOutputPort();
    try {
        auto port = std::make_unique<RtMidiOut>(RtMidi::UNSPECIFIED, "PulseLooper");
        port->openPort(portIndex, "PulseLooper Output");
        impl_->out = std::move(port);
        return true;
    } catch (const RtMidiError& e) {
        error = e.getMessage();
        return false;
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
}

bool RtMidiBackend::openVirtualInputPort(const std::string& portName,
                                         MidiMessageCallback callback,
                                         std::string& error) {
    error.clear();
    closeInputPort();
    impl_->callback = std::move(callback);
    try {
        auto port = std::make_unique<RtMidiIn>(RtMidi::UNSPECIFIED, "PulseLooper");
        // Keep timing clock (0xF8) and active sensing (0xFE); drop only SysEx.
        port->ignoreTypes(true, false, false);
        port->setCallback(
            [](double /*deltatime*/, std::vector<unsigned char>* message,
               void* userData) {
                auto* self = static_cast<Impl*>(userData);
                if (self->callback && message) {
                    try {
                        self->callback(*message);
                    } catch (...) {
                    }
                }
            },
            impl_.get());
        port->openVirtualPort(portName);
        impl_->in = std::move(port);
        return true;
    } catch (const RtMidiError& e) {
        impl_->callback = nullptr;
        error = e.getMessage();
        return false;
    } catch (const std::exception& e) {
        impl_->callback = nullptr;
        error = e.what();
        return false;
    }
}

bool RtMidiBackend::openVirtualOutputPort(const std::string& portName,
                                          std::string& error) {
    error.clear();
    closeOutputPort();
    try {
        auto port = std::make_unique<RtMidiOut>(RtMidi::UNSPECIFIED, "PulseLooper");
        port->openVirtualPort(portName);
        impl_->out = std::move(port);
        return true;
    } catch (const RtMidiError& e) {
        error = e.getMessage();
        return false;
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
}

void RtMidiBackend::closeInputPort() {
    if (impl_->in) {
        try {
            impl_->in->cancelCallback();
            impl_->in->closePort();
        } catch (...) {
        }
        impl_->in.reset();
    }
    impl_->callback = nullptr;
}

void RtMidiBackend::closeOutputPort() {
    if (impl_->out) {
        try {
            impl_->out->closePort();
        } catch (...) {
        }
        impl_->out.reset();
    }
}

bool RtMidiBackend::isInputOpen() const {
    return impl_->in != nullptr && impl_->in->isPortOpen();
}

bool RtMidiBackend::isOutputOpen() const {
    return impl_->out != nullptr && impl_->out->isPortOpen();
}

bool RtMidiBackend::sendMessage(const MidiMessage& message, std::string& error) {
    error.clear();
    if (!impl_->out) {
        error = "MIDI output port is not open";
        return false;
    }
    if (message.empty()) {
        return true;
    }
    try {
        impl_->out->sendMessage(message.data(), message.size());
        return true;
    } catch (const RtMidiError& e) {
        error = e.getMessage();
        return false;
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
}

} // namespace pl
