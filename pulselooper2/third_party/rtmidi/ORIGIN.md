# RtMidi — origin and license

This directory vendors the upstream RtMidi realtime MIDI I/O library
(`RtMidi.h` and `RtMidi.cpp`) so PulseLooper v2 can use it as a backend
without a system dependency. The upstream files are kept unmodified.

## Exact provenance

| field | value |
|---|---|
| upstream | <https://github.com/thestk/rtmidi> |
| commit | `f4b9e0451bcb398161727894243ea5cd81074615` |
| date | 2026-12-17T21:51:15Z |
| subject | *Merge pull request #423 from NullMember/fix/coremidi-utf8-names* |
| version | 6.1.0 (`RTMIDI_VERSION_*` in `RtMidi.h`) |
| license | MIT-style / Expat (see `LICENSE` and the headers of `RtMidi.h`/`RtMidi.cpp`) |

## Upstream files (copied verbatim)

```text
RtMidi.h       sha256 d350813b155af65328593ecdede98ba6da527599bb2a7175dd875a7009dea847
RtMidi.cpp     sha256 c57c210755aaf2e3ae40aab848957c63478adfb54277d6660ca29210c94de2d6
LICENSE        sha256 7fa091d9c1aa492ebfcafa9f919d27bbce61e4f048ece2dfc3b7f93181e9e364
```

## Updating

```sh
git clone https://github.com/thestk/rtmidi /tmp/rtmidi
cd /tmp/rtmidi && git checkout f4b9e0451bcb398161727894243ea5cd81074615
cp RtMidi.h RtMidi.cpp LICENSE <repo>/pulselooper2/third_party/rtmidi/
```

Update the commit and hashes in this file when replacing them.
