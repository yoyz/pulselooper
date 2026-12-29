# PulseLooper 2 — simple Makefile
#
#   make           build build/pulselooper2
#   make test      build and run build/selftest
#   make test-tsan run the selftest under ThreadSanitizer
#   make test-asan run the selftest under AddressSanitizer/UBSan
#   make clean     remove build/
#
# Audio/MIDI libraries are vendored in third_party/. pkg-config is only used
# to detect and link the OS audio APIs that RtAudio/RtMidi can compile against.

CXX      ?= g++
CXXFLAGS ?= -O2 -g
CXXFLAGS += -std=c++17 -Wall -Wextra -Wpedantic -pthread
CPPFLAGS += -Isrc -Isrc/ui -Ithird_party/rtaudio -Ithird_party/rtmidi -MMD -MP
LDFLAGS  += -pthread

PKG_CONFIG ?= pkg-config
pkg_exists  = $(shell $(PKG_CONFIG) --exists $(1) && echo 1)

# --- ALSA (also used by RtMidi) ---
ifeq ($(call pkg_exists,alsa),1)
  AUDIO_CFLAGS += $(shell $(PKG_CONFIG) --cflags alsa)
  AUDIO_LIBS   += $(shell $(PKG_CONFIG) --libs alsa)
  RTAUDIO_DEFS += -D__LINUX_ALSA__
  RTMIDI_DEFS  += -D__LINUX_ALSA__
endif

# --- PulseAudio ---
ifeq ($(call pkg_exists,libpulse-simple),1)
  AUDIO_CFLAGS += $(shell $(PKG_CONFIG) --cflags libpulse-simple)
  AUDIO_LIBS   += $(shell $(PKG_CONFIG) --libs libpulse-simple)
  RTAUDIO_DEFS += -D__LINUX_PULSE__
endif

# --- JACK ---
ifeq ($(call pkg_exists,jack),1)
  AUDIO_CFLAGS += $(shell $(PKG_CONFIG) --cflags jack)
  AUDIO_LIBS   += $(shell $(PKG_CONFIG) --libs jack)
  RTAUDIO_DEFS += -D__UNIX_JACK__
endif

# --- PipeWire ---
ifeq ($(call pkg_exists,libpipewire-0.3),1)
  AUDIO_CFLAGS += $(shell $(PKG_CONFIG) --cflags libpipewire-0.3) -DPL_HAVE_PIPEWIRE
  AUDIO_LIBS   += $(shell $(PKG_CONFIG) --libs libpipewire-0.3)
  RTAUDIO_DEFS += -D__LINUX_PIPE__
endif

# --- ncurses (TUI) ---
UI_LIBS := $(shell $(PKG_CONFIG) --libs ncursesw 2>/dev/null || echo -lncursesw)
UI_CFLAGS := $(shell $(PKG_CONFIG) --cflags ncursesw 2>/dev/null)

BUILD_DIR := build
TARGET    := $(BUILD_DIR)/pulselooper2

BACKEND_OBJS := $(BUILD_DIR)/backend_factory.o \
                $(BUILD_DIR)/rtaudio_backend.o \
                $(BUILD_DIR)/rtmidi_backend.o \
                $(BUILD_DIR)/pipewire_backend.o

CORE_SRCS := src/core/tempo_clock.cpp \
             src/core/looper_engine.cpp \
             src/core/json.cpp \
             src/core/session.cpp \
             src/core/config.cpp \
             src/core/midi_sync.cpp \
             src/core/debug_log.cpp

CORE_OBJS := $(BUILD_DIR)/tempo_clock.o \
             $(BUILD_DIR)/looper_engine.o \
             $(BUILD_DIR)/json.o \
             $(BUILD_DIR)/session.o \
             $(BUILD_DIR)/config.o \
             $(BUILD_DIR)/midi_sync.o \
             $(BUILD_DIR)/debug_log.o

UI_OBJS := $(BUILD_DIR)/theme.o \
           $(BUILD_DIR)/draw.o \
           $(BUILD_DIR)/transport_bar.o \
           $(BUILD_DIR)/device_list.o \
           $(BUILD_DIR)/buffer_list.o \
           $(BUILD_DIR)/pattern_menu.o \
           $(BUILD_DIR)/dropdown.o \
           $(BUILD_DIR)/text_input.o \
           $(BUILD_DIR)/app.o

OBJS := $(BUILD_DIR)/RtAudio.o \
        $(BUILD_DIR)/RtMidi.o \
        $(BUILD_DIR)/main.o \
        $(BACKEND_OBJS) \
        $(CORE_OBJS) \
        $(UI_OBJS)

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $(OBJS) -o $@ $(AUDIO_LIBS) $(UI_LIBS)

# Engine selftest (no audio hardware needed)
$(BUILD_DIR)/selftest: tests/selftest.cpp $(CORE_OBJS)
	$(CXX) $(CXXFLAGS) $(CPPFLAGS) tests/selftest.cpp $(CORE_OBJS) -o $@ $(LDFLAGS)

test: $(BUILD_DIR)/selftest
	./$(BUILD_DIR)/selftest

# Optional real PipeWire integration checks (skips cleanly without a server):
#   make test-pipewire
$(BUILD_DIR)/pipewire_integration: tests/pipewire_integration.cpp $(CORE_OBJS) $(BUILD_DIR)/pipewire_backend.o
	$(CXX) $(CXXFLAGS) $(CPPFLAGS) $(AUDIO_CFLAGS) tests/pipewire_integration.cpp $(CORE_OBJS) $(BUILD_DIR)/pipewire_backend.o -o $@ $(LDFLAGS) $(AUDIO_LIBS)

test-pipewire: $(BUILD_DIR)/pipewire_integration
	./$(BUILD_DIR)/pipewire_integration

# Sanitizer runs of the self-test (compile core and backend sources directly
# so every project translation unit, including RtAudio/PipeWire wrappers, is
# instrumented; vendored RtAudio/RtMidi objects are linked in as usual).
BACKEND_SRCS := src/backend/backend_factory.cpp \
                src/backend/rtaudio_backend.cpp \
                src/backend/rtmidi_backend.cpp \
                src/backend/pipewire_backend.cpp

SAN_FLAGS := -fno-omit-frame-pointer -O1 -g
$(BUILD_DIR)/selftest-tsan: tests/selftest.cpp $(CORE_SRCS) $(BACKEND_SRCS) $(BUILD_DIR)/RtAudio.o $(BUILD_DIR)/RtMidi.o
	@mkdir -p $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(CPPFLAGS) $(AUDIO_CFLAGS) $(SAN_FLAGS) -fsanitize=thread tests/selftest.cpp $(CORE_SRCS) $(BACKEND_SRCS) $(BUILD_DIR)/RtAudio.o $(BUILD_DIR)/RtMidi.o -o $@ $(LDFLAGS) $(AUDIO_LIBS) -fsanitize=thread

$(BUILD_DIR)/selftest-asan: tests/selftest.cpp $(CORE_SRCS) $(BACKEND_SRCS) $(BUILD_DIR)/RtAudio.o $(BUILD_DIR)/RtMidi.o
	@mkdir -p $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(CPPFLAGS) $(AUDIO_CFLAGS) $(SAN_FLAGS) -fsanitize=address,undefined tests/selftest.cpp $(CORE_SRCS) $(BACKEND_SRCS) $(BUILD_DIR)/RtAudio.o $(BUILD_DIR)/RtMidi.o -o $@ $(LDFLAGS) $(AUDIO_LIBS) -fsanitize=address,undefined

test-tsan: $(BUILD_DIR)/selftest-tsan
	./$(BUILD_DIR)/selftest-tsan

test-asan: $(BUILD_DIR)/selftest-asan
	ASAN_OPTIONS=detect_leaks=1 ./$(BUILD_DIR)/selftest-asan

# Vendored RtAudio (needs the API defines/flags from pkg-config)
$(BUILD_DIR)/RtAudio.o: third_party/rtaudio/RtAudio.cpp
	@mkdir -p $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(CPPFLAGS) $(AUDIO_CFLAGS) $(RTAUDIO_DEFS) -c $< -o $@

# Vendored RtMidi
$(BUILD_DIR)/RtMidi.o: third_party/rtmidi/RtMidi.cpp
	@mkdir -p $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(CPPFLAGS) $(AUDIO_CFLAGS) $(RTMIDI_DEFS) -c $< -o $@

# Project sources
$(BUILD_DIR)/main.o: src/main.cpp
	@mkdir -p $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(CPPFLAGS) $(AUDIO_CFLAGS) -c $< -o $@

$(BUILD_DIR)/%.o: src/backend/%.cpp
	@mkdir -p $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(CPPFLAGS) $(AUDIO_CFLAGS) -c $< -o $@

$(BUILD_DIR)/%.o: src/core/%.cpp
	@mkdir -p $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(CPPFLAGS) $(AUDIO_CFLAGS) -c $< -o $@

$(BUILD_DIR)/%.o: src/ui/widgets/%.cpp
	@mkdir -p $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(CPPFLAGS) $(UI_CFLAGS) -c $< -o $@

$(BUILD_DIR)/%.o: src/ui/%.cpp
	@mkdir -p $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(CPPFLAGS) $(UI_CFLAGS) -c $< -o $@

clean:
	rm -rf $(BUILD_DIR)

-include $(wildcard $(BUILD_DIR)/*.d)

.PHONY: all test test-tsan test-asan test-pipewire clean
