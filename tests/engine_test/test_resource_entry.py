"""Portable entry checks: no slicer launch and no change to original manifests."""
import contextlib
import io
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import resource_main


class PortableEntryTests(unittest.TestCase):
    def test_flat_and_engine_layouts(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            entry = root / 'tests'
            entry.mkdir()
            self.assertIsNone(resource_main.default_manifest(entry))
            (entry / 'manifest.json').write_text('{}')
            self.assertEqual(resource_main.default_manifest(entry), entry / 'manifest.json')
            portable = root / 'tests/resource_test'
            engine = root / 'tests/engine_test/baseline'
            portable.mkdir()
            engine.mkdir(parents=True)
            (engine / 'manifest.json').write_text('{}')
            self.assertEqual(resource_main.default_manifest(portable), engine / 'manifest.json')

    def test_file_directory_and_json_keep_original_entry(self):
        with tempfile.TemporaryDirectory() as tmp:
            entry = Path(tmp)
            with patch.object(resource_main, '__file__', str(entry / 'main.py')):
                for inputs in (['--input', 'model.3mf'], ['--input', 'models'], ['--manifest', 'cases.json']):
                    with patch.object(resource_main.gui_resources, 'run', return_value=0) as runner:
                        self.assertEqual(resource_main.main(['resource-test', '--collect-only',
                                                            '--count', '5', '--work-dir', 'out', *inputs]), 0)
                        args = runner.call_args.args[0]
                        self.assertEqual(args.count, 5)
                        self.assertEqual(args.mode, 'collect')
                        if inputs[0] == '--input':
                            self.assertEqual(args.manifest, entry / 'manifest.json')

    def test_missing_input_is_explained_before_launch(self):
        with tempfile.TemporaryDirectory() as tmp:
            with patch.object(resource_main, '__file__', str(Path(tmp) / 'main.py')):
                with contextlib.redirect_stderr(io.StringIO()) as error:
                    with self.assertRaises(SystemExit) as raised:
                        resource_main.main(['resource-test', '--collect-only', '--work-dir', 'out'])
                self.assertEqual(raised.exception.code, 2)
                self.assertIn('--input', error.getvalue())
                self.assertIn('--manifest', error.getvalue())


if __name__ == '__main__':
    unittest.main()
