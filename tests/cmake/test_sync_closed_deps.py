"""Exercise branch-local dependency selection without building the slicer."""

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
KM = Path("CR_KM_RECIPE/cr_km_recipe")
FILL = Path("CR_CLOSED/CR_FILLTENSOR/cr_FillTensor")


@unittest.skipUnless(shutil.which("cmake") and shutil.which("ninja"), "requires CMake and Ninja")
class ClosedDepsTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="closed deps ")
        self.addCleanup(tmp.cleanup)
        self.source = Path(tmp.name)
        self.build = self.source / "build"
        self.deps = self.source / "deps"
        for path in (KM, FILL):
            shutil.copytree(ROOT / "deps" / path, self.deps / path)
        (self.source / "CMakeLists.txt").write_text(
            """cmake_minimum_required(VERSION 3.13)
project(sync_probe NONE)
set(CMAKE_SYSTEM_NAME "${TEST_OS}")
set(CMAKE_SYSTEM_PROCESSOR "${TEST_CPU}")
set(CMAKE_OSX_ARCHITECTURES "${TEST_OSX_ARCH}")
set(CMAKE_CXX_COMPILER_ARCHITECTURE_ID "${TEST_COMPILER_ARCH}")
include("${SYNC_MODULE}")
creality_sync_closed_deps("${CMAKE_SOURCE_DIR}/deps")
find_library(CP_KM_Recipe cr_km_recipe)
find_library(CP_FILLTENSOR_Gradual cr_FillTensor_library)
file(WRITE "${CMAKE_BINARY_DIR}/selected.txt"
     "${CP_CLOSED_INCLUDE_DIR}\n${CP_KM_Recipe}\n${CP_FILLTENSOR_Gradual}\n")
""", encoding="utf-8")

    def invoke(self, *args, success=True):
        run = subprocess.run(["cmake", *args], stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT, timeout=60)
        output = run.stdout.decode("utf-8", errors="replace")
        self.assertEqual(run.returncode == 0, success, output)
        return output

    def configure(self, system="Windows", cpu="AMD64", mac="", compiler="", success=True):
        return self.invoke(
            "-S", self.source, "-B", self.build, "-G", "Ninja",
            f"-DSYNC_MODULE={(ROOT / 'cmake/SyncClosedDeps.cmake').as_posix()}",
            f"-DTEST_OS={system}", f"-DTEST_CPU={cpu}",
            f"-DTEST_OSX_ARCH={mac}", f"-DTEST_COMPILER_ARCH={compiler}",
            "-DCP_KM_Recipe:FILEPATH=/shared/stale-km.lib",
            "-DCP_FILLTENSOR_Gradual:FILEPATH=/shared/stale-fill.lib", success=success)

    def test_platforms_and_stale_cache(self):
        for system, cpu, mac, platform in [
            ("Windows", "AMD64", "", "win64"),
            ("Darwin", "arm64", "x86_64", "mac/x86_64"),
            ("Darwin", "x86_64", "arm64", "mac/arm64"),
            ("Linux", "amd64", "", "linux/x86_64"),
            ("Linux", "aarch64", "", "linux/arm64"),
        ]:
            with self.subTest(platform=platform):
                self.configure(system, cpu, mac)
                dest = self.build / "closed-deps" / platform
                selected = [Path(p) for p in (self.build / "selected.txt").read_text().splitlines()]
                self.assertEqual(selected[0], dest / "include")
                for i, (path, name) in enumerate([(KM, "cr_km_recipe"), (FILL, "cr_FillTensor_library")], 1):
                    lib = name + ".lib" if system == "Windows" else "lib" + name + ".a"
                    self.assertEqual(selected[i], dest / "lib" / lib)
                    self.assertEqual(selected[i].read_bytes(), (self.deps / path / "lib" / platform / lib).read_bytes())
                    header = Path("include") / (name + ".h")
                    self.assertEqual((dest / header).read_bytes(), (self.deps / path / header).read_bytes())

    def test_incremental_refresh_and_missing_input(self):
        self.configure()
        root = self.build / "closed-deps/win64"
        lib = root / "lib/cr_km_recipe.lib"
        header = root / "include/cr_km_recipe.h"
        timestamp = lib.stat().st_mtime_ns
        self.configure()
        self.assertEqual(lib.stat().st_mtime_ns, timestamp)
        source = self.deps / KM / "lib/win64/cr_km_recipe.lib"
        source.write_bytes(source.read_bytes() + b"changed")
        (self.deps / KM / "include/cr_km_recipe.h").write_bytes(b"// changed\n")
        self.invoke("--build", self.build)
        self.assertEqual(lib.read_bytes(), source.read_bytes())
        self.assertEqual(header.read_bytes(), b"// changed\n")
        source.write_bytes(b"not an archive")
        self.assertIn("Not a static archive", self.configure(success=False))
        source.unlink()
        self.assertIn("Missing file", self.configure(success=False))

    def test_never_pick_the_host_library_for_another_architecture(self):
        self.configure(compiler="ARM64")
        self.assertFalse((self.build / "closed-deps/win64").exists())
        self.assertIn("separately", self.configure("Darwin", "arm64", "arm64;x86_64", success=False))


if __name__ == "__main__":
    unittest.main()
