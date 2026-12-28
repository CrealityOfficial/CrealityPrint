"""Launcher tests replace the native process with filesystem evidence; no GPU runs."""
import copy
import importlib
import json
import os
from pathlib import Path
import tempfile
import unittest
from unittest import mock

capture = importlib.import_module("run_camera_probe")


class CameraCaptureTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="camera-capture-unit-")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.here = self.root / "verification"
        self.here.mkdir()
        manifest = copy.deepcopy(json.loads((capture.HERE / "assets_manifest.json").read_text()))
        self.asset = self.root / "external.stl"
        self.asset.write_bytes(b"small mocked capture asset")
        self.asset_id = manifest["assets"][0]["id"]
        manifest["assets"][0].update(bytes=self.asset.stat().st_size, sha256=capture.sha256_file(self.asset))
        fixture = self.here / "fixture.camera"
        fixture.write_bytes((capture.HERE / manifest["scenarios"][0]["fixture"]["path"]).read_bytes())
        manifest["scenarios"][0]["fixture"]["path"] = fixture.name
        self.manifest = manifest
        capture._write(self.here / "assets_manifest.json", manifest)
        self.build = self.root / "build"
        self.exe = capture._native_executable(self.build)
        self.exe.parent.mkdir(parents=True)
        self.exe.write_bytes(b"Mocked native executable; never executed")
        (self.build / "src/Release").mkdir(parents=True)
        self.provenance = {"revision": "unit", "source_manifest_sha256": "a" * 64,
            "shader_manifest_sha256": "b" * 64, "executables": {str(self.exe): capture.sha256_file(self.exe)},
            "shaders": {f"140/test-{index}.fs": f"{index:064x}" for index in range(108)}}
        self.env = {"PATH": os.environ.get("PATH", ""), "CREALITY_GPU_PAINT_INDEXED_BODY": "0",
                    "creality_gpu_paint_hierarchy_error_color": "1",
                    "CREALITY_GPU_PAINT_BODY_FLAT_DIAGNOSTIC": "1", "CREALITY_GPU_PAINT_CAMERA_TRACE": "1"}
        self.calls = []
        self.exit_code, self.timed_out, self.missing_session = 0, False, False
        patcher = mock.patch.object(capture, "HERE", self.here)
        patcher.start()
        self.addCleanup(patcher.stop)

    def fake_process(self, command, **kwargs):
        index = len(self.calls)
        self.calls.append((command, kwargs))
        settings = kwargs["env"]
        run = Path(settings["CREALITY_PAINT_PROFILE_FILE"]).parent
        pid = 20000 + index
        measurement = {"schema_version": 1, "wrapper_pid": 8000 + index,
            "status": "completed" if not self.exit_code and not self.timed_out else "failed",
            "started_utc": f"2026-10-21T00:{index * 2:02d}:00Z",
            "finished_utc": f"2026-10-21T00:{index * 2 + 1:02d}:00Z",
            "native_command": [str(self.exe), "resources/shaders/140", "--actual-source-camera-only"],
            "measurement": {"ExitCode": self.exit_code, "TimedOut": self.timed_out,
                "PeakProcessCommitBytes": 1234, "PeakJobCommitBytes": 1234, "DurationMs": 60}}
        capture._write(run / "measurement.json", measurement)
        entries = [{"relative_path": name, "source_readable_sha256": value, "staged_readable_sha256": value}
                   for name, value in self.provenance["shaders"].items()]
        capture._write(run / "shader-resource-manifest.json", {"files": entries})
        for name in ("result.metrics.json", "result.metrics.json.camera.json"):
            (run / name).write_text("{}\n")
        (run / "result.metrics.json.frames.csv").write_text("frame,render_count\n")
        (run / "console.log").write_text("Mock console, not valid performance evidence\n")
        (run / "native.stderr.log").write_text("")
        omit_session = self.missing_session is True or self.missing_session == index + 1
        (run / "paint.profile.log").write_text("" if omit_session else
            f"[paint_prof] pid={pid} phase=session_begin debugger_attached=0\n")
        process = mock.Mock()
        process.pid = 8000 + index
        process.wait.return_value = int(bool(self.exit_code or self.timed_out))
        return process

    def execute(self):
        with mock.patch.object(capture.subprocess, "Popen", side_effect=self.fake_process):
            return capture.capture_runs(self.build, self.root / "capture", self.env, self.provenance,
                                        {self.asset_id: self.asset})

    @unittest.skipUnless(os.name == "nt", "Launcher contract is Windows-specific")
    def test_three_serial_attempts_keep_native_pid_separate_and_pin_environment(self):
        paths = self.execute()
        self.assertEqual(len(paths), 3)
        self.assertEqual(len(self.calls), 3)
        for index, (path, (command, kwargs)) in enumerate(zip(paths, self.calls)):
            record = capture._read(path)
            self.assertEqual(record["native_pid"], 20000 + index)
            self.assertEqual(record["capture"]["wrapper_pid"], 8000 + index)
            self.assertNotIn("-ExecutionPolicy", command)
            self.assertIn("ParseFile", command[-1])
            self.assertNotIn("CREALITY_GPU_PAINT_INDEXED_BODY", kwargs["env"])
            self.assertNotIn("creality_gpu_paint_hierarchy_error_color", kwargs["env"])
            self.assertEqual(kwargs["env"]["CREALITY_GPU_PAINT_BODY_FLAT_DIAGNOSTIC"], "0")
            self.assertEqual(kwargs["env"]["CREALITY_GPU_PAINT_CAMERA_TRACE"], "0")
            self.assertEqual(kwargs["env"]["CREALITY_GPU_PAINT_TEST_CAMERA_FRAMES"], "120")
            self.assertEqual(kwargs["env"]["_NO_DEBUG_HEAP"], "1")
            self.assertEqual(len(record["artifacts"]), 5)
            self.assertEqual(record["provenance"]["executable_sha256"], capture.sha256_file(self.exe))
        self.assertEqual(capture._read(self.root / "capture/capture-report.json")["status"], "captured")

    @unittest.skipUnless(os.name == "nt", "Launcher contract is Windows-specific")
    def test_native_nonzero_stops_after_one_and_retains_measurement(self):
        self.exit_code = 5
        paths = self.execute()
        self.assertEqual(len(paths), 1)
        record = capture._read(paths[0])
        self.assertEqual(record["exit_code"], 5)
        self.assertTrue((paths[0].parent / "measurement.json").is_file())

    @unittest.skipUnless(os.name == "nt", "Launcher contract is Windows-specific")
    def test_timeout_is_never_reclassified_as_success(self):
        self.exit_code, self.timed_out = 124, True
        paths = self.execute()
        self.assertEqual(len(paths), 1)
        self.assertTrue(capture._read(paths[0])["capture"]["timed_out"])
        self.assertEqual(capture._read(self.root / "capture/capture-report.json")["status"], "incomplete")

    @unittest.skipUnless(os.name == "nt", "Launcher contract is Windows-specific")
    def test_missing_native_session_never_uses_wrapper_pid(self):
        self.missing_session = True
        paths = self.execute()
        self.assertEqual(len(paths), 1)
        self.assertEqual(capture._read(paths[0])["native_pid"], 0)

    @unittest.skipUnless(os.name == "nt", "Launcher contract is Windows-specific")
    def test_missing_third_session_cannot_mark_capture_complete(self):
        self.missing_session = 3
        paths = self.execute()
        self.assertEqual(len(paths), 3)
        self.assertEqual(capture._read(paths[2])["native_pid"], 0)
        self.assertEqual(capture._read(self.root / "capture/capture-report.json")["status"], "incomplete")

    def test_missing_asset_does_not_start_process(self):
        with mock.patch.object(capture.subprocess, "Popen") as popen:
            paths = capture.capture_runs(self.build, self.root / "capture", self.env, self.provenance, {})
        self.assertEqual(paths, [])
        popen.assert_not_called()
        self.assertEqual(capture._read(self.root / "capture/capture-report.json")["status"], "incomplete")

    def test_asset_hash_change_does_not_start_process(self):
        self.asset.write_bytes(b"unexpected asset")
        with mock.patch.object(capture.subprocess, "Popen") as popen:
            self.assertEqual(capture.capture_runs(self.build, self.root / "capture", self.env,
                self.provenance, {self.asset_id: self.asset}), [])
        popen.assert_not_called()
        self.assertEqual(capture._read(self.root / "capture/capture-report.json")["status"], "failed")

    def test_existing_output_is_never_reused(self):
        directory = self.root / "capture"
        directory.mkdir()
        (directory / "keep").write_text("existing evidence")
        with self.assertRaises(FileExistsError):
            capture.capture_runs(self.build, directory, self.env, self.provenance, {})
        self.assertEqual((directory / "keep").read_text(), "existing evidence")

    def test_staged_shader_manifest_rejects_a_changed_file(self):
        path = self.root / "stage.json"
        entries = [{"relative_path": name, "source_readable_sha256": value, "staged_readable_sha256": value}
                   for name, value in self.provenance["shaders"].items()]
        entries[0]["staged_readable_sha256"] = "f" * 64
        capture._write(path, {"files": entries})
        with self.assertRaises(ValueError):
            capture._stage_audit(path, self.provenance["shaders"])


if __name__ == "__main__":
    unittest.main()
