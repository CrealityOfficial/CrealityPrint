"""Small real-file controls for native readable resource staging."""
import hashlib
import importlib.util
import os
from pathlib import Path
import stat
import tempfile
import unittest


class NativeResourceControls(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        path = Path(__file__).with_name('native_resources.py')
        if not path.is_file():
            raise AssertionError('native resource staging helper is missing')
        spec = importlib.util.spec_from_file_location('native_resources_helper', path)
        cls.helper = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(cls.helper)

    def fixture(self, root):
        source = root/'source resources'
        (source/'shaders'/'140').mkdir(parents=True)
        (source/'shaders'/'140'/'draw.fs').write_bytes(b'#version 140\nvoid main() {}\n')
        (source/'shaders'/'compute.cs').write_bytes(b'#version 430\n// exact readable bytes\r\n')
        (source/'data file.txt').write_bytes(b'profile data\x00\xff')
        return source

    def test_shader_bytes_mapping_and_source_are_preserved(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp); source = self.fixture(root); destination = root/'staged resources'
            originals = {path.relative_to(source): path.read_bytes() for path in source.rglob('*') if path.is_file()}
            bindings = self.helper.stage_resources(source, destination)
            expected = {str(destination/name): hashlib.sha256(data).hexdigest() for name, data in originals.items()}
            expected[str(source/'data file.txt')] = hashlib.sha256(b'profile data\x00\xff').hexdigest()
            self.assertEqual(bindings, expected)
            for name, data in originals.items():
                self.assertEqual((source/name).read_bytes(), data)
                self.assertEqual((destination/name).read_bytes(), data)
            self.assertEqual(list(destination.rglob('*.plaintext-fixture')), [])

    def test_existing_destination_is_refused_without_changes(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp); source = self.fixture(root); destination = root/'existing'
            destination.mkdir(); (destination/'keep.txt').write_text('keep', encoding='utf-8')
            with self.assertRaises(FileExistsError): self.helper.stage_resources(source, destination)
            self.assertEqual((destination/'keep.txt').read_text(encoding='utf-8'), 'keep')
            self.assertFalse((destination/'shaders').exists())

    @unittest.skipUnless(os.name == 'nt', 'directory junction control requires Windows')
    def test_nonshader_directory_is_a_junction_without_recursive_binding(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp); source = self.fixture(root); destination = root/'staged resources'
            name = "profiles [fixture]' $(unexpected)"
            directory = source/name; directory.mkdir()
            (directory/'preset.json').write_text('{"source":true}', encoding='utf-8')
            bindings = self.helper.stage_resources(source, destination)
            link = destination/name
            self.assertTrue(link.lstat().st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT)
            self.assertEqual((link/'preset.json').read_text(encoding='utf-8'), '{"source":true}')
            self.assertNotIn(str(link/'preset.json'), bindings)
            self.assertNotIn(str(directory/'preset.json'), bindings)
            self.assertEqual((directory/'preset.json').read_text(encoding='utf-8'), '{"source":true}')


if __name__ == '__main__':
    unittest.main()
