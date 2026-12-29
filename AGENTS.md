<!-- SPDX-License-Identifier: MIT -->

# Treefall SDK

Treefall is the public product identity for this host-neutral C++20 audio SDK. Optimize for deterministic behavior, realtime safety, installed-package usability, and truthful capability reporting.

**Prefix:** ORP (`docs/ORP/`) | **docs_mode:** companion

**Hard rules:** [.agents/rules/realtime-and-boundaries.md](.agents/rules/realtime-and-boundaries.md). Read them first if your harness does not load them.

## Build and verify

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug -DTREEFALL_ENABLE_REALTIME=ON
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

Required specialized gates:

```sh
# Installed public-package consumer
ctest --test-dir build --output-on-failure -R '^cmake_find_package$'

# Strict in-repository realtime audit
ctest --test-dir build --output-on-failure -R '^realtime_static_audit$'

# Documentation links and removed paths
ctest --test-dir build --output-on-failure -R '^docs_path_audit$'
```

## Boundaries

- SDK core owns reusable transport, routing, media, session, audio I/O, diagnostics, and host-neutral workflow contracts.
- Child applications own presentation, UI view models, analyzer histories, plugin/editor state, persistence policy, musical scheduling, and interaction rules.
- Model downstream requirements with SDK-owned fixtures. Do not add app-specific policy to core to make a fixture pass.
- The repository, native target names, executable names, and canonical `orpheus` C++ namespace remain technical compatibility identities. Documentation, examples and new code samples use Treefall spellings.

## Read before you act

| Task | Read |
|---|---|
| Write tests, choose checks, push, or reproduce a CI failure | `verification` skill |
| Change an installed header, target, option, C ABI, session schema or public doc | `public-contracts` skill |
| Promote a backend or AAC, correlate clocks, rename physically, release a stable version | `deferred-work` skill |
| Touch time, latency, meters, telemetry or logging | [ARCHITECTURE.md](ARCHITECTURE.md#temporal-coherence), section "Temporal Coherence"; a release requirement |
| Change an audio-thread path | [docs/REALTIME_AUDIT.md](docs/REALTIME_AUDIT.md) and `tools/realtime_audit.py` |
| State what a platform or backend supports | [docs/SUPPORT_MATRIX.md](docs/SUPPORT_MATRIX.md) |

Skills are in `.agents/skills/<name>/SKILL.md`.

## Docs and git

- This repository is public; the engineering record is not. This section applies the workspace `companion` docs mode and overrides the workspace Documentation section where they differ.
- ORP records, sprint/session reports and progress logs live in the private companion docs repository checked out beside this one. `docs/ORP` and `docs/TRF` here are gitignored symlinks into it: pull before work, then commit and push there (`git -C docs/ORP ...`) before yielding. Pick new ORP numbers with the workspace `next-prefix.sh ORP`.
- Public history is `CHANGELOG.md` and `docs/`; human-facing product and integration guidance is in `README.md` and `docs/`.
- Use focused commits (`type(scope): imperative description`). Update documentation as part of completion, and verify that the intended commit reached `origin/main` when the task requires a mainline delivery.
