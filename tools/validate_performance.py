#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Performance budget validation.

Every budget declared in budgets.json names the CTest gate that enforces it
through its `enforcedBy` field. This script proves three things for each
declared budget:

  1. the gate is registered in the repository's CTest inventory,
  2. the gate is measurable in the requested build tree, and
  3. the gate passes.

A budget that cannot be measured is a failure, never a pass. Budgets that
nothing enforces are not declared, because an unenforced budget is a claim
without a mechanism.

Usage: python3 tools/validate_performance.py [--budgets=path/to/budgets.json]
                                             [--build-dir=build] [--config=Release]

Options are accepted only in the `--name=value` form; anything else is ignored.
"""

from __future__ import annotations

import json
import re
import subprocess
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
ADD_TEST_RE = re.compile(r"add_test\s*\(\s*NAME\s+([A-Za-z0-9_.-]+)")
REGEX_SPECIALS_RE = re.compile(r"[.*+?^${}()|\[\]\\]")


def option_value(flag: str) -> str | None:
    prefix = f"{flag}="
    for arg in sys.argv[1:]:
        if arg.startswith(prefix):
            return arg[len(prefix) :]
    return None


def collect_registered_tests() -> set[str]:
    """Collect the CTest names registered by the repository's test tree.

    Both the single-line `add_test(NAME foo ...)` form and the multi-line
    `add_test(\\n  NAME foo\\n  ...)` form are recognised.
    """
    tests_root = REPO_ROOT / "tests"
    manifests = []
    root_manifest = tests_root / "CMakeLists.txt"
    if root_manifest.exists():
        manifests.append(root_manifest)
    for entry in sorted(tests_root.iterdir()):
        candidate = entry / "CMakeLists.txt"
        if entry.is_dir() and candidate.exists():
            manifests.append(candidate)

    registered: set[str] = set()
    for manifest in manifests:
        text = manifest.read_text(encoding="utf-8")
        registered.update(ADD_TEST_RE.findall(text))
    return registered


def main() -> int:
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8")

    budgets_path = option_value("--budgets") or str(REPO_ROOT / "budgets.json")
    build_dir = option_value("--build-dir") or "build"
    build_config = option_value("--config") or "Release"

    try:
        budgets = json.loads(Path(budgets_path).read_text(encoding="utf-8"))
        print(f"✓ Loaded budgets from {budgets_path}")
    except (OSError, ValueError) as error:
        print(f"❌ Failed to load budgets from {budgets_path}: {error}", file=sys.stderr)
        return 1

    declared = budgets.get("budgets") if isinstance(budgets, dict) else None
    if not isinstance(declared, dict) or not declared:
        print("❌ budgets.json declares no budgets.", file=sys.stderr)
        return 1

    registered_tests = collect_registered_tests()

    print("\n" + "=" * 80)
    print("PERFORMANCE BUDGET VALIDATION")
    print("=" * 80 + "\n")

    failures: list[str] = []

    for name, config in declared.items():
        gate = config.get("enforcedBy") if isinstance(config, dict) else None

        if not isinstance(gate, str) or not gate:
            print(f'❌ {name}: no enforcing gate declared (missing "enforcedBy")')
            failures.append(name)
            continue

        if gate not in registered_tests:
            print(f"❌ {name}: {gate} is not registered")
            failures.append(name)
            continue

        if not Path(build_dir).exists():
            print(
                f"❌ {name}: {gate} is not measurable in this configuration "
                f'(build tree "{build_dir}" does not exist)'
            )
            failures.append(name)
            continue

        escaped_gate = REGEX_SPECIALS_RE.sub(lambda m: "\\" + m.group(0), gate)
        try:
            ctest = subprocess.run(
                [
                    "ctest",
                    "--test-dir",
                    build_dir,
                    "--build-config",
                    build_config,
                    "-R",
                    f"^{escaped_gate}$",
                    "--output-on-failure",
                ],
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
            )
        except OSError as error:
            print(f"❌ {name}: {gate} is not measurable in this configuration ({error})")
            failures.append(name)
            continue

        output = f"{ctest.stdout}\n{ctest.stderr}"
        if ctest.stdout:
            sys.stdout.write(ctest.stdout)
            sys.stdout.flush()
        if ctest.stderr:
            sys.stderr.write(ctest.stderr)
            sys.stderr.flush()

        result = re.search(
            rf"^\s*\d+/\d+\s+Test\s+#\d+:\s+{escaped_gate}\s+.*?\b(Passed|Failed|Skipped|Not Run)\b",
            output,
            re.MULTILINE,
        )
        if result is None or result.group(1) in ("Skipped", "Not Run"):
            print(f"❌ {name}: {gate} is not measurable in this configuration")
            failures.append(name)
        elif ctest.returncode == 0 and result.group(1) == "Passed":
            print(f"✅ {name}: {gate} passed")
        else:
            print(f"❌ {name}: {gate} failed")
            failures.append(name)

    print("\n" + "=" * 80)

    if not failures:
        print("✅ All performance budgets met!\n")
        return 0

    print(f"❌ {len(failures)} budget(s) not met.\n")
    return 1


if __name__ == "__main__":
    sys.exit(main())
