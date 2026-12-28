# RtAudio — origin and license

This directory vendors the upstream RtAudio realtime audio I/O library
(`RtAudio.h` and `RtAudio.cpp`) so PulseLooper v2 can use it as a backend
without a system dependency. The upstream files are kept unmodified.

## Exact provenance

| field | value |
|---|---|
| upstream | <https://github.com/thestk/rtaudio> |
| commit | `d43b60e5eb61a518294a2453b19c8f55629c108a` |
| date | 2026-12-21T07:53:05-07:00 |
| subject | *Merge pull request #500 from viftode4/fix/jack-xrun-atomic* |
| version | 6.0.1 (`RTAUDIO_VERSION_*` in `RtAudio.h`) |
| license | MIT-style (see `LICENSE` and the header of `RtAudio.h`/`RtAudio.cpp`) |

## Upstream files (copied verbatim)

```text
RtAudio.h      sha256 271f8ef687b707723e8a4229aaf30394c7382754fc92182c8c3899a9d58d0ff0
RtAudio.cpp    sha256 fe0f6e1fad5b5d187955e940e9d85ac5b9db0572a53d8bf7f799dd2688beb623
LICENSE        sha256 73eb32613a621c134b33fbe3c661562dcf5f81f0558af13d483fc241eb21be7b
```

## Local patches (PulseAudio backend)

`RtAudio.cpp` differs from upstream only in `RtApiPulse::probeDeviceOpen`:

- supports `firstChannel` offsets by opening `channels + firstChannel`
  channels and letting RtAudio's existing buffer conversion pick the
  requested channels;
- builds an extended `pa_channel_map` (`pa_channel_map_init_extend`) and
  passes it to `pa_simple_new` instead of `NULL`, so multichannel sources
  (> 8 channels, e.g. UMC1820) connect instead of failing;
- exposes Pulse/PipeWire sink monitor sources as separate input-only devices
  named `"<sink> (monitor)"` in device enumeration, allowing capture of other
  applications' playback;
- uses `pa_sink_info::description` / `pa_source_info::description` (falling
  back to `device.description` then the Pulse name) so each profile/sink of a
  card is listed individually with the same labels as `pulsemixer`/`pactl`.

Re-apply these changes if updating the vendored file.

## Updating

```sh
git clone https://github.com/thestk/rtaudio /tmp/rtaudio
cd /tmp/rtaudio && git rev-parse HEAD   # record commit/date/subject here
cp RtAudio.h RtAudio.cpp LICENSE <repo>/pulselooper2/third_party/rtaudio/
```

Update the commit and hashes in this file when replacing them.
