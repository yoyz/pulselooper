# PulseLooper 2

C++17 rewrite of PulseLooper (v1 lives in `../pulselooper1/`).

The audio and MIDI backends are hidden behind backend-agnostic interfaces
(`pl::AudioBackend`, `pl::MidiBackend`); the rest of the application must
never include a vendor header. Available backends:

- **PipeWire** native (system `libpipewire-0.3`, loaded when available) for
  low-latency Linux audio I/O: sinks, sources, sink monitors and application
  playback streams (`[APP]`)
- **RtAudio** (`third_party/rtaudio/`) for portable realtime audio I/O
  (Pulse/PipeWire-Pulse, JACK, ALSA, and other platforms)
- **RtMidi** (`third_party/rtmidi/`) for MIDI I/O

## Layout

```text
pulselooper2/
  Makefile
  src/
    main.cpp
    backend/
      audio_backend.hpp        # backend-agnostic audio interface
      midi_backend.hpp         # backend-agnostic MIDI interface
      backend_factory.hpp/.cpp # selection by name ("auto", "pipewire", "rtaudio", ...)
      pipewire_backend.hpp/.cpp # native PipeWire implementation (I/O + [APP] + monitors)
      rtaudio_backend.hpp/.cpp # RtAudio implementation
      rtmidi_backend.hpp/.cpp  # RtMidi implementation
    core/
      looper_types.hpp         # LoopBuffer, Pattern, BufferState
      tempo_clock.hpp/.cpp     # sample-accurate transport / beat grid (lock-free CAS)
      spsc_queue.hpp           # lock-free UI<->audio command/event queues
      looper_engine.hpp/.cpp   # mixing, quantized play/stop, patterns, metronome, recording
      json.hpp/.cpp            # minimal JSON parser/serializer (session/config files)
      session.hpp/.cpp         # session.json + buffer_XX.raw persistence (v1-compatible schema)
      config.hpp/.cpp          # ~/.pulselooper2 global settings persistence
      midi_sync.hpp/.cpp       # MIDI clock master/slave synchronization
    ui/
      widget.hpp               # Widget/ModalWidget/Rect base abstractions
      theme.hpp/.cpp           # curses color pairs / themes
      draw.hpp/.cpp            # safe draw helpers, bars, modal frames
      app.hpp/.cpp             # TUI app: layout, modal stack, key routing
      widgets/
        transport_bar.hpp/.cpp # tab bar, transport header, status bar
        device_list.hpp/.cpp   # F1/F2 device browser, F3 cards visibility
        buffer_list.hpp/.cpp   # F4 looper rack view and buffer keys
        pattern_menu.hpp/.cpp  # modal pattern manager
        dropdown.hpp/.cpp      # generic modal option list
        text_input.hpp/.cpp    # generic modal text input
  tests/
    selftest.cpp               # offline engine checks (make test)
    pipewire_integration.cpp   # real PipeWire loopback/[APP]/channel checks
  third_party/
    rtaudio/{RtAudio.h,RtAudio.cpp,LICENSE,ORIGIN.md}
    rtmidi/{RtMidi.h,RtMidi.cpp,LICENSE,ORIGIN.md}
```

## Build

Requires a C++17 compiler, pkg-config, and the development headers for
whichever Linux audio APIs you want RtAudio to expose (ALSA is required for
RtMidi on Linux; PulseAudio, JACK and PipeWire are optional and
auto-detected):

```bash
# Ubuntu/Debian example
sudo apt install g++ make pkg-config libasound2-dev libpulse-dev libjack-jackd2-dev libpipewire-0.3-dev

make
make test       # offline engine selftest, no audio hardware needed
make test-tsan  # selftest + instrumentation of core and backend wrappers
make test-asan  # selftest under AddressSanitizer + UBSan (core + backends)
make test-pipewire  # real PipeWire loopback/[APP]/channel integration checks
```

`libpipewire-0.3-dev` is optional at build time: when present the native
`pipewire` backend is compiled in and preferred by `auto`; otherwise the
program still builds and uses RtAudio. `make test-pipewire` skips cleanly
when no PipeWire server/devices are available.

## Usage

```bash
./build/pulselooper2                                  # TUI, /tmp/pulselooper2, backend from config (auto)
./build/pulselooper2 --backend pipewire               # switch + persist backend in ~/.pulselooper2
./build/pulselooper2 --backend rtaudio /path/session  # explicit backend + workspace
./build/pulselooper2 /path/session pipewire           # legacy positional [workspace] [backend]
./build/pulselooper2 --tui /path/session rtaudio:pulse
./build/pulselooper2 --list-backends
./build/pulselooper2 --list-audio pipewire
./build/pulselooper2 --list-audio auto
./build/pulselooper2 --list-audio rtaudio:pulse
./build/pulselooper2 --list-midi rtmidi
./build/pulselooper2 --tone pipewire 1
```

The TUI backend is saved in `audio_backend` in `~/.pulselooper2` when an
explicit backend argument is given; subsequent launches without a backend
argument reuse it. With no value (or `auto`), PulseLooper probes the native
`pipewire` backend first and falls back to the RtAudio auto-selection chain
(`pulse` → `pipe` → `jack` → `alsa`). Diagnostic commands (`--list-audio`,
`--tone`) do not modify the config.

TUI keys:
- Global: `1-4`/`F1-F4` tabs, `+/-` BPM (±1.00), `,`/`.` fine BPM
  (±0.01, outside F4), `B` enter an exact BPM (two decimals, comma or dot
  accepted), `t` time signature, `c` metronome, `o` options, `M` MIDI sync
  menu, `Space` transport, `q` quit. BPM is displayed with two decimals
  (`120.00`) and stored as floating point.
- F1/F2: `j/k` select device, `Enter` fold/unfold signal pairs, `u` or
  `*` use selected device/pair (reopen stream), `h/l` software gain,
  `b` target buffer, `r` arm/finalize recording (in F2 `r` automatically
  activates the selected input channel first). The active input/output
  route is marked with `*` in the list; the target line shows the armed
  buffer state. On the active input device, a colored `[~]` activity marker
  appears next to the device name and channel pairs when their peak level
  moves by at least 9 dB over a ~1 s sliding window (with a short 350 ms
  hold and a -75 dBFS noise floor), and disappears again when the input is
  stable/silent; per-pair markers show which stereo pair is receiving sound.
- F3: `j/k` select, `Space/Enter` hide/show device in F1/F2.
- F4: `j/k` select (row 0 = CLICK/clock metronome), `J/K` reorder buffers,
  `Enter` quantized play/stop, `m/s` mute/solo, `h/l` volume,
  `[`/`]` length, `<`/`>` micro-timing, `C/V` copy/paste buffer,
  `r` record/arm selected buffer, `n` rename, `e` export WAV,
  `Backspace` clear, `p` pattern menu. On the CLICK row, `<`/`>` or
  `,`/`.` adjust the clock compensation by ±1 ms (switches to `MAN`, shown
  as `CLICK [MAN +030.0ms]`, saved immediately), `h/l` adjust metronome
  volume and `m` mutes it.
- Pattern menu: `j/k`, `J/K` move, `c/v` copy/paste, `r` rename,
  `Enter` load.

## Debug logs and workspace

Every TUI launch rewrites `/tmp/pulselooper.debug.log` (timestamped, flushed
per event): startup context/config/devices, every key pressed with mode and
modal state, device/stream openings, capture stream state, recording
arm/start/finalize, exports, MIDI sync changes, options changes, terminal
resizes and session/config saves. Audio-callback log lines are queued in a
lock-free SPSC ring and written here by the UI thread, never from the audio
thread.

`stderr` (file descriptor 2) is redirected to `/tmp/pulselooper.stderr.log`
(also rewritten each launch) so C-level library messages (ALSA `snd_ctl_*`,
RtAudio, PulseAudio warnings) never corrupt the curses display. Only the TUI
mode redirects stderr; CLI commands (`--list-*`, `--tone`) keep normal
stderr output.

The log files are opened with `O_NOFOLLOW` and mode `0600` to prevent symlink
redirection by other local users. The default workspace `/tmp/pulselooper2`
is shared under `/tmp`; pass an explicit session directory (for example in
your home directory) if you need strict multi-user isolation. Session files
and config are written atomically via `*.tmp` + `rename`.

## Capturing other applications (PipeWire)

The native `pipewire` backend lists, in F1/F2:
- `Audio/Sink` nodes as outputs (`[OUT]`),
- `Audio/Source` nodes as inputs (`[IN ]`),
- sink monitor ports as `<sink> (monitor)` inputs,
- application playback streams (`Stream/Output/Audio`) as
  `[APP] App: <application> - <stream>` inputs.

Select an `[APP]` entry and press `*`/`u` to capture it directly from its
PipeWire output node (no rerouting/moving of the app stream, no virtual sink
needed), then record as usual with `r`. With an RtAudio backend, the same
`[APP]` list is appended automatically via the `pipewire-app` alias backend.

Multichannel sinks/sources expose every stereo pair in the unfolded device
list; both output and input channel offsets (`output_first_channel` /
`input_first_channel`) are supported and persisted. For multichannel I/O the
backend keeps the full device channel layout linked and maps the selected
pair in the realtime callback, so offsets work without relying on partial
channel-position links. Streams with AUX channel positions are opened
unpositioned (PipeWire's converter drops AUX channels when explicit
positions are sent); standard layouts keep their explicit positions.
Application streams (`[APP]`) are also listed in the `pipewire-app` backend
alias (applications-only mode for compatibility).

## MIDI synchronization

Press `M` to open the MIDI sync menu (RtMidi backend):
- **Master**: select an output port; sends Start/Stop (`0xFA`/`0xFC`) and
  24 PPQN timing clocks (`0xF8`). Clocks are scheduled against absolute
  monotonic-clock deadlines at the exact `60 / (bpm * 24)` period instead of
  being polled from the audio callback's buffer-quantised tick counter, so
  the cadence stays constant whatever the audio buffer size (no bunched
  ticks / BPM oscillation on slaved gear).
- **Slave**: select an input port; follows incoming Start/Continue/Stop
  and timing clocks, estimates the tempo and phase-locks the transport.
  Stop latches the transport: stray/continuous Clock bytes after `0xFC` are
  ignored until Start/Continue. Tempo is estimated by least-squares over a
  ~1 s clock window with a 0.10 BPM deadband (and at most one update per
  0.5 s), so incoming clock jitter does not continuously modulate track
  playback speed/pitch. Phase-locking is click-free: filtered phase drift is
  corrected by a tiny tempo trim (`TempoClock::effectiveBpm()`, ±0.5 BPM max)
  instead of jumping `exactBeat`; a hard phase snap only happens on gross
  desync (>0.25 beat). Track playback/recording follow the trimmed effective
  BPM, keeping loops and clock continuously aligned.
- **Local applications (ALSA sequencer / PipeWire patchbay)**: the menu
  lists all available ALSA MIDI ports (hardware and local software clients)
  directly. Two `[VIRTUAL]` entries expose persistent application-visible
  ports while selected:
  - `Master -> [VIRTUAL] PulseLooper Clock Out`: broadcasts Start/Stop and
    24-PPQN clocks to every subscribed application/hardware (connect several
    apps or the Analog Rytm at once with `aconnect` or `qpwgraph`).
  - `Slave <- [VIRTUAL] PulseLooper Clock In`: accepts transport/clock from
    any application connected to that port.
  The port names are `PulseLooper:PulseLooper Clock Out` and
  `PulseLooper:PulseLooper Clock In` in `aconnect -l`.

## Global configuration

Settings are persisted atomically in `~/.pulselooper2` (JSON): selected
audio backend (`audio_backend`: `auto`, `pipewire`, `rtaudio`, ...),
interpolation mode (`lofi`/`smooth`; `smooth` uses 4-point cubic Hermite
resampling and `lofi` automatically switches to cubic within ±1% of unity
playback ratio so MIDI-slave BPM micro-offsets do not cause
nearest-neighbour distortion), input latency and clock compensation (with
`latency_comp_auto`/`clock_comp_auto` auto-calibration flags, computed from
backend stream latency and refreshed live while streaming — including PipeWire
graph delay updates), metronome state/volume, hidden devices, UI theme,
frames/buffer (64–4096 frames; powers of two selectable in the options menu,
requested as PipeWire node latency), offset interpolation factor,
input/output gain and the last activated output/input nodes and channel pairs
(`output_device_name/id`, `output_first_channel`, `input_device_name/id`,
`input_first_channel`). Pressing Left/Right on a compensation option
switches it to manual and every option change is saved immediately. A manual
value edited directly in the JSON while `*_comp_auto` remains `true` is
detected (via `*_comp_auto_value_ms`) and preserved as manual instead of
being overwritten on the next stream open; pre-versioned configs keep their
explicit values as manual too. Positive `clock_comp_ms` advances the metronome
click relative to the transport (to compensate audio output latency, e.g.
tens of ms with USB/PulseAudio); negative delays it. The workspace gets the
v1-style `README.md` with raw buffer playback/conversion commands.

Audio backend specs: `auto` (native PipeWire then RtAudio), `pipewire`
(native unified I/O + monitors + `[APP]`), `pipewire-app` (applications-only
alias), `rtaudio` (auto-selected API), `rtaudio:alsa`, `rtaudio:pulse`,
`rtaudio:jack`, `rtaudio:pipe` (only compiled-in APIs). MIDI backend spec:
`rtmidi`.

Native `pipewire` uses `pw_stream` directly with separate one-direction
streams (matching the engine's separate output/capture streams). `frames_per_buffer`
is passed as `node.latency` and the graph quantum is honoured by PipeWire
when other streams allow it; the actual callback frame count can vary and is
exposed through `bufferFrames()`. Stream latency is measured live from
`pw_stream_get_time_n()` (`delay` + resampler/queue frames) and fed into the
engine's auto compensation, which refreshes as soon as the stream starts and
whenever the graph delay changes (`engine.latency.refresh` log line). This is
significantly more accurate than RtAudio/Pulse where `getStreamLatency()`
is often 0 and we only had a one-buffer fallback.

`pipewire` requires a running PipeWire server. Device enumeration is bounded
by a 500 ms timeout so a busy/stuck PipeWire daemon can never freeze the TUI;
successful snapshots are cached globally and used by stream opens (including
the separate capture backend) so selecting an already-listed device does not
perform another blocking graph query on the UI thread. The background refresh
worker keeps the cache/device list up to date. If it is absent or has no
devices, `auto` falls back to RtAudio; an explicit `--backend pipewire`
reports the connection error. On a PipeWire desktop `rtaudio:pulse` goes
through PipeWire-Pulse; in the vendored RtAudio the native `pipe` API is
less complete (only nodes attached to PipeWire devices, no virtual nodes, no
channel offsets), so prefer `pipewire` for native access.

The global config also persists the last output/input device and channel
pair (`output_device_name/id`, `output_first_channel`, `input_device_name/id`,
`input_first_channel`), re-resolved by name across backend switches or node
id changes.

`~/.pulselooper2` is written in a stable, human-editable order (same JSON
schema/indentation as before): `audio_backend`, then
`clock_comp_auto`/`clock_comp_ms`, then the remaining settings alphabetically
(with `latency_comp_auto`/`latency_comp_ms` grouped together). Internal
`*_comp_auto_value_ms` auto-calibration markers are emitted last so they never
split a visible `auto`/`ms` pair; loading accepts any key order.

## Backend contracts

Audio (`AudioBackend`): interleaved `float32`, callback receives an output
buffer already zeroed by the backend and an optional input buffer, runs on
the realtime audio thread and must not allocate or block. Backends expose
the negotiated sample rate/buffer/channel count, stream latency estimates and
`detachCallback()` (it disables the callback and waits for any in-flight
invocation, which makes the asynchronous Pulse input teardown safe). The
native PipeWire backend publishes the exact format used by each callback
(`callbackChannels`/`callbackRate`) so asynchronous format renegotiation can
never desynchronise the engine's stride/timestamps, and reports live graph
latency from `pw_stream_get_time_n()`. Multichannel channel-pair selection is
performed inside the realtime callback for output (scatter) and capture
(pack) without allocating. `LooperEngine::process()` adds into the
pre-zeroed buffer and never zeroes it again.

MIDI (`MidiBackend`): raw message bytes delivered to a callback (timing
clock and active sensing are kept, SysEx is ignored), plus port listing and
physical/virtual port opening for input and output.

## Engine features

- Independent output stream (`EngineStreamConfig`) and input-only capture
  stream (`CaptureStreamConfig`, second backend instance), so recording
  works even on backends/APIs without duplex support (PulseAudio, ALSA
  across different devices, ...). Arbitrary input channel pair/offset is
  supported through `inputFirstChannel`.
- Lock-free realtime architecture: UI->audio commands and separate audio->UI
  rings for logs, finalized clips and retired clip hand-off travel through
  bounded SPSC queues; audio clips are immutable `shared_ptr<const AudioClip>`
  with deferred reclamation on the UI thread; scalar track metadata is atomic
  and structural edits use a seqlock with bounded audio-side retries. The
  audio callback never takes a blocking mutex, allocates, formats strings or
  performs file I/O (the transport clock only uses a tiny atomic state lock
  for coherent phase updates). Recording buffers are preallocated on the UI
  thread at arm time.
- Quantized loop recording: `toggleRecord(id)` arms on the next downbeat,
  captures the selected stereo pair for `lengthBeats` beats, and finalizes to
  `PLAYING` with latency compensation offsets applied. Start alignment uses a
  timestamped capture pre-roll ring so samples before/after the downbeat are
  trimmed to the exact beat boundary even with separate capture/output
  streams; a pre-roll underrun is detected, logged (`prerollUnderrun=1`) and
  exposed via `capturePrerollUnderrun()` instead of being silent. Quantized
  play/stop transitions are applied at the exact downbeat sample, including
  blocks spanning multiple downbeats. PipeWire capture format/channel
  renegotiation is followed live so the meter/recording stride stays valid.
  Each finalized recording is auto-saved immediately by the UI, with per-buffer
  retry on write failure.
- `saveSession()` / `loadSession()` write/read `session.json` and
  `buffer_XX.raw` (interleaved float32 stereo) atomically. The JSON schema
  follows v1, so existing v1 session folders can be loaded; malformed values
  are clamped/validated and a load always resets stale patterns.
