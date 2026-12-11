#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compare decode evidence from every CI runner.

Each runner's test step sets TREEFALL_DECODE_EVIDENCE_DIR; the corpus tests
write `decode-evidence-<platform>.jsonl` (one record per decoded file) and
`pcm-<platform>/<file>.f32` (the decoded float PCM) there. This tool fails when:

- a runner has no MP3 records, or the runners decoded different MP3 files;
- the macOS runner has no AAC records (its decoder must be available);
- any two runners disagree on a file's frame count, sample rate, channels,
  trims, correlation lag or marker frame;
- the decoded MP3 PCM of two runners differs by more than the stated bound.

AAC sample values come from different operating-system decoders, so they are
bounded against the source by the tests themselves, not between platforms.
"""

from __future__ import annotations

import argparse
import array
import json
import pathlib
import sys

MP3_MAX_DIFFERENCE = 2.0**-15
COMPARED_FIELDS = (
    "frames",
    "sample_rate",
    "channels",
    "leading_trim",
    "trailing_trim",
    "lag",
    "marker_frame",
)


class EvidenceError(RuntimeError):
    pass


def load_runner(directory: pathlib.Path) -> tuple[dict[str, dict], dict[str, pathlib.Path]]:
    evidence_files = sorted(directory.rglob("decode-evidence-*.jsonl"))
    if len(evidence_files) != 1:
        raise EvidenceError(f"{directory.name}: expected one decode evidence file, found {len(evidence_files)}")
    records: dict[str, dict] = {}
    for line in evidence_files[0].read_text(encoding="utf-8").splitlines():
        if not line.strip():
            continue
        record = json.loads(line)
        key = record["file"]
        if key in records and records[key] != record:
            raise EvidenceError(f"{directory.name}: {key} recorded twice with different values")
        records[key] = record
    pcm: dict[str, pathlib.Path] = {}
    for pcm_dir in evidence_files[0].parent.glob("pcm-*"):
        for path in pcm_dir.glob("*.f32"):
            pcm[path.stem] = path
    return records, pcm


def read_pcm(path: pathlib.Path) -> array.array:
    samples = array.array("f")
    samples.frombytes(path.read_bytes())
    if sys.byteorder != "little":
        samples.byteswap()
    return samples


def compare(root: pathlib.Path) -> dict[str, dict]:
    runners = {}
    for directory in sorted(p for p in root.iterdir() if p.is_dir()):
        runners[directory.name] = load_runner(directory)
    if not runners:
        raise EvidenceError("no runner evidence found")

    mp3_sets = {}
    for name, (records, _) in runners.items():
        mp3 = {key for key, record in records.items() if record["decoder"] == "MP3"}
        if not mp3:
            raise EvidenceError(f"{name}: no MP3 decode records")
        mp3_sets[name] = mp3
    reference_set = next(iter(mp3_sets.values()))
    for name, mp3 in mp3_sets.items():
        if mp3 != reference_set:
            missing = sorted(reference_set ^ mp3)
            raise EvidenceError(f"{name}: MP3 records differ from other runners: {missing}")

    for name, (records, _) in runners.items():
        if "macos" in name and not any(r["decoder"] == "AAC" for r in records.values()):
            raise EvidenceError(f"{name}: no AAC decode records on macOS")

    summary: dict[str, dict] = {}
    all_files = sorted({key for records, _ in runners.values() for key in records})
    for file in all_files:
        present = {name: data for name, data in runners.items() if file in data[0]}
        first_name, (first_records, _) = next(iter(present.items()))
        reference = first_records[file]
        for name, (records, _) in present.items():
            for field in COMPARED_FIELDS:
                if records[file].get(field) != reference.get(field):
                    raise EvidenceError(
                        f"{file}: {field} differs: {first_name}={reference.get(field)} "
                        f"{name}={records[file].get(field)}"
                    )
        entry = {"runners": sorted(present), "frames": reference["frames"]}
        if reference["decoder"] == "MP3":
            largest = 0.0
            base_path = present[first_name][1].get(file)
            if base_path is None:
                raise EvidenceError(f"{first_name}: no PCM for {file}")
            base = read_pcm(base_path)
            for name, (_, pcm) in present.items():
                if file not in pcm:
                    raise EvidenceError(f"{name}: no PCM for {file}")
                other = read_pcm(pcm[file])
                if len(other) != len(base):
                    raise EvidenceError(f"{file}: PCM length differs on {name}")
                largest = max([largest] + [abs(a - b) for a, b in zip(base, other)])
            if largest > MP3_MAX_DIFFERENCE:
                raise EvidenceError(f"{file}: cross-platform difference {largest} exceeds 2^-15")
            entry["largest_difference"] = largest
        summary[file] = entry
    return summary


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("root", type=pathlib.Path, help="directory holding one subdirectory per runner")
    parser.add_argument("--summary", type=pathlib.Path, help="write the per-file summary as JSON")
    args = parser.parse_args()
    try:
        summary = compare(args.root)
    except (EvidenceError, KeyError, json.JSONDecodeError) as error:
        print(f"Decode evidence check failed: {error}", file=sys.stderr)
        return 1
    if args.summary is not None:
        args.summary.write_text(json.dumps(summary, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    for file, entry in summary.items():
        extra = f", largest difference {entry['largest_difference']:.3g}" if "largest_difference" in entry else ""
        print(f"{file}: {entry['frames']} frames on {len(entry['runners'])} runners{extra}")
    print(f"Decode evidence consistent across runners for {len(summary)} files")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
