# Changelog

All notable changes to the Treefall SDK will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.0.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

---

## [Unreleased]

## [0.9.8] - 2026-12-15

A bug-fix release for the Windows backend, callback accounting, MP3 reading
and endpoint discovery. Rebuild all C++ consumers and every subclass of
`IPerformanceMonitor` and `IAudioDriverManager` against matching headers and
libraries: `PerformanceMetrics` and `AudioFileMetadata` gain appended members
and both interfaces gain one appended virtual function with a default body.
The C ABI is unchanged. WASAPI remains below release-supported: this release
adds no real-device evidence (see `docs/SUPPORT_MATRIX.md`).

### Added

- **Host-scope processing record.**
  `IPerformanceMonitor::recordHostProcessing(processingDurationUs,
  bufferDurationUs, activeClips)` records a host's own processing time without
  touching the frame total, the buffer-duration estimate, the CPU figure or
  the histogram. `PerformanceMetrics` gains `hostProcessingCount`,
  `hostProcessingTimeUs`, `hostBufferTimeUs` and `hostDeadlineMissCount`;
  over a polling interval, processing time divided by buffer time is a
  duration-weighted load.
- **MP3 truncation report.** `AudioFileMetadata::stream_truncated` and
  `undecoded_bytes` tell a stream that stops before the end of its audio data
  apart from one that ends at a valid final frame or a recognised trailer
  (ID3v1, APEv2, Lyrics3, appended ID3v2). `duration_samples` still ends on
  the last decoded sample.
- **Endpoint query outcome.**
  `IAudioDriverManager::enumerateEndpointCapabilitiesWithStatus()` returns the
  same list as `enumerateEndpointCapabilities()` together with
  `AudioEndpointQueryStatus`: `Succeeded` (a Dummy-only list then means the
  system has no native endpoints), `Failed` (the native query failed) or
  `Unavailable` (no native backend in this build).

### Changed

- **Callback accounting rule.** `recordAudioCallback()` is the driver's entry:
  at most one per device callback, with the frames that callback rendered. A
  host that records its own processing uses `recordHostProcessing()` instead.
  A host that called `recordAudioCallback()` beside a driver that also records
  counted every frame twice; after moving to the host-scope call,
  `totalSamplesProcessed`, `latencyMs`, `cpuUsagePercent`, the peak and the
  histogram describe device callbacks only, so their values change on macOS
  and Windows.
- **WASAPI callback timing** (built only with
  `TREEFALL_ENABLE_AUDIO_CALLBACK_TIMING`, which now reaches the WASAPI
  target): one device refill records one entry with all the frames it
  rendered and the time spent rendering them, however many bounded blocks it
  was split into.

### Fixed

- **WASAPI service lifetime.** Each driver instance acquires and releases its
  endpoint, audio client, render client and clock on one thread it owns, which
  is not the render thread and lives from the first `initialize()` to
  destruction. `initialize()`, `start()`, `stop()` and destruction stay
  synchronous and may come from different control threads, one after another.
  No API change.
- **WASAPI never opens at a third sample rate.** When the endpoint proposes a
  format whose rate is neither the requested rate nor its mix rate,
  `initialize()` fails with `NotSupported` instead of running the stream at
  that rate while the host's transport runs at the requested one. A different
  endpoint mix rate is still converted by the audio engine.
- **WASAPI queries the active clip count only on demand:** once per recorded
  refill, and only with a monitor attached and callback timing built in.
- **A failed endpoint query is no longer indistinguishable from a system with
  no output devices** (see "Endpoint query outcome").

## [0.9.7] - 2026-12-11

Audio files are read and written without libsndfile, the reader gains MP3
and AAC, and the transport starts clips at an exact sample. Rebuild all C++
consumers and `ITransportCallback` subclasses against matching headers and
libraries: `AudioFileMetadata` and `AudioFileFormat` gain appended members, and
`ITransportController` and `ITransportCallback` gain appended virtual functions.
The C ABI and `IAudioFileReader` (no new pure virtual function) are unchanged.

### Added

- **Scheduled clip starts.** `ITransportController::startClipAfter()` starts a
  clip at the output sample where another voice's program ends by itself (its
  trim OUT or the end of its last segment pass), at any playback rate, and
  `startClipAt()` starts one at an absolute transport sample. The transport
  cuts its render block at that sample, so the start, its voice mode and its
  choke (`ScheduledStartChoke`) take effect exactly there, also inside a block;
  `onClipStarted()` and the start settlement report that sample. The source is
  prepared when the call is made, so firing decodes nothing. Up to
  `kMaxScheduledStarts` (32) can be pending; each reserves one voice of the
  pool. A pending start is cancelled by `cancelScheduledStart()`, by a stop,
  Stop All, panic or choke that selects its clip, and, for `startClipAfter()`,
  by a stop, retrigger or replacement of the source voice; a paused source
  holds it and a looping source never ends.
- **Scheduled transitions.** `scheduleTransition()` crossfades at a transport
  sample: the incoming clip starts with a ramp of the chosen `FadeCurve` over
  `durationSamples` while the exact outgoing voice (handle and voice id) fades
  with the mirrored curve and is retired at the ramp end. For `EqualPower` the
  gains are sin and cos of one angle. A voice retriggered since is not faded;
  one that ended first leaves the incoming start in place.
- **Scheduled-start outcomes.** `StartSettlementOutcome` gains `ScheduleMissed`
  (the moment had passed when the audio thread consumed the request) and
  `ScheduleCancelled`; `kStartSettlementSnapshotSchemaVersion` is 2.
  `ITransportCallback::onScheduledStartDropped()` reports both as they happen.

- **Lossless reading inside the SDK.** WAV (PCM, float, A-law, mu-law, ADPCM,
  `WAVE_FORMAT_EXTENSIBLE`, RF64 and BW64), AIFF and AIFF-C, and FLAC (8, 16
  and 24-bit) are read by SDK code on every platform. Sample values equal
  libsndfile's for integer PCM and frame counts are identical.
- **MP3 decode.** MPEG-1, MPEG-2 and MPEG-2.5 Layer III, mono and stereo,
  constant, variable and average bit rate, with or without ID3v2, ID3v1 and
  APEv2 tags, on every platform. `duration_samples` is exact, not estimated.
  A LAME header sets the trims (leading is the encoder delay plus 529,
  trailing is the padding minus 529, never below zero); a file without one is
  not trimmed, so an encoder with LAME's defaults decodes 1105 frames after
  the source's first sample and `gapless_info_present` is false. `seek` is
  sample-exact and bit-identical to an uninterrupted decode. Up to 32 KiB of
  junk may precede the first frame; ID3v2 tags of any size are skipped first.
- **AAC-LC decode from MP4 and M4A.** Mono and stereo, through the operating
  system: AudioToolbox on macOS and the Media Foundation AAC decoder on
  Windows where it is present (absent on N and KN editions without the Media
  Feature Pack, and on a Windows Server without the Media Foundation feature).
  Linux reads no AAC: `open` returns `NotSupported`, `probeAudioFile` still
  reports the file. Length and trims come from `iTunSMPB`, else the edit list,
  else none (`gapless_info_present` false). `seek` is sample-exact; it matches
  an uninterrupted decode except in files coded with perceptual noise
  substitution (FFmpeg's AAC encoder uses it by default), where noise bands
  differ after a jump. Seeking to the current position is a no-op, so
  sequential page refills of a streaming source are seamless. On Windows the
  AAC tests run in CI on Windows Server 2022, where the decoder is present;
  the Windows AAC path is not release-supported until a Windows 10 or 11
  desktop PC passes acceptance (see `docs/SUPPORT_MATRIX.md`).
- **`queryAudioFileDecoder(AudioFileFormat)`** and `AudioDecoderAvailability`
  (`Available`, `UnavailableOnThisSystem`, `NotBuilt`) tell a control thread
  whether a format decodes on this machine, without opening a file.
- **`AudioFileFormat::AAC`** and five appended `AudioFileMetadata` fields:
  `is_lossy`, `bit_rate_bps` (0 when the file states none),
  `leading_trim_frames`, `trailing_trim_frames` and `gapless_info_present`.
- **Decode acceptance tool.** `tools/decode_acceptance.cpp` and
  `docs/DECODE_ACCEPTANCE.md` describe and run the manual decode checks on a
  real machine, the gate for promoting AAC on Windows.
- **`TREEFALL_LIBSNDFILE_PARITY_TEST`**, a developer-only option (default OFF,
  not in CI) that builds a differential test against an installed libsndfile.

### Changed

- **No libsndfile.** The SDK no longer links, loads or requires libsndfile or a
  codec library, whether or not one is installed. An installed package no
  longer asks consumers to find libsndfile. Linux still needs OpenSSL
  (`Crypto`) for hashing; macOS links AudioToolbox and CoreFoundation for
  `Treefall::audio_utils`; Windows links `bcrypt`, `mfuuid` and `ole32` and
  loads `mfplat.dll` at run time.
- **First-party writer.** WAV (Int16, Int24, Float32), AIFF (Int16, Int24;
  Float32 as AIFF-C `FL32`) and FLAC (Int16, Int24) are written by SDK code.
  WAV and AIFF bytes equal libsndfile's except for two files libsndfile wrote
  damaged: AIFF-C float files shorter than 16 + 8 × channels bytes and AIFF
  rates of 2^30 Hz or more. FLAC bytes differ from libFLAC's but decode to the
  same samples. A WAV or AIFF write that would pass 4 GiB stops at the
  container limit with `InternalError` and leaves a valid file.
- **File I/O is always present.** `createAudioFileReader()`,
  `createAudioFileReaderExtended()` and `createAudioFileWriter()` never return
  null, `AudioFileCapabilities::file_io_available` is always true, and
  `preflightAudioFileWrite` no longer returns `NotReady`.
- **`getAudioFileCapabilities()`** has a seventh row (AAC) and documents MP3
  read support.
- **Errors a caller can see.** A FLAC file that does not state its length is
  `InvalidParameter` (libsndfile reported an unreadable maximum length).
  WAVE_FORMAT_EXTENSIBLE and RF64 files report format `WAV` (they were
  `Unknown`). A recognised format the SDK does not decode is `NotSupported`
  with an `Unsupported audio format: ` message; a valid AAC file on a system
  without an AAC decoder is `NotSupported` with `Audio decoder unavailable: `.
- **macOS release floor.** The Darwin-arm64 release packages declare macOS 14.0
  as their minimum system version.

### Fixed

- **Build option spelling.** `TREEFALL_ENABLE_LTO` now enables link-time
  optimisation like the other `TREEFALL_` spellings; before, only `ENABLE_LTO`
  did.
- **CoreAudio buffer sizes.** `enumerateDevices()` and `getDeviceInfo()` list
  the buffer sizes a CoreAudio device really supports, from 32 up to 4096
  frames within its reported range, where they listed a fixed 128 to 2048. A
  device without a readable name is now listed under its UID.
- **CoreAudio endpoint-change callback.** `setEndpointChangeCallback()` now
  waits for a callback that is still running before it returns, as it already
  did on Windows: after you replace or clear the callback, or destroy the
  manager, the previous callback is no longer running and is not started again.
- **WASAPI route failure.** When an output route fails more than once before it
  is initialized again, `getAudioIoRouteState()` and the telemetry keep the
  first failure instead of the last, so the reported cause is the one that
  ended playback.
- **Routing gain and pan are identical on every platform.** Channel pan and
  dB-to-linear gain in the routing matrix no longer depend on the host's math
  library, so the same session renders the same samples on macOS, Linux and
  Windows.
- **File hash behind Windows paths.** `open()` reads the file for its SHA-256
  through the same UTF-8 to wide-character path as the audio, so a path with
  non-ASCII characters or over 260 characters gets a hash on Windows. 0.9.6
  hashed through a narrow-character stream (not run on such paths).

### Removed

- **`inspect_session`.** The installed `bin/inspect_session` tool is gone. It
  read an older session layout and printed empty fields for, and rejected,
  every session the SDK now writes.
- **The libsndfile provider option.** `TREEFALL_SNDFILE_PROVIDER` and
  `ORPHEUS_SNDFILE_PROVIDER` (`Auto`, `SndFile`, `PkgConfig`, `None`) and the
  `cmake_sndfile_provider_matrix` test are gone; there is no provider to
  choose.
- **Formats libsndfile decoded incidentally.** Nothing documented them, and
  they no longer open. Sun AU, CAF, Wave64, RIFX and Ogg (Vorbis and Opus,
  where libsndfile had the libraries) are recognised and refused with
  `NotSupported`; GSM 6.10, AIFF IMA4, DWVW, and AIFF files of 0 Hz, with a
  zero-length sound chunk, with an odd `COMM` size or with more than 256
  channels fail with `InternalError`. MP3 no longer depends on a libsndfile
  built with mpg123; it decodes in the SDK as described above.

## [0.9.6] - 2026-12-07

Treefall SDK release for the Windows audio backends; stable C ABI 1.0 is
retained. Rebuild all C++ consumers against matching headers and libraries:
`AudioIoRouteState` gains an appended field. macOS, Linux and the host-neutral
core are unchanged. It does not change the backend support tiers in
`docs/SUPPORT_MATRIX.md`: every Windows result below comes from fake-runtime
tests and runs under Wine, not from a Windows machine.

### Added

- **WASAPI output channel map.** The stream opens at the endpoint's own
  shared-mode channel count, and `initializeAudioOutput()` accepts any distinct
  endpoint lanes in any order. Host channels are written to the lanes the map
  names and the other lanes carry silence. A stereo route now opens on a 5.1 or
  7.1 endpoint, which 0.9.5 refused. A lane the endpoint does not have returns
  `InvalidParameter`; nothing is remixed.
- **WASAPI latency.** `getAudioIoRouteState().latency` is complete when the
  engine reports its stream latency: `callback_buffer_frames` is the endpoint
  buffer the render thread keeps full, `output_stream_frames` is
  `IAudioClient::GetStreamLatency`, and the terms Windows does not report
  separately are zero. `getLatencySamples()` is their sum. An engine that
  reports no figure leaves the breakdown incomplete.
- **WASAPI time reference.** Blocks carry `device_sample_position` (frames
  written since `start()`, the silence queued before the first block included)
  and `host_time_nanoseconds` (the `QueryPerformanceCounter`-domain time at
  which the endpoint's device clock reaches the block, from `IAudioClock`; zero
  when the clock gives no reading). The clock's own stamp is used when it is
  at most a second older than the performance counter; otherwise the counter
  is used.
- **WASAPI low-latency shared stream.** A requested buffer shorter than the
  engine's default period opens through
  `IAudioClient3::InitializeSharedAudioStream` at the smallest engine period
  that holds the request, when the engine offers one, no rate conversion is
  needed and the buffer it grants holds two periods. The render thread then
  keeps two engine periods queued instead of the whole endpoint buffer;
  `actual_buffer_size` and the latency breakdown report that queue. Otherwise
  the stream keeps the two-period buffer. Endpoint
  capabilities offer buffer sizes down to the engine's shortest period when it
  reports one below its default; before, nothing below the default period was
  offered.
- **Windows endpoint notifications.** `setEndpointChangeCallback()` works on
  Windows: device added, removed, state changed, default render device changed
  and device format changed are coalesced into one callback on an internal
  worker (200 ms quiet period, 1 s cap).
- **Route loss on Windows.** An invalidated endpoint is
  `AudioRouteRuntimeOutcome::OutputRouteUnavailable` and
  `AudioRouteState::OutputUnavailable`, with the HRESULT in
  `AudioIoTelemetry::route_backend_error`; removal of the opened endpoint wakes
  the render thread at once. `AudioIoRouteState::output_default_changed`
  (appended) reports that a follow-default route's system default has moved
  while the route keeps playing on the endpoint it opened; once that endpoint
  is also lost the state is `ReconfigurationRequired`.
- **ASIO output backend (optional, source-only).** `TREEFALL_ENABLE_ASIO=ON`
  with `TREEFALL_ASIO_SDK_PATH` builds `createASIOAudioDriver()` and lists
  `asio:<CLSID>` devices in the driver manager. It needs a separately supplied
  Steinberg ASIO SDK, is off by default, stays out of install, export and the
  package manifest (a tree with ASIO on refuses `cmake --install`), and is
  covered by fake-driver tests only. With ASIO on, CMake 3.26 or newer is
  required.

### Changed

- **WASAPI callback blocks never exceed the requested buffer size.** A wake
  whose free space is larger (the first wake, a late wake, an endpoint buffer
  Windows rounded up) is rendered in several blocks. Before, the whole free
  space was one block, and a host transport with a smaller `maxBlockFrames`
  rendered nothing for it. `getConfig().buffer_size` is now the largest
  callback block; `AudioIoRouteState::actual_buffer_size` stays the endpoint
  buffer.
- `start()` queues a buffer of silence before the stream runs, and `stop()`
  flushes the stream (`IAudioClient::Reset`), so a restart no longer replays
  the tail of the previous run.
- One render wake-up without the device's event refills the stream and keeps
  running; three in a row are a terminal failure. Before, one 2 s timeout ended
  the route.
- WASAPI `output_discontinuities` counts an empty endpoint queue only when the
  wake-up is also late enough for the queued audio to have played out (the
  queue plus half a period of real time since the last refill). Before, every
  empty wake-up counted: an engine that drains the whole queue in one pull
  (Wine on a low-latency stream) reported about 94 a second with clean audio.
- The WASAPI render thread runs at time-critical priority and registers with
  the multimedia class scheduler as "Pro Audio", and restores both on exit.
  Before, it rendered at normal priority. A shared-mode buffer holds at least
  two device periods (`IAudioClient::GetDevicePeriod`), so one late wake-up no
  longer empties it.
- The WASAPI runtime holds the multithreaded COM apartment for its lifetime
  instead of pairing `CoInitializeEx`/`CoUninitialize` across threads, and the
  render thread sets flush-to-zero and denormals-are-zero and restores its
  state on exit. Windows enumeration holds the apartment the same way.
- Windows enumeration keeps an endpoint whose `Activate` or `GetMixFormat`
  fails: its facts come from the device-format property when readable, and it
  is listed as `FormatUnavailable` otherwise. A `wasapi:` lookup resolves one
  endpoint with `IMMDeviceEnumerator::GetDevice`.
- A WASAPI device record (`getDeviceInfo`, `enumerateDevices`) lists the same
  sample rates and buffer sizes as its capability record, so
  `setActiveDevice()` accepts every rate and size `getEndpointCapabilities()`
  offers. Before, the device record listed only the engine's own periods and
  the rates the engine confirmed without conversion, and a common request such
  as 512 frames was refused. Enumeration no longer probes six sample rates per
  endpoint.
- `AudioIoTelemetry::route_backend_error` is 0 for a WASAPI route that failed
  without a failing system call (three silent wake-ups in a row); it no longer
  repeats the code of an earlier, unrelated call.

### Removed

- The WASAPI request-descriptor speaker-mask reconciliation and its
  `wasapi_format_reconciliation_test`: the stream no longer rewrites the
  endpoint's channel count, so there is no mask to reconcile. The endpoint's
  own speaker mask is passed through unchecked.

## [0.9.5] - 2026-12-07

Treefall SDK patch release; stable C ABI 1.0 and the 0.9.4 C++ headers are
retained (no signature or layout change). It does not change the backend
support tiers in `docs/SUPPORT_MATRIX.md`.

### Fixed

- WASAPI `output_discontinuities` counted every render wake-up that found the
  device buffer full, which is the opposite of a dropout: an idle stream under
  Wine reported about ten a second. It now counts a wake-up after the first
  rendered block that finds the device buffer empty (the device played every
  queued frame), and marks only that next block as a discontinuity. A full
  buffer is skipped without counting or marking, so it no longer reaches the
  transport clock's discontinuity count either.

## [0.9.4] - 2026-12-07

Treefall SDK release; stable C ABI 1.0 is retained. Rebuild all C++ consumers
against matching headers and libraries: `ITransportController` gains two
appended virtual methods, and `TransportConfig` and `AudioIoTelemetry` gain
appended fields. It does not change the backend support tiers in
`docs/SUPPORT_MATRIX.md`; the WASAPI changes below are not a support promotion.

### Added

- **Master limiter switch.** `TransportConfig::masterClippingProtection` (appended last, default
  `true`, the historical always-on limiter) sets the initial state of the master soft limiter,
  and `ITransportController::setClippingProtection(bool)` /
  `isClippingProtectionEnabled()` change and read it while the controller runs. The pair is
  appended after `setOutputChannelCount()` with `NotSupported` / `true` defaults, so existing
  subclasses keep their behaviour; `TransportController` applies the change from the next block,
  lock-free, and keeps it across `setOutputChannelCount()` and routing changes. Metering is still
  taken ahead of the limiter. Adding the virtuals requires a C++ rebuild.
- **Mono source level on a one-lane group.** `TransportConfig::monoSingleLaneCentreGain`
  (appended after `masterClippingProtection`, default `false`) plays a mono source on a group one
  lane wide at the centre pan-law gain (about -3.01 dB) instead of unity, so the clip keeps the
  level it has on a group two lanes or wider. Off keeps unity.
- Regression tests for repeated trim-point edits on a live, looped, streamed clip (restart after
  each IN edit, tail seek after each OUT edit); both pass without a transport change.
- WASAPI implements `initializeAudioOutput()` and `getAudioIoRouteState()`. A
  request needs a non-empty identity output map (`0..n-1`, shared mode has no
  channel remap); an empty device id opens the default render endpoint and any
  other id must be a `wasapi:` identifier. A sample rate that differs from the
  endpoint's mix rate is no longer refused: the stream is initialized with
  `AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY`
  and the route state reports the endpoint's rate, the client rate and
  `output_conversion_active`. The channel count stays exact. Without this a
  Windows host that starts through `initializeAudioOutput()` could not open any
  device. The WASAPI support tier is unchanged.
- On Windows the driver manager reports WASAPI render endpoints through
  `enumerateEndpointCapabilities()` and `getEndpointCapabilities()`: the
  `wasapi:` identifier, one output channel per mix-format channel, the common
  session rates together with the mix rate, and the standard buffer sizes that
  are not below the engine period.
- `AudioIoTelemetry::output_overloads` and `output_discontinuities` are
  appended cumulative counters per driver instance; `initialize()` does not
  reset them, so hosts keep a baseline per driver and use deltas.
  `output_overloads` counts CoreAudio `kAudioDeviceProcessorOverload`
  notifications. `output_discontinuities` counts a CoreAudio render block whose
  valid device sample position differs from the position following the previous
  block (never the first block after `start()`, never a block without a device
  timestamp), and, on WASAPI, each render wake-up that finds the device buffer
  full after the first rendered block. Other backends report zero.

### Changed

- CoreAudio now asks the device for the requested buffer size when it opens a
  route: the request is clamped into `kAudioDevicePropertyBufferFrameSizeRange`
  and written to `kAudioDevicePropertyBufferFrameSize` when the property is
  settable and differs. An unsettable property or a refused write is not an
  error; the route state reports the size the device kept
  (`actual_buffer_size`). The size is not restored on `stop()`.

## [0.9.3] - 2026-12-03

Treefall SDK release; stable C ABI 1.0 is retained. Version 0.9.1 was a source
version only and 0.9.2 was not issued, so this is the first published release
since 0.9.0. Rebuild all C++ consumers against matching headers and libraries;
do not mix old and new C++ binaries. This release contains source-breaking C++
changes, each marked **Breaking** below, and raises realtime telemetry to
schema 4. It does not change the backend support tiers in
`docs/SUPPORT_MATRIX.md`.

### Migration from 0.9.0

1. Rebuild every C++ consumer and subclass: virtual methods were appended to
   public interfaces.
2. Clip DSP equalisation uses the parametric EQ types; see the **Breaking**
   entry under Changed.
3. Realtime telemetry consumers must accept schema version 4.
4. `Orpheus::shmui_juce` and `Treefall::shmui_juce` no longer exist; consume
   ShmUI from its own source.
5. `IClipRoutingMatrix` and `createClipRoutingMatrix()` are removed; use
   `IRoutingMatrix` and the transport's group routing.
6. `RoutingConfig::solo_mode`, `dim_amount_db` and `downmix_policy` are
   removed; delete assignments to them.
7. An application that built `packages/occ-app-platform` from an SDK checkout
   must carry that package itself. It was last present at commit
   `f08c86ab758fd253e731c5baaeea31cc97310e1b`.
8. `find_package(TreefallSDK 0.9.0)` accepts 0.9.3 under the same-minor rule
   even though the C++ API changed; request `0.9.3` explicitly.

### Added

- Every public build option has a `TREEFALL_` spelling
  (`cmake/TreefallOptions.cmake`), for example `TREEFALL_ENABLE_REALTIME`,
  `TREEFALL_WITH_TESTS` and `TREEFALL_SNDFILE_PROVIDER`. A `TREEFALL_` value
  seeds the physical `ORPHEUS_*`/`ORP_*` option; those spellings stay
  supported, and when a configure is given both, the `TREEFALL_` spelling wins.
- Release packages are built for macOS arm64 as well as Linux x86_64. Each
  platform's job publishes its zip, a `.zip.sha256`, an SPDX SBOM and a
  provenance statement with platform-qualified names.
- `ITransportController::pauseClip()` and `resumeClip()` pause and resume a
  clip's voices click-free. Each voice ramps to silence over a fixed 10 ms
  raised cosine (`kClipPauseRampSeconds`), holds the exact source position where
  its output reached silence, and ramps back up from it, so repeated cycles do
  not drift. A paused voice keeps its voice ID, `ClipHandle`, start tag and voice
  slot, renders exact silence, and never reaches natural-end or loop handling;
  a pause near the end of a program that does not loop holds, and resuming it
  ends the voice as a natural end. `getClipState()` reports
  `PlaybackState::Paused` from the block that consumes the command, and
  `isClipPlaying()` is false while paused. The new `ITransportCallback`
  virtuals `onClipPaused()` and `onClipResumed()` carry the held source frame.
  Stop, Stop All, `stopOtherClips()`, group choke and stop-others-on-play retire
  a paused voice in the block that consumes them; `seekClip()` moves the held
  position; restart and an in-place re-fire clear the pause.
- `ITransportController::setOutputChannelCount()` changes how many planar
  buffers `processAudio()` requires on a live controller, for a driver swap at
  an unchanged sample rate. Every voice, registration, clip setting, group
  control and output route is kept. The call never waits for the audio thread:
  it returns `NotReady` during a render, and a render during the change returns
  without touching anything. Routes or Discrete clips that do not fit the new
  count refuse the change (`InvalidParameter`); narrow after re-routing, widen
  before re-routing.
- All three are appended virtuals with `NotSupported` defaults: rebuild
  consumers and subclasses with these headers. The stable C ABI tables are
  unchanged.
- `include/orpheus/parametric_eq.h` adds a host-neutral parametric EQ of up to
  eight bands (`kParametricEqMaxBands`). Each band is a trapezoidal
  state-variable filter fitted to its analog prototype, so bell centres, notch
  zeros and shelf midpoints stay on their frequency close to Nyquist. Band types
  are `Bell`, `LowShelf`, `HighShelf`, `HighPass`, `LowPass`, `Notch`,
  `BandPass`, `AllPass` and `TiltShelf`; shelves, high-pass and low-pass also
  accept `EqBandOrder::First` (6 dB/oct). Shelf `q` is honoured up to
  `kParametricEqMaxShelfQ` (4.0), so low-Q tone shaping (Q 0.1, 0.3) is
  available. `parametricEqMagnitudeDb()` returns the target response for UI
  curves; its frequency and result spans may overlap, including an in-place
  query. `ParametricEqProcessor::transitionTo()` moves a running EQ to a new
  prepared response over `kParametricEqTransitionSeconds` (10 ms) without
  resetting its filter state. Per-band `enabled` is the band bypass and
  `ParametricEqSettings::enabled` bypasses all bands; both keep the settings
  and toggle click-free. The installed-package fixture covers the header.
- `ClipDspProcessor::transitionTo()` adopts another prepared processor while
  keeping its filter and dynamics state, and `ClipDspProcessor::active()`
  reports whether any stage, including a pending EQ or width transition, still
  processes audio. Re-requesting a pending EQ or width target keeps its ramp,
  so repeated metadata updates do not postpone the 10 ms settle or a bypass.
  If preparing an update cannot allocate its DSP payload, the transport returns
  `SessionGraphError::InternalError` without applying the update.
- `tools/docs_path_audit.py` (CTest `docs_path_audit`) now fails if private
  engineering records (`docs/orp/`, `.claude/implementation_progress.md`) are
  tracked by git. Engineering records moved to a private companion repository
  and are no longer tracked here.
- `ITransportController::registerClipAudioWithMetadata()` atomically registers a
  clip source and its complete initial `ClipMetadata` on the control thread
  without consuming a render-command node. Invalid metadata leaves the handle
  unregistered; the default interface implementation reports `NotSupported`.
  The additive C++ interface extension requires downstream consumers to rebuild.
- `ITransportController::processAudioWithTimeReference()` renders a block with
  a `TransportTimeReference` carrying the `AudioProcessBlock` device sample
  position, host time and discontinuity flag into transport telemetry. Rendered
  audio is identical to `processAudio()`, which now reports the clock reference
  unavailable. The shipped `simple_player` and `multi_clip_trigger` examples
  forward the block through it. Migration: the virtual is appended to the
  interface with a default that forwards to `processAudio()`, so custom
  implementations keep compiling, but every consumer and subclass must
  rebuild; an old prebuilt subclass must not receive the call. The stable C
  ABI tables are unchanged.
- `ITransportCallback::onClassifiedUnderrun(const TransportUnderrun&)` is called
  immediately after `onBufferUnderrun()` for every streamed-page miss, with the
  cause (`UnderrunCause::StreamingPageMiss`), clip, voice, first missing source
  frame, concealed output frames and the cumulative miss count (counting the
  same misses as `RealtimeDiagnosticsSnapshot::underrun_count`). A step above one between
  consecutive deliveries means callback-ring overflow dropped reports; see
  `getCallbackDeliveryTelemetry()`. The transport observes no device overload,
  so page misses are the only cause today. The virtual is appended to the
  interface with a no-op default: consumers and subclasses must rebuild; an old
  prebuilt subclass must not receive the call. The stable C ABI tables are
  unchanged.
- `TransportUnderrun::voiceStopping` is appended to the struct, default `false`.
  It is `true` when the voice that missed a streamed page was already in a stop
  fade (an operator stop, a group choke, Stop All or a natural-end fade), so a
  host can weigh a miss in a fading tail differently from one on a voice that is
  still playing. The field has a default and sits after `position`: aggregate
  initialisation that stops at `position` keeps compiling, and consumers must
  rebuild to read it.

### Changed

- Naming end state for C ABI 1.x: Treefall is the integration surface (package,
  targets, headers, namespace, macros, build options and C entry points) and
  Orpheus is the frozen technical identity underneath. A physical rename is
  deferred to an ABI 2.0 migration; no Orpheus name is deprecated.
- CLI banners (`orpheus_minhost`, the session inspection CLI, the render-click
  performance tool) and CMake status messages say Treefall. Executable, library
  and target file names are unchanged.
- `IRoutingCallback::onClippingDetected()` now has an empty default
  implementation. The routing matrix never emits it, so callback
  implementations no longer have to override it; its vtable slot is unchanged.
- Corrected header contracts: `IAudioDriverManager::setDeviceChangeCallback()`
  runs after a successful `setActiveDevice()` on the calling thread and is not a
  hot-plug notification (use `setEndpointChangeCallback()`);
  `IAudioDriver::getConfig()` returns driver-owned state that `initialize()`
  replaces and belongs to the control thread; `TapeVarispeedSlewClock::InputFrames`
  is reserved and currently behaves as `OutputFrames`.
- **Breaking:** clip DSP uses the parametric EQ. `ClipDspProgram::eq` is now a
  `ParametricEqSettings` with an EQ-wide `enabled` flag (default `false`) and
  eight `bands`. `ClipEqBandType` and `ClipEqBandSettings` are replaced by
  `EqBandType` and `EqBandSettings`, which add an `order` field, and
  `kClipDspEqBandCount` is removed. Hosts migrate by setting
  `dsp.eq.enabled = true`, writing `dsp.eq.bands[i]`, and padding saved
  four-band arrays with disabled bands. Shelf `q` now shapes the response:
  saved shelves with a Q other than 0.70710678 sound different, and a
  second-order shelf Q above 4.0 fails validation. The new design matches the
  analog response near Nyquist, so high bands sit higher than the former
  bilinear design placed them.
- Clip DSP EQ and stereo-width changes on a playing voice now glide over
  `kClipDspTransitionSeconds` (10 ms). Gate, compressor and limiter settings
  still apply at once; a dynamics stage switched on by an update starts idle.
- The dummy audio endpoint advertises 64 output channels instead of 32,
  matching the driver's existing 64-channel configuration limit. Clip
  Composer's `AudioEngine::initialize(config)` widens its identity map to
  every advertised output, so its headless tests will see 64 rather than 32
  outputs after bumping the SDK. Hosts wanting fewer lanes must select that
  width explicitly.
- The transport's private C++ `ActiveClip` layout changes to retain its
  configured lane-routing decision. Downstream consumers must rebuild; the
  stable C ABI 1.0 headers and tables are unchanged.
- **Behavior change:** the routing matrix returned by
  `ITransportController::getRoutingMatrix()` is transport-owned. Its
  `setChannelRoute()`, `setChannelGroup()`, `configureChannel()` and
  `initialize()` now return `SessionGraphError::NotSupported` without changing
  state, and `loadSnapshot()`/`reset()` apply everything except channel routes.
  The transport's audio thread is now the only writer of its voice-lane routes,
  so a host edit can no longer make the render path spin on the channel-route
  writer exclusion. Group-level routing and per-channel gain, mute and solo
  are unchanged, and matrices created with `createRoutingMatrix()` stay
  fully writable. Migration: hosts that edited per-channel routes on
  transport-owned lanes must use group-level routing (`setGroupOutputRoute()`,
  `configureGroup()`, `applyGroupControlSnapshot()`, group gain/mute/solo or
  `ITransportController::setGroupOutputBus()`). No rebuild is required; the
  interface layout is unchanged.
- **Behavior change:** the transport also owns its voice lanes' pans (the
  hard-left/right lane pans that carry `StereoPairs` imaging). On its routing
  matrix `setChannelPan()` returns `NotSupported`, and `loadSnapshot()` and
  `reset()` keep the lane pans instead of resetting them, so a `SceneManager`
  recall or a routing reset during playback no longer collapses a stereo voice
  toward mono. Migration: hosts position transport audio with clip metadata
  `pan` or group-level routing.
- `RoutingMatrix::processRouting()` materializes each gain and pan smoother
  ramp once per slice (a settled ramp is a constant fill), mixes groups
  lane-major over occupied lanes only, and skips true-peak history resets on
  lanes whose history is already clear. Output samples and meters are
  bit-identical to the previous per-frame form.
- Session serialization writes each track's clips in their stored order instead
  of copying and re-sorting them; the stored order is already sorted and
  validated, so the output bytes are unchanged.

- `SessionGraph::add_clip`, `set_clip_start` and `set_clip_range` insert or move
  the one clip to its sorted position and validate only its neighbours, and
  `set_clip_length` checks only the following clip, instead of re-sorting and
  re-validating the whole track. Accept/reject outcomes, clip order, error
  messages and revisions are unchanged; per-call cost is now O(N).

- Expanded realtime static audit coverage to per-block callees and optional
  adjacent FreqFinder analysis enqueue; final suite qualification is pending.

- `PreparedTapeVarispeed::process` computes its 128 windowed-sinc coefficients
  once per output frame instead of once per channel. Output is bit-identical.
- The transport render path skips per-voice clip DSP when a voice's program
  enables no stage. Output is bit-identical; the per-voice render cost drops
  (ORP282). Every routing lane of an active voice slot is still cleared each
  block, so a lane beyond the voice's channel count never replays a previous
  voice's audio.

- Routing telemetry collection merges logical group-output lanes in place and
  copies only the populated group and lane region of each snapshot instead of
  the whole fixed-capacity frame. The pending routing window now lives in the
  transport's telemetry snapshot, so a publish no longer re-initializes and
  copies the whole snapshot. Published telemetry is unchanged (ORP282).

- `kRoutingMaxOutputs` rises from 32 to 64 (ORP278). `RoutingMatrix`,
  `TransportController` (`TransportConfig::outputChannels`), the routing meter
  state, `GroupOutputMeterSnapshot` lane meters and the
  `RealtimeTelemetrySnapshot` post-master output arrays now carry up to 64 output
  lanes, and the dummy audio driver accepts up to 64 output channels. The
  per-lane and per-output occupancy masks in the render path are 64-bit; the
  audio callback remains allocation-free and lock-free. **Migration: rebuild
  every consumer.** Public C++ class and struct layouts changed
  (`GroupOutputMeterSnapshot` and `RealtimeTelemetrySnapshot` lane arrays doubled);
  the C ABI 1.0 headers embed no output-lane-sized array and are unchanged.
  Hosts that sized buffers from `kRoutingMaxOutputs` get the new capacity
  automatically; hosts that hard-coded 32 keep working unchanged.
- Transport and routing disable implicit floating-point contraction, and pinned
  fade/pan polynomials use separately rounded multiply/add operations instead
  of potentially software-emulated `fma` calls. The deterministic render
  fixture's golden is now `0x212b8a01988459a9`; consumers pinning rendered bytes
  must regenerate their own artifacts after rebuilding. This fixture does not
  establish cross-platform determinism for every enabled DSP program.
- The routing soft-clip knee uses a pinned bounded rational approximation
  instead of host `tanh`. Clipping remains enabled, signed and capped at the
  same ceiling; the exercised million-point output sweep differs from local
  libm by at most one float ULP. This deliberately changes rendered bytes.
- The suite coordination manifest now records the governed state of the
  five-repository Treefall Suite. The `sdk-shmui-juce-package` artifact
  records the imported content hash
  `4d2d4c5ba354b52fbeb0c6c59b44bb15bac90e4b65e3aa5c3bb096881a9645d7` and the
  governed ShmUI source revision
  `d420ec64dcb5fd16baa0b95d5048ee09bb95eee8` that the package's own import
  manifest names; the FourTrack generated ShmUI artifacts record the same
  revision with unchanged content hashes; the FreqFinder source overrides
  record the revisions the workspace resolves; and the Clip Composer gitlink
  expectation records the revision its checkout carries. No package byte,
  public header, ABI table or snapshot changed.
- Diagnostics now describe `latencyMs` as estimated callback-buffer duration,
  not measured route latency, and expose independently sampled metrics rather
  than claiming a coherent snapshot. Underrun reset linearizes at an atomic
  exchange; peak reset is consumed by the sole producer on its next callback.
- Legacy realtime timing counters retain their names and layouts: the `p99`
  field is a half-budget exceedance count, not a percentile. Normal transport
  telemetry carries no measured callback duration.
- Media-worker attachment is identity-idempotent; service rotates source order
  and grants one page opportunity per source per round, prioritizing command
  demand. Arbitrary blocked reads and destructor joins remain unbounded.
- Driver transitions serialize independently of state getters. Failed stops
  retain old pointer/metadata without guaranteeing backend usability.
- Session I/O is available through `<orpheus/session_io.h>` and the Treefall
  forwarding header, retaining the existing declarations and schema behavior.
  The demo now links canonical C++ core state instead of copying opaque ABI
  handles; demo/minhost/REAPER remain source-tree integrations.
- Logger and telemetry registrations retain ABI-DSO-local scope, with both
  setter spellings sharing state within each module. Graph/driver pointers
  remain borrowed; stable-ID snapshots exclude scene definitions/runtime state.

- The project is now published as the **Treefall SDK**; it was formerly the
  **Orpheus SDK**. The GitHub repository was renamed to
  `boot-industries/treefall-sdk`, and the earlier `chrislyons/orpheus-sdk` and
  `chrislyons/treefall-sdk` slugs still resolve to it. The root CMake project,
  native library and target names, the installed `OrpheusSDK` package and
  `Orpheus::` targets, the `include/orpheus/...` headers, the `orpheus` C++
  namespace, and the stable C ABI 1.0 exports keep their existing names, so the
  rename itself requires no consumer source, build, or binary change.

- The private CoreAudio aggregate device is now presented as `Treefall SDK I/O
  Bridge`. Selection behavior is unchanged: the aggregate keeps its
  `com.orpheus.sdk.aggregate.*` UID, the SDK selects by `device_id` and
  documents `display_name` as presentation-only, and that UID embeds the driver
  instance address, so it was never a stable cross-run identifier. A host that
  matches devices by display name instead of `device_id` sees the new label.

- `RealtimeTelemetrySnapshot` schema version is now 4
  (`kRealtimeTelemetrySchemaVersion == 4`). The snapshot appends a
  `RealtimeClockTelemetry clock` member: the backend device sample position
  and host time of the final rendered block with per-field validity (a zero
  backend value, or any block rendered through `processAudio()`, is
  unavailable), that block's frame count, a saturating cumulative
  `discontinuity_count` that survives decimation and dropped snapshots, and
  `discontinuity_in_window` for a break since the previous enqueued snapshot.
  Migration: the snapshot size changed, so consumers that copy, store or
  compare the schema version must rebuild and accept version 4.
- Documentation: the README now records the C ABI 1.x compatibility contract.
  The session, clipgrid and render tables are append-only within 1.x, and
  consumers must gate any member added in a later minor version on the
  negotiated `got_minor`. Known limitation: 1.x has no size handshake, so a
  consumer built against a newer header and linked to an older library cannot
  detect an extension from the table itself. A sized handshake is deferred to
  ABI 2.0, which will ship with migration guidance. No header, table or export
  changed.

### Documentation

- Clarified the distinction between rendered group geometry and clip-admission
  width. Admission width is the width last accepted by `setGroupOutputBus()`,
  initially `TransportConfig::outputChannels`; direct matrix edits and routing
  snapshot recalls do not change it. `registerClipAudioWithMetadata()` and
  `updateClipMetadata()` enforce that width, intentionally permitting a clip
  wider than matrix geometry after direct matrix narrowing. Plain
  `registerClipAudio()` only enforces source/output channel limits and does not
  perform the metadata APIs' group-width check. `getGroupOutputBus()` reports
  committed matrix geometry; `setGroupOutputBus()` rejects widths narrower than
  registered clips assigned to the group. These admission rules are unchanged.
- Aligned the clock-start contract in `audio_driver.h`,
  `transport_controller.h` and `realtime_telemetry.h`: a backend whose first
  block is at device sample position zero reports that position unavailable
  for that one block, and the same block carries `discontinuity=true`. This
  does not make host time unavailable; the two clocks have independent validity.
- README, ARCHITECTURE and the support and realtime documents no longer carry
  private record identifiers, workstation names, home-directory paths or links
  to private application repositories. `ROADMAP.md` is rewritten as delivered
  scope and open work without dates. Dead links in the example READMEs now
  point at the documentation site.

### Removed

- `packages/shmui-juce/` and its `Orpheus::shmui_juce` / `Treefall::shmui_juce`
  target facades have been removed from the public SDK. ShmUI is now consumed
  directly by child applications from `boot-industries/shmui` with zero SDK
  dependency on ShmUI or JUCE.
- `packages/occ-app-platform/` and the in-tree Wave Finder smoke-test shell
  (`apps/wave-finder/`) have been removed, together with the
  `ORPHEUS_ENABLE_APP_WAVE_FINDER` option and the `wave-finder-debug` and
  `all-apps-debug` presets. Applications own their application packages; an
  application that built `occ-app-platform` from an SDK checkout must carry the
  package itself. It was last present at commit
  `f08c86ab758fd253e731c5baaeea31cc97310e1b`.
- Tracked agent configuration (`.claude/`, `.codex/`) and the Node development
  toolchain have been removed: `package.json`, the pnpm workspace and lockfile,
  Changesets, the Husky and commitlint hooks, ESLint and Prettier configuration,
  the `dep-audit` workflow, `scripts/bootstrap-dev.sh`,
  `scripts/validate-sdk.sh` and the TypeScript-era `tests/integration/` smoke
  tests. CI's clang-format check remains the formatting gate. The docs-path
  audit now rejects any tracked file under `.claude/` or `.codex/`.
- The public `PROGRESS.md` session log and the unreferenced `wireframes/` tree
  have been removed.
- The suite coordinator (`tools/suite.py`, `suite/` and its manifest and schema,
  `tests/suite_test.py`, the `suite-coherence` workflow) has moved to the
  private companion repository, together with the `suite_manifest`,
  `suite_affected` and `suite_tool_unit` CTest entries. The SDK no longer
  carries cross-repository coordination state.
- **Breaking:** `IClipRoutingMatrix`, `createClipRoutingMatrix()` and
  `<orpheus/clip_routing.h>` (with its `<treefall/clip_routing.h>` forwarder)
  have been removed. They had no production caller and no audio path; route
  clips with `IRoutingMatrix` and the transport's group routing (`routingGroup`,
  `setGroupOutputBus()`).
- **Breaking:** `RoutingConfig::solo_mode`, `RoutingConfig::dim_amount_db`,
  `RoutingConfig::downmix_policy` and the `SoloMode` and `DownmixPolicy` enums
  have been removed. The routing matrix never read them; solo is solo-in-place.
  Delete assignments to these fields.

### Fixed

- A live `updateClipMetadata()` on a playing voice no longer resets its clip
  DSP filter and dynamics state. Replacing the processor zeroed every filter,
  so a 0.5 dB nudge of a +12 dB low shelf on a DC signal produced a sample step
  of about 0.7; the voice now keeps its state and the step stays below 1e-3.
- A looping streamed clip whose stop fade (operator stop, `stopOtherClips()`,
  `startClipWithGroupChoke()`, `stopAllClips()`) reached trim-out no longer
  retires the pages under its own cursor. On every block of the rest of the
  fade the loop-boundary interpolation read moved that voice's page demand to
  trim-in, so the next block missed, once per block until the fade ended. A
  natural-end fade of a clip whose looping was switched on mid-fade did the
  same.
- A stop fade now stays inside the loop. A looping voice keeps wrapping from
  trim-out to trim-in while it fades out, with the usual boundary interpolation:
  a 0.6 s stop fade pressed 0.2 s before trim-out plays 0.2 s up to OUT and the
  remaining 0.4 s from IN, and a fade longer than the loop wraps again. The
  voice still retires when its fade ends. Earlier the fade read on past trim-out
  into audio the clip's trim had cut away. Segment programs advance through
  their windows during a stop fade the same way; the last window of a program
  that does not loop is read through. Operator-stopped clips with looping off
  are unchanged.
- A voice that has reached the end of its program (loop off) never wraps, also
  when looping is switched on while its tail plays and also when Stop All then
  restarts its fade. The tail stays as it was: with a natural fade-out
  configured the in-window fade-out keeps the audio past trim-out silent (it
  previously dropped out with the loop flag, which made the trimmed-away audio
  audible); with none configured the clip still plays real audio past trim-out
  through the default fade instead of hard-cutting, as before.
- `stopAllClips()` no longer restarts a stop fade that is already running.
  Pressing Stop twice (the second press being Stop All) restarted every fading
  voice's envelope at full gain, so the level stepped back up before it faded
  out again. A voice already in an operator stop fade, from `stopClip()`, a
  group choke or an earlier Stop All, now keeps the fade it is on, as it does
  for `stopClip()`, `stopOtherClips()` and the choke; voices that are not
  fading start their stop fade as before. Stop All still takes over a voice in
  its natural-end tail with the operator stop fade (that restart is unchanged).
- `StreamingClipSource` reads the loop-start interpolation frame from a resident
  page without publishing a demand or retiring pages, so a second read in a
  block can no longer evict the pages under the voice's cursor.
- `prepareClipAudio()` on a stopped streamed clip no longer blocks the control
  thread for the full 2 s `StreamingClipSource::kFillWaitTimeout` after the clip
  has played. A finished play left its steady pages resident, only the audio
  thread evicted them, and with no voice reading nothing did, so the pool stayed
  full and the demand page could not be decoded. The stream worker now drops
  unpinned steady pages outside the idle window before refilling it.
- Streamed clips no longer underrun at predictable page boundaries. A looping
  clip pins every page covering its first render window at the program start
  (one page, or two when the start lies within `maxBlockFrames * 4 + 2` frames
  of a page end), starts and restarts prime the same window instead of one
  frame, and read-ahead and retention follow the playback program (a segment
  advance or loop wrap prefetches the next window start). Each path falls back
  to the previous single-page prime when the command pool is full, so none is
  refused more often than before. A looping clip occupies up to one more of its
  source's four command-pool slots; page buffers are preallocated, so memory is
  unchanged.
- `prepareClipAudio()` is accepted on a playing or fading clip. A streamed clip
  pins its first render window at the program start until the next start or
  restart, a trim, loop or metadata update, or unregistration; it no longer
  returns `NotReady`.
- A streamed-page miss in the middle of a render block keeps the resident
  frames: they fade out over 64 frames, the missing remainder is silent, the
  voice keeps its schedule and the first resident frames after a gap fade in
  over 64 frames, also when the same block misses again later.
  Previously the whole block was silent. A one-frame loop-interpolation miss is
  now reported too. `StreamingClipSource::LoopAnchorTransition` now carries page
  masks and `prepareLoopAnchorTransition()` takes a frame count; the private
  `StreamingClipSource` layout changes, so rebuild consumers with the updated
  headers.
- `StreamingClipSource` budgets its six steady pages per distinct program shape
  (cursor page plus the pages the voice's playback program reads) instead of
  per voice. Voices of one clip that sit on the same page and follow the same
  program now share one behind/current/four-forward window, so six or more
  co-located voices (the default per-clip cap is eight) no longer drop to zero
  look-ahead and underrun at every page crossing; voices on one page that
  follow different programs (a looping voice beside a stopping one) split the
  budget instead of each retaining a full window. The audio thread and the
  stream worker derive the same plan from each published demand snapshot.
  Distinct shapes keep the existing capacity limit. Migration: the class
  gains a private member, so its layout grows; consumers must rebuild against
  the updated `orpheus/clip_source.h`. No API or C ABI table changes.
- Lane routes for an already-playing mono voice now follow live group-width
  changes. A group widened from one lane to two previously rendered the
  second lane into an unassigned route, leaving it silent. Narrowing and
  widening now update the routes using the same width decision as rendering.
- A mono voice's decision to pan into two lanes follows the group width its
  transport's routing matrix actually renders. Previously it read a
  transport-side copy that only `setGroupOutputBus()` updated, so matrix
  group-width edits could render newly started voices incorrectly.
  `getGroupOutputBus()` reports the matrix's geometry for the same reason;
  metadata admission still checks the width last accepted by `setGroupOutputBus()`.
- The dummy driver's first block at device sample position zero now also
  carries `discontinuity=true`. Zero still reports the device sample position
  unavailable for that one block; host time remains independently available.
- Routing group-control publication is a fenced, non-waiting seqlock. The
  audio thread renders only complete group gain, mute, solo and output-route
  transactions on every architecture (a torn read was reachable on x86), and
  control-thread writers no longer spin waiting for the audio thread.
- `copyGroupOutputMeterSnapshot()` and `getRoutingControlSnapshot()` fence
  their seqlock reads, so a snapshot reported `coherent` can no longer mix
  lanes from two render publications on weakly ordered CPUs. Decibel
  conversion now runs after the read window closes.
- CoreAudio output clears each render chunk before the host callback runs, so
  a channel or frame the host leaves unwritten plays silence instead of the
  previous callback's audio, on both the direct and the converting output
  paths. This matches the WASAPI and Dummy drivers.
- Stopping CoreAudio endpoint-change monitoring can no longer hang: the stop
  and listener wakeups are published under the worker's wait mutex, so a
  wakeup can no longer be lost between the worker's check and its wait.
- A CoreAudio sample-rate change no longer fails spuriously when its listener
  event arrives just as the transaction starts waiting. The event was lost,
  so the transaction slept to its 2 s deadline, reported
  `SampleRateChangeFailed` and rolled the rate back.
- `AudioDriverManager::setEndpointChangeCallback` no longer holds the manager
  mutex while it stops the CoreAudio endpoint monitor. An endpoint callback in
  flight that called a manager getter could deadlock against that join.
- Stopping CoreAudio endpoint-change monitoring no longer deadlocks when the
  endpoint callback in flight clears, replaces or re-registers itself (directly
  or through `AudioDriverManager::setEndpointChangeCallback`) while another
  thread is stopping the monitor: the stop joins the worker outside the monitor's
  lifecycle lock. A worker retired by its own callback now exits after that
  callback returns, even if the callback restarted monitoring, instead of
  running beside the new worker. Concurrent stops still return only after the
  retired worker has exited.
- Session, scene, reconform-plan and ADM debug JSON, plus `orpheus_minhost`
  JSON numbers and numeric arguments, now ignore the host's global locale. A
  host that installed a comma-decimal or digit-grouping C++ locale previously
  wrote files such as `"tempo_bpm": 120,500000` that could not be read back,
  and a comma-decimal C locale made the parser reject `120.5`. The parser also
  accepts only JSON whitespace, so `\v` and `\f` between tokens are rejected.
- `orpheus_minhost` integer options such as `--sr` and `--bd` reject values
  outside `uint32_t`, signs and surrounding whitespace. `--sr 4294967297` was
  previously accepted as 1 Hz and `-1` as 4294967295.
- Seeking a sample-rate-converted streaming source no longer restarts the
  polyphase resampler with empty history at an arbitrary phase. The seek now
  restarts at a phase-aligned source frame before the target, primes the FIR
  and discards the priming output, so the samples after a page seek are
  bit-identical to a continuous decode and the page seam artifact is gone.
- Bounded session parsing checks collection limits before consuming the next
  value and caps file reads at 64 MiB. Serialization refuses documents outside
  loader limits before replacing the saved document. Rollback preserves exact
  beat values and pending grid refresh; failed bulk construction publishes no
  clips and consumes no unissued IDs.
- Block gain smoothing retains targets published while a block adopts an
  earlier update. Inactive transport routing lanes remain silent even when a
  host directly changes their routes. True-peak SIMD uses canonical phase
  accumulation order on x64 and arm64, and worker snapshot scratch is reused.
- Extreme finite clip gains saturate during pinned exponential conversion
  before integer narrowing, preserving underflow/overflow behavior without
  undefined conversion.
- Performance validation requires an actual passing CTest gate, rejects
  unmeasurable/skipped gates and accepts `--config` (default `Release`) for
  multi-configuration generators. Installed-package fixtures use separate
  runtime directories to avoid concurrent Windows app-local DLL copies.
- Shared-source streaming Stop/refire overlaps retain independent current and
  look-ahead pages through bounded voice-demand snapshots and page-copy pins.
  Worker refill remains current-first and source-fair; the six steady/four
  command-prime page budgets, observable misses, command rollback and loop-anchor
  ownership are retained. Matching C++ consumers require rebuilding.
- Loop-enabled clips now apply their configured fade-in on initial play and
  explicit start/refire. Automatic wraps still bypass natural boundary fades;
  zero-duration fade-in, non-loop natural fade-out and operator Stop are unchanged.
- Streaming loop-anchor commit now releases pins with bounded atomic work under
  exclusive command ownership, retaining old pages until audio consumption.
- Concurrent telemetry and callback fixtures cover ring saturation, newest-drop
  recovery, correlated payloads, and cache-miss callback delivery only through
  the control pump. The callback guard rejects deliberate audio-thread dispatch.
- Prepared decoding now rejects premature EOF and short reads before publishing
  a source, matching streaming corruption handling.
- Exact decibel-to-linear gain conversion moves from audio command consumption
  to control publication without changing rendered gain transitions.
- Numeric settings, signed sample rounding, assignment membership, scene recall
  and duplicate JSON keys now reject invalid inputs before mutation. Click CLI
  overrides reject fractional/out-of-range integer values instead of narrowing
  unchecked results.
- Removed unconsumed private transport command variants without changing public
  voice-policy setters. Same-file handles retain independent voices, policies,
  callbacks and rendered audio through stop/refire/unregister.
- Optional demo builds use the existing JUCE 8.0.4 pin and C/C++ language graph.
  Strict warnings remain on owned demo code, not third-party JUCE translation
  units; native UTF-8 labels now use explicit conversion.
- Graph rendering rejects a zero sample rate immediately, before synthesis.
  Installed session-I/O fixtures now exercise actual Treefall-first inclusion.
  Benchmark CPU distributions are emitted only when sampling is available and
  every observation is valid; unsupported platforms never report sentinel values.
  Scene-fixture cleanup releases transport-owned readers before deleting media.
- The platform counterpart restores WASAPI descriptor extent, sample-width,
  channel-mask, block-alignment and byte-rate validation plus 25 registered
  Windows fake cases, and reconciles a self-authored request's speaker mask
  with its own channel count before the request is validated. This source
  delivery does not promote WASAPI or qualify hardware.
- Partial-command rollback coverage advances to the first actual missing-page
  decode before injecting a next-read failure or cancellation. Read-offset
  traces verify partial unpublished decoding and retained anchor ownership.
- Linux TSan selection now includes monitor/integration/diagnostic and callback
  pump stress targets, retaining the existing ingress/voice/streaming selections,
  single-test concurrency and attributed artifacts.

- Loading a session whose primary document advertises a newer schema version
  now fails with a hard error instead of silently falling back to the `.bak`
  file. A primary document is authoritative; malformed, truncated, missing, and
  unreadable primaries continue to recover from the backup as before.

- `SessionGraph` allocator watermarks are now monotonic across transaction
  rollback and snapshot restore. A `TrackId` or `ClipId` that was issued and
  then rolled back or restored away is never handed out again.
  `SessionGraphSnapshot` is now schema 2 and appends two watermark fields, so
  every C++ consumer must be rebuilt against the matching header; the stable C
  ABI 1.0 tables and their layouts are unchanged.

- Every C ABI session handle is now validated through a shared runtime registry
  before it is cast or dereferenced. Fabricated, foreign, and already-destroyed
  handles return `ORPHEUS_STATUS_NOT_FOUND` instead of dereferencing invalid
  memory, a null handle returns `ORPHEUS_STATUS_INVALID_ARGUMENT`, and `destroy`
  is an idempotent no-op that also unregisters the handle. The contract is
  published on the handle typedefs in both `<orpheus/abi.h>` and
  `<treefall/abi.h>`.

- The CoreAudio render callback now completes output-shape validation before its
  first write, so a malformed `AudioBufferList` no longer has its caller-owned
  buffers cleared before being rejected. A valid callback that fails admission
  or conversion now clears exactly `frames * sizeof(float)` per configured
  output lane rather than each buffer's advertised byte size.

- Routing's malformed-output rejection no longer mutates meter publication
  state. A null `master_output` or a null configured output lane is now a true
  no-touch return: routing control state, the group-output meter snapshot, and
  telemetry are all left unchanged.

- Documentation correction: `PolyphaseResampler`, the README and
  `ARCHITECTURE.md` no longer claim bit-identical output across platforms.
  Output is deterministic for a given toolchain, libm and floating-point
  contraction setting; the resampler's tap design uses libm `sin`/`cos` and is
  not built with contraction disabled, so arm64 and x86 results may differ in
  the last bits. Cross-platform bit identity is established only by the
  scenarios that assert one shared golden on every tested runner (the transport
  render-hash scenario and the installed-package offline render fixture), each
  for its own path. No code or compiler flag changed.

### Verification and remaining acceptance

- Local macOS Debug T1 verification: 12 selected native/package/ABI/realtime/docs
  CTest gates passed (42.40 s). The callback dispatch mutation failed as expected;
  restoring queued delivery passed the focused guard and standalone diagnostics
  consumer. Linux TSan is still required; these results do not qualify hardware
  or temporal coherence.
- Local T2 media/manager/realtime checks passed five gates and four synthetic
  CoreAudio prime tests. The opt-in 10,000-block Release topology measurements
  failed both before and after gain precomputation; retained distributions and
  misses are documented in `docs/REALTIME_AUDIT.md`. Maximum-topology timing and
  callback-only I/O qualification remain open, not hidden by the default skip.
- Final local T4 verification passed 14 selected gates (34.11 s), including all
  four package discovery modes and targeted private/retired/constexpr negatives.
  Native demo import/commit/render/reconform and minhost click/stem commands
  passed; canonical C++ and ABI stems were byte-identical. Pixel capture remains
  unavailable because the observed screen-capture preflight was false.
  The earlier concurrent-build oscillator throughput failure is retained in
  `docs/REALTIME_AUDIT.md`, not erased by the later quiet pass.
- Integrated local nonhardware CTest passed 83 entries (200.76 s); the real
  CoreAudio target and two physical hot-swap cases were intentionally excluded.
  Local ASan/UBSan passed 15 selected entries plus four synthetic CoreAudio
  prime cases. Optional ShmUI export discovery also passed enabled/non-OpenGL
  in all four namespace modes. These checks do not replace Linux TSan,
  Windows native/fake/package/ABI execution or physical acceptance.
- The WASAPI selected-format/fake changes are isolated on
  `fix/pr265-platform-qualification`, not part of the portable hardening delta.
  Hosted run `38326895539` passed nine Linux TSan targets and the selected
  consumer syscall check at merge revision `96d5cfa307776eb2c9a13d67194700a6d490b5ee`.
  Windows Debug/Release each passed the 24-case WASAPI suite but failed scene
  media cleanup; the portable revision fixes that lifetime error. Those results
  do not claim green required CI for the amended revisions.
- Hard cancellation, maximum-topology deadlines, physical route/operator
  acceptance, child acceptance and temporal coherence remain open. WASAPI/ASIO
  support tiers, child pins and release-tag policy are unchanged.

## [0.9.1] - 2026-09-10

Source version only: 0.9.1 was never tagged or published.

Treefall SDK patch release; stable C ABI 1.0 is retained. Rebuild all C++
consumers against matching SDK and ShmUI headers and libraries. This release
does not change audio buffering, audio processing order, or supported backend
tiers.

### Changed

- The maximum-topology release fixture now separates executor cost from shared
  runner scheduling where high-resolution thread clocks are available: macOS
  and Linux enforce maximum thread CPU plus wall-clock p99; Windows retains its
  strict wall-clock maximum. Every platform reports wall average, p99, and max.

### Fixed

- Realtime telemetry publishes each completed audio callback by default instead
  of withholding seven additional callbacks. Explicit diagnostic decimation
  remains available; interval-peak accumulation and overflow accounting remain
  unchanged.
- Governed ShmUI meters consume the newest paired values at paint time and use
  display-synchronized, demand-driven repainting instead of an independent
  60 Hz display-state timer. First-paint peak/clip indication is immediate;
  elapsed-time ballistics avoid refresh-rate-dependent response and steady-peak
  needle jitter. Clip callbacks dispatch outside the paint stack while retaining
  the detected crossing's timestamp.
- Shared waveform playhead updates use JUCE's native invalidation coalescing,
  removing the additional repaint-throttle timer. Rebuild C++ consumers with
  matching SDK and ShmUI headers/libraries.

## [0.9.0] - 2026-09-09

Treefall SDK component release; stable C ABI 1.0 is retained. Rebuild all C++
consumers against matching headers and libraries; do not mix old and new C++
binaries. This release does not promote Orpheus-Suite snapshots or expand the
backend support tiers documented in `docs/SUPPORT_MATRIX.md`.

### Fixed

- FLAC writer preflight rejects rates above libsndfile's 655350 Hz encoder
  limit before creating a destination. Provider absence still returns
  `NotReady`; WAV and AIFF retain their existing backend validation.
- Transport queue refusal now returns `NotReady` without changing persistent
  clip metadata, choking peers, retaining source leases, or settling rejected
  start tags. Registry-dependent validation, preparation, admission, and
  persistent commits share one control-thread transaction.
- Package and stress fixtures allocate large fixed-capacity transport/telemetry
  owners before rendering instead of exhausting the Windows default stack.
  Source-consumer verification stages the actual legacy SDK runtime DLLs.

- Registered streaming `startClip` and `startClipWithGroupChoke` preparation now
  pins their trim-IN first-render page with command-prime capacity when the
  four-page steady window is exhausted. The fixed lease survives command
  consumption and the first render, then releases atomically; steady worker
  servicing remains restricted to its own capacity.
- `ITransportController::seekClip` now primes the renderer's effective
  first-read position for non-segment seeks below trim-IN, rather than the
  discarded pre-trim target. Looping and non-looping first accepted renders now
  use trim-IN directly without avoidable silence or `BufferUnderrun`.
- `ITransportController::seekClip` synchronously primes and pins the
  reader-validated first-render page set for registered streaming sources before
  publishing its existing FIFO command, including trim-IN for looping targets
  that reach or are already at/past trim-OUT. Rejected preparation, fixed-prime
  capacity, or full-ring seeks are failure-atomic: no cursor mutation,
  `ClipSeeked`, or synthetic `BufferUnderrun`.
- Streaming page ownership separates four steady worker pages from four bounded
  command-prime pages; unread registered-source Start/Seek commands and pending
  render-block page leases protect source lifetime through unregistration and
  controller teardown. Resampled reader failures propagate rather than becoming
  EOF silence.
- CoreAudio now preserves the native `AudioOutputUnitStart` `OSStatus` in
  `AudioIoTelemetry::route_backend_error` while retaining the existing
  `InternalError` and `BackendFailure` route semantics.
- Logical group-output topology now uses serialized odd/even route publication,
  so an in-progress route transaction cannot label mixed meter state coherent;
  reinitialization also clears the rendered topology revision.


### Added

- Public `getAudioFileCapabilities`, `preflightAudioFileWrite`, and
  `probeAudioFile` expose immutable codec policy, exact writer-tuple validation,
  and background-only header probing. Missing providers remain distinct from
  unsupported formats, invalid parameters, and runtime file failures.
- An installed public-API offline render consumer verifies exact stereo PCM16
  samples and a fixed SHA-256 across 256/512/1024/2048-frame blocks and repeats.
  The obsolete offline-renderer executable is retired; its README is the
  supported transport/reader/writer composition recipe.
- Bounded multi-producer command ingress retains 255 usable nodes, limits
  publication to 32 CAS attempts, and exposes independent saturating admission,
  capacity, contention, preparation-rejection, and processed counters. Audio
  consumption remains single-threaded; source preparation is not realtime-safe.
- Additive `TreefallSDK`, `Treefall::` targets, `treefall/` headers, a C++ namespace
  alias, and six real `treefall_*` C entrypoints share the existing binaries and
  C ABI 1.0 tables. Both package names support relocated installations.

- Added schema-3 canonical routing telemetry plus the nested schema-1
  logical-group-output lane payload. Routing now exposes independent fixed
  logical lanes while preserving legacy aggregate getters and the legacy LUFS
  proxy value; non-finite routing samples sanitize to exact silence, and
  whole-signal-silent true-peak blocks reset estimator history. SDK 0.9.0
  requires a complete C++ consumer rebuild with no old/new binary mixing; the
  stable C ABI remains 1.0. The new realtime deadline gate reports sample-peak
  and true-peak timing for the maximum topology.
- Added host-supplied `StartRequestTag` identity to transport starts, lifecycle
  callbacks, and schema-2 active-voice snapshots. A lock-free schema-1
  `StartSettlementSnapshot` retains 64 exact start outcomes with explicit
  overwrite and sequence-exhaustion state; tag-zero starts consume no sequence.
- `orpheus::UndoManager` now exposes non-mutating `peekUndoCommand()` and
  `peekRedoCommand()` queries so applications can authorize the exact pending
  history target before advancing the undo index.
- Direction-aware CoreAudio endpoint discovery and strict playback-only route
  initialization. Public route snapshots now report selected and active
  endpoints, channel maps, actual format, latency terms, and distinct input or
  output endpoint loss. Endpoint-change notifications include default input and
  output changes, run on a control worker, and are safe to replace, unregister,
  or destroy from their own callback.
- Added directional CoreAudio sample-rate conversion for `RequestExactRateOrConvert`.
  Endpoint resolution now publishes settled physical/client rates and widths,
  converter latency, Bluetooth/related-endpoint facts, a deliberate mono-output
  fallback, and saturating conversion/FIFO/capture health counters. CoreAudio
  activates only the required device-rate plan and terminates stale routes after
  a monitored profile change.

### Changed

- New archive and release-evidence names use `treefall-sdk`; existing Orpheus
  configs, headers, native libraries, exports, build options, and the actual
  source repository remain unchanged. Legacy surfaces remain throughout C ABI
  1.0; removal requires a separately approved major migration.
- The appended transport ingress telemetry virtual requires rebuilding C++
  consumers, including custom implementations. No SDK version, tag, backend
  support tier, ShmUI import, or downstream pin is promoted by this change.

- Synchronized `packages/shmui-juce` to ShmUI `6129e3cb73f32922e588aa647bbafb87fccdc324`
  and token contract 0.5.0. The package now exposes six orthogonal Console
  mode/flavor material, illumination, display, physical-control, meter, and
  waveform recipes.
- Added message-thread default-theme notifications with safe listener lifetime,
  registration-order delivery, deferred additions, removal-safe iteration, and
  coalesced reentrant updates. Existing dark Console helpers retain their behavior;
  `ShmuiTheme::forProfile` selects explicit mode and flavor.

## [0.6.7] - 2026-07-24

Patch release correcting capture-channel selection for distinct CoreAudio input
and output endpoints.

### Fixed

- CoreAudio now maps AUHAL capture channels to the explicitly resolved input
  sub-device when a private aggregate also contains input lanes from the output
  endpoint.
- Initialization rejects requested capture channel counts that exceed the
  resolved input endpoint instead of surfacing an opaque AudioUnit setup error.

### Packaging

- Preserved the governed ShmUI-JUCE 0.3.0 token package and stable text-button
  identity contracts from SDK 0.6.6 in the mainline release history.

## [0.6.6] - 2026-07-22

Patch release preserving ShmUI text-button component identity.

### Fixed

- `shmui::TextButton` now initializes its JUCE component name from the
  constructor label, retaining stable action lookup and accessibility identity
  when the visible label is changed later.

## [0.6.5] - 2026-07-22

Patch release aligning the governed ShmUI-JUCE import provenance contract.

### Changed

- Updated the recorded ShmUI source revision after repairing the authoritative
  import generator to match the SDK's canonical path-NUL-content hash and JSON
  serialization contract.

## [0.6.4] - 2026-07-22

Patch release refreshing the governed ShmUI-JUCE package import.

### Changed

- Synchronized the flattened `packages/shmui-juce` source tree to ShmUI token
  contract 0.3.0, including Console themes, transport/text controls, and meter
  presentation APIs.
- Removed the stale nested package source copy so CMake compiles the governed
  imported files recorded by `shmui-juce-import.json`.

## [0.6.3] - 2026-07-21

Patch release adding prepared and offline tape-varispeed processing.

### Added

- `PreparedTapeVarispeed` provides positive-rate `0.5x...2.0x` interleaved
  tape processing with linked channel phase, fixed Kaiser-windowed sinc kernels,
  explicit capacity outcomes, and no allocation or locks after `prepare()`.
- `OfflineTapeVarispeed` provides the matching fully prepared deterministic
  offline path for export and render workflows.


## [0.6.2] - 2026-07-18

Patch release adding bounded per-clip DSP, one-shot trigger voices, and
physical-output meter telemetry.

### Added

- `ITriggerVoice`, `TriggerVoice`, and `VoicePolicy` provide an independently
  owned one-shot sample, retrigger-cut or bounded oldest-first polyphony,
  sample-accurate in-buffer event offsets, and linear pitch-ratio playback.
- `TriggerVoice` queues up to 64 trigger events per render call and performs no
  allocation, deallocation, locking, or I/O in `trigger()` or `render()`.
- `AudioIoTelemetry` and `IAudioDriver::getTelemetry()` expose host-neutral,
  factory-visible capture-render failure diagnostics.
- `ClipDspProgram` and `ClipDspProcessor` provide a validated, fixed-capacity
  gate → four-band EQ → compressor → stereo-width → limiter chain.
- Transport clip metadata carries the DSP program into each durable voice;
  default programs remain transparent and live updates replace prepared state
  at one audio-thread command boundary.

### Changed

- `AudioDriverConfig::device_id` is replaced by direction-specific
  `input_device_id` and `output_device_id` fields without a compatibility alias.
- CoreAudio resolves persistent DeviceUIDs independently, validates endpoint
  direction, and owns private aggregate creation and destruction for distinct
  duplex endpoints.
- CoreAudio capture-render failure accounting saturates at `UINT64_MAX` and
  resets only after successful initialization.
- Routing channel meters report isolated post-gain/pan contributions while
  group and master meters retain accumulated-stage readings.
- Realtime telemetry schema 2 publishes a fixed-capacity meter for every
  configured physical output lane.

### Verification

- `trigger_voice_test` covers owned interleaved PCM, offsets, retriggering,
  oldest-first stealing, pitch interpolation, a 480,000-frame sample, and
  guarded realtime allocation behavior.
- The installed `Orpheus::audio_utils` consumer compiles and runs the public
  trigger voice contract.
- CoreAudio endpoint lifecycle coverage exercised explicit distinct endpoints,
  same-device duplex, each directional default, unknown and incompatible UIDs,
  aggregate reuse/destruction, and successful capture with zero failures.
- Clip DSP unit, live transport-update, fixed-state, and guarded realtime
  allocation contracts pass.
- Routing output-meter tests pass with isolated per-lane assertions.
- All 152 configured SDK tests pass, including the installed exact-version
  package and runtime consumers documented in ORP157.

## [0.6.1] - 2026-07-16

Patch release exposing durable per-voice callback identity.

### Changed

- `ITransportCallback::onClipStarted()`, `onClipStopped()`, and
  `onClipLooped()` now include the nonzero SDK voice identity carried by the
  realtime event ring. Every retired voice publishes its own stop event;
  handle-level consumers reconcile presentation state through `getClipState()`.

## [0.6.0] - 2026-07-16

Source version only: 0.6.0 was never tagged; v0.6.1 is the first tag of the 0.6 series.

Minor pre-1.0 release adding a coherent public routing-control contract.
Custom `IRoutingMatrix` implementations must implement the two new snapshot
methods.

### Added

- `RoutingControlSnapshot` and `RoutingGroupControlState` expose fixed-capacity,
  schema-versioned, allocation-free configured gain, mute, solo, output route,
  effective mute, and monotonic revision state.
- `IRoutingMatrix::getRoutingControlSnapshot()` returns one coherent public
  control value without allocating or capturing a scene.
- `IRoutingMatrix::applyGroupControlSnapshot()` validates every configured group
  before mutation, rejects without changing state or revision, and publishes
  accepted batches to rendering at one buffer boundary.

### Changed

- Group gain targets now enter the smoother at the render boundary rather than
  during a concurrent control-thread write.
- Routing preset load and reset apply group controls through the validated batch
  contract.

### Verification

- All 150 configured SDK tests pass.
- The installed `Orpheus::routing` and transitively linked
  `Orpheus::transport` package consumers compile and exercise snapshot
  write/readback and rejection rollback through public headers.
- All routing-matrix tests pass under ThreadSanitizer, including concurrent
  render, transaction publication, and coherent query coverage.

## [0.5.3] - 2026-07-16

Patch release for host-correct route-latency placement and isolated per-channel
routing meters. Public C and C++ interfaces remain source-compatible.

### Fixed

- CoreAudio round-trip latency now queries the active physical input/output
  routes live, including device and stream latency, safety offsets, actual I/O
  buffer depth, and AudioUnit processing latency. Private aggregate endpoints no
  longer hide high-latency consumer outputs such as Bluetooth headsets.
- `IRoutingMatrix::getChannelMeter(i)` now reports channel \(i\)'s isolated
  effective contribution after gain, pan, mute, and channel-solo logic instead
  of the shared group accumulator. Null, unrouted, and effectively muted
  channels publish silence in the current processing call.
- Channel-meter stereo reduction is defined as maximum lane peak and RMS over
  the mean power of both lanes. Group and master meters retain their summed-stage
  behavior.

### Verification

- All 149 configured SDK tests pass.
- All 39 routing-matrix tests pass, including source-order, distinct gain/pan,
  mute, solo, null-input, and group/master stage regressions.
- All changed C++ ranges pass `clang-format --dry-run --Werror`. The
  repository-wide formatting audit still reports pre-existing drift in
  unrelated files.

## [0.5.2] - 2026-07-16

Patch release for reliable simultaneous CoreAudio capture and playback when the
system defaults resolve to different HAL devices. The public C and C++ audio
driver contracts remain source-compatible.

### Fixed

- The CoreAudio driver now resolves default input and output independently and
  creates a private aggregate endpoint when AUHAL must address both devices.
- Aggregate sub-devices sharing one hardware clock avoid redundant drift
  compensation; cross-clock devices retain drift correction.
- Capture render failures remain observable through the driver's cumulative
  diagnostic counter instead of being hidden behind a zero-filled input buffer.
- Aggregate-device setup avoids redundant clock-domain property reads.

### Verification

- All 149 configured SDK tests pass.
- `coreaudio_driver_test`, `driver_manager_test`, and `device_hot_swap_test`
  pass on macOS.
- The live cross-device capture regression observes callbacks with zero
  `AudioUnitRender` failures on separate default input and output devices.
- All files changed since `v0.5.1` pass `clang-format --dry-run --Werror` and
  `git diff --check`. The repository-wide formatting audit still reports
  pre-existing drift in unrelated files.

## [0.5.1] - 2026-07-15

Patch release for failure-atomic playout control and observable transport
callback loss. C++ consumers must recompile for the appended virtual query
methods; the stable C ABI remains at 1.0.

### Added

- `ITransportController::startClipWithGroupChoke()` admits a firing voice and
  same-`routingGroup` peer choke as one bounded command. Peer fades begin only
  after the firing voice is admitted.
- Cumulative callback-delivery telemetry exposes attempted, retained, and
  dropped event sequences without resetting on callback drains.
- Coherent fixed-capacity active-voice snapshots let hosts reconcile surviving
  per-handle state after a callback-ring gap.

### Fixed

- Metadata updates now enter the transport command ring before persistent
  metadata commits, so queue saturation cannot split active and registered
  routing state.
- Voice IDs skip zero and active collisions when the 32-bit allocator wraps;
  newest-voice aggregation no longer depends on zero as a sentinel.
- Snapshot publication precedes callback-loss visibility and carries an exact
  snapshot watermark, preventing hosts from accepting stale reconciliation
  state.

### Verification

- All 149 configured SDK tests pass, including atomic choke saturation,
  callback overflow/reconciliation, multi-voice aggregation, real-time static
  and runtime harnesses, installed `find_package` consumers, C ABI linkage,
  package version policy, and documentation audits.

## [0.5.0] - 2026-07-14

Release of the explicit multichannel source, logical group-bus, and physical
output-routing contracts required by broadcast playout hosts. The pre-1.0 minor
version advances because public transport/clip metadata structures gained
source-channel fields and interface implementers must provide the group-bus
route methods.

### Added

- `TransportConfig` now declares output width, maximum source lanes, block
  capacity, voice capacity, and the source-channel policy used by the immutable
  renderer.
- `ClipMetadata` publishes logical routing group, explicit `ChannelLayout`, and
  a fixed eight-speaker patch. The transport validates the declared layout
  against the decoded file before atomically committing metadata.
- `ITransportController::{setGroupOutputBus(), getGroupOutputBus()}` routes a
  logical group to one contiguous physical output bus without rebuilding the
  transport.
- CoreAudio, WASAPI, and dummy drivers publish and render their configured
  multichannel output width. Scene snapshots preserve group/output routing and
  source-channel metadata.

### Changed

- Transport voices render up to eight discrete planar source lanes into the
  routing matrix instead of forcing every decoded file through a stereo pair.
  Named group buses can share, isolate, or span physical outputs without a
  hidden fold-down.
- Installed-package consumers and examples construct the public
  `TransportConfig` explicitly and exercise the same transport render contract
  as source-tree hosts.

### Fixed

- Channel-solo and group-solo are independent domains. Soloing a group no
  longer mutes every source channel before group summing, and soloing a channel
  no longer mutes every logical group after summing.
- A stopping loop no longer wraps from its OUT point back to IN. Stop fades now
  complete across the loop boundary, so host-level group chokes and Stop All
  cannot leave a looping voice active indefinitely. (Superseded by the
  Unreleased section: a looping voice wraps again during its stop fade, which
  stays finite, so the voice still retires when the fade ends.)

### Verification

- The complete 147-test SDK suite passes, including eight-output
  channel-order/render-hash, group-route, scene, device-swap, driver, and
  installed-package consumer coverage.
- Real multichannel CoreAudio hardware remains a downstream release gate; this
  release does not infer hardware validation from dummy-driver buffers.

## [0.4.0] - 2026-07-14

Release of the public transport-rendering contract required by host applications
that must not depend on SDK-private transport headers. The minor version
acknowledges the source migration required for interface implementers.

### Added

- `TransportRenderConfig` and
  `ITransportController::{getRenderConfig(), processAudio(), processCallbacks()}`
  publish the renderer configuration, audio-thread render entry point, and
  control-thread event/tempo pump through `<orpheus/transport_controller.h>`.
- `getRenderConfig()` reports the constructor sample rate, the routing matrix's
  current output count, and the concrete renderer's hard maximum block size.

### Changed

- Factory callers remain source-compatible after recompilation, but custom
  `ITransportController` subclasses and test doubles must implement
  `getRenderConfig() const noexcept`, `processAudio(float**, size_t, size_t)
  noexcept`, and `processCallbacks()`. This implementer source break is why the
  pre-1.0 minor version advances to `0.4.0`.
- The new virtual methods are appended after every pre-`0.4.0` interface slot,
  preserving the existing vtable entry order for factory consumers.
- The transport's routing topology remains fixed after construction in this
  release. Hosts must not call `getRoutingMatrix()->initialize(...)` on a live
  transport; doing so would discard the transport's stereo channel layout.
- Installed package version matching uses `SameMinorVersion` while the SDK is
  pre-1.0, so `0.4.x` is not selected for a source-incompatible `0.3.x`
  request. Stable major releases use `SameMajorVersion`.

### Fixed

- The realtime allocation-guard self-test now calls the replaceable allocation
  functions explicitly, so optimized Release builds cannot elide its deliberate
  violation and produce a false detector failure.

### Integration contract

- `processAudio()` is non-reentrant, is called by exactly one audio thread, and
  is the sole consumer of the control-to-audio SPSC command ring. Its realtime
  path permits no allocation, locks, blocking, I/O, or host callback dispatch.
- `processCallbacks()` is called by exactly one control/message thread and is
  the sole consumer of the audio-to-control event ring. It must run even without
  a callback object because it also republishes session tempo.
- Source-tree tests exercise the complete runtime contract through
  `ITransportController`, and an installed-package CTest configures, builds, and
  runs a public-header-only consumer linked only to `Orpheus::transport`.
- Clip Composer adoption remains downstream work: it must own the factory result
  as `std::unique_ptr<orpheus::ITransportController>`, render and pump callbacks
  through that interface, and remove its SDK-private transport header include
  and concrete-controller downcast. This release preparation does not claim that
  application migration has occurred.

## [0.3.3] - 2026-07-14

Release for downstream ORP141 adoption. This is the first tagged package that
combines generated release/version metadata, stable installed CMake target
aliases, media SHA-256 references, routing-snapshot provenance, scene-recall
transport stop semantics, fixed-capacity active-voice diagnostics, CoreAudio
performance-monitor attachment, and the merged realtime reliability fixes.

### Added

- `ITransportController::getTotalActiveVoiceCount()` and
  `ITransportCallback::onActiveClipLimitReached()` expose bounded voice-pool
  admission truth without allocations or locks on the audio thread.
- `MediaFingerprint`, `sha256File()`, and `resolveMediaReference()` provide one
  verified media-identity and relative-path security contract.
- Generated `orpheus/version.h`, package inventory JSON, stable
  `Orpheus::*` installed-target aliases, and release-artifact metadata.
- A self-contained `createSceneManager()` factory lets installed-package
  consumers exercise scene capture/recall without private `SessionGraph`
  headers.

### Changed

- Scene recall stops attached transport before applying captured routing/session
  state, and routing snapshots retain optional control-time/audio-position
  provenance.
- CoreAudio reports total active voices and callback timing through an attached
  performance monitor.
- Realtime command/callback, transport snapshot, and routing reliability
  contracts now fail explicitly instead of publishing partial state.

## [0.3.2] - 2026-07-10

### Fixed

- **ShmUI `AudioAnalyzer`.** Fixed an audio-thread heap overflow in the
  `AudioAnalyzer` of the then-bundled ShmUI JUCE package, and corrected the 0.3.1
  packaging (tag `v0.3.2`). That package has since left the SDK.

## [0.3.1] - 2026-07-10

Release tag cut for Clip Composer's submodule bump (OCC155 Ask #1). Rolls up all
work landed on `main` since `v0.3.0` (ORP127 voice/SRC, ORP132–136 hardening,
ORP133/134 realtime safety, FTR live-tempo/routing fixes) and adds the transport
API OCC requested below.

### Added - OCC155 Transport API Requests (2026-07-10)

- **`ITransportController::getRoutingMatrix()` (OCC155 Ask #3).** Public accessor
  returning the transport's `IRoutingMatrix` (group gains/mutes/solos/meters).
  Hosts that expose group faders/meters no longer need to reach into the internal
  `transport_controller.h` with `#define private public`. The pointer is owned by
  the transport and stable for its lifetime.
- **`ITransportController::panic()` (OCC155 Ask #5).** Immediate hard-cut: drops
  every active voice with no fade and silences output on the next audio block,
  unlike `stopAllClips()` which rides each voice's fade-out envelope. Intended for
  emergency "immediate mute" controls. Control-thread callable (SPSC command
  queue), RT-safe on the audio side.
- **`ITransportController::unregisterClipAudio(handle)` (OCC155 Ask #4).** Inverse
  of `registerClipAudio()`: frees the clip's reader and prepared/streaming source.
  No-op returning `NotReady` while any voice for the handle is still active
  (caller must `stopClip`/`panic` first); idempotent `OK` on an unregistered
  handle; `InvalidHandle` for handle 0. Prevents unbounded reader retention across
  a long broadcast day of clear/reload cycles.

  > **Implementer note:** these are new pure-virtuals on `ITransportController`.
  > For consumers that use the interface through `createTransportController()`
  > (the supported path — OCC included) this is source-additive: recompile only.
  > Any code that *subclasses* `ITransportController` (e.g. a test double) must add
  > stubs for the three methods.

- **Confirmed: ORP134 G1 resolves the fade-overlap shared-cursor bug (OCC155
  Ask #2).** In `v0.3.0`, the two voices of a `MonoWithFadeOverlap` clip shared a
  single `IAudioFileReader` cursor during the fade-overlap window, corrupting each
  other's file position on re-fire. ORP134 G1's position-explicit `IClipSource`
  reads make multi-voice playback of one clip correct by construction. New
  regression `occ155_api_test.FadeOverlapReFireHasIndependentCursors` fires,
  stops into a fade tail, re-fires during the tail, and asserts the fresh voice
  plays from near trim IN while the deep tail lives on independently — proving the
  cursors no longer share state.

### Changed - ORP133 Realtime Callback Safety & Contract Truth (2026-07-09)

- **Audio→UI event ring is now POD (ORP133 G1).** The transport's internal
  callback ring no longer stores `std::function<void()>` payloads; the audio
  thread enqueues trivially-copyable `TransportEvent`s and
  `processCallbacks()` translates them into the unchanged public
  `ITransportCallback` virtuals on the UI thread. Emission points, ordering,
  and timing are 1:1 with the previous behavior. No public API change.
- **Command-queue threading contract documented and enforced (ORP133 G3).**
  Control-mutating transport methods are single-producer: exactly one control
  thread may call them (funnel UI/MIDI/OSC through one dispatcher). Queries
  remain lock-free and callable from any thread. Debug builds now assert if
  commands are posted from more than one thread. All control entry points
  funnel through a single `postCommand()` choke point.
- **Version realigned to the build's truth (ORP133 G4).** The SDK version is
  **0.3.0**, sourced from `project(orpheus VERSION 0.3.0)` in
  `CMakeLists.txt`; README and docs now reference CMake as the single source
  of truth. The October 2025 "v1.0.0-rc.1"/"v1.0.0-rc.2" README/docs banners
  predated the 0.x renumbering (downstream apps pin `v0.3.0`); those labels
  remain in this changelog as historical release names only.
- **Documentation truth pass + CI gate (ORP133 G5/G6).** README,
  ARCHITECTURE.md, ROADMAP.md, docs/INDEX.md, and docs/API_SURFACE_INDEX.md no
  longer describe the extracted `apps/clip-composer` subdirectory, the removed
  `ORPHEUS_ENABLE_APP_CLIP_COMPOSER` option, or the archived TypeScript driver
  layer as live; `packages/occ-app-platform` and `packages/shmui-juce` are
  documented as active C++ packages. A new `tools/docs_path_audit.py` gate
  (ctest `docs_path_audit` + CI lint step) fails on broken internal doc links,
  unlabeled references to the extracted `apps/clip-composer` subdirectory, and
  references to CMake options that no longer exist.

### Added - ORP134 Platform Primitives (2026-07-09)

- **`IAudioFileWriter` (ORP134 G5 — FourTrack's FTR007 request).** New public
  interface `include/orpheus/audio_file_writer.h` mirroring
  `IAudioFileReader`'s shape and error model: `open(path, config)` /
  `writeSamples(interleaved float32)` / `close()`, background-thread contract
  (never the audio thread — capture feeds a ring buffer that a writer thread
  drains). Libsndfile-backed implementation supports WAV/AIFF in
  Int16/Int24/Float32 and FLAC in Int16/Int24 (Float32 is rejected — FLAC is
  integer-only); out-of-range floats saturate rather than wrap
  (`SFC_SET_CLIPPING`). `createAudioFileWriter()` returns nullptr when built
  without libsndfile (stub, same pattern as the reader). Round-trip tests
  prove bit-exact float32 WAV and ≤1 LSB integer encodings via the SDK's own
  reader. FourTrack can drop its local `WavWriter` on the next submodule bump.

- **The audio thread no longer reads files (ORP134 G1 — the program's
  defining migration).** `processAudio()` used to call
  `IAudioFileReader::readSamples()`/`seek()` per clip — blocking libsndfile
  decode on the audio callback (tracked debt since ORP121). The transport now
  renders from immutable, position-explicit `IClipSource` views built off the
  audio thread: whole-file PCM decoded in `prepareClipAudio()`/`startClip()`
  (control thread) for short clips, and a background-worker-fed fixed page
  ring for long files (> ~30 s; internal threshold). A streaming cache miss
  NEVER blocks: the clip renders silence for that buffer and the transport
  emits the (previously never-fired) `onBufferUnderrun` callback while the
  worker refills. Seeks became prefetch hints — there is no file cursor
  anywhere near the callback — which also makes multi-voice playback of one
  clip correct by construction (voices no longer fight over a shared reader
  position). The public transport API is unchanged.
  **Verified:** golden render-hash parity is bit-exact against the old
  reading path (same hash, all block sizes); the runtime harness measures the
  file-backed callback at ~0 read syscalls (was ~2,400 / ~4.9 MB per 300
  buffers) with zero allocations; streaming prefill plays gap-free and
  seek-past-window underruns recover; `tools/realtime_audit.py
  --fail-known-debt` now PASSES in-repo and runs as the strict CI gate
  (`realtime_static_audit`). Remaining `--include-adjacent` findings are
  app-repo debt for the downstream sprints (REALTIME_AUDIT.md).
- **Stable identity & time-domain primitives (ORP134 G2 — additive).** New
  public headers `identity.h` (opaque `SessionId`/`TrackId`/`ClipId`/
  `MediaId`/`AutomationLaneId` strong types over `uint64_t`, plus a
  deterministic monotonic `IdAllocator` with a serializable watermark),
  `time_domain.h` (`TimePoint`/`TimeRange` with the 64-bit sample count as
  the canonical value and seconds/beats/timecode as derived views), and
  `media_model.h` (`MediaRegion`, `Take`, `ClipSlot`, `LauncherScene` thin
  aggregates). The pointer-based `SessionGraph` is untouched (ORP134 §7);
  these types are the vocabulary new code and serialization should prefer.
  IDs serialize as decimal strings (the SDK JSON number type is a double —
  53-bit mantissa); tests round-trip IDs > 2^53 through the SDK JSON parser
  and the installed-header compile gate covers the new headers.
- **Recorder plumbing (ORP134 G7).** New `audio_input.h`: `AudioInputRing`
  (lock-free SPSC ring of interleaved frames — audio-thread producer never
  blocks, drops whole buffers on overflow and counts them) and
  `IAudioInputStream` (the capture contract hosts consume instead of hooking
  the raw driver callback; `createAudioInputStream()` returns the ring-backed
  implementation). Paired with `IAudioFileWriter` this makes "capture → disk"
  an SDK-supported path (integration test drives audio-thread capture through
  a background writer to a WAV and verifies the samples). Take/punch/latency
  policy stays host-side by design.
- **Analysis facade (ORP134 G6).** New `audio_analysis.h`
  (`orpheus::analysis`): radix-2 FFT/STFT (new), RMS/peak, integrated LUFS
  (WRAPS the existing `LoudnessMeter` — parity asserted by test, not
  re-implemented), spectral centroid/rolloff, spectral-flux onset detection,
  and an in-memory min/max waveform proxy (file-backed proxies remain
  `IAudioFileReaderExtended`'s job). Offline/background utilities only.
- **Graph-neutral routing seam (ORP134 G3).** New `audio_graph.h`:
  sources/processors/buses/sinks/sends/taps/channel-layout vocabulary as a
  validated `GraphDescription`, plus the soundboard facade
  (`makeSoundboardGraph`) and `toRoutingConfig()` mapping onto the EXISTING
  routing matrix (not replaced — ORP134 §7). Tests prove the facade's
  translation equals the transport's hard-wired topology (64 ch / 4 groups /
  stereo out) and that the vocabulary expresses FourTrack's bus shapes and
  FreqFinder's analysis taps. The executing graph engine remains an ORP135
  candidate.
- **Scene manager wired + tested at launcher scale (ORP134 G8).**
  `ISceneManager::setRoutingMatrix()` is now on the public interface (it
  previously existed only on the hidden concrete class, making routing
  capture/recall unreachable through `createSceneManager()`). New
  `scene_routing_test` drives capture/recall of group assignments and gains
  end-to-end, including an 8-tab page-switching round-trip. Gap documented
  by design: `SceneSnapshot::assignedClips` is host presentation state the
  SDK cannot derive — hosts persist grids with `media_model.h`'s
  `ClipSlot`/`LauncherScene` shapes.
- **Offline render determinism gate completed (ORP134 G4).** `RenderSpec` is
  the offline render-job descriptor (sample rate, bit depth, channel layout,
  dither + seed, output target). New `DitheredRenderIsSeedDeterministic` test
  proves the same job descriptor reproduces byte-identical output including
  the dither noise, and that changing the seed changes the bytes. Combined
  with the pre-existing undithered golden hashes (`render_tracks_basic`) and
  the transport-side block-size-invariance gate (ORP136 bootstrap), the
  "same input → same output, always" loop is closed for both render paths.

### Added - ORP136 Verification Bootstrap (2026-07-09)

- **Runtime realtime-safety harness** (`tests/transport/realtime_harness_test.cpp`
  + `tests/support/rt_guard.hpp`, ORP136 §2.2). Global allocation hooks count
  any C++ alloc/dealloc performed while the calling thread is inside a marked
  audio-callback section, and Linux `/proc/self/io` sampling observes file I/O
  at the syscall level. Proven red/green: the pure (reader-less) 16-clip render
  path performs ZERO allocations across 500 callbacks, while the file-backed
  path is pinned as KNOWN DEBT (~2,400 read syscalls observed on the audio
  thread) with an explicit flip-point marker for the ORP134 streaming reader.
  This is the runtime gate ORP134 G1 is blocked on.
- **Golden render-hash determinism gate**
  (`tests/transport/transport_render_hash_test.cpp`, ORP136 §2.3). The
  transport render path (trims, Linear/EqualPower fades, gain, OUT-point stop
  fades, mono→stereo, routing + limiter) is proven **bit-identical across
  block sizes 256/512/1024/2048** and across repeated runs (FNV-1a 64 over
  raw sample bytes). Serves as the parity oracle for the ORP134 G1
  streaming-reader migration. Cross-platform golden constants are deferred
  until the fade math is pinned (ORP134 G4); drift is a bug to file, not mask.

### Deprecated - ORP133

- **`ITransportController::stopAllInGroup()` (ORP133 G2).** This method was a
  silent no-op in every release (the transport has no clip→group mapping;
  grouping is a host concern). It now returns
  `SessionGraphError::NotSupported` and is documented as deprecated. Hosts
  implement scoped group-stop with their own group model on top of
  `stopOtherClips()` (ORP127 G7 choke primitive). The method is retained for
  source compatibility and may be removed in a future major version.

### Added - ORP109 Professional Features (2025-11-11)

#### Feature 1: Routing Matrix API (ORP109, ORP110)

- **Routing Matrix (`routing_matrix.h`)** - Professional N×M audio routing system
  - N×M routing: 64 channels → 16 groups → 32 outputs
  - Multiple solo modes (SIP, AFL, PFL, Destructive)
  - Per-channel gain/pan/mute/solo controls
  - Per-group gain/mute/solo controls
  - Real-time metering (Peak/RMS/TruePeak/LUFS)
  - Snapshot/preset system for instant recall
  - Lock-free audio thread processing
  - Sample-accurate gain smoothing (10ms ramps)
  - Clipping protection (soft-clip before 0 dBFS)

- **Simplified Clip Routing API (`clip_routing.h`)** - Clip-based routing for OCC
  - `assignClipToGroup()` - Assign clip to one of 4 Clip Groups
  - `setGroupGain()`, `setGroupMute()`, `setGroupSolo()` - Per-group controls
  - `routeGroupToMaster()` - Enable/disable group routing
  - Query methods: `getClipGroup()`, `getGroupGain()`, `isGroupMuted()`, `isGroupSoloed()`

- **Unit Tests:** 40+ routing tests passing (routing_matrix_test, gain_smoother_test, clip_routing_test)
- **Implementation:** `src/core/routing/routing_matrix.cpp` (896 LOC), `src/core/routing/clip_routing.cpp` (342 LOC)
- **Performance:** <1% CPU overhead per clip, lock-free operation

#### Feature 2: Audio Device Selection (ORP109, ORP110)

- **Audio Driver Manager (`audio_driver_manager.h`)** - Runtime device management
  - `enumerateDevices()` - List all available output devices
  - `getDeviceInfo()` - Query device capabilities (channels, sample rates, buffer sizes)
  - `setActiveDevice()` - Hot-swap audio device without app restart
  - `getCurrentDevice()`, `getCurrentSampleRate()`, `getCurrentBufferSize()` - Query active state
  - `setDeviceChangeCallback()` - Hot-plug event detection (USB interfaces)

- **Platform Support:**
  - ✅ macOS: Full CoreAudio device enumeration + hot-swap
  - ⚠️ Windows: WASAPI/ASIO stubs (returns dummy driver, planned for v1.1)
  - ⚠️ Linux: ALSA stubs (returns dummy driver, planned for v1.1)

- **Unit Tests:** 25+ device manager tests passing (driver_manager_test, device_hot_swap_test)
- **Implementation:** `src/platform/audio_drivers/driver_manager.cpp` (687 LOC), `src/platform/audio_drivers/coreaudio_device_enumerator.mm` (345 LOC)
- **Performance:** N/A (not in audio thread), device switch causes brief ~100ms dropout

#### Feature 3: Performance Monitoring API (ORP109, ORP110)

- **Performance Monitor (`performance_monitor.h`)** - Real-time diagnostics
  - `getMetrics()` - CPU usage, latency, underrun count, active clip count, uptime
  - `getPeakCpuUsage()` - Peak CPU since last reset (worst-case profiling)
  - `resetUnderrunCount()`, `resetPeakCpuUsage()` - Reset diagnostics
  - `getCallbackTimingHistogram()` - Callback jitter profiling

- **Metrics Provided:**
  - CPU usage (0-100%, exponential moving average)
  - Round-trip latency (input + processing + output)
  - Buffer underrun count (dropout detection)
  - Active clip count, total samples processed, uptime

- **Unit Tests:** 20+ performance monitor tests passing (performance_monitor_test, performance_integration_test)
- **Implementation:** `src/core/common/performance_monitor.cpp` (167 LOC)
- **Performance:** <100 CPU cycles per query, <1% audio thread overhead

#### Feature 4: Waveform Pre-Processing (ORP109, ORP110)

- **Audio File Reader Extended (`audio_file_reader_extended.h`)** - Fast waveform extraction
  - `getWaveformData()` - Downsampled min/max peaks per pixel
  - `getPeakLevel()` - Peak level for normalization
  - `precomputeWaveformAsync()` - Background pre-computation for instant queries

- **Capabilities:**
  - Multi-resolution LOD pyramid (zoom levels)
  - Multi-channel support (stereo, 5.1, etc.)
  - Efficient streaming reads (large files >100MB)
  - Sample-accurate downsampling algorithm

- **Unit Tests:** 15+ waveform processor tests passing (waveform_processor_test)
- **Implementation:** `src/core/audio_io/waveform_processor.cpp` (302 LOC)
- **Performance:** 1-min WAV → 800px in ~10ms, 10-min WAV → 800px in ~80ms

#### Feature 5: Scene/Preset System (ORP109, ORP110)

- **Scene Manager (`scene_manager.h`)** - Lightweight preset snapshots
  - `captureScene()` - Save current session state (metadata only)
  - `recallScene()` - Restore session state without reloading audio files
  - `listScenes()` - Query all saved scenes (ordered by timestamp)
  - `deleteScene()`, `clearAllScenes()` - Scene management
  - `exportScene()`, `importScene()` - JSON export/import for portability

- **Scene Format:**
  - UUID-based scene identification (timestamp + counter)
  - Stores clip assignments, routing, group gains
  - Does NOT store audio file paths (assumes clips already loaded)

- **Unit Tests:** 40+ scene manager tests passing (scene_manager_test)
- **Implementation:** `src/core/session/scene_manager.cpp` (460 LOC)
- **Performance:** Metadata only (~1 KB per scene), instant capture/recall

#### Feature 6: Cue Points/Markers (ORP109, ORP110)

- **Transport Controller Extensions (`transport_controller.h`)** - In-clip markers
  - `addCuePoint()` - Add named marker at sample position
  - `getCuePoints()` - Query all cue points for clip (ordered by position)
  - `seekToCuePoint()` - Jump to specific cue point (sample-accurate)
  - `removeCuePoint()` - Delete cue point by index

- **Cue Point Structure:**
  - `position` - Sample offset (file-relative, 0-based)
  - `name` - User label (e.g., "Verse 1", "Chorus")
  - `color` - RGBA color for UI rendering (0xRRGGBBAA)

- **Unit Tests:** 15+ cue point tests (clip_cue_points_test, 1 known abort issue)
- **Implementation:** Extended `src/core/transport/transport_controller.cpp` (+120 LOC)
- **Performance:** <0.1% CPU overhead per cue, sample-accurate seek

#### Feature 7: Multi-Channel Routing (ORP109, ORP110)

- **Clip Routing Extensions (`clip_routing.h`)** - Multi-channel support
  - `setClipOutputBus()` - Route clip to specific output bus (0 = channels 1-2, 1 = channels 3-4, etc.)
  - `mapChannels()` - Fine-grained channel mapping (clip channel → output channel)
  - `getClipOutputBus()` - Query current bus assignment

- **Bus Mapping:** Support for up to 32 output channels (16 stereo buses)
- **Unit Tests:** 10+ multi-channel routing tests passing (multi_channel_routing_test)
- **Implementation:** Extended `src/core/routing/clip_routing.cpp` (+80 LOC)
- **Performance:** <0.5% CPU overhead per clip

### Technical Details - ORP109

- **Files Created:** 23 files (7 headers, 9 implementations, 7 test files)
- **Lines of Code:** ~5,000+ production code, ~4,350+ test code
- **Test Coverage:** 165+ new tests (98%+ pass rate)
- **Zero Regressions:** All existing tests continue to pass
- **Platform Support:** macOS complete, Windows/Linux partial (stubs)
- **Binary Size Impact:** +600 KB (+21% from 2.8 MB → 3.4 MB)
- **Memory Overhead:** ~10-15 KB per active session (excluding waveform cache)
- **CPU Overhead:** <5% with all features active (16 clips, 4 groups, metering enabled)

### Documentation - ORP109

- **Migration Guide:** Extended `docs/MIGRATION_v0_to_v1.md` with ORP109 feature section
- **README:** Updated with ORP109 features in "What's New" section
- **API Surface Index:** Updated with 7 new public headers
- **Architecture:** Updated with new SDK capabilities (routing, device management, diagnostics)
- **Implementation Report:** Complete documentation in `docs/ORP/ORP110 ORP109 Implementation Report.md`
- **Roadmap:** Original specification in `docs/ORP/ORP109 SDK Feature Roadmap for Clip Composer Integration.md`

## [0.3.0] - 2026-07-07

Tag only: v0.3.0 marks the build whose CMake version first read 0.3.0. No separate notes were written; 0.3.1 lists the changes made after it.

---

## [1.0.0-rc.1] - 2025-10-31

Historical release name from before the 0.x renumbering; it was never tagged.

First release candidate for Orpheus SDK v1.0. This release introduces comprehensive clip playback control, metadata persistence, and transport features for professional broadcast and live performance applications.

### Added

#### Gain Control API (ORP074, ORP100)

- `updateClipGain(ClipHandle, float gainDb)` - Per-clip gain adjustment (-96 to +12 dB)
- Gain conversion: `linear = 10^(gainDb / 20)` (0 dB = unity, -6 dB = 0.5, +6 dB = 2.0)
- Thread-safe: Immediate effect for active clips, on next start for stopped clips
- Validated: Must be finite (not NaN or Inf)
- Unit tests: `tests/transport/clip_gain_test.cpp` (11/11 passing)

#### Loop Mode API (ORP074, ORP090, ORP100)

- `setClipLoopMode(ClipHandle, bool shouldLoop)` - Enable seamless clip looping
- `isClipLooping(ClipHandle)` - Query loop state for UI indicators
- Loop behavior: Seek to trim IN at trim OUT (no fade-out on loop)
- `onClipLooped()` callback fires on each loop iteration
- Unit tests: `tests/transport/clip_loop_test.cpp` (11/11 passing)

#### Persistent Metadata Storage (ORP074, ORP100)

- `updateClipMetadata(ClipHandle, ClipMetadata)` - Batch update all metadata
- `getClipMetadata(ClipHandle)` - Query all metadata in single call
- `setSessionDefaults(SessionDefaults)` - Global defaults for new clips
- `getSessionDefaults()` - Query session-level defaults
- Metadata persists through stop/start cycles (stored in `AudioFileEntry`)
- Fields: trim points, fade curves, gain, loop mode, stop others mode
- Unit tests: `tests/transport/clip_metadata_test.cpp` (10/10 passing)

#### Seamless Clip Restart (ORP087)

- `restartClip(ClipHandle)` - Gap-free restart from trim IN point
- Sample-accurate: ±0 samples (not ±1 sample tolerance)
- Unlike `startClip()`: ALWAYS restarts even if already playing
- Use case: Clip editor preview with < > trim nudge buttons
- Fires `onClipRestarted()` callback

#### Clip Seek API (ORP088)

- `seekClip(ClipHandle, int64_t position)` - Sample-accurate position seeking
- Thread-safe: Callable from UI thread
- Real-time safe: Seek happens in audio thread (no allocations)
- Use case: Waveform click-to-jog (SpotOn/Pyramix UX)
- Fires `onClipSeeked()` callback

#### Trim Boundary Enforcement (ORP091, ORP093, ORP094)

- Strict enforcement of trim IN/OUT points (no playback beyond boundaries)
- Non-looping clips: Stop at trim OUT (fade-out applied)
- Looping clips: Seek to trim IN at trim OUT (seamless)
- Validation: Returns `SessionGraphError::InvalidClipTrimPoints` if invalid
- Fixed illegal loop-to-zero bug (ORP092)

#### Transport Callbacks

- `onClipRestarted(ClipHandle, TransportPosition)` - Restart event
- `onClipSeeked(ClipHandle, TransportPosition)` - Seek event

#### Testing & Validation

- `tests/transport/multi_clip_stress_test.cpp` - Enhanced 16-clip integration test
- Test coverage: 60 seconds runtime, varied gain/loop/trim settings
- 32/32 unit tests passing (100% success rate)
- AddressSanitizer clean (no memory leaks detected)

#### Documentation

- `docs/MIGRATION_v0_to_v1.md` - Comprehensive migration guide
- `docs/orp/ORP100 Unit Tests Implementation Report.md` - Test coverage report
- `docs/orp/ORP099 SDK Track Phase 4 Completion & Testing.md` - Release plan

### Changed

#### Trim Point Behavior

- **Breaking (behavioral):** Trim OUT now strictly enforced (clips cannot play beyond OUT)
- **Before v1.0:** Trim points were advisory (clips could exceed boundaries)
- **v1.0:** Trim boundaries mandatory (no opt-out)

#### Performance

- **Memory:** +64 bytes per clip (ClipMetadata structure)
- **CPU:** <1% overhead for gain/loop/metadata features (16 clips)
- **Audio Thread:** No allocations, lock-free command processing

### Fixed

#### Audio Engine

- Fix use-after-free bug in AudioEngine destructor (ORP096)
- Fix zigzag fade distortion by pre-computing gains (ORP097)
- Disable routing matrix gain smoothing (caused distortion)
- Remove file I/O from audio callback (ORP097)
- Fix fade timing bug (ORP097)

#### Transport

- Fix illegal loop-to-zero bug for non-loop clips (ORP092)
- Fix OUT point enforcement not working (ORP091)
- Eliminate transport spam with `seekClip()` API (ORP088)

#### Testing

- Add `orpheus_audio_io` library link to transport tests

### Deprecated

None. v1.0 is fully backward compatible with v0.x.

### Performance

**Measured (16 simultaneous clips, 60s runtime):**

- Callback accuracy: 74.9% (dummy driver)
- Clips started: 16/16
- Looping clips still playing: 8/8
- Memory: Stable (no leaks)
- CPU: <10% estimated (Intel i5 8th gen)

**Overhead:**

- Gain control: ~10 CPU cycles per sample
- Loop mode: ~50 CPU cycles per loop iteration
- Metadata: Zero overhead in audio thread (cached)

---

## [0.2.0-alpha] - 2025-10-28

Historical release name from before the 0.x renumbering; it was never tagged.

### Added

- Clip Composer v0.2.0 (OCC application)
- Multi-tab transport isolation (OCC)
- Clip Edit Dialog redesign with color picker (OCC)
- Keyboard navigation and shortcuts (OCC)

### Fixed

- Multi-tab transport isolation bug (critical)
- Clip metadata persistence issues (fades, loop, stop-others)
- Audio I/O Settings dialog layout issues
- Trim point edit laws on Cmd+Click waveform
- OUT point edit law enforcement

---

## [0.1.0-alpha] - 2025-10-22

### Added

- Initial alpha release of Orpheus SDK
- Core transport controller
- Audio file I/O (WAV, AIFF, FLAC)
- Routing matrix (4 Clip Groups → Master)
- CoreAudio driver (macOS)
- Dummy audio driver (testing)
- Sample-accurate timing (±1 sample tolerance)
- Fade-in/out with curve types (Linear, EqualPower, Exponential)
- Trim points (IN/OUT samples)
- Stop Others mode

---

## References

- [ORP068] Implementation Plan v2.0 - SDK architecture and milestones
- [ORP074] SDK Enhancement Sprint - Gain/loop/metadata features
- [ORP087] Seamless Clip Restart API - Gap-free restart implementation
- [ORP088] Edit Law Enforcement - Clip seek and position tracking
- [ORP091] SDK OUT Point Enforcement Not Working - Boundary bug fix
- [ORP092] Fix Non-Loop Clips Illegal Loop-to-Zero Bug
- [ORP093] Sprint - Trim Point Boundary Enforcement
- [ORP094] Fix - Trim Point Boundary Enforcement
- [ORP095] Hot Buffer Size Change Implementation
- [ORP096] Fix Use-After-Free Bug in AudioEngine Destructor
- [ORP097] SDK Transport/Fade Bug Fixes for OCC v0.2.0
- [ORP099] SDK Track: Phase 4 Completion & Testing
- [ORP100] Unit Tests Implementation Report

---

## Contributors

- Orpheus SDK Team
- Claude Code (AI-assisted development)

---

**Support:**

- Documentation: `docs/`
- Issues: https://github.com/boot-industries/treefall-sdk/issues

**License:** MIT
