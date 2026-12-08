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
| Windows | Visual Studio 2022 MSVC, CMake 3.27, vcpkg x64-windows | MSVC STL | x64 |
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
- ASIO requires a separately supplied vendor SDK and is not part of release
  artifacts or required CI. It has fake-driver tests only and no real-device
  acceptance record.
- Plugin hosting, network audio, WASM/mobile, and device-specific control drivers
  are outside the current released core.
