"""Offline, on-demand file comparisons; never launches the slicing engine."""
import contextlib
import io
import tempfile
import unittest
from pathlib import Path
from unittest import mock
import common
import main


class GcodeCompareTests(unittest.TestCase):
    def compare(self, reference, candidate, *extra):
        with mock.patch('fingerprint.run_case') as slicer, contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            code = main.main(['gcode-compare', '--reference', str(reference), '--candidate', str(candidate), *extra])
        slicer.assert_not_called()
        return code

    def test_volatile_metadata_only_is_equal_without_creating_baseline(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            a, b = root/'a.gcode', root/'b.gcode'
            a.write_text('; generated at yesterday\nG1 X1 E2 F100\n', encoding='utf-8')
            b.write_text('; generated at today\nG1 X1 E2 F100\n', encoding='utf-8')
            self.assertEqual(0, self.compare(a, b))
            self.assertEqual({'a.gcode', 'b.gcode'}, {p.name for p in root.iterdir()})

    def test_commands_cfg_and_eof_changes_are_not_filtered(self):
        for old, new in [('M73 P1', 'M73 P2'), ('G1 X1 F100 E2', 'G1 X1 F101 E2'),
                         ('G1 X1 F100 E2', 'G1 X1 F100 E3'), ('M106 S100', 'M106 S200'),
                         ('G2 X1 I2', 'G2 X1 I3'), ('; cfg = 1', '; cfg = 2'), ('G1 X1', 'G1 X1\nM107')]:
            with self.subTest(old=old), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                a, b, report = root/'a.gcode', root/'b.gcode', root/'result.json'
                a.write_text(old+'\n', encoding='utf-8')
                b.write_text(new+'\n', encoding='utf-8')
                self.assertEqual(1, self.compare(a, b, '--result-json', str(report)))
                saved = common.read_json(report)
                self.assertEqual('different', saved['status'])
                self.assertTrue(saved['changed_line_ranges'])

    def test_errors_and_input_overwrite_are_rejected(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            a, b = root/'a.gcode', root/'b.gcode'
            a.write_text('G1 X1\n', encoding='utf-8')
            self.assertEqual(2, self.compare(a, b))
            b.write_text('G1 X2\n', encoding='utf-8')
            original = a.read_bytes()
            self.assertEqual(2, self.compare(a, b, '--result-json', str(a)))
            self.assertEqual(original, a.read_bytes())


if __name__ == '__main__':
    unittest.main()
