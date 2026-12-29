"""Audit native full-STL camera evidence and compare explicitly approved baselines.

No native process is launched here.  The orchestrator owns GPU exclusivity, build,
shader export and capture.  Metrics alone never establish success: hashes, native
PID, frame matrices, production routes and raw color/depth witnesses are audited.
This is GPU timestamp evidence, not application FPS or a GPU residency measure.
"""
from __future__ import annotations

import argparse
import array
import csv
import datetime as dt
import hashlib
import json
import math
import os
from pathlib import Path
import re
import statistics
import struct
import sys
from collections import defaultdict

SCHEMA_VERSION = 1
DEFAULT_SCENARIO = "source_camera_8m_gui_three_pose_v1"
_SHA = re.compile(r"[0-9a-f]{64}\Z")
_KV = re.compile(r"(?:^|\s)([A-Za-z0-9_]+)=([^\s]+)")


class EvidenceError(Exception):
    def __init__(self, code, message, status="failed"):
        super().__init__(message)
        self.code, self.status = code, status


def _need(value, code, message, status="failed"):
    if not value:
        raise EvidenceError(code, message, status)


def sha256_file(path):
    digest = hashlib.sha256()
    with Path(path).open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def _unique_pairs(pairs):
    result = {}
    for key, value in pairs:
        _need(key not in result, "duplicate_json_key", f"Duplicate JSON key: {key}")
        result[key] = value
    return result


def _json(path):
    return json.loads(Path(path).read_text(encoding="utf-8-sig"),
                      object_pairs_hook=_unique_pairs,
                      parse_constant=lambda value: (_ for _ in ()).throw(
                          EvidenceError("nonfinite_json", f"Nonfinite JSON value {value}")))


def _path(parent, value):
    path = Path(value)
    return path if path.is_absolute() else Path(parent) / path


def _sha(value):
    return isinstance(value, str) and _SHA.fullmatch(value) is not None


def _integer(value, minimum=0):
    return type(value) is int and value >= minimum


def _number(value, positive=False):
    return (type(value) in (int, float) and math.isfinite(value)
            and (value > 0 if positive else value >= 0))


def _equal(actual, expected, context, status="failed"):
    # JSON booleans must not silently compare equal to 0 / 1.
    for key, wanted in expected.items():
        found = actual.get(key)
        _need(type(found) is type(wanted) and found == wanted, "field_mismatch",
              f"{context}.{key}: expected {wanted!r}, got {found!r}", status)


def _quantile(values, fraction):
    values = sorted(values)
    _need(bool(values), "empty_samples", "No valid timing samples")
    return values[math.ceil(fraction * (len(values) - 1))]


def _statistics(rows):
    result = {"samples": len(rows)}
    for source, target in (("gpu_interval_us", "gpu"), ("cpu_submit_us", "cpu_submit"),
                           ("wait_us", "wait"), ("wall_us", "wall")):
        values = [row[source] for row in rows]
        for fraction, label in ((.5, "p50"), (.95, "p95")):
            result[f"{target}_{label}_us"] = _quantile(values, fraction)
    return result


def _utc(value):
    _need(isinstance(value, str), "invalid_time", "UTC capture time is required")
    parsed = dt.datetime.fromisoformat(value.replace("Z", "+00:00"))
    _need(parsed.tzinfo is not None and parsed.utcoffset() == dt.timedelta(0),
          "invalid_time", f"Capture time must carry UTC offset: {value}")
    return parsed


def _fixture(path, scenario):
    _need(Path(path).is_file(), "missing_fixture", f"Missing camera fixture: {path}", "incomplete")
    _need(sha256_file(path) == scenario["fixture"]["sha256"], "fixture_hash", "Camera fixture SHA differs")
    lines = Path(path).read_text(encoding="ascii").splitlines()
    header = lines[0].split()
    wanted = scenario["camera"]
    _need(header == ["camera_replay_v1", str(wanted["width"]), str(wanted["height"]),
                     str(wanted["requested_samples"]), str(wanted["warmup_frames"] + wanted["measured_frames"])],
          "fixture_header", "Camera fixture header disagrees with scenario")
    _need(len(lines) - 1 == int(header[-1]), "fixture_rows", "Fixture row count differs")
    result = []
    for line in lines[1:]:
        tokens = line.split()
        _need(len(tokens) == 49, "fixture_row", "Camera row must contain source count and 48 doubles")
        values = [float(token) for token in tokens[1:]]
        _need(all(math.isfinite(v) for v in values), "fixture_nonfinite", "Nonfinite fixture matrix")
        result.append((int(tokens[0]), struct.pack("<48d", *values)))
    pose_bits = {}
    for source, bits in result:
        _need(source not in pose_bits or pose_bits[source] == bits,
              "fixture_pose_identity", "A pose ID must identify exactly one matrix triple")
        pose_bits[source] = bits
    _need(sorted(pose_bits) == sorted(scenario["pose_ids"]), "fixture_pose_set", "Unexpected fixture pose set")
    return result


def _artifact(run, parent, key):
    entry = run.get("artifacts", {}).get(key, {})
    _need(_sha(entry.get("sha256")) and isinstance(entry.get("path"), str),
          "artifact_receipt", f"Missing path/SHA receipt for {key}", "incomplete")
    path = _path(parent, entry["path"])
    _need(path.is_file(), "missing_artifact", f"Missing {key}: {path}", "incomplete")
    _need(sha256_file(path) == entry["sha256"], "artifact_hash", f"{key} SHA receipt differs: {path}")
    return path


def _profile(path, pid):
    records = []
    for line in Path(path).read_text(encoding="utf-8-sig", errors="strict").splitlines():
        if "[paint_prof]" in line:
            record = dict(_KV.findall(line))
            _need(record.get("pid") == str(pid), "profile_pid", "Profile includes a different native PID")
            records.append(record)
    sessions = [r for r in records if r.get("phase") == "session_begin"]
    _need(len(sessions) == 1, "native_session", "Exactly one native profile session is required")
    _need(sessions[0].get("debugger_attached") == "0", "debugger_attached",
          "Native session was debugged", "incomplete")
    _need(not any(r.get("phase") == "gpu_paint_camera_frame" for r in records),
          "camera_trace", "Verbose camera tracing changes the comparison environment", "incomplete")
    frames = defaultdict(list)
    for record in records:
        if record.get("phase") == "gpu_paint_render_frame":
            frames[int(record["render_count"])].append(record)
    return frames


def _audit_route(production, rc, scenario):
    matches = production.get(rc, [])
    _need(len(matches) == 1, "route_receipt", f"Render {rc} must match one native production route")
    route = matches[0]
    for key, wanted in scenario["route"].items():
        _need(route.get(key) == str(wanted), "production_route",
              f"Render {rc} {key}: expected {wanted}, got {route.get(key)}")
    _need(route.get("source_body_culling_policy") in scenario["allowed_culling_policies"],
          "production_route", f"Unreviewed culling policy at render {rc}")


def _frames(path, fixture, scenario, production):
    with Path(path).open(newline="", encoding="utf-8-sig") as stream:
        reader = csv.DictReader(stream)
        _need(reader.fieldnames and len(reader.fieldnames) == len(set(reader.fieldnames)),
              "csv_header", "Missing or duplicate CSV columns")
        rows = list(reader)
    camera = scenario["camera"]
    count, warmup = camera["measured_frames"], camera["warmup_frames"]
    _need(len(rows) == count, "sample_count", f"Expected {count} measured frames, got {len(rows)}")
    parsed, previous = [], None
    groups = defaultdict(list)
    for index, row in enumerate(rows):
        _need(int(row["frame"]) == index, "sample_sequence", "Missing, duplicate or reordered CSV frame")
        rc, pose = int(row["render_count"]), int(row["original_render_count"])
        _need(rc > 0 and (previous is None or rc == previous + 1),
              "render_sequence", "Each measured frame needs a unique consecutive production draw")
        previous = rc
        expected_pose, expected_bits = fixture[warmup + index]
        values = [float(row[f"{kind}_m{i}"]) for kind in ("model", "view", "projection") for i in range(16)]
        _need(all(math.isfinite(v) for v in values) and pose == expected_pose
              and struct.pack("<48d", *values) == expected_bits,
              "camera_matrix", f"Frame {index} differs from pinned camera matrix bits")
        _need(int(row["index_count"]) == scenario["geometry"]["index_count"],
              "source_index_count", "Source geometry was not submitted in full")
        timed = {key: float(row[key]) for key in ("gpu_interval_us", "cpu_submit_us", "wait_us", "wall_us")}
        _need(all(_number(v, positive=(key == "gpu_interval_us")) for key, v in timed.items()),
              "invalid_timing", f"Nonfinite or invalid frame timing at {index}")
        _need(timed["wall_us"] + 1 >= timed["cpu_submit_us"], "invalid_wall", "Wall time is less than CPU submission")
        _audit_route(production, rc, scenario)
        record = dict(timed, frame=index, render_count=rc, pose_id=pose)
        parsed.append(record)
        groups[str(pose)].append(record)
    _need(all(len(groups[str(pose)]) >= scenario["minimum_samples_per_pose"] for pose in scenario["pose_ids"]),
          "pose_samples", "Insufficient samples for at least one pose")
    return parsed, {pose: _statistics(values) for pose, values in groups.items()}


def _snapshots(camera, camera_path, scenario, measured_counts, production):
    snapshots = camera.get("correctness_snapshots", [])
    _need(len(snapshots) == len(scenario["pose_ids"]), "snapshot_count", "Every pinned pose requires a raw color/depth witness")
    result = {}
    for item in snapshots:
        pose = str(item["original_render_count"])
        _need(int(pose) in scenario["pose_ids"] and pose not in result,
              "snapshot_pose", "Missing or duplicate snapshot pose")
        _need(_integer(item.get("render_count"), 1) and item["render_count"] > max(measured_counts),
              "snapshot_timing", "Correctness readback must use additional draws after measured frames")
        _audit_route(production, item["render_count"], scenario)
        paths = {kind: _path(camera_path.parent, item[f"{kind}_path"])
                 for kind in ("rgba", "depth")}
        size = camera["width"] * camera["height"] * 4
        for kind, path in paths.items():
            _need(path.is_file(), "missing_snapshot", f"Missing raw {kind}: {path}", "incomplete")
            _need(path.stat().st_size == size, "snapshot_size", f"Wrong raw {kind} size: {path}")
        depths = array.array("f")
        depths.frombytes(paths["depth"].read_bytes())
        if sys.byteorder != "little":
            depths.byteswap()
        _need(all(math.isfinite(v) and 0 <= v <= 1 for v in depths),
              "snapshot_depth", "Depth witness contains nonfinite or out-of-range values")
        covered = sum(v < 1 for v in depths)
        _need(covered > 64 and covered == item.get("covered_pixels"),
              "snapshot_coverage", "Raw depth coverage differs from camera evidence")
        result[pose] = {"rgba_sha256": sha256_file(paths["rgba"]),
                        "depth_sha256": sha256_file(paths["depth"]), "covered_pixels": covered}
    return result


def _audit_run(run_path, scenario, fixture):
    run_path = Path(run_path)
    _need(run_path.is_file(), "missing_run", f"Missing run evidence: {run_path}", "incomplete")
    run = _json(run_path)
    _equal(run, {"schema_version": 1, "scenario_id": scenario["id"], "exit_code": 0}, "run")
    _need(isinstance(run.get("run_id"), str) and bool(run["run_id"]), "run_id", "Run needs a nonempty ID")
    _need(_integer(run.get("native_pid"), 1), "native_pid", "Run needs its native PID")
    start, finish = _utc(run.get("started_utc")), _utc(run.get("finished_utc"))
    _need(finish > start, "capture_time", "Run end must follow start")
    capture = run.get("capture")
    _need(isinstance(capture, dict), "capture_completion", "Missing wrapper completion evidence")
    _equal(capture, {"wrapper_exit_code": 0, "timed_out": False}, "capture")
    _need(not capture.get("error"), "capture_completion", "Capture wrapper reported an error")
    measurement_path = _artifact({"artifacts": {"measurement": {
        "path": capture.get("measurement_path"), "sha256": capture.get("measurement_sha256")}}},
        run_path.parent, "measurement")
    measurement = _json(measurement_path)
    _equal(measurement, {"schema_version": 1, "status": "completed",
                         "started_utc": run["started_utc"], "finished_utc": run["finished_utc"]}, "measurement")
    _need(not measurement.get("error"), "capture_completion", "Native measurement reported an error")
    _equal(measurement.get("measurement") or {}, {"ExitCode": 0, "TimedOut": False}, "measurement.native")
    _equal(run.get("environment", {}), scenario["environment"], "run.environment", "incomplete")
    provenance = run.get("provenance", {})
    _need(isinstance(provenance.get("revision"), str) and bool(provenance["revision"]),
          "provenance", "Revision is required", "incomplete")
    _need(all(_sha(provenance.get(key)) for key in
              ("source_manifest_sha256", "executable_sha256", "shader_manifest_sha256")),
          "provenance", "Source, executable and shader manifest SHAs are required", "incomplete")
    paths = {key: _artifact(run, run_path.parent, key)
             for key in ("metrics", "camera", "frames", "profile", "console")}
    metrics, camera = _json(paths["metrics"]), _json(paths["camera"])
    _equal(metrics, {"schema_version": 1, "suite": "actual_source_camera_gpu", "passed": True}, "metrics")
    _equal(metrics, {"build_configuration": "Release"}, "metrics", "incomplete")
    cases = metrics.get("cases", [])
    _need(len(cases) == 1 and cases[0].get("name") == "actual_full_stl_native_empty_orbit_zoom_gpu_intervals"
          and cases[0].get("passed") is True and not cases[0].get("failure"),
          "native_case", "Expected native camera case did not pass")
    _equal(camera, scenario["camera"], "camera", "incomplete")
    _equal(camera, scenario["geometry"], "camera.geometry")
    environment_proofs = {key: value for key, value in scenario["camera_proofs"].items()
                          if key in scenario["baseline_camera_fields"]}
    _equal(camera, environment_proofs, "camera.environment", "incomplete")
    _equal(camera, scenario["camera_proofs"], "camera.proofs")
    _need(_integer(camera.get("warmup_actual_renderer_calls"), scenario["camera"]["warmup_frames"])
          and _integer(camera.get("warmup_internal_cache_hits")),
          "warmup_receipt", "Warmup must report actual production calls and startup-only cache captures")
    for key in ("vendor", "renderer", "gl_version"):
        _need(isinstance(camera.get(key), str) and bool(camera[key]), "gpu_identity", f"Missing GPU {key}", "incomplete")
    _need(not any(token in camera["renderer"].lower() for token in
                  ("llvmpipe", "softpipe", "software rasterizer", "gdi generic", "swiftshader")),
          "software_gpu", "Software rasterization is not a GPU performance baseline", "incomplete")
    production = _profile(paths["profile"], run["native_pid"])
    rows, poses = _frames(paths["frames"], fixture, scenario, production)
    total = _statistics(rows)
    for key in ("gpu_p50_us", "gpu_p95_us", "cpu_submit_p50_us", "cpu_submit_p95_us",
                "wait_p50_us", "wait_p95_us", "wall_p50_us", "wall_p95_us"):
        _need(_number(camera.get(key)) and math.isclose(camera[key], total[key], rel_tol=1e-6, abs_tol=.1),
              "summary_timing", f"Camera {key} disagrees with independently recomputed CSV")
    trajectory = 1469598103934665603
    for _, bits in fixture[scenario["camera"]["warmup_frames"]:]:
        for byte in bits[16 * 8:32 * 8]:
            trajectory = ((trajectory ^ byte) * 1099511628211) & ((1 << 64) - 1)
    _need(camera.get("trajectory_hash") == trajectory, "trajectory_hash", "Native trajectory hash disagrees with fixture")
    console = paths["console"].read_text(encoding="utf-8-sig")
    completes = [dict(_KV.findall(line)) for line in console.splitlines()
                 if "ActualSourceCamera phase=complete " in line]
    _need(len(completes) == 1 and completes[0].get("measured_frames") == str(len(rows))
          and completes[0].get("geometry_hash") == str(scenario["geometry"]["geometry_hash"])
          and completes[0].get("trajectory_hash") == str(trajectory)
          and completes[0].get("gpu_timestamp_delayed_read") == "1"
          and completes[0].get("per_frame_finish") == "0"
          and "Focused replay GL resources released; hidden context closed" in console,
          "console_completion", "Native completion / delayed timestamp / teardown proof is incomplete")
    snapshots = _snapshots(camera, paths["camera"], scenario, [r["render_count"] for r in rows], production)
    environment = {**run["environment"], **{key: camera[key] for key in scenario["baseline_camera_fields"]}}
    return {"run_id": run["run_id"], "native_pid": run["native_pid"],
            "started_utc": run["started_utc"], "finished_utc": run["finished_utc"],
            "environment": environment, "provenance": provenance,
            "run_evidence_sha256": sha256_file(run_path),
            "artifacts": {key: value["sha256"] for key, value in run["artifacts"].items()},
            "pose_statistics": poses, "overall_statistics": total, "snapshots": snapshots,
            "sampled_peak_resident_bytes": cases[0].get("sampled_peak_resident_bytes"),
            "memory_scope": "CPU process checkpoint samples; not GPU VRAM or complete transient peak"}


def _issue(error, context=None):
    return {"code": error.code, "message": str(error), "status": error.status,
            **({"context": str(context)} if context else {})}


def _unexpected(error, context):
    return _issue(EvidenceError("invalid_evidence", f"{type(error).__name__}: {error}"), context)


def _collect(manifest_path, run_paths, scenario_id, asset_paths, environ):
    report = {"schema_version": 1, "kind": "gpu_paint_camera_performance_gate",
              "status": "incomplete", "issues": [], "runs": [], "comparison": [],
              "application_fps_measured": False, "gpu_residency_measured": False}
    scenario = None
    try:
        manifest_path = Path(manifest_path)
        manifest = _json(manifest_path)
        _need(manifest.get("schema_version") == 1, "manifest_schema", "Unsupported asset manifest schema")
        scenario_id = scenario_id or DEFAULT_SCENARIO
        scenario = next((s for s in manifest["scenarios"] if s["id"] == scenario_id), None)
        _need(scenario is not None, "unknown_scenario", f"Unknown scenario: {scenario_id}", "incomplete")
        report["scenario_id"], report["manifest_sha256"] = scenario_id, sha256_file(manifest_path)
        asset = next(a for a in manifest["assets"] if a["id"] == scenario["asset_id"])
        report["asset_sha256"], report["fixture_sha256"] = asset["sha256"], scenario["fixture"]["sha256"]
        value = (asset_paths or {}).get(asset["id"]) or (os.environ if environ is None else environ).get(asset["path_env"])
        _need(value, "missing_asset", f"Set {asset['path_env']} or supply asset_paths[{asset['id']!r}]", "incomplete")
        path = Path(value)
        _need(path.is_file(), "missing_asset", f"Missing external asset: {path}", "incomplete")
        _need(path.stat().st_size == asset["bytes"] and sha256_file(path) == asset["sha256"],
              "asset_hash", "External STL size or SHA differs from pinned asset")
        fixture = _fixture(_path(manifest_path.parent, scenario["fixture"]["path"]), scenario)
    except EvidenceError as error:
        report["issues"].append(_issue(error, manifest_path))
        return report, scenario
    except (OSError, ValueError, KeyError, TypeError, StopIteration) as error:
        report["issues"].append(_unexpected(error, manifest_path))
        return report, scenario
    seen_paths = set()
    for path in run_paths:
        absolute = str(Path(path).resolve())
        if absolute in seen_paths:
            report["issues"].append(_issue(EvidenceError("duplicate_run", "Run evidence was supplied twice"), path))
            continue
        seen_paths.add(absolute)
        try:
            report["runs"].append(_audit_run(path, scenario, fixture))
        except EvidenceError as error:
            report["issues"].append(_issue(error, path))
        except (OSError, ValueError, KeyError, TypeError, OverflowError, struct.error) as error:
            report["issues"].append(_unexpected(error, path))
    runs = report["runs"]
    try:
        _need(len(runs) >= scenario["minimum_processes"], "process_count",
              f"Need {scenario['minimum_processes']} valid independent processes, got {len(runs)}", "incomplete")
        _need(len({r["native_pid"] for r in runs}) == len(runs)
              and len({r["run_id"] for r in runs}) == len(runs),
              "independent_processes", "Native PID / run ID was reused")
        ordered = sorted(runs, key=lambda r: _utc(r["started_utc"]))
        _need(all(_utc(a["finished_utc"]) <= _utc(b["started_utc"]) for a, b in zip(ordered, ordered[1:])),
              "concurrent_gpu_runs", "Performance processes overlap; GPU runs must be serial")
        for run in runs[1:]:
            _need(run["environment"] == runs[0]["environment"], "run_environment",
                  "GPU / driver / GL / capture environment differs across processes", "incomplete")
            _need(run["provenance"] == runs[0]["provenance"], "run_build",
                  "Processes must use the same source / executable / shader build", "incomplete")
            _need(run["snapshots"] == runs[0]["snapshots"], "run_pixels",
                  "Color/depth witnesses differ across independent runs")
        report["environment"] = runs[0]["environment"]
        report["snapshots"] = runs[0]["snapshots"]
        report["process_count"] = len(runs)
        report["pose_statistics"] = {
            str(pose): {key: (sum(r["pose_statistics"][str(pose)][key] for r in runs) if key == "samples"
                              else statistics.median(r["pose_statistics"][str(pose)][key] for r in runs))
                        for key in runs[0]["pose_statistics"][str(pose)]}
            for pose in scenario["pose_ids"]}
        report["aggregation"] = "Median of independent process quantiles, per pose; samples are total audited CSV rows"
    except EvidenceError as error:
        report["issues"].append(_issue(error))
    return report, scenario


def _status(report):
    issues = report["issues"]
    report["status"] = ("failed" if any(i["status"] == "failed" for i in issues)
                        else "incomplete" if issues else "passed")
    return report


def capture_baseline_candidate(manifest_path, run_paths, *, candidate_id,
                               scenario_id=None, asset_paths=None, environ=None):
    """Create an audited candidate; approval requires a separate explicit review."""
    report, scenario = _collect(manifest_path, run_paths, scenario_id, asset_paths, environ)
    _status(report)
    if report["status"] != "passed":
        return report
    if not isinstance(candidate_id, str) or not candidate_id.strip():
        report["issues"].append(_issue(EvidenceError("baseline_id", "Candidate ID must be nonempty")))
        return _status(report)
    return {"schema_version": 1, "kind": "gpu_paint_camera_performance_baseline",
            "status": "candidate", "baseline_id": candidate_id,
            "created_utc": dt.datetime.now(dt.timezone.utc).isoformat(),
            **{key: report[key] for key in ("scenario_id", "manifest_sha256", "asset_sha256", "fixture_sha256",
                                            "environment", "process_count", "pose_statistics", "snapshots", "aggregation")},
            "measured_frames_per_process": scenario["camera"]["measured_frames"],
            "thresholds": scenario["thresholds"], "approval": None,
            "runs": report["runs"],
            "review_requirement": "Explicitly approve after independent functional, route, pixel and environment review; never auto-accept a regression"}


def _baseline(path, report, scenario, baseline_id):
    _need(path and Path(path).is_file(), "no_baseline", "No baseline file is available", "incomplete")
    registry = _json(path)
    _need(registry.get("schema_version") == 1, "baseline_schema", "Unsupported baseline schema", "incomplete")
    values = registry.get("baselines", [registry])
    matches = [b for b in values if b.get("scenario_id") == report["scenario_id"]
               and b.get("status") == "approved" and (baseline_id is None or b.get("baseline_id") == baseline_id)]
    _need(len(matches) == 1, "no_unique_approved_baseline",
          "Select exactly one explicitly approved baseline", "incomplete")
    baseline = matches[0]
    _need(isinstance(baseline.get("baseline_id"), str) and baseline["baseline_id"],
          "invalid_baseline", "Baseline ID is required", "incomplete")
    approval = baseline.get("approval") or {}
    _need(isinstance(approval.get("approved_by"), str) and bool(approval["approved_by"])
          and isinstance(approval.get("review_note"), str) and bool(approval["review_note"])
          and _sha(approval.get("functional_evidence_sha256")),
          "unreviewed_baseline", "Approval needs reviewer, review note and functional evidence SHA", "incomplete")
    try:
        _utc(approval.get("approved_utc"))
    except (EvidenceError, ValueError, TypeError) as error:
        raise EvidenceError("invalid_baseline", f"Approval UTC is invalid: {error}", "incomplete") from error
    for key in ("scenario_id", "manifest_sha256", "asset_sha256", "fixture_sha256", "environment"):
        _need(baseline.get(key) == report.get(key), "baseline_environment",
              f"Baseline {key} differs from this capture", "incomplete")
    _need(_integer(baseline.get("process_count"), scenario["minimum_processes"])
          and baseline.get("measured_frames_per_process") == scenario["camera"]["measured_frames"]
          and baseline.get("thresholds") == scenario["thresholds"],
          "invalid_baseline", "Baseline sample counts or thresholds differ", "incomplete")
    _need(set(baseline.get("pose_statistics", {})) == set(report["pose_statistics"]),
          "invalid_baseline", "Baseline pose set differs", "incomplete")
    _need(set(baseline.get("snapshots", {})) == set(report["snapshots"]),
          "invalid_baseline", "Baseline snapshot pose set differs", "incomplete")
    for pose, stats in baseline["pose_statistics"].items():
        _need(_integer(stats.get("samples"), scenario["minimum_samples_per_pose"] * baseline["process_count"]),
              "invalid_baseline", "Baseline lacks independent per-pose samples", "incomplete")
        _need(all(_number(stats.get(metric), True) for metric in scenario["thresholds"]),
              "invalid_baseline", "Baseline has invalid quantiles", "incomplete")
        _need(stats["gpu_p95_us"] >= stats["gpu_p50_us"],
              "invalid_baseline", "Baseline P95 is below P50", "incomplete")
        snap = baseline["snapshots"][pose]
        _need(_sha(snap.get("rgba_sha256")) and _sha(snap.get("depth_sha256"))
              and _integer(snap.get("covered_pixels"), 65), "invalid_baseline",
              "Baseline snapshot witness is invalid", "incomplete")
    _need(isinstance(baseline.get("runs"), list) and len(baseline["runs"]) >= scenario["minimum_processes"]
          and all(_sha(run.get("run_evidence_sha256")) for run in baseline["runs"]),
          "invalid_baseline", "Baseline lacks accepted source run receipts", "incomplete")
    return baseline


def verify_gate(manifest_path, baseline_path, run_paths, *, scenario_id=None,
                baseline_id=None, asset_paths=None, environ=None):
    """Return passed / failed / incomplete; missing prerequisites never pass."""
    report, scenario = _collect(manifest_path, run_paths, scenario_id, asset_paths, environ)
    if report["issues"]:
        return _status(report)
    try:
        baseline = _baseline(baseline_path, report, scenario, baseline_id)
        report["baseline_id"] = baseline["baseline_id"]
        _need(report["snapshots"] == baseline["snapshots"], "baseline_pixels",
              "Current exact RGBA/depth witnesses differ from the reviewed baseline")
        for pose, current in report["pose_statistics"].items():
            for metric, limits in scenario["thresholds"].items():
                before, after = baseline["pose_statistics"][pose][metric], current[metric]
                difference = after - before
                regression = difference > limits["absolute_us"] and after > before * (1 + limits["relative"])
                report["comparison"].append({"pose_id": pose, "metric": metric,
                    "baseline_us": before, "current_us": after,
                    "difference_us": difference, "relative_change": difference / before,
                    "relative_limit": limits["relative"], "absolute_limit_us": limits["absolute_us"],
                    "passed": not regression})
                if regression:
                    report["issues"].append(_issue(EvidenceError("performance_regression",
                        f"Pose {pose} {metric}: {before:.3f} -> {after:.3f} us")))
    except EvidenceError as error:
        report["issues"].append(_issue(error, baseline_path))
    except (OSError, ValueError, KeyError, TypeError) as error:
        report["issues"].append(_issue(EvidenceError("invalid_baseline", str(error), "incomplete"), baseline_path))
    return _status(report)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)
    for command in ("verify", "capture-baseline"):
        item = sub.add_parser(command)
        item.add_argument("--manifest", required=True, type=Path)
        item.add_argument("--scenario")
        item.add_argument("--run", required=True, action="append", type=Path,
                          help="One evidence JSON per native process; repeat for all three")
        item.add_argument("--asset-map", type=Path, help="JSON object mapping asset IDs to local STL paths")
        item.add_argument("--output", required=True, type=Path)
        if command == "verify":
            item.add_argument("--baseline", required=True, type=Path)
            item.add_argument("--baseline-id")
        else:
            item.add_argument("--candidate-id", required=True)
    args = parser.parse_args(argv)
    kwargs = {"scenario_id": args.scenario, "asset_paths": _json(args.asset_map) if args.asset_map else None}
    if args.command == "verify":
        report = verify_gate(args.manifest, args.baseline, args.run, baseline_id=args.baseline_id, **kwargs)
    else:
        report = capture_baseline_candidate(args.manifest, args.run, candidate_id=args.candidate_id, **kwargs)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(report, indent=2, allow_nan=False) + "\n", encoding="utf-8")
    print(json.dumps({"status": report["status"], "output": str(args.output),
                      "issues": len(report.get("issues", []))}))
    return 0 if report["status"] in ("passed", "candidate") else 2 if report["status"] == "incomplete" else 1


if __name__ == "__main__":
    raise SystemExit(main())
