<!-- SPDX-License-Identifier: MIT -->

# Treefall SDK Agent Guide

This file applies to the entire repository. It records repository-specific
engineering and verification rules for automated contributors. Human-facing
product and integration guidance remains in `README.md` and `docs/`.

## Mission and boundaries

Treefall is the public product identity for this host-neutral C++20 audio SDK.
The repository, native target names, executable names, and canonical `orpheus`
C++ namespace remain technical compatibility identities. Optimize for
deterministic behavior, realtime safety, installed-package usability, and
truthful capability reporting. Documentation, examples and new code samples use
Treefall spellings.

- SDK core owns reusable transport, routing, media, session, audio I/O,
  diagnostics, and host-neutral workflow contracts.
- Child applications own presentation, UI view models, analyzer histories,
  plugin/editor state, persistence policy, musical scheduling, and interaction
  rules.
- Do not modify child-app repositories, SDK pins, or child-app CI as part of an
  SDK task unless that repository is explicitly in scope.
- Model downstream requirements with SDK-owned fixtures. Do not add app-specific
  policy to core to make a fixture pass.

## Suite temporal coherence

`ARCHITECTURE.md` §Temporal Coherence is a release requirement for the SDK,
ShmUI and every child app. Preserve phase/sample integrity and realtime safety
while eliminating stale meters, counter stutter and delayed interaction.
Reuse existing sample/host timestamps and latency validity; do not create a
competing clock. Carry freshness and discontinuities through bounded transfers.
Demand-driven work must reduce wakeups/CPU without reducing live responsiveness.
Verify worst-case timing and resource behavior under load, not just average FPS.
Known time-coherence failures block release; policy adoption is not proof that
the current implementation meets the requirement.

Current downstream-facing SDK contracts are the installed public headers,
`README.md`, `ARCHITECTURE.md`, and `docs/SUPPORT_MATRIX.md`. Historical
completion and child-team handoff records (including the FourTrack handoffs)
are ignored local provenance that keeps its original identifiers and claims;
they are not public documentation links or build inputs.

## Sources of truth

- Current source version: SDK 0.9.7 with stable C ABI 1.0. The root CMake project
  remains technically named `orpheus`; Treefall is the active product identity.
- Compatibility package/configuration names: `TreefallSDK` and `OrpheusSDK`;
  both resolve the same physical target graph.
- Platform/backend support: `docs/SUPPORT_MATRIX.md`.
- Installed target manifest: generated package metadata and the clean-prefix
  fixture under `tests/cmake/find_package/`.
- Realtime constraints: `docs/REALTIME_AUDIT.md` and
  `tools/realtime_audit.py`.
- Public API: installed headers under `include/orpheus/`.
- Sprint completion and explicit deferrals: ORP143.

Never promote a planned or merely compiled backend to supported status without
the evidence required by the support matrix. In particular, the merged WASAPI
implementation is not release-supported until hosted Windows package/ABI checks
and a real-device acceptance record pass.

## Build and verification

Baseline local workflow:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug -DTREEFALL_ENABLE_REALTIME=ON
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

For a behavioral change, run the narrow test or executable that exercises the
changed path, then the relevant package/realtime gate. Before merging a broad SDK
change, run the full configured suite.

Required specialized gates:

```sh
# Installed public-package consumer
ctest --test-dir build --output-on-failure -R '^cmake_find_package$'

# Strict in-repository realtime audit
ctest --test-dir build --output-on-failure -R '^realtime_static_audit$'

# Documentation links and removed paths
ctest --test-dir build --output-on-failure -R '^docs_path_audit$'
```

CI (`.github/workflows/ci-pipeline.yml`) also blocks on these checks; run the
ones your change touches before pushing:

- Formatting: `clang-format-14 --dry-run --Werror` over every `*.cpp`, `*.h`,
  and `*.hpp` under `src` and `include`. Newer local clang-format releases
  disagree with 14: do not write brace-only scopes such as
  `{ std::lock_guard g(m); }` (use `m.lock(); m.unlock();`), and wrap long
  declarations by hand within the 100-column limit the way 14 does. Without a
  system package, `uv tool install clang-format==14.0.6` provides version 14.
- Windows (job `cpp-build-test-windows`): real MSVC 2022 with `/W4 /WX
  /permissive-`, Debug and Release, then plain `ctest` on a runner with no
  audio device. A cross-build with clang-cl does not see MSVC-only warnings
  (narrowing conversions, unreferenced parameters, unreachable code), and a
  test that needs an endpoint or a vendor driver must skip cleanly there.
- Version contract: `python3 tools/version_contract.py --check`.
- Linux TSan (job `linux-tsan`): Debug with `-fsanitize=thread`; it builds and
  runs only the focused targets named in the workflow, with
  `TSAN_OPTIONS=halt_on_error=1:exitcode=66 ORP_SANITIZED_BUILD=1` and
  `ctest -j 1 --timeout 300`. Reproduce it for changes to ingress, voice state,
  telemetry or streaming.
- GCC rejects a direct `std::atomic_thread_fence` under `-fsanitize=thread`
  (`-Wtsan` with `-Werror`). Use the helpers in
  `src/core/common/seqlock_fence.h` instead of calling the fence directly.

Tests give every scratch file a per-process unique path through
`tests/support/unique_temp_dir.hpp`, so `ctest -j` is safe, even with two
checkouts testing at once. That stays true only while tests use the helper
and never write a fixed name under the temp directory.

The performance gate is not run by CI. Run it in a Release tree on an idle
machine:

```sh
cmake --preset sdk-release
cmake --build --preset sdk-release
ctest --test-dir build-sdk-release --output-on-failure -R '^realtime_render_deadline_distribution$'
python3 tools/validate_performance.py --build-dir=build-sdk-release --config=Release
```

`validate_performance.py` accepts only the `--option=value` form. A
space-separated value is ignored, and the script falls back to its defaults
(`build`, `Release`).

Release artifacts: `release-artifacts.yml` packages Linux x86_64 and macOS
arm64 on a `v*` tag; the GitHub release is created by hand from those artifacts.

Use sanitizer, TSan, deterministic render-hash, and hardware tests when the
changed surface requires them. Do not substitute macOS or Dummy-driver results
for Windows or real-device evidence.

## Public API and package rules

- Public contracts live in `include/orpheus/`; private headers under `src/` must
  not be required by consumers.
- Every public capability needs an installed clean-prefix compile/link/run
  fixture that links the documented targets and runs under both `TreefallSDK`
  and `OrpheusSDK` discovery.
- Run symbol/reference analysis before changing an exported C++ interface.
- Append new virtual methods when a virtual extension is unavoidable; do not
  insert them among existing vtable entries.
- Decorate Windows-visible public symbols with the repository export macro.
- Use stable IDs and `TimePoint`/`TimeRange` across persistence and cross-thread
  boundaries. Do not expose raw graph pointers in snapshots.
- Make success, invalid input, unavailable capability, capacity refusal, and
  runtime failure distinguishable.
- Prefer a clean cutover: migrate every in-repository caller and remove obsolete
  paths rather than leaving aliases or shims.

Treefall compatibility rules:

- New integrations may use `Treefall::` targets, `include/treefall/...`
  forwarding headers, and the `treefall` namespace alias. Existing `Orpheus::`
  targets, `include/orpheus/...` headers, and `orpheus` code remain supported.
- `TREEFALL_*` macros/types and `treefall_*` C wrappers are additive over the
  stable C ABI 1.0 tables and layouts. Keep all old C exports indefinitely
  during ABI 1.0.
- An appended C++ virtual method is source-compatible only after rebuilding
  consumers and subclasses with the matching headers. It is not safe to call
  through an old prebuilt C++ subclass. Legacy removal requires a separately
  approved major migration; do not invent a deprecation deadline.
- Naming end state for ABI 1.x: Treefall is the integration surface (package,
  targets, headers, namespace, macros, build options, C entry points) and
  Orpheus is the frozen physical identity. Every public build option has a
  `TREEFALL_` spelling in `cmake/TreefallOptions.cmake`; add new options to that
  table. Public documentation and examples use Treefall spellings only.

## Realtime rules

Audio callbacks must not allocate, lock, perform file/network I/O, log, own
callbacks through allocating wrappers, or execute unbounded work.

- Preallocate on the control thread.
- Use fixed-capacity queues/rings with explicit overflow outcomes.
- Keep callback work deterministic and bounded for every public block size.
- Use atomic publication or a proven SPSC contract for cross-thread state; never
  create a data race with plain-struct overwrite.
- Cache media before callback use. A streaming miss emits silence plus an
  observable underrun and never performs synchronous file I/O.
- Keep canonical time as integer samples. Seconds, beats, and timecode are
  derived views.
- Realtime telemetry is a bounded transport/routing/diagnostic bridge, not an
  analyzer framework. Drain it on the message thread.

## Session, media, and workflow invariants

- Media identity is a versioned fingerprint, not a path.
- Hashing, verification, session serialization, migration, and recovery occur
  off the audio thread.
- Preserve the last valid session document across failed or interrupted saves.
- Unsupported future schemas must remain distinguishable from recoverable
  corruption.
- `SessionGraph` transactions coalesce one logical edit into one revision,
  rollback on destruction, reject nesting, and restore ID allocator watermarks.
- Application undo stacks and presentation state stay outside the graph.

## ShmUI private source boundary

ShmUI is an independent private component library (SHM028/SHM029). It is
consumed directly by child applications (`freqfinder`,
`fourtrack`, `clip-composer`) via direct source trees, generated token
artifacts, or application-level submodules.

- The Treefall SDK is a public-only SDK with zero dependencies on ShmUI, JUCE,
  or private credentials.
- Do not add ShmUI source files, mirrored packages, or JUCE UI dependencies to
  the SDK repository.
- Do not re-add `Orpheus::shmui_juce` or `Treefall::shmui_juce` target facades or
  compatibility shims.

## Tests and documentation

Tests must defend observable behavior and fail on plausible regressions. Prefer
boundaries, invariants, transitions, overflow, ordering, deterministic output,
and real error paths over source-text or plumbing assertions.

- Match existing GoogleTest/CMake conventions.
- Keep fixtures deterministic and full-suite safe.
- Session schema changes must update both `tests/fixtures/session/` and
  `tools/fixtures/` golden sets.
- Public contract changes update headers, package fixtures, and migration
  guidance. ORP records live in the private companion docs repository (see
  "Private documentation trail") and must not be linked from public docs.
- External factual claims in documentation require IEEE-style citations.
- Do not claim verification that was not directly observed.

## Private documentation trail

This repository is public; the engineering record is not. This section applies
the workspace `companion` docs mode and overrides the workspace Documentation
section where they differ.

- ORP records, sprint/session reports and progress logs live in the private
  companion docs repository checked out beside this one. `docs/ORP` here is a
  gitignored symlink into it: pull before work, then commit and push there
  (`git -C docs/ORP ...`) before yielding. Pick new ORP numbers with the
  workspace `next-prefix.sh ORP`.
- Never track `docs/orp`, `docs/ORP` (file, directory or symlink), or anything
  under `.claude/` or `.codex/` here; `tools/docs_path_audit.py` fails the build
  if they are tracked.
- Public history is `CHANGELOG.md` and `docs/`. Keep private repository names,
  host names, absolute home paths, and unpublished commit SHAs out of tracked
  files.

## Deferred work

Do not silently implement or mark these complete:

- ORP170 candidate and stable promotion remain gated on the external acceptance
  records enumerated in ORP173; the observed development snapshot is not a
  release claim. The suite coordinator and its manifest live in the private
  companion repository, not here.
- Windows/WASAPI support promotion remains gated on the evidence in ORP143 §7.
- Clock-domain correlation beyond the delivered plumbing. The transport carries
  the backend's device sample position, host time and discontinuity into
  telemetry schema 4, and since 0.9.6 WASAPI and the optional ASIO backend
  supply both (owner approval 2026-12-07). Still open: correlating the device
  and host clocks with `AudioLatencyBreakdown` and presentation time, a
  rate/origin/epoch on `TimePoint`, one reference point across backends, and
  consumer adoption of `processAudioWithTimeReference`. Owner and target
  release are to be assigned by the repository owner; `ARCHITECTURE.md`
  §Temporal Coherence states exactly what is delivered.
- ASIO support promotion. The backend is optional and source-only
  (`TREEFALL_ENABLE_ASIO`, a separately supplied vendor SDK), covered by
  fake-driver tests only. Promotion needs a real-device acceptance record, and
  distributing a build that includes it needs the integrator's own licence
  with the SDK's vendor. Never track a vendor SDK file here.
- Windows AAC support promotion. AAC decodes through the Media Foundation
  decoder and passes on the hosted Windows Server CI image, but the tier stays
  below Supported until a Windows 10 or 11 desktop PC passes the procedure in
  `docs/DECODE_ACCEPTANCE.md`. Linux has no AAC decoder.
- Bluetooth directional-SRC candidate (PR #250): parked pending hardware
  re-acceptance; not a current priority.
- Physical Treefall rename (CMake project, native targets and library files,
  `include/treefall` as the physical header tree, `namespace treefall` as the
  physical namespace, `TREEFALL_` as the physical option prefix): deferred to an
  ABI 2.0 migration. Prerequisites: consumers no longer open `namespace orpheus`,
  and a separately approved migration plan. `ARCHITECTURE.md` §Treefall
  compatibility boundary states the end state for ABI 1.x.

Reopen any of these only with an explicit task and the stated prerequisite
proof.

## Git delivery

Use focused commits in the workspace format (`type(scope): imperative
description`). Keep the working tree clean, update documentation as part of
completion, and verify that the intended commit reached `origin/main` when the
task requires a mainline delivery.
