<!-- SPDX-License-Identifier: MIT -->

# Architecture Overview

**Document Version:** 2.1
**Last Updated:** December 3, 2026
**Status:** Authoritative

Treefall is a professional audio SDK built around a deterministic, host-neutral C++20 core library with optional adapter layers for different integration scenarios. Treefall names are the integration surface; “Orpheus” is the frozen physical identity of the libraries, executables and C++ namespace (see "Treefall compatibility boundary"). The architecture prioritizes offline-first operation, sample-accurate determinism, and broadcast-safe real-time processing.

The temporal-coherence requirements below are current policy. Older milestone
descriptions later in this document are historical architecture context, not
capability or release evidence; use installed headers and
[the support matrix](docs/SUPPORT_MATRIX.md) for current supported behavior.

---

## Table of Contents

- [Design Principles](#design-principles)
- [Temporal Coherence](#temporal-coherence)
- [System Architecture](#system-architecture)
- [Core Library](#core-library-src--include)
- [Shared App Packages](#shared-app-packages-packages)
- [Transport Controller](#transport-controller)
- [Applications](#applications-apps)
- [Adapters](#adapters-adapters)
- [Testing](#testing-tests--tools)
- [Threading Model](#threading-model)
- [Tooling](#tooling)
- [Future Architecture](#future-architecture)
- [Related Documentation](#related-documentation)

---

## Design Principles

The Treefall SDK is built on four non-negotiable principles:

1. **Offline-first** – No runtime network calls for core features. All essential functionality works without internet connectivity.

2. **Deterministic** – Same input produces the same output across runs for a given toolchain, libm and floating-point contraction setting. Sample-accurate timing, reproducible renders. Cross-platform bit identity is established only for the exact scenarios that assert one shared golden on every tested runner (the transport render-hash scenario and the installed-package offline render fixture), each for its own path; resampled, varispeed and other DSP paths that use libm may differ in the last bits between architectures.

3. **Host-neutral** – Core SDK works across REAPER, standalone apps, plugins, embedded systems without host-specific dependencies.

4. **Broadcast-safe** – 24/7 reliability with no allocations in audio threads, no blocking operations in real-time paths.

These principles guide all architectural decisions and feature implementations.

## Temporal Coherence

**Suite-wide release requirement, established 2026-09-10.** The SDK, ShmUI and
every child application must behave as one responsive physical instrument.
Temporal incoherence is a release blocker, not optional UI polish. This is an
acceptance requirement; it is not a claim that all existing paths are qualified.

- Preserve sample-accurate audio alignment, phase-coherent paths and uninterrupted
  realtime processing. Shared clocks do not erase differential filtering,
  resampling or processing delay. Declare and verify those delays.
- Reuse canonical integer sample time, `AudioProcessBlock` device/host timestamps
  and discontinuity, and directional `AudioLatencyBreakdown`. Correlate render,
  capture, audible output, observation and display time explicitly. Unknown
  clock/latency terms remain unknown; never manufacture zero latency.
- Carry freshness, measurement intervals and discontinuities across thread
  boundaries. Preserve interval peaks and ordered transport events while
  coalescing replaceable current state. No unread-slot overwrite or audio-thread
  backpressure is permitted.
- Counters, playheads, meters and control feedback must be coherent for their
  intended presentation frame. Immediate input feedback must not impersonate
  confirmed audio execution. Do not hide visual lateness by delaying audio.
- ShmUI owns shared presentation behavior; apps own their frame scheduling and
  view models. Avoid serial producer/component polling delays, cosmetic attack
  lag and duplicate ballistics. Keep intentional measurement windows distinct
  from unwanted presentation delay.
- Schedule by demand and deadlines: audio at its required cadence, visible motion
  at display cadence, static state on change, background analysis only as needed.
  Stop unused rendering/analysis work without disabling live input meters,
  accumulating stale telemetry, or disturbing transport event reconciliation.
  Never replace polling with callback-side locks, dispatch allocations or I/O.
- Qualify responsiveness and efficiency together: audio/phase invariants,
  observation age, frame deadlines, counter continuity, transient retention,
  CPU time, wakeups and sustained thermal behavior. Cover load, interaction,
  live-input idle, hidden/show, route changes and long-running operation.
  Percentile summaries cannot conceal worst-case hitches or stale state.

The SDK owns host-neutral timing evidence and bounded transfer; ShmUI and apps
must carry that evidence to actual presentation. Software timing checks do not
substitute for audible-to-photon hardware acceptance or prove universal zero
latency. Every observed coherence failure requires resolution before release
within the declared support envelope.

### Clock-domain integrity

Build on `AudioProcessBlock` and existing frame planners. Every timing
observation must identify its clock domain and timestamp reference point,
sample position and applicable rate, clock/route epoch, transport segment,
validity/discontinuity/uncertainty, observation sequence and measurement interval.
Device time advances during transport stop; transport may seek, loop or reverse.
Conversions are valid only within declared segments. Never compare unrelated
clocks or add output latency without knowing whether the timestamp includes it.

Delivered: `ITransportController::processAudioWithTimeReference()` takes a
`TransportTimeReference` copied from the callback's `AudioProcessBlock`
(device sample position, host time, discontinuity; zero means unavailable),
and the shipped examples forward it. The transport carries the reference on
the audio thread without allocation or locks and publishes it in
`RealtimeTelemetrySnapshot::clock` (schema version 4): the final rendered
block's device position and host time with separate validity flags, its frame
count, a saturating cumulative discontinuity count that acts as the clock epoch
across decimated callbacks and dropped snapshots, and a flag for a break since
the previous enqueued snapshot. Rendered audio is unchanged. The legacy
`processAudio()` entry point reports the reference unavailable.

Still open: the device and host clocks are only carried, never correlated with
each other, with `AudioLatencyBreakdown`, or with presentation time. The epoch
counts backend-reported discontinuities only; route changes, clip seeks and
loops, and transport segments do not advance it. `TimePoint` still carries no
rate, origin or epoch. Backend coverage differs, and so does the reference
point: CoreAudio supplies device position and host time when the HAL timestamp
is valid; the dummy driver supplies both; WASAPI supplies the stream position
(frames written since start) and, when the endpoint's device clock gives a
reading, the host time at which that clock reaches the block; the optional ASIO
backend supplies the driver's sample position when the driver marks it valid
and the host time of its buffer switch. ShmUI and child apps must still consume
these fields.

### Atomic observation publication

A reader receives immutable, internally consistent state, not a collection of
independently changing atomic fields. Plan each display frame for one target
presentation time using compatible observations from the same valid epoch.
Peak, RMS, loudness and counters retain their different measurement semantics;
coherence does not require an identical window for every instrument.
Project counters only through valid transport mappings; never predict meter
amplitudes or silently extrapolate through discontinuities.

| Information | Required delivery contract |
| --- | --- |
| Replaceable current state | Freshest coherent state, bounded reader work and explicit age. |
| Peak measurements | Extrema over declared intervals, with coverage gaps reported. |
| Transport outcomes | Ordered events, explicit loss detection and authoritative reconciliation. |
| Session log records | Event-time/cause/session correlation and explicit ordering/loss; writing time is not event time. |

Every retry loop and copy volume must have a bound. Stall consumers, overflow
queues and change routes concurrently; verify recovery without stale-state
replay, lost transients, unsafe overwrite or audio-thread backpressure.

### Independent signal-path and resource acceptance

Preserve existing sample-accurate locks. Verify differential delay, drift and
frequency-dependent phase across routing, DSP and resampling using impulses,
coherent multitone/sweep measurements, and null tests only where identical
outputs are expected. A scalar delay cannot correct arbitrary phase response;
a shared sample rate does not establish coherent summing.

Declare the supported hardware/workload envelope and enforce audio deadlines,
phase/alignment invariants, frame deadlines, maximum observation age, counter
continuity, transient retention, discontinuity recovery, CPU time, wakeups,
allocations and sustained thermal behavior. Hidden rendering stops; required
audio/event accounting continues. Low CPU obtained by sluggish presentation
fails acceptance.

### Session logging is a first-class temporal surface

Preserve event time, clock/route epoch, transport segment, sequence, session
identity and causality independently of collection/serialization/write time.
Correlate wall-clock display timestamps off the realtime path; wall-clock
adjustments must not reorder monotonic events. Do not infer a total causal
order across uncorrelated clocks. Report gaps, truncation and persistence
failures explicitly; a successful enqueue is not proof of durable storage.
Bound collection, queue capacity, batching and log-view updates. Serialization,
disk I/O and retention policy remain off the audio thread; app-owned logging
and log viewers must not compromise audio or presentation deadlines. Preserve
privacy/redaction boundaries.

Use **temporal coherence**, **clock-domain integrity**, and **atomic observation
publication** as precise terms. “Atomic time” is not an API name or an
instantaneous-behavior claim. Time defines the meaning of an observation; it is
not metadata that can be attached after its causal context has been discarded.

## Treefall compatibility boundary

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

### Deferred: physical rename

A physical rename would change the CMake project name, the native target and
library file names, the header directory (`include/treefall` as the real
tree with `include/orpheus` forwarding), the C++ namespace (`treefall` as the
real namespace) and the option prefix. It is deferred to an ABI 2.0
migration because three things are frozen or blocking in ABI 1.x:

- The six `orpheus_*` C exports, the `orpheus_*` C types and layouts, and the
  loader-visible `liborpheus_session`, `liborpheus_clipgrid` and
  `liborpheus_render` names are part of the C ABI 1.0 promise.
- A C++ namespace alias cannot be reopened. Consumers that declare their own
  code inside `namespace orpheus` would stop compiling if `orpheus` became
  an alias of `treefall`, so they must migrate first.
- C++ symbol names change, so every consumer rebuilds and no old binary can
  be mixed with a new one.

---

## System Architecture

Treefall is organized into distinct layers, each with clear responsibilities:

```mermaid
graph TD
    A[Applications] --> B[Adapters: REAPER, minhost]
    A --> D
    B --> D[Core SDK: Transport, Session, Audio I/O]
    D --> E[Platform: CoreAudio, WASAPI, libsndfile]

    style A fill:#4a9eff
    style B fill:#ffa94a
    style D fill:#ff4a9e
    style E fill:#4aff9e
```

**Layer Hierarchy:**

- **Core SDK** (`src/`, `include/`) – Minimal, deterministic primitives. No UI, no network, no host assumptions.
- **Adapters** (`adapters/`) – Optional, platform-specific integrations. Thin wrappers around core SDK.
- **In-tree demo** (`apps/juce-demo-host`) – JUCE demo host for integration experiments. Applications built on the SDK live in their own repositories.

---

## Core Library (`src/` + `include/`)

The core library provides deterministic audio session and transport management.

### Key Components

#### 1. Session Graph (`treefall::core::SessionGraph`)

In-memory representation of an audio project:

- **Tracks** – Ordered containers for musical events (Audio or MIDI)
- **Clips** – Named spans with trim points, fade settings, gain, loop state
- **Tempo** – BPM and time signature information
- **Metadata** – Session name, creation date, versioning

**Thread Safety:** Read-only from the audio thread. Mutations are single-owner on the
control thread and go through explicit transactions that roll back when the
transaction is destroyed; nested transactions are rejected.

**File:** `include/orpheus/session_graph.h`, `src/core/session/session_graph.cpp`

#### 2. Transport Controller (`treefall::ITransportController`)

Real-time audio playback engine:

- **Clip Playback** – Start, stop, pause clips with sample-accurate timing
- **Fade Processing** – Configurable fade IN/OUT with curve types (Linear, EqualPower, Exponential)
- **Loop Mode** – Sample-accurate restart at trim IN point
- **Gain Control** – Per-clip gain adjustment in decibels (-96dB to +12dB)
- **Metadata Persistence** – Trim/fade/gain/loop settings survive session reload

**Audio Thread Contract:**

- No allocations (pre-allocated lock-free structures)
- No locks (atomic operations only)
- No I/O (file reads handled during load, not playback)
- No blocking operations

**Files:** `include/orpheus/transport_controller.h`; `src/core/transport/transport_controller.cpp`
holds the realtime core (render path, command consumer, and every audited audio-thread
helper), `src/core/transport/transport_control.cpp` the control-thread mutations and
command producers, and `src/core/transport/transport_queries.cpp` the const queries and
snapshot readers.

#### 3. Audio File Reader (`treefall::IAudioFileReader`)

Decodes audio files for playback:

- **Supported Formats** – WAV, AIFF, FLAC via libsndfile
- **Memory Management** – Decoded off the audio thread; the callback reads an `IClipSource` view (whole file prepared in memory, or paged streaming), never an `IAudioFileReader`
- **Sample Rate** – Engine rate 48 kHz; sources at other rates are resampled off the audio thread by `ResamplingAudioFileReader` (polyphase)

**File:** `include/orpheus/audio_file_reader.h`, `src/core/audio_io/audio_file_reader.cpp`

#### 4. Audio Driver Interface (`treefall::IAudioDriver`)

Platform-agnostic audio I/O abstraction:

- **CoreAudio** (macOS) – Native low-latency driver
- **WASAPI** (Windows) – Implemented in `src/platform/audio_drivers/wasapi/`; source/fake-test capable, not release-supported
- **ALSA** (Linux) – Planned for v1.0
- **Dummy Driver** – For testing without hardware

**File:** `include/orpheus/audio_driver.h`, `src/platform/audio_drivers/` (CoreAudio, WASAPI; Dummy driver: `src/core/audio_io/dummy_audio_driver.cpp`)

#### 5. Session JSON (`treefall::core::session_json`)

Session serialization utilities:

- **Load/Save** – Human-readable JSON format for version control
- **Validation** – Structural validation on load
- **Filesystem Helpers** – Path resolution, filename generation

**File:** `include/orpheus/session_io.h` (namespace `treefall::core::session_json`), `src/core/session/json_io.cpp`

#### 6. ABI Negotiation (`treefall::AbiVersion`)

Version compatibility helpers:

- **Version Descriptors** – Major/minor/patch semantic versioning
- **Compatibility Checks** – Graceful degradation on version mismatch
- **Future-Proofing** – Enables plugin-host compatibility across releases

**File:** `include/orpheus/abi_version.h`

#### 7. Platform Primitives (2026-07-09)

Additive public surfaces from the hardening program; the tracked public headers
and support matrix are the active contract.

- **Clip sources** (`src/core/transport/clip_source.h`, internal) – prepared/
  streaming PCM views; the audio thread no longer reads files
- **Identity & time** (`identity.h`, `time_domain.h`, `media_model.h`) –
  stable IDs, sample-canonical time, media/launcher aggregates
- **Graph seam** (`audio_graph.h`) – neutral routing vocabulary + soundboard
  facade over the existing matrix
- **File writer** (`audio_file_writer.h`) – WAV/AIFF/FLAC encoding
- **Analysis facade** (`audio_analysis.h`) – FFT/STFT + LUFS/waveform wrappers
- **Capture plumbing** (`audio_input.h`) – lock-free input ring + stream contract

### Build Artifacts

- **`orpheus_core`** – Static library with session/transport primitives
- **`orpheus_transport`** – Real-time transport controller module
- **`orpheus_audio_io`** – Audio file reader/writer, capture ring, platform drivers

---

## Layers this repository does not contain

The SDK ships no UI components and no application packages. The former
`packages/` tree (a JUCE UI component package and an application-platform
helper package) and the former TypeScript driver packages are not part of
this repository. Applications own those layers.

---

## Transport Controller

The transport controller is the heart of real-time audio processing in Orpheus.

### Architecture

```
UI Thread                   Audio Thread
┌──────────────┐           ┌──────────────┐
│ startClip()  │──Atomic──>│ processAudio()│
│ stopClip()   │           │   - Read trim │
│ updateGain() │           │   - Apply gain│
│ setLoopMode()│           │   - Apply fade│
│              │           │   - Check loop│
└──────────────┘           └──────────────┘
     ▲                             │
     │                             │
     └─────────Callback────────────┘
           (onClipFinished, onClipLooped)
```

### Data Structures

#### ActiveClip (Audio Thread, Lock-Free)

```cpp
struct ActiveClip {
    int64_t currentSample;       // Audio-thread-owned position; not atomic
    double sourcePosition;       // Fractional source cursor for varispeed interpolation
    std::atomic<float> gainLinear;
    std::atomic<bool> loopEnabled;
    // The clip's IClipSource view is held by ClipPlaybackContext.
    // ... fade state, trim points
};
```

#### AudioFileEntry (Persistent Storage)

```cpp
struct AudioFileEntry {
    std::string filePath;
    uint64_t trimInSamples;
    uint64_t trimOutSamples;
    float fadeInSeconds;
    float fadeOutSeconds;
    FadeCurve fadeInCurve;
    FadeCurve fadeOutCurve;
    float gainDb;
    bool loopEnabled;
};
```

### Threading Model

See [Threading Model](#threading-model) section below for full details.

---

## Applications (`apps/`)

The `apps/` directory contains one in-tree development app, `apps/juce-demo-host/`, a JUCE demo host for SDK integration experiments (`TREEFALL_ENABLE_APP_JUCE_HOST=ON`). Production applications are external consumers that pin this SDK as a source submodule or use the installed package.

---

## Adapters (`adapters/`)

Adapters are thin CMake targets that integrate the core SDK into specific host environments.

### Minhost (`orpheus_minhost`)

Command-line interface for SDK operations:

**Features:**

- Load session JSON
- Render click tracks to WAV
- Offline render with deterministic output
- Transport simulation (beat ticks to stdout)

**Example Usage:**

```sh
./build/adapters/minhost/orpheus_minhost \
  --session tools/fixtures/solo_click.json \
  --render click.wav \
  --bars 2 \
  --bpm 100
```

**File:** `adapters/minhost/main.cpp`

### REAPER Adapter (`reaper_orpheus`) - Quarantined

**Status:** Quarantined pending SDK stabilization

The REAPER adapter builds a shared library that exports extension metadata for REAPER DAW integration. Currently isolated from active builds to simplify SDK development.

**File:** `adapters/reaper/` (quarantined)

---

## Testing (`tests/` + `tools/`)

Comprehensive test suite ensures correctness across platforms.

### Test Categories

#### 1. Unit Tests (GoogleTest)

- **ABI Smoke** (`tests/abi_smoke.cpp`) – Version negotiation, compatibility
- **Session Round-Trip** (`tests/session_roundtrip.cpp`) – JSON serialization
- **Transport Tests** (`tests/transport/`) – Clip playback, gain, loop, metadata
- **Routing Tests** (`tests/routing/`) – Gain smoother, routing matrix
- **Audio I/O Tests** (`tests/audio_io/`) – Driver integration, file reading

**Total:** 51+ tests (as of October 2025)

#### 2. Integration Tests

- **Multi-Clip Stress Test** (`tests/transport/multi_clip_stress_test.cpp`) – 16 simultaneous clips
- **Offline Render Fixture** (`tests/cmake/find_package/offline_render.cpp`) – Portable PCM golden for its own installed-package render path

#### 3. Conformance Tools

- **JSON Round-Trip** (`tools/conformance/json_roundtrip.cpp`) – Full-file comparison
- **Session Inspector** (`tools/cli/inspect_session`) – Human-readable session summary

### Test Infrastructure

- **AddressSanitizer** – Detects memory leaks, use-after-free, buffer overflows
- **UBSanitizer** – Detects undefined behavior (signed overflow, null deref, etc.)
- **ThreadSanitizer** – Detects race conditions (manual runs, not CI)
- **ctest** – Test orchestration and reporting

### Running Tests

```sh
# Full test suite
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build
ctest --test-dir build --output-on-failure

# Specific test
ctest --test-dir build -R clip_gain_test -VV

# With sanitizers (Debug builds only)
ASAN_OPTIONS=detect_leaks=1 ctest --test-dir build
```

---

## Threading Model

Treefall separates one nonreentrant audio consumer and one callback/message pump
from concurrent control producers. UI, MIDI, OSC, and automation threads may post
commands directly; registry-dependent preparation remains internally serialized
control/background work, not realtime work. SessionGraph and routing keep their
own threading contracts.

### Control and Message Threads

**Responsibilities:**

- User interaction (button clicks, keyboard shortcuts)
- File I/O (load audio files, save sessions)
- Metadata updates (trim points, fade settings, gain, loop)
- Driver communication (send commands, receive events)

**Allowed Operations:**

- Memory allocation (heap, stack)
- Blocking I/O (file reads, network calls)
- Lock acquisition (mutexes, condition variables)

**Forbidden Operations:**

- Direct audio buffer manipulation

### Audio Thread

**Responsibilities:**

- Audio callback processing (`processAudio()`)
- Read clip state (trim, gain, fade, loop)
- Apply audio processing (gain, fade)
- Advance playhead, check loop restart
- Post completion callbacks (via lock-free queue)

**Allowed Operations:**

- Read atomic values (clip state)
- Lock-free queue operations
- CPU-bound calculations (fade curves, gain conversion)

**Forbidden Operations (Broadcast-Safe Contract):**

- ❌ Memory allocation (`new`, `malloc`, `std::vector::push_back`)
- ❌ Locks (`std::mutex::lock()`, `std::condition_variable::wait()`)
- ❌ File I/O (`fread()`, `fwrite()`, `fopen()`)
- ❌ Network I/O (HTTP, WebSocket, TCP/UDP)
- ❌ System calls (blocking operations)

### Communication Patterns

**Concurrent Control Producers → Audio Thread:**

- Lock-free bounded MPSC command ingress for control calls from UI, MIDI, OSC,
  and automation. Successful publication order defines concurrent admission
  order; the audio consumer detaches a batch and processes it FIFO without
  allocation or blocking.
- Control-side source preparation may allocate, lock, and perform file I/O before
  publication. This preparation is never performed by the audio consumer.
- The ingress capacity is 255 usable nodes. Full-capacity and bounded-publication
  refusal return `NotReady` and are observable through ingress telemetry.

**Audio → UI Thread:**

- Lock-free SPSC event queue carrying POD `TransportEvent`s — no
  `std::function` on the audio thread. `processCallbacks()` translates events
  into `ITransportCallback` virtuals (`onClipStarted`, `onClipStopped`,
  `onClipLooped`, `onClipRestarted`, `onClipSeeked`, `onBufferUnderrun` and its
  classified companion `onClassifiedUnderrun`) on
  the host's UI thread (typically from a UI timer). This reverse-direction
  callback queue remains SPSC; it is distinct from the bounded MPSC command
  ingress described above.
- Queries (`getClipState`, `getClipPosition`, voice counts) read a
  coherent atomic voice snapshot published by the audio thread —
  lock-free for non-realtime readers.

### Verification

- **`tools/realtime_audit.py`** – static audit of audio-thread bodies (`ctest -R '^realtime_static_audit$'`)
- **`realtime_harness_test`** – runtime guard on the render path
- **AddressSanitizer** – Runtime detection of allocations in audio thread

---

## Tooling

### CMake Build System

**Superbuild** with fine-grained control:

```sh
# Minimal build (core + minhost)
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release

# With the JUCE demo host
cmake -S . -B build -DTREEFALL_ENABLE_APP_JUCE_HOST=ON

# Disable real-time audio (offline rendering only)
cmake -S . -B build -DTREEFALL_ENABLE_REALTIME=OFF
```

(Clip Composer is built from its own repository, not via an SDK CMake option.)

**Build Types:**

- **Debug** – Sanitizers enabled, assertions enabled, debug symbols
- **Release** – Optimizations enabled, assertions disabled, minimal symbols
- **RelWithDebInfo** – Optimizations + debug symbols (for profiling)

### Code Quality

- **clang-format** – Enforces code style (CI gate)
- **clang-tidy** – Static analysis (recommended, not CI gate)

### CI/CD Pipeline

**Unified Pipeline** (`.github/workflows/ci-pipeline.yml`):

- Matrix builds: 3 OS × 2 build types (ubuntu/windows/macos, Debug/Release)
- Sanitizers (ASan/UBSan) on Debug for ubuntu/macos
- C++ lint job: clang-format, Windows-include hygiene, binary-artifact
  rejection, docs-path validation

**Specialized Workflows:**

- **Release artifacts** (`.github/workflows/release-artifacts.yml`) – packages Linux x86_64 and macOS arm64 on a `v*` tag with checksums, SBOM and provenance
- **WASAPI hardware acceptance** (`.github/workflows/wasapi-hardware-acceptance.yml`) – manual real-device run on a self-hosted Windows runner

### Developer Scripts

- `scripts/check-determinism.sh` – verify bit-identical render output
- `scripts/generate-coverage.sh` – lcov coverage report
- `scripts/lint-cpp.sh` – clang-format dry run over `src` and `include`
- `scripts/validate-performance.js` – check `budgets.json` against the CTest deadline gate

---

## SDK Enhancements (November 2025)

**Added:** 2025-11-11
**Status:** Complete, production-ready
**Test Coverage:** 165+ new tests (98%+ pass rate)

Treefall SDK has been extended with six major features for professional workflows:

### 1. Routing Matrix Architecture

**Implementation:** Professional N×M audio routing inspired by Dante Controller, Calrec Argo, and Yamaha CL/QL consoles.

**Capabilities:**

- N×M routing: 64 channels → 16 groups → up to 64 outputs (`kRoutingMaxOutputs`)
- Solo-in-place across channels and groups
- Per-channel and per-group gain/pan/mute/solo controls
- Real-time metering (Peak/RMS/TruePeak/LUFS)
- Snapshot/preset system for instant recall
- Lock-free audio thread processing with gain smoothing (10ms ramps)

**API Layers:**

- `IRoutingMatrix` - Full professional routing matrix

**Files:** `include/orpheus/routing_matrix.h`

**Integration:** OCC Routing Panel, session JSON with `clipGroup` field per clip

---

### 2. Audio Device Management

**Implementation:** Runtime device enumeration, configuration, and hot-swap capabilities.

**Capabilities:**

- Device enumeration (all available output devices)
- Device hot-swap (graceful fade-out/fade-in, ~100ms dropout)
- Sample rate / buffer size configuration
- Device capability queries (channels, supported rates)
- Hot-plug event detection (USB interfaces)

**Platform Support:**

- ✅ macOS: Full CoreAudio support
- ⚠️ Windows: WASAPI shared-mode and an optional source-only ASIO output backend; neither is release-supported (see `docs/SUPPORT_MATRIX.md`)
- ⚠️ Linux: ALSA stubs (planned v1.1)

**Files:** `include/orpheus/audio_driver_manager.h`

**Integration:** OCC Audio Device Panel, preferences.json persistence

---

### 3. Performance Monitoring

**Implementation:** Real-time diagnostics for CPU usage, latency, and buffer underruns.

**Capabilities:**

- Real-time CPU usage (exponential moving average)
- Round-trip latency calculation (input + processing + output)
- Buffer underrun detection and counting
- Peak CPU tracking (worst-case profiling)
- Callback timing histogram (jitter profiling)
- Active clip count, total samples processed, uptime

**Query Overhead:** <100 CPU cycles, <1% audio thread overhead

**Files:** `include/orpheus/performance_monitor.h`

**Integration:** OCC Performance Monitor Panel, 30 Hz polling from UI thread

---

### 4. Waveform Pre-Processing

**Implementation:** Fast waveform data extraction for UI rendering.

**Capabilities:**

- Downsampled min/max peaks per pixel
- Multi-resolution LOD pyramid (zoom levels)
- Peak level calculation (for normalization)
- Background pre-computation (instant subsequent queries)
- Multi-channel support (stereo, 5.1, etc.)

**Performance:** 1-min WAV → 800px in ~10ms, 10-min WAV → 800px in ~80ms

**Files:** `include/orpheus/audio_file_reader_extended.h`

**Integration:** OCC Waveform Display, Edit Dialog zoom/pan

---

### 5. Scene/Preset System

**Implementation:** Lightweight preset snapshots for theater/broadcast workflows.

**Capabilities:**

- Lightweight snapshots (metadata only, no audio file copying)
- UUID-based scene identification
- JSON export/import for portability
- State restoration without audio file reloading
- Scene management (list, delete, clear)

**Memory:** ~1 KB per scene (metadata only)

**Files:** `include/orpheus/scene_manager.h`

**Integration:** OCC Scenes Menu, F1-F12 hotkeys for recall

---

### 6. Cue Points/Markers

**Implementation:** In-clip markers for complex show workflows.

**Capabilities:**

- Named cue points within clips (sample-accurate positions)
- Color-coded markers for UI rendering (RGBA)
- Seek-to-cue operations (jump to marker)
- Multiple cue points per clip (ordered by position)
- JSON serialization (included in ClipMetadata)

**Performance:** <0.1% CPU overhead per cue, sample-accurate seek

**Files:** `include/orpheus/transport_controller.h` (extended)

**Integration:** OCC Edit Dialog (Ctrl+M to add, click to seek)

---

### Performance Impact

**Memory Overhead:**

- Routing Matrix: ~8 KB per session
- Audio Device Manager: ~1 KB
- Performance Monitor: ~2 KB
- Waveform Processor: ~100 KB (cached)
- Scene Manager: ~1 KB per scene
- Cue Points: ~50 bytes per cue
- **Total:** ~10-15 KB per active session (excluding waveform cache)

**CPU Overhead:**

- <5% CPU with all features active (16 clips, 4 groups, metering enabled)

**Binary Size:**

- +600 KB (+21% from 2.8 MB → 3.4 MB)

---

## Future Architecture (Post v1.0)

### MIDI Control Surface Support

**Planned Features:**

- Device enumeration (MIDI input/output)
- MIDI Learn mode (click button, press key → bind)
- Note → clip trigger binding
- CC → parameter binding (gain, fade, etc.)

**Status:** Planned for OCC v1.0+

---

### Timecode Sync

**Planned Features:**

- LTC/MTC input parsing
- Transport lock to timecode
- Timecode display in UI

**Status:** Planned for OCC v2.0+

---

## Related Documentation

- [README.md](README.md) – Quick start guide and compatibility overview
- [SUPPORT_MATRIX.md](docs/SUPPORT_MATRIX.md) – active platform and capability posture
- [REALTIME_AUDIT.md](docs/REALTIME_AUDIT.md) – realtime safety audit and constraints

### Current Contracts

- Installed public headers and CMake package fixtures define the shipped API.

### Developer Tools

- [AGENTS.md](AGENTS.md) – repository development guide and workflow conventions

---

**Document Status:** Authoritative
**Maintained By:** SDK Core Team
**Next Review:** After v1.0.0 stable release
**Last Updated:** December 3, 2026
