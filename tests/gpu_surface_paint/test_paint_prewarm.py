"""Run against a built application on a supported GPU with an active desktop."""
import os
from pathlib import Path
import subprocess
import sys
import unittest


@unittest.skipUnless(os.getenv("CREALITY_PRINTER_PATH"), "Set CREALITY_PRINTER_PATH to the executable")
class PaintPrewarmTest(unittest.TestCase):
    def run_helper(self, disabled=False):
        exe = Path(os.environ["CREALITY_PRINTER_PATH"]).resolve()
        if exe.suffix == ".app":
            exe = exe / "Contents/MacOS/CrealityPrint"
        flag = "--prewarm-metal-paint" if sys.platform == "darwin" else "--prewarm-gl-paint"
        env = os.environ.copy()
        env["CREALITY_GPU_PAINT"] = "off" if disabled else "1"
        # Allow for process startup before the helper starts its watchdog.
        timeout = 40 if sys.platform == "darwin" else 70
        return subprocess.run([str(exe), flag], cwd=exe.parent, env=env,
                              capture_output=True, timeout=timeout)

    def test_helper_exits_without_starting_editor(self):
        for _ in range(2):
            result = self.run_helper()
            self.assertEqual(result.returncode, 0, result.stderr)
            if sys.platform == "darwin":
                self.assertEqual(result.stderr.count(b"gpu_paint_metal_prewarm ready"), 1)

    @unittest.skipIf(sys.platform == "darwin", "Metal launch is gated by the editor")
    def test_gl_helper_respects_environment_disable(self):
        result = self.run_helper(disabled=True)
        self.assertEqual(result.returncode, 1, result.stderr)


if __name__ == "__main__":
    unittest.main()
