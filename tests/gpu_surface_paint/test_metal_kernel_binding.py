"""Build-time integrity regression: stale generated kernels must fail closed."""
import importlib.util
from pathlib import Path
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location(
    "generate_metal", ROOT / "tools/gpu_surface_paint/generate_metal.py")


class KernelBindingTests(unittest.TestCase):
    def test_production_sources_and_generated_payload_are_bound(self):
        module = importlib.util.module_from_spec(SPEC)
        SPEC.loader.exec_module(module)
        module.verify(ROOT)

    def test_modified_source_and_modified_payload_are_rejected(self):
        module = importlib.util.module_from_spec(SPEC)
        SPEC.loader.exec_module(module)
        import json
        manifest = json.loads((ROOT / module.MANIFEST).read_text())
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for name in (*manifest["files"], str(module.MANIFEST)):
                dest = root / name
                dest.parent.mkdir(parents=True, exist_ok=True)
                dest.write_bytes((ROOT / name).read_bytes())
            module.verify(root)
            for name in manifest["files"]:
                dest = root / name
                original = dest.read_bytes()
                dest.write_bytes(original + b"\n// stale\n")
                with self.assertRaises(ValueError, msg=name):
                    module.verify(root)
                dest.write_bytes(original)


if __name__ == "__main__":
    unittest.main()
