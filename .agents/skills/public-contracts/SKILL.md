---
name: public-contracts
description: Sources of truth, public API, package and ABI compatibility rules, and session and media invariants of the Treefall SDK. Use before changing an installed header, CMake target or option, C ABI, session schema, or public documentation.
---

<!-- SPDX-License-Identifier: MIT -->

# Public contracts

## Sources of truth

- Source version: `project(orpheus VERSION ...)` in `CMakeLists.txt`. After a bump,
  `python3 tools/version_contract.py --sync` updates the public claims.
- The stable C ABI is 1.0. The root CMake project
  remains technically named `orpheus`; Treefall is the active product identity.
- Compatibility package/configuration names: `TreefallSDK` and `OrpheusSDK`;
  both resolve the same physical target graph.
- Platform/backend support: `docs/SUPPORT_MATRIX.md`.
- Installed target manifest: generated package metadata and the clean-prefix
  fixture under `tests/cmake/find_package/`.
- Realtime constraints: `docs/REALTIME_AUDIT.md` and
  `tools/realtime_audit.py`.
- Public API: installed headers under `include/orpheus/`.

Current downstream-facing SDK contracts are the installed public headers,
`README.md`, `ARCHITECTURE.md`, and `docs/SUPPORT_MATRIX.md`. Private engineering
records are not public documentation links or build inputs.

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

## UI boundary

Applications supply their own UI component library and presentation layer. What
must stay out of this repository is in
[the hard rules](../../rules/realtime-and-boundaries.md).

## Documentation

- Public contract changes update headers, package fixtures, and migration
  guidance.
- External factual claims in documentation require IEEE-style citations.
