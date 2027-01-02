#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Deterministic unit fixtures for the repository realtime scanner."""

from __future__ import annotations
import importlib.util
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location("realtime_audit", ROOT / "tools" / "realtime_audit.py")
assert SPEC and SPEC.loader
AUDIT = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = AUDIT
SPEC.loader.exec_module(AUDIT)


class RealtimeAuditFixturesTest(unittest.TestCase):
    def scan(self, source: str, *, pattern_sets=None):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "fixture.cpp"
            path.write_text(source, encoding="utf-8")
            target = AUDIT.ScanTarget(
                "fixture",
                path,
                r"void\s+render\s*\(",
                pattern_sets=pattern_sets or (AUDIT.HARD_REALTIME_SET,),
            )
            return AUDIT.scan_target(target)

    def test_guarded_timing_is_allowed_but_unguarded_timing_fails(self):
        guarded = """
        void render() {
        #if defined(ORPHEUS_ENABLE_AUDIO_CALLBACK_TIMING)
          std::chrono::steady_clock::now();
        #endif
        }
        """
        self.assertEqual(self.scan(guarded), [])

        unguarded = """
        void render() {
          std::chrono::steady_clock::now();
        }
        """
        findings = self.scan(unguarded)
        self.assertEqual([finding.pattern for finding in findings], ["std::chrono"])
        self.assertTrue(findings[0].hard_fail)

    def test_forbidden_realtime_families_are_all_hard_failures(self):
        body = "\n".join(
            [
                "void render() {",
                "  std::mutex mutex; std::lock_guard lock(mutex);",
                "  std::condition_variable condition; condition.wait(lock);",
                "  condition.notify_one(); condition.notify_all();",
                "  std::this_thread::sleep_for(duration);",
                "  auto* value = new int; delete value;",
                "  auto* bytes = malloc(1); bytes = realloc(bytes, 2); free(bytes);",
                "  std::make_unique<int>(); std::make_shared<int>();",
                "  values.resize(2); values.reserve(2); values.push_back(1);",
                "  values.emplace_back(1); values.insert(values.begin(), 1);",
                "  values.assign(1, 1);",
                "  fopen(\"x\", \"r\"); fread(nullptr, 1, 1, nullptr);",
                "  fprintf(stderr, \"x\"); std::function<void()> callback;",
                "}",
            ]
        )
        findings = self.scan(body)
        patterns = {finding.pattern for finding in findings}
        for expected in (
            "std::mutex",
            ".wait(",
            ".notify_one(",
            ".notify_all(",
            "sleep_for",
            " new ",
            " delete ",
            "malloc(",
            "realloc(",
            "free(",
            "make_unique",
            "make_shared",
            ".resize(",
            ".reserve(",
            ".push_back(",
            ".emplace_back(",
            ".insert(",
            ".assign(",
            "fopen",
            "fread",
            "fprintf",
            "std::function",
        ):
            self.assertIn(expected, patterns)
        self.assertTrue(findings)
        self.assertTrue(all(finding.hard_fail for finding in findings))

    def test_dereference_leading_statement_is_scanned(self):
        source = """
        void render() {
            float* out = nullptr;
            *out = new float[8];
        }
        """
        findings = self.scan(source)
        self.assertEqual([finding.pattern for finding in findings], [" new "])
        self.assertTrue(findings[0].hard_fail)

    def test_code_after_block_comment_close_is_scanned(self):
        source = """
        void render() {
            /* note */ std::mutex mutex;
        }
        """
        findings = self.scan(source)
        self.assertEqual([finding.pattern for finding in findings], ["std::mutex"])

    def test_comment_marker_inside_literal_does_not_open_block_comment(self):
        source = """
        void render() {
            const char* marker = "/*";
            std::mutex mutex;
        }
        """
        findings = self.scan(source)
        self.assertEqual([finding.pattern for finding in findings], ["std::mutex"])

    def test_in_repo_target_treats_file_reads_as_hard_failures(self):
        source = """
        void render() {
          reader->seek(0);
          readSamples();
          std::mutex mutex;
        }
        """
        findings = self.scan(source)
        self.assertEqual(
            {finding.pattern for finding in findings}, {"->seek(", "readSamples(", "std::mutex"}
        )
        self.assertTrue(all(finding.hard_fail for finding in findings))

    def test_file_reader_debt_patterns_stay_tracked_debt(self):
        findings = self.scan(
            "void render() { readSamples(); }",
            pattern_sets=(AUDIT.FILE_READER_DEBT_SET,),
        )
        self.assertEqual([finding.pattern for finding in findings], ["readSamples("])
        self.assertFalse(findings[0].hard_fail)

    def test_decoder_read_entry_points_are_hard_failures_in_repository_callbacks(self):
        source = """
        void render() {
          decoder->readFrames(out, 64);
          drwav_read_pcm_frames_f32(&wav, 64, out);
          drflac_read_pcm_frames_f32(flac, 64, out);
          drmp3dec_decode_frame(&dec, data, size, out, &info);
          AudioConverterFillComplexBuffer(converter, input, nullptr, &frames, &list, nullptr);
          transform->ProcessOutput(0, 1, &buffer, &status);
        }
        """
        findings = self.scan(source)
        self.assertEqual(
            {finding.pattern for finding in findings}, set(AUDIT.DECODER_READ_PATTERNS)
        )
        self.assertTrue(all(finding.hard_fail for finding in findings))

    def test_every_repository_target_resolves_on_the_real_tree(self):
        targets = AUDIT.default_targets(ROOT)
        self.assertGreater(len(targets), 100)
        for target in targets:
            AUDIT.scan_target(target)  # raises AuditConfigurationError when stale

    def test_header_inline_regex_matches_process_but_not_a_longer_name(self):
        row = AUDIT.TargetRow(
            "inline {name}",
            "fixture.h",
            None,
            (("process", r"\bfloat\s+process\s*\(\s*\)\s*(?=\{)"),),
        )
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "fixture.h").write_text(
                "float processBuffer() { std::mutex m; return 0.0f; }\n"
                "float process() { return 1.0f; }\n",
                encoding="utf-8",
            )
            (target,) = row.expand(root)
            self.assertEqual(AUDIT.scan_target(target), [])
            (root / "fixture.h").write_text(
                "float processBuffer() { return 0.0f; }\n"
                "float process() { std::mutex m; return 1.0f; }\n",
                encoding="utf-8",
            )
            self.assertEqual([f.pattern for f in AUDIT.scan_target(target)], ["std::mutex"])

    def test_event_signalling_is_a_hard_failure_in_a_callback(self):
        # juce::WaitableEvent::signal() takes the mutex the waiting worker
        # holds, so signalling from a render callback is a lock.
        findings = self.scan(
            """
            void render() {
              jobAvailableEvent_.signal();
            }
            """
        )
        self.assertEqual([finding.pattern for finding in findings], [".signal("])
        self.assertTrue(findings[0].hard_fail)
        self.assertFalse(self.scan("void render() { juce::Thread::signalThreadShouldExit(); }"))

    def test_targets_file_scans_application_callbacks_with_the_named_rules(self):
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "src" / "engine.cpp"
            source.parent.mkdir()
            source.write_text(
                """
                bool Engine::enqueueJob(int n) {
                  jobAvailableEvent_.signal();
                  return n > 0;
                }
                void Engine::processAudio(int n) { reader->readSamples(n); }
                """,
                encoding="utf-8",
            )
            targets = Path(directory) / "targets.json"
            targets.write_text(
                json.dumps(
                    [
                        {"label": "hand-off", "path": "src/engine.cpp",
                         "function": r"bool\s+Engine::enqueueJob\s*\(", "rules": "hard"},
                        {"label": "callback", "path": "src/engine.cpp",
                         "function": r"void\s+Engine::processAudio\s*\(", "rules": "debt"},
                    ]
                ),
                encoding="utf-8",
            )
            findings = [f for target in AUDIT.load_targets_file(targets) for f in AUDIT.scan_target(target)]
            self.assertEqual(
                [(f.target, f.pattern, f.hard_fail) for f in findings],
                [("hand-off", ".signal(", True), ("callback", "readSamples(", False)],
            )

    def test_targets_file_with_a_missing_source_fails_loudly(self):
        with tempfile.TemporaryDirectory() as directory:
            targets = Path(directory) / "targets.json"
            targets.write_text(
                json.dumps([{"label": "gone", "path": "gone.cpp", "function": "render", "rules": "hard"}]),
                encoding="utf-8",
            )
            with self.assertRaises(AUDIT.AuditConfigurationError):
                AUDIT.scan_target(AUDIT.load_targets_file(targets)[0])

    def test_invalid_targets_file_fails_loudly(self):
        with tempfile.TemporaryDirectory() as directory:
            targets = Path(directory) / "targets.json"
            targets.write_text(json.dumps([{"label": "x", "path": "x.cpp", "function": "x", "rules": "soft"}]), encoding="utf-8")
            with self.assertRaises(AUDIT.AuditConfigurationError):
                AUDIT.load_targets_file(targets)

    def test_missing_configured_function_fails_loudly(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "fixture.cpp"
            path.write_text("void unrelated() {}\n", encoding="utf-8")
            target = AUDIT.ScanTarget("missing callback", path, r"void\s+render\s*\(")
            with self.assertRaises(AUDIT.AuditConfigurationError):
                AUDIT.scan_target(target)


class RealtimeAuditCommandLineTest(unittest.TestCase):
    """The tool as an application's own build runs it."""

    def audit(self, body: str | None, rules: str, *options: str):
        """Audit one callback with this body; None leaves its source missing."""
        with tempfile.TemporaryDirectory() as directory:
            if body is not None:
                (Path(directory) / "engine.cpp").write_text(
                    f"void Engine::render(int n) {{\n{body}\n}}\n", encoding="utf-8"
                )
            targets = Path(directory) / "targets.json"
            targets.write_text(
                json.dumps(
                    [{"label": "app callback", "path": "engine.cpp",
                      "function": r"void\s+Engine::render\s*\(", "rules": rules}]
                ),
                encoding="utf-8",
            )
            return self.run_tool("--targets-file", str(targets), *options)

    def run_tool(self, *options: str):
        return subprocess.run(
            [sys.executable, str(ROOT / "tools" / "realtime_audit.py"), "--root", str(ROOT), *options],
            capture_output=True,
            text=True,
            check=False,
        )

    def test_a_missing_targets_file_is_a_configuration_error(self):
        with tempfile.TemporaryDirectory() as directory:
            result = self.run_tool("--targets-file", str(Path(directory) / "absent.json"))
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)

    def test_a_row_naming_a_missing_source_is_a_configuration_error(self):
        result = self.audit(None, "hard")
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)

    def test_an_allocation_fails_under_both_hard_rule_sets(self):
        for rules in ("hard", "hard-except-reads"):
            with self.subTest(rules=rules):
                result = self.audit("  void* block = malloc(64);", rules)
                self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
                self.assertIn("FAIL: app callback:", result.stdout)
                self.assertIn("malloc(", result.stdout)

    def test_a_file_read_is_tracked_debt_under_hard_except_reads(self):
        body = "  reader->readSamples(out, n);"
        result = self.audit(body, "hard-except-reads")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("DEBT: app callback:", result.stdout)
        self.assertNotIn("FAIL:", result.stdout)
        result = self.audit(body, "hard-except-reads", "--fail-known-debt")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("DEBT: app callback:", result.stdout)
        # The full rule set does not make the exception.
        result = self.audit(body, "hard")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("FAIL: app callback:", result.stdout)


if __name__ == "__main__":
    unittest.main()
