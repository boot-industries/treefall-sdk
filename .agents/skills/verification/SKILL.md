---
name: verification
description: Test policy, CI gates, sanitizer, Windows and performance checks, and release packaging for the Treefall SDK. Use before writing tests, choosing which checks to run, pushing, or reproducing a CI failure.
---

<!-- SPDX-License-Identifier: MIT -->

# Verification

The baseline build and the three required gates are in
[AGENTS.md](../../../AGENTS.md), section "Build and verify".

## Tests

Tests must defend observable behavior and fail on plausible regressions. Prefer
boundaries, invariants, transitions, overflow, ordering, deterministic output,
and real error paths over source-text or plumbing assertions.

- Match existing GoogleTest/CMake conventions.
- Keep fixtures deterministic and full-suite safe.
- Session schema changes must update both `tests/fixtures/session/` and
  `tools/fixtures/` golden sets.
- Do not claim verification that was not directly observed.

Tests give every scratch file a per-process unique path through
`tests/support/unique_temp_dir.hpp`, so `ctest -j` is safe, even with two
checkouts testing at once. That stays true only while tests use the helper
and never write a fixed name under the temp directory.

## What to run

For a behavioral change, run the narrow test or executable that exercises the
changed path, then the relevant package/realtime gate. Before merging a broad SDK
change, run the full configured suite.

For a quick local loop, the `sdk-fast` preset builds an unsanitized Debug tree
without the extended tests. It is not a substitute for the gates below.

Use sanitizer, TSan, deterministic render-hash, and hardware tests when the
changed surface requires them. Do not substitute macOS or Dummy-driver results
for Windows or real-device evidence.

## CI gates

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
- Lint (job `cpp-lint`): `python3 tools/docs_path_audit.py --root .`,
  `python3 tools/realtime_audit.py --root . --fail-known-debt` and
  `python3 tests/realtime_audit_test.py`. It also requires `#define NOMINMAX`
  before every `#include <windows.h>` and rejects tracked binaries (`.wav`,
  `.dll`, `.exe`, `.a`, `.so`, `.dylib`, `.lib`); store a binary fixture as text.
- Ubuntu and macOS Debug legs build with ASan and UBSan and run `ctest` with
  `ORP_SANITIZED_BUILD=1`.
- No test binary may link libsndfile.
- Consumer syscalls (job `linux-consumer-syscalls`): the consumer harness runs
  under `strace` and must make none of the selected I/O calls. Linux only.
- Offline evidence (job `offline-evidence`): the Ubuntu and Windows legs and
  macOS Debug must all match the golden PCM hash at every block size, and their
  decode evidence must agree (`tools/compare_decode_evidence.py`).
- Linux TSan (job `linux-tsan`): Debug with `-fsanitize=thread`; it builds and
  runs only the focused targets named in the workflow, with
  `TSAN_OPTIONS=halt_on_error=1:exitcode=66 ORP_SANITIZED_BUILD=1` and
  `ctest -j 1 --timeout 300`. Reproduce it for changes to ingress, voice state,
  telemetry or streaming.
- GCC rejects a direct `std::atomic_thread_fence` under `-fsanitize=thread`
  (`-Wtsan` with `-Werror`). Use the helpers in
  `src/core/common/seqlock_fence.h` instead of calling the fence directly.

## Performance gate

`realtime_render_deadline_distribution` measures only in an unsanitized Release
build. CI runs it on shared runners in the Ubuntu and Windows Release legs and in
the Linux packaging job; macOS CI does not measure it, and no CI job runs
`validate_performance.py`. Run both in a Release tree on an idle machine:

```sh
cmake --preset sdk-release
cmake --build --preset sdk-release
ctest --test-dir build-sdk-release --output-on-failure -R '^realtime_render_deadline_distribution$'
python3 tools/validate_performance.py --build-dir=build-sdk-release --config=Release
```

`validate_performance.py` accepts only the `--option=value` form. A
space-separated value is ignored, and the script falls back to its defaults
(`build`, `Release`).

## Release packaging

Release artifacts: `release-artifacts.yml` packages Linux x86_64 and macOS
arm64 on a `v*` tag; the GitHub release is created by hand from those artifacts.
