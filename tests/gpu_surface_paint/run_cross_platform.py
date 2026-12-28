#!/usr/bin/env python3
"""Build/native feedback for Jenkins. This never awards full GUI acceptance."""
import argparse
import contextlib
import datetime
import hashlib
import json
import os
from pathlib import Path
import platform
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]


def sha(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--configuration", default="Release")
    parser.add_argument("--build-only", action="store_true")
    args = parser.parse_args()
    build = args.build_dir.resolve()
    output = args.output.resolve()
    # Reports are new artifacts: do not mix new source with old test evidence.
    output.mkdir(parents=True, exist_ok=False)
    report = {"platform": platform.platform(), "configuration": args.configuration,
              "timestamp_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
              "status": "incomplete", "acceptance_complete": False,
              "scope": "build_and_native_compute", "steps": [],
              "limitations": ["Full GUI/history/save/exit and performance acceptance is still required."]}
    code = 1
    try:
        if not (build / "CMakeCache.txt").is_file():
            raise RuntimeError("Provision the normal application dependencies and CMake build cache first")
        # Freeze all tracked + new non-ignored implementation inputs, including
        # generated kernels, shaders, CMake and the verification driver itself.
        def inputs():
            names = subprocess.check_output(["git", "ls-files", "-c", "-o", "--exclude-standard", "-z", "--",
                "src", "resources/shaders", "tests/gpu_surface_paint", "tools/gpu_surface_paint", "cmake",
                "CMakeLists.txt", "CMakePresets.json", "AGENTS.md", "Jenkinsfile.gpu-paint-cross-platform"], cwd=ROOT).split(b"\0")
            return {os.fsdecode(name).replace("\\", "/"): sha(ROOT / os.fsdecode(name))
                for name in names if name and "__pycache__" not in Path(os.fsdecode(name)).parts
                and (ROOT / os.fsdecode(name)).is_file()}
        report["source_sha256"] = inputs()
        commands = [
            [sys.executable, ROOT / "tools/gpu_surface_paint/generate_metal.py", "--check"],
            ["cmake", "-S", ROOT, "-B", build, "-DSLIC3R_BUILD_GPU_PAINT_TESTS=ON"],
            ["cmake", "--build", build, "--config", args.configuration, "--target",
             "gpu_paint_application", "gpu_paint_compute_backend_tests", "--parallel", "2"],
        ]
        if platform.system() == "Windows":
            commands[-1] += ["--", "/p:CL_MPCount=3", "/nodeReuse:false"]
        if not args.build_only:
            if platform.system() == "Windows":
                sys.path.insert(0, str(ROOT / "tests/gpu_surface_paint/verification"))
                from gate_support import powershell_script, gpu_exclusive, active_gui_processes
                commands.append(powershell_script(ROOT / "tests/gpu_surface_paint/run_regression.ps1", [
                    "-BuildDirectory", build, "-Configuration", args.configuration, "-SkipBuild", "-StageShaderResources",
                    "-TestRegex", "^gpu_paint_compute_backend$", "-OutputDirectory", output / "native"]))
            else:
                commands.append(["ctest", "--test-dir", build, "-C", args.configuration,
                    "-R", "^gpu_paint_compute_backend$", "-j", "1", "--output-on-failure",
                    "--no-tests=error", "--output-junit", output / "native.xml"])
        for index, command in enumerate(commands):
            command = [str(value) for value in command]
            log = output / f"step-{index}.log"
            print("Running:", subprocess.list2cmdline(command), flush=True)
            windows_gpu = index == 3 and platform.system() == "Windows"
            with gpu_exclusive() if windows_gpu else contextlib.nullcontext():
                if windows_gpu:
                    report["existing_gui_processes"] = active_gui_processes()
                    if report["existing_gui_processes"]:
                        raise RuntimeError("A CrealityPrint GUI is running; native execution requires an available desktop")
                with log.open("wb") as stream:
                    result = subprocess.run(command, cwd=ROOT, stdout=stream, stderr=subprocess.STDOUT, timeout=7200)
            report["steps"].append({"command": command, "exit_code": result.returncode, "log": str(log)})
            if result.returncode:
                raise RuntimeError(f"Step {index} failed: {log}")
        after = inputs()
        changed = [name for name in report["source_sha256"].keys() | after.keys()
                   if report["source_sha256"].get(name) != after.get(name)]
        if changed:
            raise RuntimeError(f"Inputs changed during verification: {changed}")
        candidates = list((build / "tests/gpu_surface_paint").rglob("gpu_paint_compute_backend_tests*"))
        report["native_binary_sha256"] = {str(p): sha(p) for p in candidates if p.is_file() and
            (p.suffix == ".exe" or (not p.suffix and os.access(p, os.X_OK)))}
        if not report["native_binary_sha256"]:
            raise RuntimeError("Native test executable was not found")
        runtime = (build / f"gpu-paint-runtime-{args.configuration}.txt").read_text().splitlines()
        if not runtime or any(not Path(name).is_file() for name in runtime):
            raise RuntimeError("Application runtime manifest is missing or incomplete")
        report["application_sha256"] = {name: sha(Path(name)) for name in runtime}
        report["status"] = "build_passed" if args.build_only else "native_passed"
        code = 0
    except Exception as error:
        report["reason"] = str(error)
        print(error, file=sys.stderr)
    finally:
        (output / "report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    return code


if __name__ == "__main__":
    raise SystemExit(main())
