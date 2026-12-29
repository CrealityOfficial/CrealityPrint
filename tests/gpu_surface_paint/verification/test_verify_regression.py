"""Offline end-to-end corruption tests. No compiler, application, GL or GPU runs."""

from __future__ import annotations

import copy
from datetime import datetime, timedelta, timezone
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

try:
    from .verify_regression import verify
except ImportError:
    from verify_regression import verify


def write_json(path, value):
    path.write_text(json.dumps(value, indent=2) + "\n", encoding="utf-8")


class EvidenceFixture:
    """A small genuine trace with two overlapping allocation lifetimes."""

    def __init__(self, root):
        self.root = root
        self.report_path = root / "regression-report.json"
        self.catalog_path = root / "catalog.json"
        self.manifest_path = root / "ctest-manifest.json"
        self.profile_path = root / "real_gl.profile.log"
        self.ledger_path = root / "real_gl.buffer-ledger.json"
        self.metrics_path = root / "cpu.metrics.json"
        self.profile_path.write_text(
            "[paint_prof] seq=10 pid=150 tid=7 phase=gpu_paint_buffer_lifetime result=allocation_requested buffer_id=8 lifetime=1 bytes=100 tracked_live_bytes=100 scope=instrumented_gl_thread\n"
            "[paint_prof] seq=20 pid=150 tid=7 phase=gpu_paint_buffer_lifetime result=allocation_requested buffer_id=9 lifetime=2 bytes=60 tracked_live_bytes=160 scope=instrumented_gl_thread\n"
            "[paint_prof] seq=30 pid=150 tid=7 phase=gpu_paint_buffer_lifetime result=delete_requested buffer_id=8 lifetime=1 bytes=100 tracked_live_bytes=60\n"
            "[paint_prof] seq=40 pid=150 tid=7 phase=gpu_paint_buffer_lifetime result=delete_requested buffer_id=9 lifetime=2 bytes=60 tracked_live_bytes=0\n",
            encoding="utf-8")
        self.ledger = {
            "status": "available", "source_profile": str(self.profile_path),
            "source_sha256": hashlib.sha256(self.profile_path.read_bytes()).hexdigest(),
            "source_bytes": self.profile_path.stat().st_size,
            "allocation_requested_count": 2, "delete_requested_count": 2,
            "tracked_live_samples": 4, "unavailable_samples": 0,
            "first_tracked_live_bytes": 100, "peak_tracked_live_bytes": 160,
            "last_tracked_live_bytes": 0,
        }
        write_json(self.ledger_path, self.ledger)
        self.metrics = {
            "schema_version": 1, "suite": "paint_cpu_contracts", "passed": True,
            "scope": "CPU annotation contracts; no GUI or real GL", "build_configuration": "Release",
            "cases": [{"name": name, "passed": True, "failure": "", "elapsed_ms": 1.5,
                       "checkpoints": [{"name": "verified"}]} for name in ("paint", "erase")],
        }
        write_json(self.metrics_path, self.metrics)
        self.catalog = {
            "schema_version": 1, "catalog_id": "test-inventory",
            "required_counts": {"tests": 2, "metrics_suites": 1, "metric_cases": 2, "gl_profiles": 1},
            "tests": [
                {"id": "cpu", "required": True, "execution": "cpu",
                 "profile": {"policy": "optional_diagnostic"},
                 "metrics": {"suite": "paint_cpu_contracts", "case_ids": ["paint", "erase"],
                             "build_configuration_recorded": True, "checkpoints_required": True}},
                {"id": "real_gl", "required": True, "execution": "real_gl", "metrics": None,
                 "profile": {"policy": "balanced_zero_required", "expected_processes": 1,
                             "expected_scope_end_bytes": 0}},
            ],
        }
        write_json(self.catalog_path, self.catalog)
        commands = [[str(root / "cpu.exe"), "--metrics", str(self.metrics_path)],
                    [str(root / "gl.exe")]]
        tests = []
        for name, command in zip(("cpu", "real_gl"), commands):
            stdout, stderr = root / (name + ".stdout.log"), root / (name + ".stderr.log")
            stdout.write_text("component assertions passed\n", encoding="utf-8")
            stderr.write_text("", encoding="utf-8")
            tests.append({"name": name, "status": "passed", "command": command,
                          "stdout": str(stdout), "stderr": str(stderr), "exit_code": 0,
                          "timeout_seconds": 60, "elapsed_ms": 30.0})
        tests[0]["metrics_artifact"] = str(self.metrics_path)
        tests[1].update({"profile_artifact": str(self.profile_path),
                         "profile_buffer_ledger": copy.deepcopy(self.ledger),
                         "profile_buffer_ledger_artifact": str(self.ledger_path),
                         "environment": ["CREALITY_PAINT_PROFILE_FILE=" + str(self.profile_path)]})
        now = datetime.now(timezone.utc)
        self.report = {"schema_version": 1, "status": "passed", "configuration": "Release",
                       "started_at": (now - timedelta(seconds=30)).isoformat(),
                       "ended_at": (now + timedelta(seconds=30)).isoformat(),
                       "expected_tests": 2, "discovered_tests": 2, "passed": 2,
                       "unsuccessful": 0, "tests": tests}
        self.manifest = {"kind": "ctestInfo", "version": {"major": 1, "minor": 0},
                         "tests": [{"name": test["name"], "config": "Release",
                                    "command": test["command"], "properties": []} for test in tests]}
        write_json(self.manifest_path, self.manifest)
        self.save_report()

    def save_report(self):
        write_json(self.report_path, self.report)

    def save_metrics(self):
        write_json(self.metrics_path, self.metrics)

    def refresh_declared_trace_digest(self):
        """An attacker can forge summaries; the lifetime reconstruction must still fail."""
        self.ledger["source_sha256"] = hashlib.sha256(self.profile_path.read_bytes()).hexdigest()
        self.ledger["source_bytes"] = self.profile_path.stat().st_size
        write_json(self.ledger_path, self.ledger)
        self.report["tests"][1]["profile_buffer_ledger"] = copy.deepcopy(self.ledger)
        self.save_report()

    def verify(self):
        return verify(self.report_path, self.catalog_path)


class OfflineVerificationTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.fixture = EvidenceFixture(Path(self.temporary.name))

    def rejected(self, code=None):
        result = self.fixture.verify()
        self.assertNotEqual("passed", result["status"], result)
        self.assertFalse(result["verification_passed"])
        if code:
            self.assertIn(code, [item["code"] for item in result["findings"]], result)
        return result

    def test_complete_evidence_passes_but_never_claims_build_provenance(self):
        result = self.fixture.verify()
        self.assertEqual("passed", result["status"], result["findings"])
        self.assertEqual(2, result["observed_counts"]["metric_cases"])
        ledger = result["tests"][1]["gl_ledger"]
        self.assertEqual(0, ledger["remaining_lifetimes"])
        self.assertTrue(ledger["scope_end_zero"])
        self.assertFalse(result["provenance_verified"])
        self.assertFalse(result["release_gate_verified"])
        self.assertEqual("externally_required", result["provenance_requirement"])

    def test_malformed_report_and_duplicate_json_key_fail_closed(self):
        for text in ('{"tests":', '{"status":"passed","status":"passed"}', '{"elapsed_ms":NaN}'):
            with self.subTest(text=text):
                self.fixture.report_path.write_text(text, encoding="utf-8")
                self.rejected("report_decode")

    def test_non_object_report_and_invalid_shape_fail_as_machine_result(self):
        write_json(self.fixture.report_path, ["passed"])
        self.rejected("report_invalid")
        self.fixture.report["tests"] = 55
        self.fixture.save_report()
        self.rejected("report_test_invalid")

    def test_missing_required_test_cannot_hide_behind_passed_totals(self):
        self.fixture.report["tests"].pop()
        self.fixture.report.update(passed=1, expected_tests=1, discovered_tests=1)
        self.fixture.save_report()
        self.rejected("report_test_missing")

    def test_unregistered_or_disabled_required_test_is_incomplete(self):
        self.fixture.manifest["tests"].pop()
        write_json(self.fixture.manifest_path, self.fixture.manifest)
        self.rejected("manifest_test_missing")

    def test_duplicate_test_id_is_rejected_even_when_counts_claim_success(self):
        self.fixture.report["tests"].append(copy.deepcopy(self.fixture.report["tests"][0]))
        self.fixture.save_report()
        self.rejected("report_test_duplicate")

    def test_missing_case_is_incomplete_and_empty_suite_is_rejected(self):
        self.fixture.metrics["cases"].pop()
        self.fixture.save_metrics()
        self.rejected("metrics_case_missing")
        self.fixture.metrics["cases"] = []
        self.fixture.save_metrics()
        self.rejected("metrics_case_missing")

    def test_duplicate_and_unreviewed_case_ids_do_not_inflate_coverage(self):
        self.fixture.metrics["cases"].append(copy.deepcopy(self.fixture.metrics["cases"][0]))
        self.fixture.save_metrics()
        self.rejected("metrics_case_duplicate")
        self.fixture.metrics["cases"][-1]["name"] = "unreviewed_new_case"
        self.fixture.save_metrics()
        self.rejected("metrics_case_unreviewed")

    def test_suite_passed_cannot_override_failed_case_or_failure_text(self):
        for passed, failure in ((False, ""), (True, "wrong paint survived"), (1, ""), (None, "")):
            with self.subTest(passed=passed, failure=failure):
                self.fixture.metrics["cases"][0].update(passed=passed, failure=failure)
                self.fixture.save_metrics()
                self.rejected("metrics_case_failed")

    def test_case_passed_cannot_override_failed_suite(self):
        self.fixture.metrics["passed"] = False
        self.fixture.save_metrics()
        self.rejected("metrics_failed")

    def test_success_status_cannot_override_failure_evidence_or_boolean_schema(self):
        self.fixture.metrics["failure"] = "caught exception in suite teardown"
        self.fixture.save_metrics()
        self.rejected("metrics_failed")
        self.fixture.metrics.pop("failure")
        self.fixture.metrics["schema_version"] = True
        self.fixture.save_metrics()
        self.rejected("metrics_identity")
        self.fixture.metrics["schema_version"] = 1
        self.fixture.save_metrics()
        self.fixture.report["tests"][0]["failure"] = "aborted after assertions"
        self.fixture.save_report()
        self.rejected("execution_failure")

    def test_nonempty_metrics_identity_configuration_and_checkpoints_required(self):
        self.fixture.metrics["suite"] = "old_other_suite"
        self.fixture.metrics["build_configuration"] = "Debug"
        self.fixture.metrics["cases"][0]["checkpoints"] = []
        self.fixture.save_metrics()
        result = self.rejected("metrics_identity")
        codes = {item["code"] for item in result["findings"]}
        self.assertTrue({"metrics_configuration", "metrics_case_empty"} <= codes)

    def test_invalid_metrics_utf8_and_nonfinite_json_do_not_pass(self):
        self.fixture.metrics_path.write_bytes(b"\xff\xfeinvalid")
        self.rejected("metrics_decode")
        self.fixture.metrics_path.write_text('{"cases":[{"elapsed_ms":Infinity}]}', encoding="utf-8")
        self.rejected("metrics_decode")

    def test_false_exit_timeout_and_not_run_are_rejected(self):
        for change in ({"exit_code": 4}, {"exit_code": True}, {"timed_out": True},
                       {"status": "not_run"}, {"natural_exit": False}, {"elapsed_ms": 80000}):
            with self.subTest(change=change):
                original = copy.deepcopy(self.fixture.report["tests"][0])
                self.fixture.report["tests"][0].update(change)
                self.fixture.save_report()
                self.rejected()
                self.fixture.report["tests"][0] = original

    def test_missing_artifact_is_incomplete_not_empty_success(self):
        self.fixture.metrics_path.unlink()
        self.assertEqual("incomplete", self.rejected("artifact_missing")["status"])

    def test_old_run_path_and_stale_timestamp_are_rejected(self):
        with tempfile.TemporaryDirectory() as other:
            old = Path(other) / "cpu.metrics.json"
            write_json(old, self.fixture.metrics)
            self.fixture.report["tests"][0]["metrics_artifact"] = str(old)
            self.fixture.save_report()
            self.rejected("artifact_outside_run")
        self.fixture.report["tests"][0]["metrics_artifact"] = str(self.fixture.metrics_path)
        self.fixture.save_report()
        old_time = datetime.now(timezone.utc).timestamp() - 3600
        os.utime(self.fixture.metrics_path, (old_time, old_time))
        self.rejected("artifact_stale")

    def test_manifest_mode_or_executable_change_is_rejected(self):
        self.fixture.manifest["tests"][0]["command"] = ["different.exe", "--metrics", str(self.fixture.metrics_path)]
        write_json(self.fixture.manifest_path, self.fixture.manifest)
        self.rejected("manifest_command")

    def test_shared_artifacts_and_wrong_metrics_output_are_rejected(self):
        self.fixture.report["tests"][1]["stdout"] = self.fixture.report["tests"][0]["stdout"]
        self.fixture.report["tests"][0]["command"][-1] = str(self.fixture.root / "other.json")
        self.fixture.save_report()
        result = self.rejected("artifact_reused")
        self.assertIn("metrics_command", [item["code"] for item in result["findings"]])

    def test_missing_real_gl_profile_never_uses_summary_as_substitute(self):
        self.fixture.profile_path.unlink()
        self.rejected("artifact_missing")

    def test_lost_delete_with_forged_zero_summary_is_reconstructed(self):
        lines = self.fixture.profile_path.read_text(encoding="utf-8").splitlines()
        self.fixture.profile_path.write_text("\n".join(lines[:2] + lines[3:]) + "\n", encoding="utf-8")
        self.fixture.ledger.update(delete_requested_count=1, tracked_live_samples=3, last_tracked_live_bytes=0)
        self.fixture.refresh_declared_trace_digest()
        result = self.rejected("ledger_accounting")
        self.assertIn("ledger_scope_end", [item["code"] for item in result["findings"]])

    def test_reused_lifetime_or_mismatched_delete_rejected(self):
        original = self.fixture.profile_path.read_text(encoding="utf-8")
        self.fixture.profile_path.write_text(original.replace("seq=40", "seq=20"), encoding="utf-8")
        self.fixture.refresh_declared_trace_digest()
        self.rejected("ledger_sequence")
        self.fixture.profile_path.write_text(original.replace("result=delete_requested buffer_id=8", "result=delete_requested buffer_id=19"), encoding="utf-8")
        self.fixture.refresh_declared_trace_digest()
        self.rejected("ledger_delete_mismatch")

    def test_invalid_ledger_numeric_decode_and_unavailable_accounting_fail(self):
        original = self.fixture.profile_path.read_text(encoding="utf-8")
        for value in ("oops", "18446744073709551615"):
            with self.subTest(value=value):
                self.fixture.profile_path.write_text(original.replace("tracked_live_bytes=100", "tracked_live_bytes=" + value), encoding="utf-8")
                self.fixture.refresh_declared_trace_digest()
                self.rejected("ledger_decode")

    def test_profile_digest_mismatch_and_summary_disagreement_fail(self):
        self.fixture.report["tests"][1]["profile_buffer_ledger"]["source_sha256"] = "0" * 64
        self.fixture.save_report()
        self.rejected("ledger_summary_mismatch")

    def test_no_lifetime_events_and_appended_other_process_do_not_pass(self):
        original = self.fixture.profile_path.read_text(encoding="utf-8")
        self.fixture.profile_path.write_text("phase=gpu_paint_buffer_lifetimes tracked_live_bytes=0\n", encoding="utf-8")
        self.fixture.refresh_declared_trace_digest()
        self.rejected("ledger_missing_events")
        self.fixture.profile_path.write_text(original + original.replace("pid=150", "pid=151"), encoding="utf-8")
        self.fixture.refresh_declared_trace_digest()
        self.rejected("ledger_process_scope")

    def test_catalog_duplicate_or_reduced_counts_are_rejected(self):
        self.fixture.catalog["tests"].append(copy.deepcopy(self.fixture.catalog["tests"][0]))
        write_json(self.fixture.catalog_path, self.fixture.catalog)
        self.rejected("catalog_test_duplicate")
        self.fixture.catalog["tests"].pop()
        self.fixture.catalog["required_counts"]["metric_cases"] = 1
        write_json(self.fixture.catalog_path, self.fixture.catalog)
        self.rejected("catalog_counts")

    def test_cli_returns_machine_json_and_nonzero_for_bad_evidence(self):
        self.fixture.metrics["cases"][0]["failure"] = "erased geometry changed"
        self.fixture.save_metrics()
        output = self.fixture.root / "verification.json"
        completed = subprocess.run([sys.executable, str(Path(__file__).with_name("verify_regression.py")),
                                    "--report", str(self.fixture.report_path), "--catalog", str(self.fixture.catalog_path),
                                    "--output", str(output)], capture_output=True, text=True, timeout=20)
        self.assertEqual(1, completed.returncode, completed.stderr)
        self.assertEqual("failed", json.loads(completed.stdout)["status"])
        self.assertFalse(json.loads(output.read_text(encoding="utf-8"))["verification_passed"])


if __name__ == "__main__":
    unittest.main()
