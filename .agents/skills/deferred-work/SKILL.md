---
name: deferred-work
description: Work that is deliberately deferred in the Treefall SDK, with the proof each item needs before it reopens - backend and AAC promotion, clock correlation, physical rename, stable release. Use before starting or closing any of these.
---

<!-- SPDX-License-Identifier: MIT -->

# Deferred work

Do not silently implement or mark these complete:

- Stable (1.0) promotion remains gated on external acceptance records. A
  development snapshot is not a release claim.
- Windows/WASAPI support promotion remains gated on the evidence listed in
  `docs/SUPPORT_MATRIX.md`.
- Clock-domain correlation beyond the delivered plumbing. The transport carries
  the backend's device sample position, host time and discontinuity into
  telemetry schema 4, and since 0.9.6 WASAPI and the optional ASIO backend
  supply both. Still open: correlating the device
  and host clocks with `AudioLatencyBreakdown` and presentation time, a
  rate/origin/epoch on `TimePoint`, one reference point across backends, and
  consumer adoption of `processAudioWithTimeReference`. Owner and target
  release are to be assigned by the repository owner; `ARCHITECTURE.md`
  §Temporal Coherence states exactly what is delivered.
- ASIO support promotion. The backend is optional and source-only
  (`TREEFALL_ENABLE_ASIO`, a separately supplied vendor SDK), covered by
  fake-driver tests only. Promotion needs a real-device acceptance record, and
  distributing a build that includes it needs the integrator's own licence
  with the SDK's vendor.
- Windows AAC support promotion. AAC decodes through the Media Foundation
  decoder and passes on the hosted Windows Server CI image, but the tier stays
  below Supported until a Windows 10 or 11 desktop PC passes the procedure in
  `docs/DECODE_ACCEPTANCE.md`. Linux has no AAC decoder.
- Bluetooth input on macOS: parked until real Bluetooth hardware is available to
  verify it. Not a current priority.
- Physical Treefall rename (CMake project, native targets and library files,
  `include/treefall` as the physical header tree, `namespace treefall` as the
  physical namespace, `TREEFALL_` as the physical option prefix): deferred to an
  ABI 2.0 migration. Prerequisites: consumers no longer open `namespace orpheus`,
  and a separately approved migration plan. `ARCHITECTURE.md` §Treefall
  compatibility boundary states the end state for ABI 1.x.

Reopen any of these only with an explicit task and the stated prerequisite
proof.
