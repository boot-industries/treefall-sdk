---
description: Realtime callback rules, repository boundaries and publication rules for every agent and subagent in the Treefall SDK.
alwaysApply: true
---

<!-- SPDX-License-Identifier: MIT -->

# Treefall SDK hard rules

## Realtime callbacks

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

## Boundaries

- Do not modify application repositories, SDK pins, or application CI as part of an
  SDK task unless that repository is explicitly in scope.
- The Treefall SDK is a public-only SDK with zero dependencies on UI libraries, JUCE,
  or private credentials.
- Do not add UI component sources, mirrored packages, UI target facades, or JUCE
  UI dependencies to the SDK repository.
- The optional demo host in `apps/juce-demo-host` (off by default) is the only
  JUCE user.
- Never promote a planned or merely compiled backend to supported status without
  the evidence required by `docs/SUPPORT_MATRIX.md`. In particular, the merged
  WASAPI implementation is not release-supported until hosted Windows package/ABI
  checks and a real-device acceptance record pass.
- Never track a vendor SDK file here.

## This repository is public

- Never track `docs/ORP` or `docs/TRF` in any case (file, directory or symlink), or anything
  under `.claude/` or `.codex/` here; `tools/docs_path_audit.py` fails the build
  if they are tracked.
- Keep private repository names, host names, absolute home paths, and unpublished
  commit SHAs out of tracked files, `AGENTS.md` and `.agents/` included.
- Private records must not be linked, quoted or cited by number in tracked files,
  code comments and test names included.
