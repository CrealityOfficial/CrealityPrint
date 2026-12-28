"""Keep compatible Ninja intermediates, never reuse signed or packaged output."""

import json
import os
from pathlib import Path
import shutil
import sys


def build_identity(root, env):
    tools = []
    for name in ("cl.exe", "cmake.exe", env["NINJA_EXE"]):
        path = Path(shutil.which(name) or name).resolve(strict=True)
        tools.append([str(path), path.stat().st_mtime_ns])
    return {
        "schema": 1,
        "workspace": str(root),
        "tools": tools,
        "config": {key: env.get(key, "") for key in (
            "BRANCH", "APPNAME", "CUSTOM_TYPE", "BUILD_DEPLIB", "WindowsSDKVersion",
            "VCToolsVersion", "INCLUDE", "LIB", "CL", "_CL_", "LINK", "VSLANG",
        )},
    }


def prepare(root, identity, rebuild_deps):
    build = root / "build_Release"
    app = identity["config"]["APPNAME"].strip('"')
    if not app or Path(app).name != app or app in (".", ".."):
        raise ValueError("Expected a single application directory name")

    # The Release directory can contain a resources junction into the source tree.
    # Python 3.8+ removes junctions without descending into them on Windows.
    if sys.platform == "win32" and sys.version_info < (3, 8):
        raise RuntimeError("Cleaning Windows junctions requires Python 3.8 or newer")
    if build.resolve() != build:
        raise ValueError("Refusing to clean a redirected build directory")
    marker = build / ".jenkins-build"
    state = json.dumps(identity, sort_keys=True)
    compatible = (not rebuild_deps and marker.is_file()
                  and marker.read_text(encoding="utf-8") == state
                  and (build / "CMakeCache.txt").is_file()
                  and (build / ".ninja_deps").is_file())
    if compatible:
        print("Windows incremental build: reusing Ninja objects and precompiled headers")
        marker.unlink()
        # Relink binaries modified by signing. Keep compiler PDBs under CMakeFiles.
        for path in (build / app, build / "_CPack_Packages", build / "src/Release",
                     build / "ai_parameter_recommendation/native/Release"):
            if path.resolve() != path:
                raise ValueError(f"Refusing to clean redirected path {path}")
            if path.exists():
                shutil.rmtree(path)
        for pattern in ("*.zip", "*.exe"):
            for path in build.glob(pattern):
                path.unlink()
    elif build.exists():
        print("Windows incremental build: clean build (incomplete or incompatible cache)")
        shutil.rmtree(build)

    build.mkdir(exist_ok=True)
    # Only a successful compile promotes this file to .jenkins-build.
    (build / ".jenkins-pending").write_text(state, encoding="utf-8")


if __name__ == "__main__":
    workspace = Path(__file__).resolve().parents[1]
    if Path.cwd().resolve() != workspace:
        raise RuntimeError("Run from the source root")
    prepare(workspace, build_identity(workspace, os.environ),
            os.environ["REBUILD_DEPS_REQUESTED"] == "1")
