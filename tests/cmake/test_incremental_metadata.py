"""Run with python3 -m unittest discover -s tests/cmake on macOS or in a VS developer shell."""

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]


WINDOWS = sys.platform == "win32"


@unittest.skipUnless(WINDOWS or sys.platform == "darwin", "Requires MSVC or Apple Clang")
class BuildMetadataTest(unittest.TestCase):
    def test_metadata_change_leaves_pch_intact(self):
        for tool in ("cmake", "ninja", "cl" if WINDOWS else "ccache"):
            if not shutil.which(tool):
                self.skipTest(f"Missing {tool}")

        with tempfile.TemporaryDirectory(prefix="build metadata ") as directory:
            source = Path(directory)
            build = source / "build"
            generated = build / "src/libslic3r"
            env = dict(os.environ, CCACHE_DIR=str(source / "cache"),
                       CCACHE_STATSLOG=str(source / "stats"))
            for name in ("cmake/buildinfo.h.in", "src/libslic3r/BuildMetadata.hpp",
                         "src/libslic3r/BuildMetadata.inc.in", "src/libslic3r/libslic3r_version.h.in",
                         "src/libslic3r/common_header/common_header.cpp",
                         "src/libslic3r/common_header/common_header.h"):
                dest = source / name
                dest.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(ROOT / name, dest)

            (source / "CMakeLists.txt").write_text("""
cmake_minimum_required(VERSION 3.20)
if(WIN32 AND CREALITY_WINDOWS_INCREMENTAL)
    include("${ROOT}/cmake/MSVCNinjaEncoding.cmake")
endif()
project(probe LANGUAGES CXX)
include("${ROOT}/cmake/modules/git.cmake")
include("${ROOT}/cmake/BuildInfoUtil.cmake")
set(GENERATE_ORCA_HEADER ON)
set(SLIC3R_VERSION "${CREALITYPRINT_VERSION}")
__build_info_slic3r_header()
configure_file(src/libslic3r/libslic3r_version.h.in src/libslic3r/libslic3r_version.h @ONLY)
if(APPLE)
    find_program(CCACHE ccache REQUIRED)
    set(CMAKE_CXX_COMPILER_LAUNCHER "/bin/bash;${ROOT}/scripts/macos_ccache_launcher.sh;${CCACHE}")
    list(APPEND CMAKE_CXX_COMPILE_OPTIONS_CREATE_PCH -Xclang -fno-pch-timestamp)
elseif(MSVC)
    include("${ROOT}/cmake/MSVCNinjaEncoding.cmake")
endif()
add_executable(probe main.cpp src/libslic3r/common_header/common_header.cpp)
target_compile_features(probe PRIVATE cxx_std_17)
target_include_directories(probe PRIVATE "${CMAKE_BINARY_DIR}/src/libslic3r" src/libslic3r)
target_precompile_headers(probe PRIVATE "${CMAKE_BINARY_DIR}/src/libslic3r/libslic3r_version.h"
                                        "${CMAKE_BINARY_DIR}/src/libslic3r/buildinfo.h")
""")
            (source / "main.cpp").write_text("""
#include "common_header/common_header.h"
#include <iostream>
int main() {
    using namespace Slic3r::CxBuildInfo;
    if (getVersion() != SLIC3R_VERSION || getBuildId() != SLIC3R_BUILD_ID)
        return 1;
    std::cout << getVersion() << " " << getBuildId() << " " << MAIN_GIT_HASH;
}
""")

            platform = "WINDOWS" if WINDOWS else "MACOS"
            generator = "Ninja Multi-Config" if WINDOWS else "Ninja"
            executable = build / ("Release/probe.exe" if WINDOWS else "probe")

            def compile_and_check(number, commit, incremental):
                version = f"8.0.0.{number}"
                subprocess.run([
                    "cmake", "-S", source, "-B", build, "-G", generator, f"-DROOT={ROOT}",
                    f"-DCREALITY_{platform}_INCREMENTAL={incremental}", f"-DSLIC3R_BUILD_ID={number}",
                    f"-DCREALITYPRINT_VERSION={version}", f"-DBUILD_VERSION_HASH={commit}",
                ], env=env, check=True, stdout=subprocess.DEVNULL)
                subprocess.run(["cmake", "--build", build, "--config", "Release"], env=env, check=True)
                output = subprocess.check_output([executable], text=True)
                self.assertEqual(output, f"{version} {number} {commit}")

            compile_and_check(1, "first", "ON")
            stable = [generated / "libslic3r_version.h", generated / "buildinfo.h",
                      next(build.rglob("*.pch")), next(build.rglob("main.cpp.obj" if WINDOWS else "main.cpp.o"))]
            before = [p.stat().st_mtime_ns for p in stable]
            compile_and_check(2, "second", "ON")
            self.assertEqual(before, [p.stat().st_mtime_ns for p in stable])
            if not WINDOWS:
                stats = (source / "stats").read_text()
                self.assertIn("main.cpp", stats)
                self.assertNotIn("common_header.cpp", stats)
            compile_and_check(3, "third", "OFF")
            self.assertIn('#define SLIC3R_VERSION "8.0.0.3"', (generated / "libslic3r_version.h").read_text())
