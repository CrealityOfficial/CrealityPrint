"""Evidence validation tests: no GPU, GUI, native process or large asset needed."""
import copy
import csv
import datetime as dt
import importlib.util
import json
from pathlib import Path
import struct
import tempfile
import unittest

_HERE = Path(__file__).resolve().parent
_SPEC = importlib.util.spec_from_file_location("performance_gate_under_test", _HERE / "performance_gate.py")
gate = importlib.util.module_from_spec(_SPEC)
_SPEC.loader.exec_module(gate)


class PerformanceGateTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="gpu-paint-gate-unit-")
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.manifest = copy.deepcopy(json.loads((_HERE / "assets_manifest.json").read_text()))
        self.scenario = self.manifest["scenarios"][0]
        self.scenario["camera"].update(width=10, height=10, requested_samples=1, actual_gl_samples=1)
        self.scenario["geometry"] = dict.fromkeys(self.scenario["geometry"], 3)
        self.scenario["geometry"]["index_count"] = 9
        self.scenario["camera_proofs"].update(render_chunk_count=1, render_chunk_facet_total=3,
                                              chunk_source_ids_hash=42)
        for key in ("source_facets", "submitted_triangles"):
            self.scenario["route"][key] = 3
        self.scenario["route"]["source_body_draw_vertices"] = 9
        self.asset_id = self.scenario["asset_id"]
        self.asset = self.root / "external.stl"
        self.asset.write_bytes(b"Unit fixture asset; not a native GPU result")
        self.manifest["assets"][0].update(bytes=self.asset.stat().st_size, sha256=gate.sha256_file(self.asset))
        source = (_HERE / self.scenario["fixture"]["path"]).read_text().splitlines()
        source[0] = "camera_replay_v1 10 10 1 124"
        self.fixture = self.root / "poses.camera-fixture"
        self.fixture.write_text("\n".join(source) + "\n", encoding="ascii")
        self.scenario["fixture"].update(path=self.fixture.name, sha256=gate.sha256_file(self.fixture))
        self.manifest_path = self.root / "manifest.json"
        self.write(self.manifest_path, self.manifest)
        self.baseline_path = self.root / "baseline.json"
        self.write(self.baseline_path, {"schema_version": 1, "baselines": []})
        self.runs = [self.make_run(i) for i in range(3)]

    @staticmethod
    def write(path, data):
        path.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")

    def make_run(self, number, gpu_us=10000):
        folder = self.root / f"run-{number}"
        folder.mkdir()
        pid = 1000 + number
        run_path = folder / "run.json"
        fixture = gate._fixture(self.fixture, self.scenario)
        camera = {**self.scenario["camera"], **self.scenario["geometry"], **self.scenario["camera_proofs"],
                  "vendor": "Test vendor", "renderer": "Test discrete GPU", "gl_version": "Test GL driver 1",
                  "warmup_actual_renderer_calls": 4, "warmup_internal_cache_hits": 0}
        fieldnames = ["frame", "render_count", "gpu_interval_us", "cpu_submit_us", "index_count", "wait_us", "wall_us",
                      "original_render_count"] + [f"{kind}_m{i}" for kind in ("model", "view", "projection") for i in range(16)]
        rows, trajectory = [], 1469598103934665603
        for index, (pose, bits) in enumerate(fixture[4:]):
            values = struct.unpack("<48d", bits)
            row = dict(zip(fieldnames[8:], values))
            row.update(frame=index, render_count=index + 5, gpu_interval_us=gpu_us,
                       cpu_submit_us=50, index_count=9, wait_us=gpu_us, wall_us=gpu_us + 60,
                       original_render_count=pose)
            rows.append(row)
            for byte in bits[128:256]:
                trajectory = ((trajectory ^ byte) * 1099511628211) & ((1 << 64) - 1)
        with (folder / "frames.csv").open("w", newline="", encoding="utf-8") as output:
            writer = csv.DictWriter(output, fieldnames)
            writer.writeheader()
            writer.writerows(rows)
        camera["trajectory_hash"] = trajectory
        camera.update(gate._statistics(rows))
        camera.pop("samples")
        camera["correctness_snapshots"] = []
        for index, pose in enumerate(self.scenario["pose_ids"]):
            rgba, depth = folder / f"{pose}.rgba8", folder / f"{pose}.depth-f32"
            rgba.write_bytes(bytes([pose % 255, 1, 2, 255]) * 100)
            depth.write_bytes(struct.pack("<100f", *([.5] * 80 + [1.] * 20)))
            camera["correctness_snapshots"].append({"original_render_count": pose,
                "render_count": 125 + index, "rgba_path": rgba.name, "depth_path": depth.name,
                "rgba_hash": 1, "depth_hash": 1, "covered_pixels": 80})
        self.write(folder / "camera.json", camera)
        metrics = {"schema_version": 1, "suite": "actual_source_camera_gpu", "passed": True,
                   "build_configuration": "Release", "cases": [{
                       "name": "actual_full_stl_native_empty_orbit_zoom_gpu_intervals", "passed": True,
                       "failure": "", "sampled_peak_resident_bytes": 12345}]}
        self.write(folder / "metrics.json", metrics)
        route = " ".join(f"{key}={value}" for key, value in self.scenario["route"].items())
        prefix = f"[paint_prof] fmt=kv pid={pid} "
        profile = prefix + "phase=session_begin debugger_attached=0\n"
        profile += "".join(prefix + f"phase=gpu_paint_render_frame render_count={rc} {route} "
                           "source_body_culling_policy=small_frustum_saving\n" for rc in range(1, 128))
        (folder / "profile.log").write_text(profile)
        (folder / "console.log").write_text(
            f"ActualSourceCamera phase=complete measured_frames=120 geometry_hash=3 trajectory_hash={trajectory} "
            "gpu_timestamp_delayed_read=1 per_frame_finish=0\n"
            "Focused replay GL resources released; hidden context closed\n")
        start = dt.datetime(2026, 10, 21, tzinfo=dt.timezone.utc) + dt.timedelta(minutes=number * 2)
        finish = start + dt.timedelta(minutes=1)
        measurement_path = folder / "measurement.json"
        self.write(measurement_path, {
            "schema_version": 1, "status": "completed", "error": None,
            "started_utc": start.isoformat(), "finished_utc": finish.isoformat(),
            "measurement": {"ExitCode": 0, "TimedOut": False},
        })
        run = {"schema_version": 1, "run_id": f"unit-{number}", "scenario_id": self.scenario["id"],
               "native_pid": pid, "exit_code": 0, "started_utc": start.isoformat(),
               "finished_utc": finish.isoformat(),
               "environment": self.scenario["environment"],
               "provenance": {"revision": "test-revision", "source_manifest_sha256": "a" * 64,
                              "executable_sha256": "b" * 64, "shader_manifest_sha256": "c" * 64},
               "capture": {"wrapper_exit_code": 0, "timed_out": False, "error": None,
                           "measurement_path": measurement_path.name,
                           "measurement_sha256": gate.sha256_file(measurement_path)},
               "artifacts": {key: {"path": file, "sha256": gate.sha256_file(folder / file)}
                   for key, file in {"metrics": "metrics.json", "camera": "camera.json", "frames": "frames.csv",
                                     "profile": "profile.log", "console": "console.log"}.items()}}
        self.write(run_path, run)
        return run_path

    def refresh(self, index, key, transform):
        run = json.loads(self.runs[index].read_text())
        path = self.runs[index].parent / run["artifacts"][key]["path"]
        if path.suffix == ".json":
            data = json.loads(path.read_text())
            transform(data)
            self.write(path, data)
        else:
            path.write_text(transform(path.read_text()))
        run["artifacts"][key]["sha256"] = gate.sha256_file(path)
        self.write(self.runs[index], run)

    def capture(self):
        return gate.capture_baseline_candidate(self.manifest_path, self.runs, candidate_id="unit-baseline",
            asset_paths={self.asset_id: self.asset}, environ={})

    def approve(self):
        baseline = self.capture()
        self.assertEqual(baseline["status"], "candidate", baseline)
        baseline.update(status="approved", approval={"approved_by": "Codex unit reviewer",
            "approved_utc": "2026-10-21T00:00:00Z", "functional_evidence_sha256": "d" * 64,
            "review_note": "Synthetic test fixture approval, never a production performance baseline"})
        self.write(self.baseline_path, baseline)
        return baseline

    def verify(self, runs=None, environ=None):
        return gate.verify_gate(self.manifest_path, self.baseline_path, self.runs if runs is None else runs,
            asset_paths={self.asset_id: self.asset}, environ={} if environ is None else environ)

    def assert_issue(self, report, status, code):
        self.assertEqual(report["status"], status, report)
        self.assertIn(code, [issue["code"] for issue in report["issues"]], report)

    def change_capture(self, transform, index=2):
        """Corrupt the last completed run without losing any valid native products."""
        run = json.loads(self.runs[index].read_text())
        transform(run["capture"])
        self.write(self.runs[index], run)

    def change_measurement(self, transform, index=2):
        run = json.loads(self.runs[index].read_text())
        path = self.runs[index].parent / run["capture"]["measurement_path"]
        measurement = json.loads(path.read_text())
        transform(measurement)
        self.write(path, measurement)
        run["capture"]["measurement_sha256"] = gate.sha256_file(path)
        self.write(self.runs[index], run)

    def test_approved_matching_evidence_passes_and_counts_processes_per_pose(self):
        self.approve()
        report = self.verify()
        self.assertEqual(report["status"], "passed", report)
        self.assertEqual(report["process_count"], 3)
        self.assertEqual(report["pose_statistics"]["380"]["samples"], 120)
        self.assertEqual(len(report["comparison"]), 6)
        self.assertFalse(report["application_fps_measured"])

    def test_missing_baseline_is_incomplete(self):
        self.assert_issue(self.verify(), "incomplete", "no_unique_approved_baseline")

    def test_candidate_never_self_approves(self):
        self.write(self.baseline_path, self.capture())
        self.assert_issue(self.verify(), "incomplete", "no_unique_approved_baseline")

    def test_complete_metrics_cannot_hide_last_wrapper_failure(self):
        self.approve()
        self.change_capture(lambda capture: capture.update(wrapper_exit_code=1))
        self.assert_issue(self.verify(), "failed", "field_mismatch")
        self.assert_issue(self.capture(), "failed", "field_mismatch")

    def test_native_exit_zero_cannot_hide_wrapper_timeout(self):
        self.change_capture(lambda capture: capture.update(timed_out=True))
        self.assert_issue(self.capture(), "failed", "field_mismatch")

    def test_completed_products_do_not_erase_capture_exception(self):
        self.change_capture(lambda capture: capture.update(error="Exporter failed after native completion"))
        self.assert_issue(self.capture(), "failed", "capture_completion")

    def test_capture_receipt_is_required_even_with_all_native_artifacts(self):
        run = json.loads(self.runs[2].read_text())
        run.pop("capture")
        self.write(self.runs[2], run)
        self.assert_issue(self.capture(), "failed", "capture_completion")

    def test_capture_completion_metadata_requires_exact_types(self):
        original = json.loads(self.runs[2].read_text())
        for field, value in (("wrapper_exit_code", False), ("wrapper_exit_code", "0"),
                             ("timed_out", 0), ("timed_out", None)):
            with self.subTest(field=field, value=value):
                run = copy.deepcopy(original)
                run["capture"][field] = value
                self.write(self.runs[2], run)
                self.assert_issue(self.capture(), "failed", "field_mismatch")

    def test_completed_capture_cannot_contradict_native_measurement(self):
        original_run = json.loads(self.runs[2].read_text())
        path = self.runs[2].parent / original_run["capture"]["measurement_path"]
        original_measurement = json.loads(path.read_text())
        contradictions = (
            ("status", lambda value: value.update(status="failed")),
            ("schema", lambda value: value.update(schema_version=2)),
            ("error", lambda value: value.update(error="Native wrapper exception")),
            ("native_exit", lambda value: value["measurement"].update(ExitCode=9)),
            ("native_timeout", lambda value: value["measurement"].update(TimedOut=True)),
            ("bool_exit", lambda value: value["measurement"].update(ExitCode=False)),
            ("integer_timeout", lambda value: value["measurement"].update(TimedOut=0)),
            ("missing_native", lambda value: value.pop("measurement")),
            ("start", lambda value: value.update(started_utc="2026-10-21T00:00:00Z")),
            ("finish", lambda value: value.update(finished_utc="2026-10-21T00:01:00Z")),
        )
        for name, transform in contradictions:
            with self.subTest(contradiction=name):
                self.write(path, original_measurement)
                self.write(self.runs[2], original_run)
                self.change_measurement(transform)
                self.assert_issue(self.capture(), "failed", "capture_completion" if name == "error" else "field_mismatch")

    def test_missing_measurement_file_cannot_reuse_native_metrics(self):
        (self.runs[2].parent / "measurement.json").unlink()
        self.assert_issue(self.capture(), "incomplete", "missing_artifact")

    def test_native_measurement_bytes_are_bound_to_the_capture_receipt(self):
        path = self.runs[2].parent / "measurement.json"
        value = json.loads(path.read_text())
        value["measurement"]["TimedOut"] = True
        self.write(path, value)  # Deliberately retain the old receipt SHA.
        self.assert_issue(self.capture(), "failed", "artifact_hash")

    def test_missing_measurement_receipt_cannot_reuse_native_metrics(self):
        self.change_capture(lambda capture: capture.pop("measurement_sha256"))
        self.assert_issue(self.capture(), "incomplete", "artifact_receipt")

    def test_metrics_alone_cannot_claim_success(self):
        run = json.loads(self.runs[0].read_text())
        run["artifacts"] = {"metrics": run["artifacts"]["metrics"]}
        self.write(self.runs[0], run)
        self.assert_issue(self.verify(), "incomplete", "artifact_receipt")

    def test_hash_receipt_tampering_fails(self):
        (self.runs[0].parent / "metrics.json").write_text('{"passed":true}')
        self.assert_issue(self.verify(), "failed", "artifact_hash")

    def test_cpu_fallback_or_nonindexed_route_fails(self):
        self.refresh(0, "profile", lambda text: text.replace("source_body_indexed=1", "source_body_indexed=0"))
        self.assert_issue(self.verify(), "failed", "production_route")

    def test_native_pid_mismatch_fails(self):
        self.refresh(0, "profile", lambda text: text.replace("pid=1000", "pid=9999"))
        self.assert_issue(self.verify(), "failed", "profile_pid")

    def test_debugger_presence_is_incomplete(self):
        self.refresh(0, "profile", lambda text: text.replace("debugger_attached=0", "debugger_attached=1"))
        self.assert_issue(self.verify(), "incomplete", "debugger_attached")

    def test_driver_environment_change_is_incomplete(self):
        self.approve()
        for index in range(3):
            self.refresh(index, "camera", lambda data: data.update(gl_version="different driver"))
        self.assert_issue(self.verify(), "incomplete", "baseline_environment")

    def test_msaa_environment_change_is_incomplete(self):
        self.refresh(0, "camera", lambda data: data.update(actual_gl_samples=4))
        self.assert_issue(self.verify(), "incomplete", "field_mismatch")

    def test_software_gpu_is_incomplete(self):
        self.refresh(0, "camera", lambda data: data.update(renderer="llvmpipe software rasterizer"))
        self.assert_issue(self.verify(), "incomplete", "software_gpu")

    def test_changed_owner_history_proof_fails(self):
        self.refresh(0, "camera", lambda data: data.update(original_annotation_and_history_unchanged=False))
        self.assert_issue(self.verify(), "failed", "field_mismatch")

    def test_duplicate_production_render_receipt_fails(self):
        def duplicate(text):
            line = next(line for line in text.splitlines() if "render_count=5 " in line)
            return text + line + "\n"
        self.refresh(0, "profile", duplicate)
        self.assert_issue(self.verify(), "failed", "route_receipt")

    def test_snapshot_draw_route_also_has_to_be_exact(self):
        self.refresh(0, "profile", lambda text: "\n".join(
            line.replace("source_body_indexed=1", "source_body_indexed=0")
            if "render_count=125 " in line else line for line in text.splitlines()) + "\n")
        self.assert_issue(self.verify(), "failed", "production_route")

    def test_missing_frame_fails(self):
        self.refresh(0, "frames", lambda text: "\n".join(text.splitlines()[:-1]) + "\n")
        self.assert_issue(self.verify(), "failed", "sample_count")

    def test_duplicate_frame_fails(self):
        def duplicate(text):
            lines = text.splitlines()
            lines[2] = lines[1]
            return "\n".join(lines) + "\n"
        self.refresh(0, "frames", duplicate)
        self.assert_issue(self.verify(), "failed", "sample_sequence")

    def test_matrix_bit_change_fails(self):
        def change(text):
            lines = text.splitlines()
            names, row = lines[0].split(","), lines[1].split(",")
            row[names.index("projection_m0")] = "999"
            lines[1] = ",".join(row)
            return "\n".join(lines) + "\n"
        self.refresh(0, "frames", change)
        self.assert_issue(self.verify(), "failed", "camera_matrix")

    def test_duplicate_native_process_cannot_supply_three_runs(self):
        self.assert_issue(self.verify([self.runs[0], self.runs[0], self.runs[1]]), "failed", "duplicate_run")

    def test_insufficient_smoke_process_count_is_incomplete(self):
        self.assert_issue(self.verify(self.runs[:1]), "incomplete", "process_count")

    def test_missing_external_asset_is_incomplete(self):
        report = gate.verify_gate(self.manifest_path, self.baseline_path, self.runs, environ={})
        self.assert_issue(report, "incomplete", "missing_asset")

    def test_asset_substitution_fails(self):
        self.asset.write_bytes(b"different STL")
        self.assert_issue(self.verify(), "failed", "asset_hash")

    def test_bad_baseline_quantile_is_incomplete(self):
        baseline = self.approve()
        baseline["pose_statistics"]["380"]["gpu_p50_us"] = -1
        self.write(self.baseline_path, baseline)
        self.assert_issue(self.verify(), "incomplete", "invalid_baseline")

    def test_approval_without_functional_evidence_is_incomplete(self):
        baseline = self.approve()
        baseline["approval"].pop("functional_evidence_sha256")
        self.write(self.baseline_path, baseline)
        self.assert_issue(self.verify(), "incomplete", "unreviewed_baseline")

    def test_invalid_approval_time_is_incomplete(self):
        baseline = self.approve()
        baseline["approval"]["approved_utc"] = "not-a-time"
        self.write(self.baseline_path, baseline)
        self.assert_issue(self.verify(), "incomplete", "invalid_baseline")

    def test_nan_timing_is_rejected_even_with_valid_artifact_sha(self):
        self.refresh(0, "frames", lambda text: text.replace(",10000,50,9,", ",nan,50,9,", 1))
        self.assert_issue(self.verify(), "failed", "invalid_timing")

    def test_missing_gpu_timestamp_completion_proof_fails(self):
        self.refresh(0, "console", lambda text: text.replace("gpu_timestamp_delayed_read=1", "gpu_timestamp_delayed_read=0"))
        self.assert_issue(self.verify(), "failed", "console_completion")

    def test_summary_cannot_hide_csv_timing(self):
        self.refresh(0, "camera", lambda data: data.update(gpu_p50_us=1))
        self.assert_issue(self.verify(), "failed", "summary_timing")

    def test_regression_over_both_limits_fails(self):
        self.approve()
        for index in range(3):
            self.refresh(index, "frames", lambda text: text.replace(",10000,50,9,", ",14000,50,9,"))
            self.refresh(index, "camera", lambda data: data.update(gpu_p50_us=14000, gpu_p95_us=14000))
        self.assert_issue(self.verify(), "failed", "performance_regression")

    def test_absolute_floor_avoids_small_relative_noise_failure(self):
        self.approve()
        for index in range(3):
            self.refresh(index, "frames", lambda text: text.replace(",10000,50,9,", ",11900,50,9,"))
            self.refresh(index, "camera", lambda data: data.update(gpu_p50_us=11900, gpu_p95_us=11900))
        self.assertEqual(self.verify()["status"], "passed")

    def test_baseline_pixel_difference_fails(self):
        self.approve()
        for run in self.runs:
            (run.parent / "380.rgba8").write_bytes(b"x" * 400)
        self.assert_issue(self.verify(), "failed", "baseline_pixels")

    def test_missing_raw_pixels_is_incomplete(self):
        (self.runs[0].parent / "380.rgba8").unlink()
        self.assert_issue(self.verify(), "incomplete", "missing_snapshot")

    def test_raw_depth_coverage_is_verified(self):
        (self.runs[0].parent / "380.depth-f32").write_bytes(struct.pack("<100f", *([1.] * 100)))
        self.assert_issue(self.verify(), "failed", "snapshot_coverage")

    def test_overlapping_gpu_processes_fail(self):
        run = json.loads(self.runs[1].read_text())
        run.update(started_utc="2026-10-21T00:00:30Z", finished_utc="2026-10-21T00:01:30Z")
        self.write(self.runs[1], run)
        self.change_measurement(lambda value: value.update(
            started_utc=run["started_utc"], finished_utc=run["finished_utc"]), index=1)
        self.assert_issue(self.verify(), "failed", "concurrent_gpu_runs")

    def test_changed_shader_between_processes_is_incomplete(self):
        run = json.loads(self.runs[1].read_text())
        run["provenance"]["shader_manifest_sha256"] = "e" * 64
        self.write(self.runs[1], run)
        self.assert_issue(self.verify(), "incomplete", "run_build")

    def test_source_and_shader_may_change_against_baseline(self):
        self.approve()
        for path in self.runs:
            run = json.loads(path.read_text())
            run["provenance"].update(revision="new revision", source_manifest_sha256="e" * 64,
                                      executable_sha256="f" * 64, shader_manifest_sha256="0" * 64)
            self.write(path, run)
        self.assertEqual(self.verify()["status"], "passed")


if __name__ == "__main__":
    unittest.main()
