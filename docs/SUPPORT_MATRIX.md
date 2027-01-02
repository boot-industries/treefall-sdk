<!-- SPDX-License-Identifier: MIT -->

# Treefall SDK support matrix

**Public product identity:** Treefall SDK. The technical CMake project remains
`orpheus`, so the SDK version is generated from `project(orpheus VERSION ...)`
in the root `CMakeLists.txt`. Run `python3 tools/version_contract.py --check`
to verify the repository claims. Documentation uses Treefall spellings; the
Orpheus names are the frozen compatibility identity for C ABI 1.x.

## Release tiers

| Surface | macOS | Windows | Linux |
| --- | --- | --- | --- |
| Host-neutral core, session, transport, routing, analysis, writer/input | Supported; required CI | Supported; required Debug/Release CI | Supported; required Debug/Release CI |
| Lossless audio file reading (WAV, AIFF, FLAC) and writing (WAV, AIFF, FLAC) | Supported; required CI | Supported; required Debug/Release CI | Supported; required Debug/Release CI |
| MP3 decode | Supported; required CI | Supported; required Debug/Release CI | Supported; required Debug/Release CI |
| AAC-LC (MP4/M4A) decode | Supported; required CI through AudioToolbox, and the test fails if the decoder is missing | Not release-supported until desktop-PC acceptance; required Debug/Release CI on Windows Server 2022 decodes the corpus (see below) | Unavailable: no AAC decoder; `probeAudioFile` still reports the file and `open` returns `NotSupported` |
| Installed CMake package and documented target manifest | Supported; clean-prefix fixture | Source/package validation only; WASAPI is not release-supported | Supported; clean-prefix fixture |
| Dummy audio driver | Supported | Supported | Supported |
| CoreAudio device backend | Supported on Apple platforms | Unavailable | Unavailable |
| WASAPI device backend | Unavailable | Source/fake-test capable only; not release-supported pending package/ABI and physical-hardware evidence | Unavailable |
| ASIO device backend | Unavailable | Optional, source-only, output-only integration (`TREEFALL_ENABLE_ASIO` with `TREEFALL_ASIO_SDK_PATH`) that needs a separately supplied Steinberg ASIO SDK; covered by fake-driver tests only, no real-device evidence, not release-supported; excluded from install/export/manifest | Unavailable |
| ALSA device backend | Unavailable | Unavailable | Not implemented |
| JACK device backend | Unavailable | Unavailable | Not implemented |
| PipeWire device backend | Unavailable | Unavailable | Not implemented |

“Supported” means the surface is built, its SDK-owned tests run, and its installed
package is consumed through documented targets in required CI. A device backend is
not promoted to supported solely because its source compiles; it also requires the
backend-specific conformance and real-device acceptance record.

## Audio file decode tiers

`README.md` ("Audio File Formats") lists what each format reads, the error
codes and the gapless and seek rules; this section states how far each tier is
proven.

- **Lossless and MP3** decode inside the SDK with no operating-system
  dependency. Their tests run on every required CI leg. Release macOS packages
  declare macOS 14.0 as the minimum system version.
- **AAC on macOS** is Supported: AudioToolbox decodes the packets the SDK's own
  MP4 demuxer hands it, and the macOS CI leg must find the decoder.
- **AAC on Windows** uses the Media Foundation AAC decoder [1]. The hosted
  Windows Server 2022 CI image has it: the AAC tests decode the corpus there in
  the Debug and Release legs, and every file matches the macOS decode in
  length, trims, alignment and marker position. They also pass under CrossOver
  (Wine), though there the decoder transform's output-type setup fails on some
  runs (error `0xD000001D`). It is
  not release-supported until a Windows 10 or 11 desktop PC passes acceptance,
  produced as described in [`DECODE_ACCEPTANCE.md`](DECODE_ACCEPTANCE.md). A
  machine without the decoder reads no AAC and the AAC tests skip there: N and
  KN editions lack it until the Media Feature Pack is installed [2], and
  Windows Server documents Media Foundation as an installable feature [3].
- **AAC on Linux** is Unavailable: the SDK parses the container but no decoder
  exists. The Linux CI leg runs the unavailable path.
- A consumer asks the system, not the operating-system name:
  `queryAudioFileDecoder(AudioFileFormat::AAC)` returns `Available`,
  `UnavailableOnThisSystem` or `NotBuilt`.
- Known behaviours that stay as they are: an MP3 without a LAME header is not
  trimmed; seeking inside an AAC file coded with perceptual noise substitution
  is exact in length and alignment but not bit-identical to an uninterrupted
  decode; the MP3 leading-junk scan stops at 32 KiB.

## Fixed remediation policy

- CoreAudio is the only shipped production device backend, and only on Apple.
- WASAPI remains source/fake-test capable but is not release-supported until
  Windows package/ABI and physical-hardware evidence exists.
- ASIO remains opt-in Windows source integration with a separately supplied SDK
  (Steinberg's headers are never copied into this repository; the SDK is
  dual-licensed and distributing a build that includes it is the integrator's
  licensing step). The backend is output only and is exercised by fake-driver
  tests; no real ASIO driver or device has been run, so it is not
  release-supported. Its target is source-only and never enters install, export,
  or manifest surfaces. Because the driver manager references the ASIO backend,
  a tree configured with `TREEFALL_ENABLE_ASIO=ON` cannot produce an installable
  package: `cmake --install` and packaging fail with an explicit error, and the
  build-tree package export is not written. Install and package from a tree with
  ASIO off.
- ASIO enumeration reads the registry and never loads driver code. Asking for
  one driver's info or capabilities probes it on demand on a worker thread,
  bounded by a timeout, never while another ASIO driver is open, and the result
  is not cached. One ASIO driver is open per process: a stopped holder
  surrenders the slot to a newcomer, a running holder refuses it.
- Linux exposes Dummy only; no production ALSA, JACK, or PipeWire provider is
  claimed.
- `TREEFALL_ENABLE_AUDIO_CALLBACK_TIMING` defaults OFF. Timing diagnostics are
  compiled and executed only when explicitly enabled and a monitor is attached.
- WASAPI opens the endpoint at its own shared-mode channel count and writes the
  host's channels to the lanes the output map names (any distinct lanes); the
  other lanes carry silence. A lane the endpoint does not have returns
  `InvalidParameter`: nothing is folded down or remixed to make a request fit.

## Required toolchain combinations

| Platform | Required CI toolchain | C++ library | Architectures |
| --- | --- | --- | --- |
| macOS | Apple Clang supplied by `macos-latest`, CMake 3.27 | libc++ | arm64 CI; x86_64 not currently a release gate |
| Windows | Visual Studio 2022 MSVC, CMake 3.27 | MSVC STL | x64 |
| Linux | GCC supplied by `ubuntu-latest`, CMake 3.27 | libstdc++ | x86_64 |

CMake 3.22 is the package minimum. The required compiler must provide C++20.
Toolchains outside this table may work but are not release-qualified until added
to required CI.

## Documented installed targets

The machine-readable manifest is installed at `share/orpheus/installed-targets.json`;
Treefall package discovery provides the same physical targets under the
`Treefall::` namespace. Stable targets for supported host-neutral
scenarios are:

- `Orpheus::core` / `Treefall::core`
- `Orpheus::diagnostics` / `Treefall::diagnostics`
- `Orpheus::audio_utils` / `Treefall::audio_utils`
- `Orpheus::audio_io` / `Treefall::audio_io`
- `Orpheus::audio_driver_manager` / `Treefall::audio_driver_manager`
- `Orpheus::routing` / `Treefall::routing`
- `Orpheus::transport` / `Treefall::transport`

Integrations discover `TreefallSDK`; the `OrpheusSDK` package configuration
remains supported. These names do not create a second binary graph.
Platform and optional targets appear only when their build feature and
dependencies are enabled. Consumers must not infer availability from the
operating system; they must test the CMake target or query the driver capability
API.

## Linux backend decision

ALSA, JACK, and PipeWire are distinct providers, not interchangeable labels for a
generic Linux backend. The SDK currently ships none of them and therefore claims
only host-neutral core/package support on Linux. The first provider must land
behind its own CMake target and capability identity, then pass the common device
conformance contract: truthful enumeration, selected-device open, negotiated
format/buffer reporting, callback lifecycle, xrun accounting, and a hardware-backed
acceptance artifact. Until all gates pass, the dummy driver is the only advertised
Linux audio driver.

## Hardware acceptance records

CoreAudio hardware acceptance is exercised on the maintained macOS workstation.
WASAPI has no passing real-device artifact in this repository yet. The manual
`wasapi-hardware-acceptance` workflow is the release gate; ordinary hosted
Windows CI is compile/package conformance only and cannot promote the backend.

## Known unavailable capabilities

- No Linux production device backend is shipped. ALSA, JACK, and PipeWire remain
  separate future capabilities; the SDK does not advertise a generic Linux driver.
- WASAPI shared-mode enumeration, requested-format negotiation, callback playback,
  and negotiated rate/buffer reporting are implemented and required to compile in
  Windows CI. Promotion from release candidate to Supported is blocked until the
  self-hosted real-device acceptance workflow publishes a passing artifact.
- WASAPI device wake records, the stream-position re-base after a starved buffer,
  render-thread scheduling and stream-progress reports are verified against the
  driver's test runtime only. They are unproven on physical hardware and do not
  change the backend's status.
- ASIO requires a separately supplied vendor SDK and is not part of release
  artifacts or required CI. It has fake-driver tests only and no real-device
  acceptance record.
- AAC decode on Windows is not release-supported (see "Audio file decode
  tiers"), and no AAC decoder exists on Linux.
- Plugin hosting, network audio, WASM/mobile, and device-specific control drivers
  are outside the current released core.

## References

[1] Microsoft, "AAC Decoder," Microsoft Learn. [Online]. Available:
https://learn.microsoft.com/en-us/windows/win32/medfound/aac-decoder.
Accessed: Dec. 11, 2026.

[2] Microsoft, "Media Feature Pack for Windows N," Microsoft Support.
[Online]. Available:
https://support.microsoft.com/en-us/windows/experience/platform-variants/media-feature-pack-for-windows-n.
Accessed: Dec. 11, 2026.

[3] Microsoft, "Desktop Experience Overview," Windows Server 2012 R2 and 2012,
Microsoft Learn. [Online]. Available:
https://learn.microsoft.com/en-us/previous-versions/windows/it-pro/windows-server-2012-r2-and-2012/dn609826(v=ws.11).
Accessed: Dec. 11, 2026.
