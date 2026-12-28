#!/usr/bin/env python3
"""Verify component regression evidence without launching tests or a GPU.

Exit 0 means the catalogued component evidence passed; exit 1 means failed,
exit 2 means incomplete, and exit 3 is a CLI/output error. Build/source/binary
provenance is deliberately an external gate requirement, never inferred from
an external-log pathname or a successful report status.
"""

from __future__ import annotations

import argparse
from datetime import datetime, timezone
import json
from pathlib import Path
import sys

try:
    from .evidence import EvidenceError, Findings, integer, number, read_json, sha256_file
    from .ledger import compare_declared, inspect_ledger
except ImportError:
    from evidence import EvidenceError, Findings, integer, number, read_json, sha256_file
    from ledger import compare_declared, inspect_ledger


FRESHNESS_TOLERANCE_SECONDS = 2.0  # Filesystem timestamp granularity, not permission to reuse a run.


def _timestamp(value):
    if not isinstance(value, str):
        raise ValueError("timestamp is not a string")
    result = datetime.fromisoformat(value.replace("Z", "+00:00"))
    if result.tzinfo is None:
        raise ValueError("timestamp lacks UTC offset")
    return result.timestamp()


def _string(value):
    return isinstance(value, str) and bool(value.strip())


def _same_path(first, second):
    try:
        return Path(first).resolve() == Path(second).resolve()
    except (OSError, ValueError, TypeError):
        return False


def _index(items, key, findings, label):
    indexed = {}
    if not isinstance(items, list):
        findings.add(label + "_invalid", label + " must be an array")
        return indexed
    for item in items:
        if not isinstance(item, dict) or not _string(item.get(key)):
            findings.add(label + "_invalid", label + " entry lacks a nonempty " + key)
            continue
        identity = item[key]
        if identity in indexed:
            findings.add(label + "_duplicate", "duplicate " + label + " ID: " + identity)
        else:
            indexed[identity] = item
    return indexed


class Verifier:
    def __init__(self, report_path, catalog_path):
        self.report_path = Path(report_path).resolve()
        self.catalog_path = Path(catalog_path).resolve()
        self.root = self.report_path.parent
        self.findings = Findings()
        self.started = self.ended = None
        self.artifacts = {}
        self.test_results = []
        self.report = {}
        self.catalog = {}
        self.report_sha = self.catalog_sha = None

    def load(self, path, label):
        if not path.is_file():
            self.findings.add(label + "_missing", str(path), severity="incomplete")
            return None
        try:
            return read_json(path)
        except EvidenceError as exc:
            self.findings.add(label + "_decode", "%s: %s" % (path, exc))
            return None

    def artifact(self, raw, label, test_id=None, nonempty=False, unique=True):
        if not _string(raw):
            self.findings.add("artifact_missing", label + " pathname missing", test_id, "incomplete")
            return None
        try:
            path = Path(raw)
            if not path.is_absolute():
                path = self.root / path
            path = path.resolve()
            path.relative_to(self.root)
        except (OSError, ValueError):
            self.findings.add("artifact_outside_run", label + " escapes this report directory: " + raw, test_id)
            return None
        if unique:
            identity = str(path).casefold() if sys.platform == "win32" else str(path)
            if identity in self.artifacts:
                self.findings.add("artifact_reused", label + " reuses " + self.artifacts[identity], test_id)
            self.artifacts[identity] = "%s/%s" % (test_id or "report", label)
        if not path.is_file():
            self.findings.add("artifact_missing", label + ": " + str(path), test_id, "incomplete")
            return None
        try:
            stat = path.stat()
            if nonempty and stat.st_size == 0:
                self.findings.add("artifact_empty", label + " is empty", test_id)
            if self.started is not None and self.ended is not None:
                if not (self.started - FRESHNESS_TOLERANCE_SECONDS <= stat.st_mtime <=
                        self.ended + FRESHNESS_TOLERANCE_SECONDS):
                    self.findings.add("artifact_stale", label + " modification time lies outside this run", test_id)
        except OSError as exc:
            self.findings.add("artifact_read", str(exc), test_id)
            return None
        return path

    def catalog_tests(self):
        catalog = self.catalog
        if type(catalog.get("schema_version")) is not int or catalog["schema_version"] != 1:
            self.findings.add("catalog_schema", "unsupported catalog schema_version")
        tests = _index(catalog.get("tests"), "id", self.findings, "catalog_test")
        counts = {"tests": len(tests), "metrics_suites": 0, "metric_cases": 0, "gl_profiles": 0}
        for identity, entry in tests.items():
            if entry.get("required") is not True:
                self.findings.add("catalog_required", "inventory entries must explicitly be required", identity)
            if entry.get("execution") not in ("cpu", "real_gl", "native_gpu", "application"):
                self.findings.add("catalog_execution", "unknown execution class", identity)
            profile = entry.get("profile")
            if not isinstance(profile, dict):
                self.findings.add("catalog_profile", "profile evidence contract must be an object", identity)
                profile = {}
            if entry.get("execution") == "real_gl":
                counts["gl_profiles"] += 1
                if profile.get("policy") != "balanced_zero_required":
                    self.findings.add("catalog_gl_profile", "real GL inventory requires lifetime reconstruction", identity)
                if (profile.get("expected_scope_end_bytes") != 0 or
                        not integer(profile.get("expected_processes"), 1)):
                    self.findings.add("catalog_gl_scope", "GL process scope and zero terminal balance are required", identity)
            shader_argument = entry.get("shader_resource_argument")
            if shader_argument is not None and not integer(shader_argument, 1):
                self.findings.add("catalog_shader_argument", "shader argument index must be a positive integer", identity)
            metrics = entry.get("metrics")
            if metrics is not None:
                if not isinstance(metrics, dict) or not _string(metrics.get("suite")):
                    self.findings.add("catalog_metrics", "metrics suite missing", identity)
                    continue
                counts["metrics_suites"] += 1
                names = metrics.get("case_ids")
                if not isinstance(names, list) or not names or any(not _string(name) for name in names):
                    self.findings.add("catalog_cases", "metrics cases must be a nonempty stable ID array", identity)
                    continue
                counts["metric_cases"] += len(names)
                if len(names) != len(set(names)):
                    self.findings.add("catalog_case_duplicate", "duplicate case ID", identity)
                if type(metrics.get("build_configuration_recorded")) is not bool:
                    self.findings.add("catalog_configuration", "configuration evidence contract missing", identity)
        expected = catalog.get("required_counts")
        if not isinstance(expected, dict) or any(type(expected.get(key)) is not int or expected[key] != value
                                                 for key, value in counts.items()):
            self.findings.add("catalog_counts", "required_counts disagrees with approved inventory")
        if not tests:
            self.findings.add("catalog_empty", "empty inventory cannot pass")
        return tests, counts

    def execution(self, test, manifest, spec):
        identity = spec["id"]
        status = test.get("status")
        if status != "passed":
            missing = status in ("not_configured", "not_run", "disabled", "skipped", None)
            self.findings.add("execution_status", "test status is " + str(status), identity,
                              "incomplete" if missing else "failed")
        if type(test.get("exit_code")) is not int or test["exit_code"] != 0:
            self.findings.add("execution_exit", "a successful, recorded process exit code 0 is required", identity)
        for flag in ("timed_out", "timeout", "killed", "cancelled", "canceled"):
            if test.get(flag) not in (None, False):
                self.findings.add("execution_interrupted", flag + " is set", identity)
        if test.get("natural_exit") is False:
            self.findings.add("execution_interrupted", "natural_exit is false", identity)
        if test.get("failure", "") != "":
            self.findings.add("execution_failure", "successful test entry contains failure evidence", identity)
        if not number(test.get("elapsed_ms")) or not number(test.get("timeout_seconds"), 0.001):
            self.findings.add("execution_timing", "finite elapsed time and positive timeout are required", identity)
        elif test["elapsed_ms"] > 1000 * test["timeout_seconds"] + 5000:
            self.findings.add("execution_timeout", "elapsed time exceeds the recorded timeout and exit grace", identity)
        command = test.get("command")
        if not isinstance(command, list) or not command or any(not _string(arg) for arg in command):
            self.findings.add("execution_command", "nonempty command array is required", identity)
            command = []
        if manifest is not None:
            if manifest.get("config") != self.report.get("configuration"):
                self.findings.add("manifest_configuration", "CTest configuration differs from report", identity)
            original = manifest.get("command")
            if not isinstance(original, list) or len(original) != len(command) or not command:
                self.findings.add("manifest_command", "CTest and executed commands differ in shape", identity)
            else:
                mutable = set()
                if spec.get("shader_resource_argument") is not None:
                    mutable.add(spec["shader_resource_argument"])
                for index, arg in enumerate(original):
                    if index and original[index - 1] == "--metrics":
                        mutable.add(index)
                    if index in mutable:
                        continue
                    if command[index] != arg and not _same_path(command[index], arg):
                        self.findings.add("manifest_command", "executed command changes CTest argument %d" % index, identity)
            properties = manifest.get("properties", [])
            if not isinstance(properties, list):
                self.findings.add("manifest_properties", "CTest properties must be an array", identity)
                properties = []
            for prop in properties:
                if isinstance(prop, dict) and prop.get("name") == "DISABLED" and prop.get("value"):
                    self.findings.add("manifest_disabled", "required CTest registration is disabled", identity, "incomplete")
        for field in ("stdout", "stderr"):
            self.artifact(test.get(field), field, identity)
        return command

    def metrics(self, test, spec, command):
        identity = spec["id"]
        contract = spec.get("metrics")
        if contract is None:
            if test.get("metrics_artifact"):
                self.findings.add("metrics_unreviewed", "metrics suite is not in the catalog", identity)
            return None
        path = self.artifact(test.get("metrics_artifact"), "metrics", identity, nonempty=True)
        indices = [index for index, arg in enumerate(command) if arg == "--metrics"]
        if (len(indices) != 1 or indices[0] + 1 >= len(command) or
                (path is not None and not _same_path(command[indices[0] + 1], path))):
            self.findings.add("metrics_command", "exactly one --metrics argument must identify this run's artifact", identity)
        if path is None:
            return None
        document = self.load(path, "metrics")
        if not isinstance(document, dict):
            self.findings.add("metrics_invalid", "metrics root must be an object", identity)
            return None
        if (type(document.get("schema_version")) is not int or document["schema_version"] != 1 or
                document.get("suite") != contract.get("suite")):
            self.findings.add("metrics_identity", "metrics schema/suite differs from approved identity", identity)
        if document.get("passed") is not True:
            self.findings.add("metrics_failed", "metrics suite does not explicitly pass", identity)
        if document.get("failure", "") != "":
            self.findings.add("metrics_failed", "metrics suite contains failure evidence", identity)
        if not _string(document.get("scope")):
            self.findings.add("metrics_scope", "metrics must declare its actual measurement scope", identity)
        config = document.get("build_configuration")
        if ((contract.get("build_configuration_recorded") is True or config is not None)
                and config != self.report.get("configuration")):
            self.findings.add("metrics_configuration", "metrics configuration is absent or differs from report", identity)
        cases = _index(document.get("cases"), "name", self.findings, "metrics_case")
        expected = set(contract.get("case_ids", []))
        for name in sorted(expected - cases.keys()):
            self.findings.add("metrics_case_missing", "missing stable case ID: " + name, identity, "incomplete")
        for name in sorted(cases.keys() - expected):
            self.findings.add("metrics_case_unreviewed", "unreviewed case ID: " + name, identity)
        for name, case in cases.items():
            if case.get("passed") is not True or case.get("failure") != "":
                self.findings.add("metrics_case_failed", "case %s has failed/absent passed or failure evidence" % name, identity)
            if not number(case.get("elapsed_ms")):
                self.findings.add("metrics_case_timing", "case %s lacks finite nonnegative elapsed_ms" % name, identity)
            if contract.get("checkpoints_required") is True:
                checkpoints = case.get("checkpoints")
                if not isinstance(checkpoints, list) or not checkpoints:
                    self.findings.add("metrics_case_empty", "case %s has no checkpoints" % name, identity)
        return {"suite": document.get("suite"), "case_count": len(cases),
                "case_ids": list(cases), "configuration_recorded": config is not None,
                "artifact_sha256": sha256_file(path)}

    def gl_profile(self, test, spec):
        if spec.get("profile", {}).get("policy") != "balanced_zero_required":
            return None
        identity = spec["id"]
        path = self.artifact(test.get("profile_artifact"), "GL profile", identity, nonempty=True)
        summary_path = self.artifact(test.get("profile_buffer_ledger_artifact"), "GL ledger summary", identity, nonempty=True)
        if path is None:
            return None
        environment = test.get("environment")
        if not isinstance(environment, list):
            self.findings.add("profile_environment", "test environment must be an array", identity)
            environment = []
        profile_env = [entry.split("=", 1)[1] for entry in environment
                       if isinstance(entry, str) and entry.startswith("CREALITY_PAINT_PROFILE_FILE=")]
        if len(profile_env) != 1 or not _same_path(profile_env[0], path):
            self.findings.add("profile_environment", "process environment does not point to its unique GL profile", identity)
        actual = inspect_ledger(path, self.findings, identity,
                                spec.get("profile", {}).get("expected_processes", 1))
        declared = test.get("profile_buffer_ledger")
        compare_declared(declared, actual, self.findings, identity, "report ledger")
        if isinstance(declared, dict) and not _same_path(declared.get("source_profile"), path):
            self.findings.add("ledger_source", "report ledger points to a different trace", identity)
        if summary_path is not None:
            summary = self.load(summary_path, "ledger_summary")
            compare_declared(summary, actual, self.findings, identity, "ledger artifact")
            if isinstance(summary, dict) and not _same_path(summary.get("source_profile"), path):
                self.findings.add("ledger_source", "ledger artifact points to a different trace", identity)
        return actual

    def run(self):
        report = self.load(self.report_path, "report")
        catalog = self.load(self.catalog_path, "catalog")
        if report is not None:
            self.report_sha = sha256_file(self.report_path)
        if catalog is not None:
            self.catalog_sha = sha256_file(self.catalog_path)
        if not isinstance(report, dict) or not isinstance(catalog, dict):
            if report is not None and not isinstance(report, dict):
                self.findings.add("report_invalid", "report root must be an object")
            if catalog is not None and not isinstance(catalog, dict):
                self.findings.add("catalog_invalid", "catalog root must be an object")
            return self.result()
        self.report, self.catalog = report, catalog
        specs, required = self.catalog_tests()
        if self.findings.failed:
            return self.result(required)
        if type(report.get("schema_version")) is not int or report["schema_version"] != 1:
            self.findings.add("report_schema", "unsupported report schema_version")
        if not _string(report.get("configuration")):
            self.findings.add("report_configuration", "configuration missing")
        if report.get("status") != "passed":
            self.findings.add("report_status", "runner report does not pass")
        try:
            self.started, self.ended = _timestamp(report.get("started_at")), _timestamp(report.get("ended_at"))
            if self.started > self.ended:
                raise ValueError("run ends before it starts")
        except (ValueError, OverflowError) as exc:
            self.findings.add("report_time", str(exc))
            self.started = self.ended = None
        tests = _index(report.get("tests"), "name", self.findings, "report_test")
        manifest_path = self.artifact("ctest-manifest.json", "CTest manifest", nonempty=True)
        manifest_document = self.load(manifest_path, "manifest") if manifest_path else None
        manifest = {}
        if isinstance(manifest_document, dict) and manifest_document.get("kind") == "ctestInfo":
            manifest = _index(manifest_document.get("tests"), "name", self.findings, "manifest_test")
        elif manifest_document is not None:
            self.findings.add("manifest_invalid", "CTest discovery manifest is invalid")
        for label, entries in (("report", tests), ("manifest", manifest)):
            for name in sorted(specs.keys() - entries.keys()):
                self.findings.add(label + "_test_missing", "required registered test missing: " + name,
                                  name, "incomplete")
            for name in sorted(entries.keys() - specs.keys()):
                self.findings.add(label + "_test_unreviewed", "test is not in the approved inventory: " + name, name)
        for field in ("expected_tests", "discovered_tests"):
            if type(report.get(field)) is not int or report[field] != required["tests"]:
                self.findings.add("report_count", field + " disagrees with required inventory")
        actual_passed = sum(test.get("status") == "passed" for test in tests.values())
        actual_unsuccessful = len(tests) - actual_passed
        if (type(report.get("passed")) is not int or report["passed"] != actual_passed or
                type(report.get("unsuccessful")) is not int or report["unsuccessful"] != actual_unsuccessful):
            self.findings.add("report_summary", "reported pass/failure totals contradict actual test entries")
        for identity, spec in specs.items():
            test = tests.get(identity)
            if test is None:
                continue
            before = self.findings.failed + self.findings.incomplete
            command = self.execution(test, manifest.get(identity), spec)
            metrics = self.metrics(test, spec, command)
            ledger = self.gl_profile(test, spec)
            self.test_results.append({
                "id": identity, "execution": spec["execution"],
                "verification_passed": self.findings.failed + self.findings.incomplete == before,
                "exit_evidence": "runner status and process exit_code; no separate process monitor replay",
                "metrics": metrics, "gl_ledger": ledger,
            })
        return self.result(required)

    def result(self, required=None):
        status = self.findings.status
        metrics = [item["metrics"] for item in self.test_results if item["metrics"] is not None]
        ledgers = [item["gl_ledger"] for item in self.test_results if item["gl_ledger"] is not None]
        return {
            "schema_version": 1, "verifier": "gpu-paint-component-evidence-v1",
            "verified_at_utc": datetime.now(timezone.utc).isoformat(),
            "status": status, "verification_passed": status == "passed",
            "scope": "catalogued component test execution, metrics cases and instrumented GL lifetimes",
            "provenance_verified": False, "provenance_requirement": "externally_required",
            "release_gate_verified": False,
            "provenance_note": "The outer gate must independently verify same-run source/build/binary/shader provenance. Component passed alone is not release approval.",
            "report": str(self.report_path), "report_sha256": self.report_sha,
            "catalog": str(self.catalog_path), "catalog_sha256": self.catalog_sha,
            "catalog_id": self.catalog.get("catalog_id"),
            "required_counts": required,
            "observed_counts": {"tests": len(self.test_results),
                                "tests_verified": sum(item["verification_passed"] for item in self.test_results),
                                "metrics_suites": len(metrics),
                                "metric_cases": sum(item["case_count"] for item in metrics),
                                "gl_profiles": len(ledgers),
                                "gl_profiles_verified": sum(item["verification_passed"] for item in ledgers)},
            "freshness": {"artifact_root": str(self.root),
                          "mtime_tolerance_seconds": FRESHNESS_TOLERANCE_SECONDS,
                          "scope": "same report directory and run interval; not a cryptographic build/source provenance proof"},
            "findings": self.findings.items,
            "finding_counts": {"failed": self.findings.failed, "incomplete": self.findings.incomplete,
                               "omitted": max(0, self.findings.failed + self.findings.incomplete - len(self.findings.items))},
            "tests": self.test_results, "coverage_gaps": self.catalog.get("coverage_gaps", []),
        }


def verify(report_path, catalog_path):
    """Return machine evidence. This function never builds or executes a test."""
    verifier = Verifier(report_path, catalog_path)
    try:
        return verifier.run()
    except (OSError, ValueError, TypeError, AttributeError, OverflowError) as exc:
        verifier.findings.add("evidence_structure", "invalid or unreadable evidence: " + str(exc))
        return verifier.result()


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--report", required=True, type=Path)
    parser.add_argument("--catalog", required=True, type=Path)
    parser.add_argument("--output", type=Path, help="machine JSON; defaults to stdout only")
    args = parser.parse_args(argv)
    if args.output and args.output.resolve() in (args.report.resolve(), args.catalog.resolve()):
        parser.error("--output must not overwrite report or catalog")
    try:
        result = verify(args.report, args.catalog)
        encoded = json.dumps(result, indent=2, ensure_ascii=True, allow_nan=False) + "\n"
        if args.output:
            args.output.parent.mkdir(parents=True, exist_ok=True)
            args.output.write_text(encoded, encoding="utf-8")
        sys.stdout.write(encoded)
    except (OSError, EvidenceError, ValueError, TypeError) as exc:
        # No parse/error path may be mistaken for a successful verification.
        sys.stderr.write("verification error: %s\n" % exc)
        return 3
    return {"passed": 0, "failed": 1, "incomplete": 2}[result["status"]]


if __name__ == "__main__":
    raise SystemExit(main())
