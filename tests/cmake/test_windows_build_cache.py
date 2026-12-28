"""Exercise workspace reuse without contacting Jenkins or signing binaries."""

from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "scripts"))
from prepare_windows_build import prepare


class WindowsBuildCacheTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()
        self.build = self.root / "build_Release"
        self.identity = {"config": {"BRANCH": "release", "APPNAME": "CrealityPrint"}}
        prepare(self.root, self.identity, False)
        self.obj = self.build / "src/CMakeFiles/main.dir/Release/main.obj"
        self.obj.parent.mkdir(parents=True)
        self.obj.touch()
        for name in ("CMakeCache.txt", ".ninja_deps"):
            (self.build / name).touch()
        (self.build / ".jenkins-pending").rename(self.build / ".jenkins-build")

    def test_reuse_keeps_objects_but_clears_previous_package(self):
        stale = [self.build / name for name in (
            "old.zip", "old.exe", "_CPack_Packages/old", "CrealityPrint/old.dll",
            "src/Release/old.sym.zip", "src/Release/symbols/old.sym",
            "src/Release/signed.dll", "ai_parameter_recommendation/native/Release/signed.exe",
        )]
        for path in stale:
            path.parent.mkdir(parents=True, exist_ok=True)
            path.touch()
        resources = self.root / "resources"
        resources.mkdir()
        (resources / "keep").touch()
        junction = self.build / "src/Release/resources"
        if sys.platform == "win32":
            subprocess.run(["cmd", "/d", "/c", "mklink", "/J", junction, resources], check=True)
        else:
            junction.symlink_to(resources, target_is_directory=True)
        prepare(self.root, self.identity, False)
        self.assertTrue(self.obj.exists())
        self.assertTrue((resources / "keep").exists())
        for path in stale:
            self.assertFalse(path.exists(), path)
        # Interrupted builds have no success marker.
        prepare(self.root, self.identity, False)
        self.assertFalse(self.obj.exists())

    def test_branch_change(self):
        self.identity["config"]["BRANCH"] = "other"
        prepare(self.root, self.identity, False)
        self.assertFalse(self.obj.exists())

    def test_rebuild_dependencies(self):
        prepare(self.root, self.identity, True)
        self.assertFalse(self.obj.exists())

    def test_missing_ninja_dependencies(self):
        (self.build / ".ninja_deps").unlink()
        prepare(self.root, self.identity, False)
        self.assertFalse(self.obj.exists())

    def test_reject_external_install_path(self):
        self.identity["config"]["APPNAME"] = "../outside"
        with self.assertRaises(ValueError):
            prepare(self.root, self.identity, False)
        self.assertTrue(self.obj.exists())
