#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Unit tests for tools/compare_decode_evidence.py."""

from __future__ import annotations

import array
import importlib.util
import json
import pathlib
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location("compare_decode_evidence", ROOT / "tools" / "compare_decode_evidence.py")
TOOL = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(TOOL)


def record(file: str, decoder: str, frames: int = 44100, lag: int = 0) -> dict:
    return {
        "file": file,
        "decoder": decoder,
        "platform": "x",
        "frames": frames,
        "sample_rate": 44100,
        "channels": 2,
        "leading_trim": 1105,
        "trailing_trim": 300,
        "lag": lag,
        "marker_frame": 12000,
        "error_ratio_db": 40.0,
        "pcm_hash": "0",
    }


class CompareDecodeEvidenceTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.root = pathlib.Path(self.temp.name)

    def tearDown(self):
        self.temp.cleanup()

    def runner(self, name: str, records: list[dict], pcm: dict[str, list[float]]):
        decode = self.root / name / "build" / "ci-evidence" / "decode"
        (decode / "pcm-p").mkdir(parents=True)
        (decode / "decode-evidence-p.jsonl").write_text(
            "".join(json.dumps(r) + "\n" for r in records), encoding="utf-8"
        )
        for file, samples in pcm.items():
            (decode / "pcm-p" / f"{file}.f32").write_bytes(array.array("f", samples).tobytes())

    def standard(self, linux_pcm=(0.25, -0.5), linux_frames=44100, macos_aac=True):
        mac_records = [record("a.mp3", "MP3")] + ([record("b.m4a", "AAC")] if macos_aac else [])
        self.runner("offline-evidence-macos-latest-Debug", mac_records, {"a.mp3": [0.25, -0.5]})
        self.runner(
            "offline-evidence-ubuntu-latest-Debug",
            [record("a.mp3", "MP3", frames=linux_frames)],
            {"a.mp3": list(linux_pcm)},
        )

    def test_consistent_runners_pass_and_report_the_largest_difference(self):
        self.standard(linux_pcm=(0.25 + 2.0**-20, -0.5))
        summary = TOOL.compare(self.root)
        self.assertAlmostEqual(summary["a.mp3"]["largest_difference"], 2.0**-20)
        self.assertEqual(summary["b.m4a"]["runners"], ["offline-evidence-macos-latest-Debug"])

    def test_frame_count_difference_fails(self):
        self.standard(linux_frames=44099)
        with self.assertRaisesRegex(TOOL.EvidenceError, "frames differs"):
            TOOL.compare(self.root)

    def test_pcm_difference_above_bound_fails(self):
        self.standard(linux_pcm=(0.25 + 2.0**-14, -0.5))
        with self.assertRaisesRegex(TOOL.EvidenceError, "exceeds"):
            TOOL.compare(self.root)

    def test_missing_mp3_records_fail(self):
        self.runner("offline-evidence-macos-latest-Debug", [record("b.m4a", "AAC")], {})
        with self.assertRaisesRegex(TOOL.EvidenceError, "no MP3 decode records"):
            TOOL.compare(self.root)

    def test_macos_without_aac_fails(self):
        self.standard(macos_aac=False)
        with self.assertRaisesRegex(TOOL.EvidenceError, "no AAC"):
            TOOL.compare(self.root)


if __name__ == "__main__":
    unittest.main()
