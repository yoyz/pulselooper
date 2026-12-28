# PulseLooper

Real-time audio looper with tempo clock, MIDI sync and patterns.

This repository contains two versions:

- **`pulselooper1/`** — functional Python prototype (v1.0.2): curses + PyAudio,
  used to validate the behavior (buffers, patterns, micro-timing, click).
- **`pulselooper2/`** — C++17 rewrite under **active development**: real-time
  audio engine (RtAudio / PipeWire), MIDI sync (RtMidi, master/slave + virtual
  ALSA ports), TUI. See `pulselooper2/README.md` for full documentation and
  `pulselooper2/TODO.md` for progress.