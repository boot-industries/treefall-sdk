<!-- SPDX-License-Identifier: MIT -->

# Treefall SDK

**Professional audio SDK for broadcast, live performance, and DAW applications**

**Treefall SDK** is a host-neutral C++20 audio SDK, formerly the **Orpheus SDK**.
Integrations use Treefall names (`TreefallSDK`, `Treefall::`, `<treefall/...>`,
`treefall::`). The Orpheus names remain supported and are described under
"Compatibility names" below; the earlier `chrislyons/orpheus-sdk` repository
slug still resolves.
Treefall provides deterministic session/transport control, sample-accurate clip
playback, and real-time audio infrastructure.

**Current version:** 0.9.5 (pre-1.0 SDK; stable C ABI 1.0). The authoritative
value is `project(orpheus VERSION ...)` in [`CMakeLists.txt`](CMakeLists.txt);
`tools/version_contract.py` synchronizes public claims and CI rejects drift.

## ⚡ Quick Start

**New to Treefall SDK?** Get up and running in under 5 minutes:

```bash
# Clone repository
git clone https://github.com/boot-industries/treefall-sdk.git
cd treefall-sdk

# Build SDK (Debug with AddressSanitizer)
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j8

# Run the configured SDK contracts
ctest --test-dir build --output-on-failure
```

**Required specialized gates.** `AGENTS.md` names three gates that a change to a
public contract or a realtime path must satisfy. The full `ctest` run above
executes all three as registered tests; run each on its own while iterating on
the surface it guards:

```sh
# Installed public-package consumer
ctest --test-dir build --output-on-failure -R '^cmake_find_package$'
```

```sh
# Strict in-repository realtime audit
ctest --test-dir build --output-on-failure -R '^realtime_static_audit$'
```

```sh
# Documentation links and removed paths
ctest --test-dir build --output-on-failure -R '^docs_path_audit$'
```

The CI `C++ Lint` job also runs the realtime audit and its unit tests as
standalone steps (`python3 tools/realtime_audit.py --root . --fail-known-debt`
and `python3 tests/realtime_audit_test.py`), so the gate does not depend on
the CTest registration succeeding. A new audio-thread function must gain a row
in the audit's target table in the same change.

**Prerequisites:**

- CMake 3.22+
- C++20 compiler: VS 2022 MSVC, Apple Clang with libc++, or GCC 11+
- libsndfile (audio file I/O): Homebrew, apt, or vcpkg package

**Next Steps:**

- **Review current contracts:** [`SUPPORT_MATRIX.md`](docs/SUPPORT_MATRIX.md) and
  [`REALTIME_AUDIT.md`](docs/REALTIME_AUDIT.md) define the active platform, capability,
  and realtime posture.
- **Historical qualification records:** ORP qualification and handoff records
  remain local provenance only and are intentionally not part of the public checkout.
- **View Changelog:** See [`CHANGELOG.md`](CHANGELOG.md)


## Compatibility names

Treefall is the name of every surface an integrator types: the `TreefallSDK`
CMake package, `Treefall::` targets, `<treefall/...>` headers, the `treefall`
C++ namespace, `TREEFALL_*` macros and build options, and the `treefall_*` C
entry points. Documentation and examples use these spellings.

Orpheus is the frozen technical identity underneath. The `OrpheusSDK` package,
`Orpheus::` targets, `<orpheus/...>` headers, the `orpheus` namespace,
`ORPHEUS_*` and `ORP_*` options and macros, the `orpheus_*` C exports, and the
`liborpheus_*` library and `orpheus_*` executable file names stay supported and
unchanged for every C ABI 1.x release. Both spellings resolve to the same
libraries, types, tables and state and may be mixed in one program. When a
build is given both spellings of an option, the `TREEFALL_` spelling wins.

This is the end state for ABI 1.x, not a transition: no Orpheus name is
deprecated and none has a removal date. Making Treefall the physical name of
the namespace, headers, targets and binaries is deferred to a future ABI 2.0
migration, which needs separate approval and a consumer migration path.

The C ABI remains version 1.0. An appended C++ virtual extension preserves
source compatibility for recompiled implementations, but every C++ consumer
and subclass must be rebuilt against the matching headers.

The checkout directory is local and need not match the product name. The root
CMake project remains `project(orpheus VERSION ...)`.

### C ABI 1.x compatibility contract and known limitation

The three C ABI function tables, `orpheus_session_api_v1`,
`orpheus_clipgrid_api_v1` and `orpheus_render_api_v1` (also spelled
`treefall_*_api_v1`), follow this contract for every ABI 1.x release:

- Tables are append-only within 1.x. Existing members never move, change type
  or disappear; a later minor version may add members only at the end of a
  table.
- Each `*_abi_v1(want_major, &got_major, &got_minor)` entry point returns its
  table only when `want_major` matches the library's major version, and
  otherwise returns null. It always reports the library's own major and minor
  through `got_major` and `got_minor`.
- Consumers must not assume a table is larger than the version they
  negotiated. Use a member added in minor version N only when `got_minor` is at
  least N.

**Known limitation:** ABI 1.x has no size handshake. The tables carry no size
field or reserved tail, and each table's leading `caps` member is a capability
bitmask, not a size. A consumer built against a newer header and linked to an
older library therefore cannot detect an extension from the table itself; the
negotiated `got_minor` is the only safeguard. The append-only rule is enforced
by review, not by the table layout. Adding a size field would change the 1.x
layout, so a sized handshake will be introduced only with the next major
version, ABI 2.0, together with migration guidance.

## Lightweight Integration Targets

For downstream integrations that only need diagnostics or audio utilities, link the
thin targets instead of the full session/transport stack:

```cmake
find_package(TreefallSDK CONFIG REQUIRED)
target_link_libraries(my_app PRIVATE Treefall::diagnostics Treefall::audio_utils)
```

- `Treefall::diagnostics` exposes
  `performance_monitor.h` and `loudness_meter.h`. Use
  `createStandalonePerformanceMonitor()` when no `SessionGraph` is involved.
  `latencyMs` is estimated callback-buffer duration, not measured route latency;
  use complete directional route data for measured terms. Metrics are independent
  aggregates. Peak reset takes effect on the next callback, not while idle.
- `Treefall::audio_utils` exposes file I/O and
  format-conversion helpers plus `trigger_voice.h`, the allocation-free one-shot
  voice utility used by host-owned sequencers and generated tracks.

## Session I/O and Stable Ownership

Link `Treefall::core` for `<treefall/session_io.h>`. The
`treefall::core::session_json` namespace provides parsing, serialization, save,
load, and recovery contracts. The former private `json_io.h` is not an installed
consumer header. Loading an unsupported future primary schema is a hard error,
not permission to recover an older backup; missing or corrupt primary documents
remain recoverable under the existing recovery API.

Session input and serialized output are limited to 64 MiB. JSON parsing also
defaults to depth 64, 1,000,000 value nodes, 1,024 members per object and 65,536
elements per array; `<treefall/json.hpp>` exposes `JsonParseLimits` for direct
parser callers. Exceeding a limit is an error, never truncation. Serialization
rejects documents outside the loader's limits before save replaces an existing
document. Parsing, serialization and transaction setup remain control-thread
work.

`SessionGraph` exposes stable `TrackId`/`ClipId` values and pointer-free
snapshots. Borrowed `Track*`, `Clip*`, and `CommittedClip::clip` are invalidated
by removal or graph rebuild/restore; re-resolve IDs after these operations
instead of retaining pointers. Transactions/snapshots exclude scene definitions
and runtime scene-trigger, marker, playlist and transport state. Application
undo and presentation policy remain host-owned. Issued IDs are not reused after
rollback or restore.

`SessionGraph::add_clips(track, specs)` constructs a batch with one revision,
returns the created clips in track order and rejects an invalid batch without
publishing partial edits. Transaction rollback restores the original beat
values and pending grid refresh without allocating in the rollback path.
Rebuild C++ SDK consumers against matching headers: the parser and transaction
storage changed; this does not change the stable C ABI 1.0 tables.

Invalid numeric conversions, duplicate JSON object keys, and clip assignments
to IDs absent from the session are rejected before publication/mutation.
Repeated valid assignments remain permitted. Scene recall validates clip
membership before changing playback/routing; historical dangling scenes are
rejected, not silently pruned.

Device-manager driver pointers are also borrowed, not leased. Coordinate their
use with route replacement/destruction; retaining a pointer after failed stop
does not prove the backend remains usable. The media worker cannot bound an
arbitrary blocked synchronous reader or its destructor join.

ABI logger and telemetry setters configure the module through which they are
called, not every module in the process. Resolve/set callbacks on each ABI DSO
that needs them; Orpheus and Treefall setter spellings share state within that
module. Static builds use final-link-unit scope. The shared session-handle
registry in the default shared ABI build is a separate ownership contract.

## CoreAudio Route Reliability

CoreAudio I/O selection is direction-specific. Input and output identifiers are
persistent HAL DeviceUID values; an empty identifier selects only that
direction's current system default.

```cpp
treefall::AudioDriverConfig audio;
audio.input_device_id = selectedInputUID;
audio.output_device_id = selectedOutputUID;
audio.num_inputs = 2;
audio.num_outputs = 2;

auto driver = treefall::createCoreAudioDriver();
if (driver->initialize(audio) == treefall::SessionGraphError::OK) {
  const auto io = driver->getTelemetry();
  // io.input_render_failures distinguishes capture failure from real silence.

  const auto start_error = driver->start(callback);
  if (start_error != treefall::SessionGraphError::OK) {
    const auto failed_io = driver->getTelemetry();
    if (failed_io.route_outcome == treefall::AudioRouteRuntimeOutcome::BackendFailure &&
        failed_io.route_backend_error != 0) {
      // failed_io.route_backend_error is the platform-native start status.
    }
    // Reinitialize explicitly after handling a terminal route outcome.
  }
}

Distinct CoreAudio endpoints use a driver-owned private aggregate. Unknown or
direction-incompatible UIDs fail with `InvalidParameter`; they never fall back
to another endpoint. During an active route, listeners close the render gate
and a control worker verifies the physical devices and format. A refused rate
restore, endpoint loss, or format change stops rendering; the driver never
silently changes an endpoint or rate.
See the tracked `ARCHITECTURE.md`, [`SUPPORT_MATRIX.md`](docs/SUPPORT_MATRIX.md),
and [`REALTIME_AUDIT.md`](docs/REALTIME_AUDIT.md) for active contracts and support
posture. The referenced route-compatibility handoff is a local ORP engineering
record, intentionally not linked from the public README.

Windows/WASAPI is not yet a release-supported backend. The implementation is
present, but hosted Windows package/ABI proof and a real-device acceptance
artifact remain required; see the [support posture in `AGENTS.md`](AGENTS.md#sources-of-truth).

---

## Table of Contents

- [Feature Highlights](#feature-highlights)
- [Core Capabilities](#core-capabilities)
- [Repository Layout](#repository-layout)
- [CoreAudio Route Reliability](#coreaudio-route-reliability)
- [Supported Platforms](#supported-platforms)
- [Getting Started](#getting-started)
  - [C++ Toolchain](#c-toolchain)
  - [Optional Targets](#optional-targets)
  - [Running Tests](#running-tests)
- [Demo Workflows](#demo-workflows)
  - [Standalone Demo Host](#standalone-demo-host)
  - [Render a Click Track](#render-a-click-track)
- [Applications Built on Treefall SDK](#applications-built-on-treefall-sdk)
- [Tooling & Quality](#tooling--quality)
- [Documentation](#documentation)
- [Contributing](#contributing)
- [License](#license)

## Feature Highlights

The SDK provides comprehensive clip playback control, metadata persistence, and professional workflow features:

### 🎚️ Gain Control API

```cpp
// Per-clip gain adjustment (-96 to +12 dB)
transport->updateClipGain(handle, -6.0f);  // Half amplitude
```

### 🔁 Loop Mode API

```cpp
// Seamless clip looping (no fade-out at boundary)
transport->setClipLoopMode(handle, true);
```

An enabled clip fade-in applies on the initial playthrough, including when loop
mode is enabled. Automatic loop wraps bypass both the initial fade-in and the
natural fade-out, preserving seamless boundaries. An explicit start/refire
begins a new initial playthrough under the selected voice policy. A zero
`fadeInSeconds` value disables the clip fade-in entirely. Operator-stop envelopes
remain independently controlled by `stopFadeOutSeconds` and `stopFadeOutCurve`.

### 💾 Persistent Metadata

Initial state for a replacement/unpublished transport can be installed with
`registerClipAudioWithMetadata(handle, path, metadata)`. Unlike
`updateClipMetadata()`, this control-thread operation commits the source and
complete playback metadata together without using the bounded render-command
queue; invalid metadata leaves the handle unregistered. It is intended for
initial configuration only. Active metadata changes should continue to use
`updateClipMetadata()` so the audio thread applies them atomically at a render
boundary.

The call follows the same handle contract as `registerClipAudio()`: the handle
must be non-zero and must not already be registered, and a handle that is
already registered returns `NotReady`. Metadata is validated against the
opened file, so the file's channel count and duration stay authoritative: a
`trimOutSamples` of `0` resolves to the file duration, and the supplied
speaker patch is validated against the file's channel count. The registered DSP
program is prepared per voice when the clip starts.

```cpp
// Batch update all clip settings (survives stop/start cycles)
ClipMetadata metadata;
metadata.trimInSamples = 1000;
metadata.gainDb = -6.0f;
metadata.loopEnabled = true;
transport->updateClipMetadata(handle, metadata);
```

Streaming clips share one decoder across their voices. The source keeps six
steady pages and four separate command-prime pages. Steady pages are budgeted
per distinct program shape (a cursor page plus the pages the voice's playback
program reads): voices on the same page that follow the same program share one
window (behind, current and four forward pages), and a Stop/refire overlap with
two independent cursors receives three steady pages per cursor (behind,
current, and forward). Read-ahead follows the playback program, so a segment
advance or loop wrap prefetches the next window start. Starts, restarts and
loop anchors pin the pages covering a voice's first render window, and
`prepareClipAudio()` pins that window for a playing clip. Audio reads retain
transient pins, while the worker consumes a coherent bounded cursor snapshot
and refills current pages before look-ahead. First-render primes and loop
anchors retain independent ownership.

This fixed cache is not an arbitrary-polyphony guarantee. More distinct shapes
reduce their windows; shapes beyond the six steady-page budget can miss.
Unavailable command-prime capacity returns `NotReady` (a start, restart or
anchor then falls back to a one-page prime); a render cache miss never decodes
synchronously. The resident frames of the block still render and fade out over
64 frames, the voice keeps its schedule and fades back in over 64 frames, and
every miss is reported through `onBufferUnderrun()`, `onClassifiedUnderrun()`
and the cumulative `underrun_count`.

Rebuild consumers with matching SDK headers/libraries when adopting this change:
streaming-source and internal voice layouts changed and `ITransportCallback`
gained an appended `onClassifiedUnderrun()` virtual; existing public signatures
and the stable C ABI 1.0 exports/layouts did not change.

### ⚡ Seamless Restart & Seek

```cpp
// Gap-free restart from IN point (sample-accurate)
transport->restartClip(handle);

// Sample-accurate seek for waveform scrubbing
transport->seekClip(handle, position);

// Click-free pause and resume: 10 ms declick, exact position held
transport->pauseClip(handle);
transport->resumeClip(handle);

// Driver swap at the same sample rate: change the output count, keep every voice
transport->setOutputChannelCount(64);
```

**See:** [`CHANGELOG.md`](CHANGELOG.md) for full release notes
**Current contracts:** See the public headers, [`SUPPORT_MATRIX.md`](docs/SUPPORT_MATRIX.md),
and [`REALTIME_AUDIT.md`](docs/REALTIME_AUDIT.md); release notes remain in
[`CHANGELOG.md`](CHANGELOG.md).

### Directional endpoint discovery and playback routing

`IAudioDriverManager::enumerateEndpointCapabilities()` returns persistent
backend device IDs, independent input/output channel descriptors, current
format facts, and the directional system-default flags. Use those IDs for
route selection; display names are not stable identifiers.

```cpp
auto manager = createAudioDriverManager();
for (const auto& endpoint : manager->enumerateEndpointCapabilities()) {
  if (endpoint.supports_output && endpoint.is_default_output) {
    auto driver = createCoreAudioDriver();
    AudioOutputRouteRequest route{
        .output_device_id = endpoint.device_id,
        .output_channel_map = {0, 1},
        .requested_sample_rate = 48000,
        .requested_buffer_size = 512,
    };
    if (driver->initializeAudioOutput(route) == SessionGraphError::OK) {
      // Start the playback-only driver with the application callback.
    }
  }
}
```

An empty `AudioOutputRouteRequest::output_device_id` follows the current
default output. A non-empty ID is strict: unsupported, unavailable, or
directionally incompatible IDs fail initialization rather than falling back.
`getAudioIoRouteState()` exposes the selected IDs, active physical route,
channel maps, actual format, latency terms, and a detail string. Poll it on a
control thread after an I/O failure; `InputUnavailable` and
`OutputUnavailable` identify a distinct failed duplex endpoint.

`setEndpointChangeCallback()` is notification-only. On CoreAudio and WASAPI it
runs on an internal control worker, never the realtime audio callback or the
system's property-listener or MMDevice notification thread. On Windows a burst
of notifications (unplugging one device raises several) becomes one callback
after a short quiet period. The callback may replace or unregister itself, or
destroy the manager. It must arrange application-thread re-enumeration and
must not perform realtime work.

On Windows an active render endpoint stays listed when the system refuses to
activate it (another application holds it, or its driver fails). Its channel
count and rate come from the endpoint's stored device format when that is
readable; otherwise the endpoint reports `FormatUnavailable` with no channels,
rates or buffer sizes instead of guessed values.


---

## Overview

The Treefall SDK provides deterministic session/transport control for professional audio applications. Built for broadcast and live performance with 24/7 reliability.

**Key Design Principles:**

1. **Host-neutral Core** – C++20 library works across DAWs, plugins, and standalone apps
2. **Real-time Safe** – Zero allocations on audio thread, lock-free command processing
3. **Sample-accurate** – ±0 sample tolerance for transport operations
4. **Deterministic** – Same input → same output for a given toolchain, libm and floating-point contraction setting. Cross-platform bit identity is established only for the exact scenarios that assert one shared golden on every tested runner (the transport render-hash scenario and the installed-package offline render fixture), each for its own path; resampled, varispeed and other DSP paths that use libm may differ in the last bits between architectures

## Core Capabilities

### Transport & Playback

- **Multi-clip transport** – Simultaneous clip playback (tested with 16 clips)
- **Gain control** – Per-clip gain adjustment (-96 to +12 dB)
- **Loop mode** – Seamless clip looping with boundary enforcement
- **Trim points** – Sample-accurate IN/OUT boundaries
- **Fade curves** – Linear, EqualPower, Exponential
- **Restart/Seek** – Gap-free position control (±0 samples)
- **Cue points** – In-clip markers with seek-to-cue

### Audio I/O

- **Audio file reader** – WAV/AIFF/FLAC via libsndfile. The
  `TREEFALL_SNDFILE_PROVIDER=Auto|SndFile|PkgConfig|None` CMake choice resolves
  one imported provider target; `None` builds dependency-free stubs and raw
  producer paths never enter installed exports.
- **Platform drivers** – CoreAudio (supported), Dummy (supported); WASAPI, the
  optional source-only ASIO output backend (separately supplied vendor SDK,
  fake-driver tests only) and Linux device backends are not yet release-supported
- **Offline render-to-disk** – Call public transport `processAudio` synchronously,
  then interleave/write after each call returns. The
  [installed offline recipe](examples/offline_renderer/README.md) uses no device,
  sleeps, or callback-time file I/O.
- **Codec preflight** – Query SDK format policy and exact writer tuples before
  allocating media objects; separately probe actual file headers on a background thread.
- **Dummy driver** – Timed device-loop simulation for testing, not the offline seam.
- **Device selection** – Direction-specific stable input/output IDs; persistent
  CoreAudio DeviceUIDs and owned duplex aggregates
- **Capture and rate diagnostics** – Factory-visible saturating input-render
  failure telemetry plus runtime nominal-rate recovery/reinitialization
  outcomes

### Routing & Mixing

- **Routing matrix** – Professional N×M routing with aggregate and logical
  lane metering, and bounded schema-4 telemetry
- **Multi-channel** – Routing to up to 64 output channels (`kRoutingMaxOutputs`)
- **Clip groups** – Each clip carries a `routingGroup` (`TransportConfig::numGroups`,
  four by default); a group takes an output bus (`setGroupOutputBus()`), stops
  together (`stopAllInGroup()`) and supports choke starts
  (`startClipWithGroupChoke()`)

### Performance & Diagnostics

- **Performance monitoring** – Real-time CPU/latency/underrun tracking
- **Routing-level metering** – Sample/RMS/SDK true-peak lanes plus the
  retained legacy routing LUFS proxy; standalone K-weighted loudness analysis
  is a separate control/offline facility
- **Callback timing histogram** – Opt-in jitter profiling; disabled by default
  (`TREEFALL_ENABLE_AUDIO_CALLBACK_TIMING=OFF`) and active only with an attached
  performance monitor
- **Bounded realtime telemetry** – Decimated transport/routing/diagnostic
  snapshots for message-thread consumers

### Workflow Management

- **Scene/Preset system** – Lightweight snapshot management
- **Session JSON** – Human-readable format with metadata persistence
- **Metadata persistence** – Clip settings survive stop/start cycles
- **Stable session transactions** – Stable-ID edits, rollback, revisioned change sets, and pointer-free snapshots
- **Media integrity and recovery** – Versioned SHA-256 fingerprints, explicit resolution states, atomic save, and schema migration

### Developer Tools

- **Session graphs** – Tempo maps, clip grids, metadata storage
- **ABI negotiation** – Deterministic host/plugin compatibility
- **Click-track rendering** – Via minhost CLI adapter
- **Comprehensive tests** – GoogleTest suites run under AddressSanitizer and UBSan in CI

## Repository Layout

```
├── adapters/           # Host integrations (minhost CLI, REAPER extension)
├── apps/               # In-tree demo (juce-demo-host)
├── cmake/              # CMake helper modules and compiler policies
├── docs/               # Support matrix and realtime audit
├── include/            # Public C++ headers (install these with your app)
├── src/                # Core library implementation (C++20)
│   ├── core/           # Transport, routing, audio I/O, session
│   └── platform/       # Platform-specific drivers (CoreAudio, WASAPI, ASIO)
├── tests/              # GoogleTest unit tests (270+ tests, sanitizer-clean)
└── CHANGELOG.md        # Release notes and version history
```

**Package status (one authoritative sentence each):**

- ShmUI is a separate private source tree. Its native consumers supply JUCE and
  add ShmUI's `juce/` subdirectory directly; the Treefall SDK neither builds nor
  exports ShmUI.
- The former **TypeScript** packages (`@orpheus/engine-*`, `@orpheus/client`,
  `@orpheus/shmui`) are **archived** as part of the C++ SDK focus; they are not
  part of this repository.

## Supported Platforms

The host-neutral core, Dummy driver, installed package, and conformance fixtures
are required on macOS, Windows, and Linux. Device backend support is narrower:
CoreAudio is supported on macOS; WASAPI is not yet a supported release backend;
and ALSA, JACK, and PipeWire are not implemented. For exact compiler,
architecture, backend, and unavailable-capability status, see
[the support posture in `AGENTS.md`](AGENTS.md#sources-of-truth).
Planned backends are not shipped capabilities.

## Getting Started

### C++ Toolchain

1. Install the prerequisites:
   - CMake 3.22+
   - A C++20-capable compiler (MSVC 2019+, Clang 13+, or GCC 11+)
   - Ninja or Make (optional, for faster incremental builds)
2. Configure, build, and test the core library:

   ```sh
   cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
   cmake --build build
   ctest --test-dir build --output-on-failure
   ```

   These commands build the SDK libraries and `orpheus_minhost` adapter and run
   the GoogleTest suite. `Treefall::core` is an interface target that links the
   component libraries, not an `orpheus_core` archive.
   The required specialized gates are the same three listed under
   "Required specialized gates" in the quick start above; run them after the
   full-suite pass.

### Linkage and app distribution

`TREEFALL_BUILD_ABI_DYNAMIC` defaults to `ON` and forces
`TREEFALL_BUILD_SHARED_CORE=ON`. For static SDK libraries, set both
`-DTREEFALL_BUILD_ABI_DYNAMIC=OFF` and `-DTREEFALL_BUILD_SHARED_CORE=OFF`. Set
both explicitly in a reused build directory:
disabling the first option does not clear a cached shared-core setting.

SDK linkage does not select the linkage of libsndfile or its codec dependencies.
`TREEFALL_SNDFILE_PROVIDER=None` disables audio-file I/O; it is not a
drop-in packaging alternative for apps that need file playback. An installed
SDK or a static SDK build does not make an application self-contained. For
distribution, inspect the final application's transitive runtime dependencies
and package them as needed. On macOS, verify install names, runtime search
paths and launch on a machine without the build tree or development packages.

### Optional Targets

Additional components are disabled unless explicitly requested during
configuration:

- **Real-time audio infrastructure** (M2 modules, enabled by default):

  ```sh
  # Required for the public transport-to-disk offline recipe as well as playback
  cmake -S . -B build -DTREEFALL_ENABLE_REALTIME=ON
  ```

  Includes:
  - `Treefall::transport` – Lock-free transport controller for clip playback
  - `Treefall::audio_utils` – Audio analysis and file I/O (file I/O requires libsndfile)
  - `Treefall::audio_io` – Host-neutral audio I/O and Dummy driver

  **Install libsndfile:** `brew install libsndfile` (macOS) or `vcpkg install libsndfile` (Windows)

- **JUCE demo application** – build an interactive host for session inspection:

  ```sh
  cmake -S . -B build -DTREEFALL_ENABLE_APP_JUCE_HOST=ON
  cmake --build build --target orpheus_demo_host_app
  ```

- **Host integrations** – toggle adapters with the documented CMake cache
  entries in the top-level `CMakeLists.txt`.

### Running Tests

Run all tests with detailed output:

```bash
# All tests (270+ tests, core unit suite ~2 seconds)
ctest --test-dir build --output-on-failure

# Specific test suite
./build/tests/transport/clip_gain_test        # Gain control tests
./build/tests/transport/clip_loop_test        # Loop mode tests
./build/tests/transport/clip_metadata_test    # Metadata persistence tests

# 16-clip stress test (60 seconds runtime)
./build/tests/transport/multi_clip_stress_test
```

**Test Coverage:**

- **Gain control:** 11/11 tests passing
- **Loop mode:** 11/11 tests passing
- **Metadata persistence:** 10/10 tests passing
- **Integration:** 16-clip stress test (60s, no memory leaks)

## Demo Workflows

### Standalone Demo Host

`OrpheusDemoHost` links the canonical C++ core and owns one session graph:

1. **File → Open Session…** – load a session JSON file.
2. **Session → Trigger ClipGrid Scene** – commit the graph's clip grid.
3. **Session → Render WAV Stems…** – write deterministic synthetic stems to disk.

The executable (`OrpheusDemoHost` plus the platform extension) is emitted inside
your build directory.
The demo, minhost, and REAPER adapter remain source-tree integrations, not
installed-prefix consumers: private render/OTIO integration helpers still
belong to those optional hosts. Public session I/O does not promote their whole
integration boundary.

### Render a Click Track

Save a click override as `click-spec.json`:

```json
{"tempo_bpm": 100, "bars": 2}
```

Then use minhost's render command:

```sh
./build/adapters/minhost/orpheus_minhost render-click \
  --session tools/fixtures/solo_click.json \
  --spec click-spec.json \
  --out click.wav
```

Use the `simulate-transport` command for a transport simulation instead of
writing audio. Each command exposes its supported options with `--help`.

## Tooling & Quality

- **Sanitizers** – AddressSanitizer and UBSan are enabled automatically for
  Debug builds on non-MSVC toolchains.
- **Formatting & linting** – GitHub Actions runs `clang-format` against the C++
  sources. A project-wide `.clang-tidy` configuration is available for
  local static analysis, but it is not currently a required CI gate.
- **Continuous Integration** – GitHub Actions builds and tests the C++ targets
  on Linux, macOS, and Windows, verifies sanitizer builds, and checks for
  accidentally committed binary artifacts.

To experiment with `clang-tidy` locally, configure a build with
`-DCMAKE_EXPORT_COMPILE_COMMANDS=ON` and invoke `clang-tidy -p build` (or the
LLVM `run-clang-tidy.py` helper) on the files you want to inspect.

## Applications Built on Treefall SDK

Applications consume the SDK as a pinned source submodule or as the installed
`TreefallSDK` package. They are separate products with their own repositories,
user interfaces and persistence; none of their code lives here. The in-tree
`apps/juce-demo-host` is a demo for SDK integration experiments only.

---

## Documentation

- Integration guides: <https://docs.treefall.dev/>
- [`ARCHITECTURE.md`](ARCHITECTURE.md) – design and threading model.
- [`docs/SUPPORT_MATRIX.md`](docs/SUPPORT_MATRIX.md) – supported platforms, backends and installed targets.
- [`docs/REALTIME_AUDIT.md`](docs/REALTIME_AUDIT.md) – realtime rules and evidence.
- [`CHANGELOG.md`](CHANGELOG.md) – release notes and migration guidance.
- [`ROADMAP.md`](ROADMAP.md) – delivered scope and open work.
- [`AGENTS.md`](AGENTS.md) – contributor and coding-assistant rules.

## Contributing

Issues and pull requests are welcome. Please discuss substantial changes in an
issue before opening a PR so design goals remain aligned. Follow the existing
code style (`.clang-format`, `.clang-tidy`) and ensure `ctest` passes locally before submitting.

## License

This project is released under the [MIT License](LICENSE).
