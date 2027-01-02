# Changelog

All notable changes to the Treefall SDK will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.0.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

---

## [Unreleased]

**Meter readings change.** True-peak and loudness readings now follow the published
filters, so the same audio reads differently than in 0.9.9. Review stored readings,
thresholds and alarms that were set against the old values. Audio passing through the SDK
is unchanged; only tones made by `dsp::Oscillator` differ.

Rebuild every C++ consumer, and every subclass of `ITransportController` and
`IAudioDriver`, against matching headers and libraries. `ITransportController` gains four
appended virtual functions and `IAudioDriver` two, all with default bodies;
`RealtimeTelemetrySnapshot` gains an appended block (schema version 5);
`SessionGraphError` gains two values, so a `switch` over it without a `default` needs new
cases; `StreamingClipSource` and `MediaStreamWorker` change layout; `LoudnessMeter` grows
to about 15 KB and the oscillator table is compiled from a public header. An old prebuilt
subclass must not receive the new calls. The C ABI is unchanged.

### Added

- **Levels of selected clips.** `ITransportController::setClipLevelTargets()` selects up to
  eight clips, and `RealtimeTelemetrySnapshot::clip_levels` reports sample peak, RMS and
  clipped lanes for each. A level is taken after the clip's DSP, gain, fades and pan and
  before the routing matrix, so group and master changes do not move it. Two voices of one
  clip read as the level of their sum. `findClipLevel()` tells a clip that is not selected,
  a selected clip with no voice, and a measured one apart. With no clip selected the
  callback does no extra metering work.
- **Clip preparation off the control thread.** `beginClipPreparation()` issues a ticket,
  `prepareClipMedia()` opens, fingerprints and decodes or primes the file on any thread, and
  `commitPreparedClip()` registers it ready to start without file work. If the handle was
  registered, unregistered or given a newer ticket meanwhile, the commit returns the new
  `SessionGraphError::PreparationSuperseded` and changes nothing. `CapacityExceeded` is the
  other new value, for a request larger than a fixed capacity.
- **Device service timing.** `IAudioDriver::readDeviceWakeRecords()` drains one record per
  wake of a backend's render thread: lateness, time from wake to handing over the frames,
  queued and written frames, and whether the wake was a discontinuity.
  `getDeviceStreamState()` reports wake and late-wake counts, frames rendered, and whether the
  render thread runs with realtime scheduling. These times are separate from the host
  processing load of the performance monitor. The WASAPI driver reports them; other drivers
  return `supported == false`.
- **Stream progress.** `AudioDeviceStreamState::progress` becomes `NotAdvancing` when an
  output stream keeps waking its thread while the device clock has stood still for 1 s, and
  `Advancing` again when it moves. It is a report only: the driver keeps running and the
  route outcome does not change. WASAPI only.
- **Audit rule set for application callbacks.** A row of a `tools/realtime_audit.py
  --targets-file` file accepts `"rules": "hard-except-reads"`: every callback rule applies,
  and file reads are reported as tracked debt. `"hard"` and `"debt"` are unchanged.
- **`TruePeakMeter`** (`treefall/true_peak_meter.h`, target `Treefall::diagnostics`) is
  the true-peak meter that routing uses, now public. One instance measures one channel;
  `process()` and `processBuffer()` never allocate and are safe in an audio callback.

### Changed

- **Copyright owner.** `LICENSE` names Chris Lyons instead of "Orpheus SDK Contributors". The
  licence is still MIT.
- **Calls on different clips no longer wait for each other.** Each registered clip has its
  own lock. `unregisterClipAudio()` waits for a control call in progress on the same clip and
  no longer for calls on other clips.
- **Stream worker threads.** The worker that feeds long clips owns four threads instead of
  one. One works at a time; the others take over from a file read that has not returned
  within 100 ms.

### Fixed

- **A clip with a fade-out stops at its OUT point.** The fade-out ends at OUT, but the voice
  then stayed for one more fade length, silent: `onClipStopped()` came that much late,
  `getClipState()` read `Stopping`, and a host that plays the clip again when it has stopped
  left a gap as long as the fade. The voice now retires at OUT. Rendered audio is unchanged,
  and a clip without a fade-out keeps its 10 ms de-click tail.
- **A stop during a crossfade had no effect on the outgoing clip.** `stopClip()` and
  `stopAllClips()` ignored a voice that `scheduleTransition()` was fading out, so it played to
  the end of the ramp, up to 60 s. They now take it over: it fades from the gain it has
  reached, over the clip's stop fade or what is left of the ramp, whichever is shorter, and
  `onClipStopped()` reports the same request tag and voice id. A second stop still does not
  restart the fade. An incoming clip that is stopped no longer goes on rising along its ramp.
- **The outgoing clip of a crossfade played past its OUT point** when the ramp was longer than
  what the clip had left. It now fades to silence over the last 10 ms before OUT and stops
  there.
- **Registration blocked every other clip.** Opening, hashing and decoding a file held one
  lock shared by all clips, so a slow or unreachable file delayed starting a clip that was
  ready. File work now holds no shared lock.
- **Files at another sample rate were opened and hashed twice** at registration. They are now
  opened and hashed once.
- **One stalled file read starved every streaming clip.** A read that did not return stopped
  look-ahead for all of them. It now affects only its own clip, whose misses are reported
  under its handle; up to three such reads are set aside at once. A control call on that clip
  returns `NotReady` after 2.5 s on the stuck read, and at once after that until the read
  returns. Destroying the transport waits at most 1 s for it.
- **WASAPI host times after a gap.** After a starved buffer the stream position stayed behind
  the device clock by the length of the gap, so later blocks carried host times in the past.
  The position is now re-based on the device clock on the block that reports the
  discontinuity, and jumps by the length of the gap there. These WASAPI changes are verified
  against the driver's test runtime only. They have not run on Windows audio hardware, and
  the backend's support status is unchanged.
- **True-peak readings.** The interpolation filter did not match ITU-R BS.1770-4, Annex 2.
  Peaks between samples were missed: a sine at a quarter of the sample rate could read
  3.01 dB low. Low frequencies read up to 0.67 dB high. The meter now uses the published
  coefficients, and steady sines up to 0.45 of the sample rate read within 0.3 dB of
  their continuous peak. This affects `MeteringMode::TruePeak`, the output meters, which
  always use the true-peak estimator, and the clip counts that follow from either.
- **Loudness weighting.** `LoudnessMeter` and `integratedLufs()` read between 0.04 and
  0.49 LU low, depending on frequency; the 997 Hz reference tone read -3.27 instead of
  -3.01 LUFS. Both K-weighting filters now match ITU-R BS.1770-4 at every sample rate.
- **Loudness meter memory.** `LoudnessMeter` kept every gating block, so it allocated
  while processing and each block cost more as the programme went on. It now gates from a
  fixed table of 0.1 LU steps: processing and `reset()` never allocate, and the cost per
  block is constant. The realtime audit covers it.
- **Oscillator sine purity.** The sine table was up to 0.7% of full scale off, which put
  distortion at -54 dB. Distortion and noise are now below -110 dB. The sub-oscillator
  uses the same table.

## [0.9.9] - 2026-12-29

The first release published from this repository. Earlier versions are not distributed
here, and the older repository addresses do not lead to it.

CoreAudio rates, wide conversion and teardown. Rebuild every C++ consumer, and every
subclass of `IAudioDriver`, against matching headers and libraries:
`AudioDriverConfig`, `AudioOutputRouteRequest` and `AudioIoRouteState` each gain one
appended member, which changes their size. `AudioRouteCompatibilityStatus` and
`AudioRouteRuntimeOutcome` each gain one appended value, so a `switch` over them
without a `default` needs a new case. No virtual function changes. The C ABI is unchanged.

### Added

- **Output device rate.** `AudioDriverConfig::output_device_sample_rate` and
  `AudioOutputRouteRequest::output_device_sample_rate` run the output device at a rate of
  its own while the session keeps `sample_rate`; the CoreAudio driver converts between
  them. A host can change the device's rate by swapping the driver, without rebuilding
  its transport. Unset, nothing changes. A rate the device cannot take is refused as
  `OutputDeviceRateUnavailable`; a rate write the device rejects or never confirms is
  still `SampleRateChangeFailed`. Either way the device keeps the rate it had. The option needs `RequestExactRateOrConvert`. A device in use
  at another rate counts as unavailable, so stop the old driver before opening the new
  one. A separate input device that runs at the session rate cannot be combined with a
  different output device rate. The Dummy and WASAPI drivers return `NotSupported` when
  it is set; the ASIO driver does not read it.
- **`AudioIoRouteState::native_teardown_pending`** is true while CoreAudio is still
  stopping a stream after `stop()` or a lost route. `initialize()` and `start()` on the
  same device wait for that; a host that must not block defers them until it is false.
- **`DirectionalSampleRateConverter::supportsRates()`** and **`kMaxChannels`** state what
  `prepare()` accepts.

### Fixed

- **CoreAudio devices and sessions above 48 kHz.** A device sitting at 88.2, 96, 176.4 or
  192 kHz was refused even when it could be set to the session rate, and a high-rate
  session was refused even on a device running at that rate. An idle device is now set to
  the session rate, a device that cannot change is converted from a 44.1 or 48 kHz
  session, and matching rates need no converter.
- **CoreAudio routes with separate input and output devices.** `start()` failed with
  `BufferSizeChanged` unless both devices already ran at the route's buffer size. Each
  device may now keep its own size; a change to it while running still ends the route.
- **Conversion beyond two outputs.** The converter takes up to 64 channels, the routing
  limit, instead of two. Mono and stereo output is bit-identical to before.
- **Host freeze when a CoreAudio device is lost or changes rate.** Status reads waited
  for the native stop, which can take seconds, and a lost unit was stopped more than
  once. `getAudioIoRouteState()`, `getActiveRoute()` and `getLatencySamples()` now return
  the last published state without calling CoreAudio, and each started unit gets exactly
  one native stop.

### Changed

- **CoreAudio `stop()` and destruction no longer wait for the native stop.** No host
  callback runs once `stop()` returns, as before; the native part finishes in the
  background. A driver from `createCoreAudioDriver()` can be destroyed while it does.
- **`probeRoute()` with `PreserveDeviceRate`** reports `RequiresSampleRateChange` when the
  device runs at another rate. It reported `Compatible` for a route `initialize()` refuses.
- **`tools/realtime_audit.py --targets-file FILE`** replaces `--include-adjacent`. An
  application lists its own callbacks in a JSON file; a missing file or function is an
  error instead of a silent pass.
- Contributor and coding-assistant rules are split: `AGENTS.md` is a short guide,
  hard rules are in `.agents/rules/` and runbooks in `.agents/skills/`. The
  docs-path audit checks both, and `tools/version_contract.py` no longer tracks a
  version in `AGENTS.md`.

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
4. The bundled UI component package and its CMake targets no longer exist; an
   application supplies its own UI components.
5. `IClipRoutingMatrix` and `createClipRoutingMatrix()` are removed; use
   `IRoutingMatrix` and the transport's group routing.
6. `RoutingConfig::solo_mode`, `dim_amount_db` and `downmix_policy` are
   removed; delete assignments to them.
7. `find_package(TreefallSDK 0.9.0)` accepts 0.9.3 under the same-minor rule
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
- `tools/docs_path_audit.py` (CTest `docs_path_audit`) now fails if local working
  records or agent configuration are tracked by git.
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
  matching the driver's existing 64-channel configuration limit. A host
  that maps every advertised output will see 64 outputs rather than 32 after
  updating. Hosts wanting fewer lanes must select that width explicitly.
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

- Expanded realtime static audit coverage to per-block callees.

- `PreparedTapeVarispeed::process` computes its 128 windowed-sinc coefficients
  once per output frame instead of once per channel. Output is bit-identical.
- The transport render path skips per-voice clip DSP when a voice's program
  enables no stage. Output is bit-identical; the per-voice render cost drops. Every routing lane of an active voice slot is still cleared each
  block, so a lane beyond the voice's channel count never replays a previous
  voice's audio.

- Routing telemetry collection merges logical group-output lanes in place and
  copies only the populated group and lane region of each snapshot instead of
  the whole fixed-capacity frame. The pending routing window now lives in the
  transport's telemetry snapshot, so a publish no longer re-initializes and
  copies the whole snapshot. Published telemetry is unchanged.

- `kRoutingMaxOutputs` rises from 32 to 64. `RoutingMatrix`,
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
  **Orpheus SDK**. The root CMake project,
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
- `ROADMAP.md` is rewritten as delivered scope and open work without dates. Dead
  links in the example READMEs now point at the documentation site.

### Removed

- The bundled JUCE UI component package and its CMake targets have been removed.
  The SDK has no dependency on UI components or JUCE.
- The bundled application platform package and its smoke-test shell have been
  removed, with their options and presets. Applications own their packages.
- Tracked agent configuration (`.claude/`, `.codex/`) and the Node development
  toolchain have been removed: `package.json`, the pnpm workspace and lockfile,
  Changesets, the Husky and commitlint hooks, ESLint and Prettier configuration,
  the `dep-audit` workflow, `scripts/bootstrap-dev.sh`,
  `scripts/validate-sdk.sh` and the TypeScript-era `tests/integration/` smoke
  tests. CI's clang-format check remains the formatting gate. The docs-path
  audit now rejects any tracked file under `.claude/` or `.codex/`.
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

## [0.9.1] - 2026-09-10

Source version only: 0.9.1 was never tagged or published.

Treefall SDK patch release; stable C ABI 1.0 is retained. Rebuild all C++
consumers against matching headers and libraries. This release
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

## [0.9.0] - 2026-09-09

Treefall SDK component release; stable C ABI 1.0 is retained. Rebuild all C++
consumers against matching headers and libraries; do not mix old and new C++
binaries. This release does not expand the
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
  consumers, including custom implementations. No SDK version, tag or backend
  support tier is promoted by this change.
