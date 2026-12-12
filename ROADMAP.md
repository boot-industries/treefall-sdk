<!-- SPDX-License-Identifier: MIT -->

# Roadmap

This roadmap lists what the Treefall SDK delivers today and what is open. It
carries no dates. Supported platforms and backends are defined by
[`docs/SUPPORT_MATRIX.md`](docs/SUPPORT_MATRIX.md); released changes are in
[`CHANGELOG.md`](CHANGELOG.md).

## Delivered (through 0.9.7)

- Host-neutral core: session graph, transport, routing matrix, prepared and
  streaming clip sources, analysis, audio-file read and write.
- Audio files without third-party libraries: WAV, AIFF and FLAC read and write
  and MP3 decode in SDK code on every platform; AAC decode through the
  operating system's decoder on macOS and Windows.
- Device I/O: the Dummy driver on all platforms; CoreAudio on macOS, including
  directional endpoints, route-state telemetry and input capture.
- Sample-accurate scheduled starts: after another voice ends, at a transport
  sample, and as a crossfade from one exact voice.
- Stable C ABI 1.0 for session, clip grid and offline render.
- Installed CMake package (`TreefallSDK`) with a clean-prefix consumer gate.
- Realtime evidence: static audio-thread audit, runtime harness and a
  render-deadline budget.

## Open

- **Windows device I/O.** WASAPI builds and passes fake-device tests but is not
  release-supported until hosted package and ABI checks and a real-device
  acceptance record pass. ASIO is an optional, source-only, output-only integration
  that needs a separately supplied vendor SDK; it has fake-driver tests only and no
  real-device evidence, so it is not release-supported.
- **Linux device I/O.** ALSA, JACK and PipeWire backends are not implemented.
- **AAC on Windows desktops and Linux.** Windows AAC decode is not
  release-supported until a desktop PC passes decode acceptance; Linux has no
  AAC decoder.
- **Clock-domain correlation.** The transport carries device sample position,
  host time and discontinuity into telemetry. Correlating device and host
  clocks with latency and presentation time is not delivered.
- **C ABI growth.** ABI 1.x has no size handshake; additions that need one wait
  for a negotiated extension.
- **Physical Treefall naming.** Treefall is the integration surface; Orpheus
  remains the physical name of the namespace, headers, targets and binaries
  through ABI 1.x. A physical rename belongs to an ABI 2.0 migration.

## Not planned in this repository

User interfaces, application persistence policy and product workflows belong
to applications built on the SDK.
