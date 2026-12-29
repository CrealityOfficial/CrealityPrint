"""Capture three serialized real-STL camera processes using the shared Windows Job runner.

Only capture evidence here. performance_gate independently audits native artifacts;
success of this launcher never blesses a baseline or implies GUI FPS acceptance.
"""
from __future__ import annotations

import datetime as dt
import json
import os
from pathlib import Path
import re
import subprocess
import time

try:
    from .performance_gate import DEFAULT_SCENARIO, sha256_file
    from .gate_support import powershell_script
except ImportError:
    from performance_gate import DEFAULT_SCENARIO, sha256_file
    from gate_support import powershell_script

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
_KV = re.compile(r"(?:^|\s)([A-Za-z0-9_]+)=([^\s]+)")


def _utc_now():
    return dt.datetime.now(dt.timezone.utc).isoformat()


def _write(path, value):
    path = Path(path)
    temporary = path.with_suffix(path.suffix + ".temporary")
    temporary.write_text(json.dumps(value, indent=2, allow_nan=False) + "\n", encoding="utf-8")
    temporary.replace(path)


def _read(path):
    return json.loads(Path(path).read_text(encoding="utf-8-sig"))


def _native_executable(build_dir):
    return Path(build_dir).resolve() / "tests/gpu_surface_paint/Release/gpu_paint_working_page_cache_gl_tests.exe"


def _provenance(provenance, executable):
    expected = provenance.get("executable_sha256")
    if expected is None:
        expected = next((value for name, value in provenance.get("executables", {}).items()
                         if Path(name).resolve() == executable), None)
    actual = sha256_file(executable)
    if expected != actual:
        raise ValueError("Camera executable differs from accepted build provenance")
    return {"revision": provenance["revision"],
            "source_manifest_sha256": provenance["source_manifest_sha256"],
            "executable_sha256": actual,
            "shader_manifest_sha256": provenance["shader_manifest_sha256"]}


def _settings(scenario, asset, fixture, directory):
    camera, proofs, expected = scenario["camera"], scenario["camera_proofs"], scenario["environment"]
    return {
        "CREALITY_GPU_PAINT_TEST_IMPORTED_ORIGIN_ASSET_PATH": str(asset),
        "CREALITY_GPU_PAINT_TEST_CAMERA_WIDTH": str(camera["width"]),
        "CREALITY_GPU_PAINT_TEST_CAMERA_HEIGHT": str(camera["height"]),
        "CREALITY_GPU_PAINT_TEST_CAMERA_SAMPLES": str(camera["requested_samples"]),
        "CREALITY_GPU_PAINT_TEST_CAMERA_FRAMES": str(camera["measured_frames"]),
        "CREALITY_GPU_PAINT_TEST_CAMERA_WARMUP": str(camera["warmup_frames"]),
        "CREALITY_GPU_PAINT_TEST_CAMERA_BLEND": str(int(proofs["blend_requested"])),
        "CREALITY_GPU_PAINT_TEST_CAMERA_SINGLE_INFLIGHT": str(int(proofs["single_inflight"])),
        "CREALITY_GPU_PAINT_TEST_CAMERA_REAL_CHUNKS": str(int(proofs["actual_real_chunks"])),
        "CREALITY_GPU_PAINT_TEST_CAMERA_SNAPSHOTS": str(int(proofs["correctness_snapshots_enabled"])),
        "CREALITY_GPU_PAINT_TEST_CAMERA_REPLAY_PATH": str(fixture),
        "CREALITY_GPU_PAINT_BODY_FLAT_DIAGNOSTIC": str(int(proofs["flat_requested"])),
        "CREALITY_PAINT_PROFILE": "1", "CREALITY_PAINT_PROFILE_FILE": str(directory / "paint.profile.log"),
        "CREALITY_GPU_PAINT_PAGE_DRAW_TRACE": str(expected["page_draw_trace"]),
        "CREALITY_GPU_PAINT_CAMERA_TRACE": str(expected["camera_trace"]),
        "_NO_DEBUG_HEAP": expected["no_debug_heap"], "PYTHONDONTWRITEBYTECODE": "1"}


def _native_session(path):
    if not path.is_file():
        return None
    sessions = [dict(_KV.findall(line)) for line in path.read_text(encoding="utf-8-sig").splitlines()
                if "phase=session_begin " in line]
    if len(sessions) != 1:
        return None
    try:
        return {"native_pid": int(sessions[0]["pid"]),
                "debugger_attached": int(sessions[0]["debugger_attached"])}
    except (KeyError, ValueError):
        return None


def _stage_audit(path, shaders):
    staged = _read(path)
    files = staged.get("files", [])
    expected = {name.replace("\\", "/"): value for name, value in shaders.items()}
    found = {entry["relative_path"]: entry["staged_readable_sha256"] for entry in files}
    if (len(files) != 108 or len(found) != 108 or found != expected
            or any(entry["source_readable_sha256"] != entry["staged_readable_sha256"] for entry in files)):
        raise ValueError("Exported shaders differ from the accepted 108-file shader manifest")


def capture_runs(build_dir, output_dir, env, provenance, asset_map):
    """Return one run.json Path per completed attempt; no concurrent native jobs.

    Missing external asset is left to performance_gate as an incomplete result.
    Native/timeout/setup failures retain their console, Job measurement and run
    receipt, then stop further attempts. Existing directories are never reused.
    The caller owns the global GPU mutex; each PS child also refuses an open GUI.
    """
    directory = Path(output_dir).resolve()
    directory.mkdir(parents=True, exist_ok=False)
    manifest = _read(HERE / "assets_manifest.json")
    scenario = next(item for item in manifest["scenarios"] if item["id"] == DEFAULT_SCENARIO)
    asset_spec = next(item for item in manifest["assets"] if item["id"] == scenario["asset_id"])
    value = (asset_map or {}).get(asset_spec["id"]) or env.get(asset_spec["path_env"])
    if not value or not Path(value).is_file():
        _write(directory / "capture-report.json", {"schema_version": 1, "status": "incomplete",
            "reason": "External STL is unavailable; set " + asset_spec["path_env"], "runs": []})
        return []
    asset = Path(value).resolve()
    if asset.stat().st_size != asset_spec["bytes"] or sha256_file(asset) != asset_spec["sha256"]:
        _write(directory / "capture-report.json", {"schema_version": 1, "status": "failed",
            "reason": "External STL size / SHA differs from pinned asset", "runs": []})
        return []
    if os.name != "nt":
        raise RuntimeError("Native camera capture requires Windows OpenGL and Job counters")
    executable = _native_executable(build_dir)
    native_provenance = _provenance(provenance, executable)
    shaders = provenance.get("shaders", {})
    if len(shaders) != 108:
        raise ValueError("Build provenance must contain exactly 108 shader hashes")
    fixture = (HERE / scenario["fixture"]["path"]).resolve()
    if sha256_file(fixture) != scenario["fixture"]["sha256"]:
        raise ValueError("Camera fixture changed since the scenario was pinned")
    working_directory = Path(build_dir).resolve() / "src/Release"
    if not working_directory.is_dir():
        raise ValueError("Production Release runtime directory is missing")
    isolated = {key: str(value) for key, value in env.items()
                if not (key.upper().startswith("CREALITY_") and "PAINT" in key.upper())}
    isolated["PATH"] = str(working_directory) + os.pathsep + isolated.get("PATH", "")
    runs, attempts = [], []
    for index in range(scenario["minimum_processes"]):
        run_dir = directory / f"process-{index + 1:02d}"
        run_dir.mkdir(exist_ok=False)
        settings = _settings(scenario, asset, fixture, run_dir)
        child_env = {**isolated, **settings}
        request = {"schema_version": 1, "source_root": str(ROOT), "output_dir": str(run_dir),
                   "executable": str(executable), "working_directory": str(working_directory),
                   "timeout_seconds": 900, "sample_interval_ms": 10,
                   "environment_settings": settings, "shader_manifest": shaders}
        request_path = run_dir / "capture-request.json"
        _write(request_path, request)
        command = powershell_script(HERE / "run_native_probe.ps1", ["-RequestPath", request_path])
        started, timer = _utc_now(), time.monotonic()
        print(f"Camera capture process {index + 1}/{scenario['minimum_processes']}: {run_dir}", flush=True)
        # The PS exporter must remain alive while the native reader consumes
        # decrypted fixtures. Its Job enforces the native timeout independently.
        with (run_dir / "wrapper.stdout.log").open("xb") as stdout, (run_dir / "wrapper.stderr.log").open("xb") as stderr:
            process = subprocess.Popen(command, cwd=working_directory, env=child_env, stdout=stdout, stderr=stderr,
                                       creationflags=subprocess.CREATE_NO_WINDOW)
            code = process.wait()
        finished = _utc_now()
        measurement_path = run_dir / "measurement.json"
        measurement = _read(measurement_path) if measurement_path.is_file() else {}
        native_measurement = measurement.get("measurement") or {}
        session = _native_session(run_dir / "paint.profile.log")
        exit_code = native_measurement.get("ExitCode", 1)
        artifacts = {key: {"path": name, "sha256": sha256_file(run_dir / name)}
                     for key, name in {"metrics": "result.metrics.json", "camera": "result.metrics.json.camera.json",
                         "frames": "result.metrics.json.frames.csv", "profile": "paint.profile.log",
                         "console": "console.log"}.items() if (run_dir / name).is_file()}
        environment = dict(scenario["environment"])
        if session:
            environment["debugger_attached"] = session["debugger_attached"]
        run = {"schema_version": 1, "run_id": directory.name + f"-process-{index + 1:02d}",
               "scenario_id": scenario["id"], "native_pid": session["native_pid"] if session else 0,
               "exit_code": exit_code, "started_utc": measurement.get("started_utc") or started,
               "finished_utc": measurement.get("finished_utc") or finished,
               "environment": environment, "provenance": native_provenance, "artifacts": artifacts,
               "capture": {"wrapper_pid": process.pid, "wrapper_exit_code": code,
                   "wrapper_command": command, "native_command": measurement.get("native_command"),
                   "elapsed_ms": (time.monotonic() - timer) * 1000,
                   "measurement_path": measurement_path.name,
                   "measurement_sha256": sha256_file(measurement_path) if measurement_path.is_file() else None,
                   "shader_resource_manifest": "shader-resource-manifest.json",
                   "request_sha256": sha256_file(request_path), "error": measurement.get("error"),
                   "timed_out": native_measurement.get("TimedOut", False)}}
        stage = run_dir / "shader-resource-manifest.json"
        if stage.is_file():
            _stage_audit(stage, shaders)
            run["capture"]["shader_resource_manifest_sha256"] = sha256_file(stage)
        run_path = run_dir / "run.json"
        _write(run_path, run)
        runs.append(run_path)
        completed = (code == 0 and exit_code == 0 and session is not None
                     and not native_measurement.get("TimedOut") and measurement.get("status") == "completed")
        attempts.append({"run": str(run_path), "native_pid": run["native_pid"], "exit_code": exit_code,
                         "wrapper_pid": process.pid, "wrapper_exit_code": code,
                         "timed_out": run["capture"]["timed_out"], "completed": completed})
        if not completed:
            break
    _write(directory / "capture-report.json", {"schema_version": 1, "status": "captured" if
        len(runs) == scenario["minimum_processes"] and all(a["completed"] for a in attempts)
        else "incomplete", "scope": "Capture only; independent performance gate decides acceptance", "runs": attempts})
    return runs
