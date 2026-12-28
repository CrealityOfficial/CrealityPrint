"""Only formal module/G-code baselines are persisted; no model is sliced."""
from pathlib import Path
from types import SimpleNamespace
import tempfile
import unittest
from unittest import mock
import contextlib
import io
import fingerprint


class FormalFingerprintTests(unittest.TestCase):
    def test_record_only_creates_formal_files_and_keeps_module_contracts(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            model = root/'model.3mf'
            model.write_bytes(b'offline fixture')
            case = dict(name='fixture', input=model.name, plate=1, modules=['support'])
            baseline = root/'baselines'
            baseline.mkdir()
            report = dict(schema_version=1, plates=[dict(plate_id=1, fingerprints=[
                dict(path='module.support.input', fingerprint='input-sentinel'),
                dict(path='module.support.output', fingerprint='output-sentinel'),
            ])])
            gcode = dict(schema=1, case='fixture', input=model.name,
                         input_sha256='fixture', plate=1, args=[], outputs={})
            args = SimpleNamespace(mode='record', timeout=1, module='support',
                                   seam_evidence=False, result_json=None)
            with mock.patch.object(fingerprint, 'run_case', return_value=(gcode, report, .01)), contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(0, fingerprint.run_gcode(args, root/'manifest.json', root/'slicer.exe', baseline, [case], root/'runs'))
                self.assertEqual(0, fingerprint.run_module(args, root/'manifest.json', root/'slicer.exe', baseline, [case], root/'runs'))
            self.assertEqual({'fixture.gcode-baseline.json', 'fixture.module-baseline.json'}, {p.name for p in baseline.iterdir()})
            formal = fingerprint.read_json(baseline/'fixture.module-baseline.json')['modules']['support']
            self.assertEqual('input-sentinel', formal['input_fingerprints']['plates'][0]['fingerprints'][0]['fingerprint'])
            self.assertEqual('output-sentinel', formal['output_fingerprints']['plates'][0]['fingerprints'][0]['fingerprint'])
            # A stale/invalid old diagnostic file must no longer be read.
            (baseline/'fixture.diagnostics-baseline.json').write_text('invalid old diagnostic', encoding='utf-8')
            args.mode = 'check'
            with mock.patch.object(fingerprint, 'run_case', return_value=(gcode, report, .01)), contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(0, fingerprint.run_gcode(args, root/'manifest.json', root/'slicer.exe', baseline, [case], root/'runs'))
                self.assertEqual(0, fingerprint.run_module(args, root/'manifest.json', root/'slicer.exe', baseline, [case], root/'runs'))

    def test_stability_capture_keeps_formal_report_without_diagnostic_baseline(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            case = dict(name='fixture', input='model.3mf', plate=1)
            report = dict(schema_version=1, plates=[dict(plate_id=1, fingerprints=[dict(path='module.support.output', fingerprint='sentinel')])])
            args = SimpleNamespace(mode='capture', timeout=1, result_json=root/'result.json')
            with mock.patch.object(fingerprint, 'run_case', return_value=({'outputs': {}}, report, .01)), contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(0, fingerprint.run(args, root/'manifest.json', root/'slicer.exe', root/'baselines', [case], root/'runs'))
            saved = fingerprint.read_json(args.result_json)
            self.assertEqual(report, saved['cases'][0]['fingerprint_report'])
            self.assertFalse((root/'baselines').exists())

    def module_snapshot(self, module='support'):
        def report(direction):
            return dict(schema_version=1, plates=[dict(plate_id=1, fingerprints=[
                dict(path=f'module.{module}.{direction}', fingerprint=direction)])])
        return dict(schema=1, case='case', input='model.3mf', input_sha256='hash', plate=1, args=[],
                    module=module, input_fingerprints=report('input'), output_fingerprints=report('output'))

    def test_update_and_add_module_preserve_other_modules(self):
        import copy
        document = fingerprint.merge_module_baseline(None, self.module_snapshot())
        document = fingerprint.merge_module_baseline(document, self.module_snapshot('wall'))
        original = copy.deepcopy(document)
        changed = self.module_snapshot()
        changed['output_fingerprints']['plates'][0]['fingerprints'][0]['fingerprint'] = 'new-output'
        updated = fingerprint.merge_module_baseline(document, changed)
        self.assertEqual(original, document)
        self.assertEqual(original['modules']['wall'], updated['modules']['wall'])
        selected = fingerprint.select_module_baseline(updated, 'support')
        self.assertEqual(changed['output_fingerprints'], selected['output_fingerprints'])

    def test_changed_common_input_cannot_leave_other_modules_stale(self):
        document = fingerprint.merge_module_baseline(None, self.module_snapshot())
        document = fingerprint.merge_module_baseline(document, self.module_snapshot('wall'))
        changed = self.module_snapshot()
        changed['input_sha256'] = 'different-model'
        with self.assertRaises(ValueError):
            fingerprint.merge_module_baseline(document, changed)

    def test_missing_module_is_not_a_pass(self):
        import common
        document = fingerprint.merge_module_baseline(None, self.module_snapshot('wall'))
        with self.assertRaises(ValueError):
            fingerprint.select_module_baseline(document, 'support')
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root/'baselines').mkdir()
            fingerprint.write_json(root/'baselines/case.module-baseline.json', document)
            cases = [dict(name='case', modules=['support'])]
            with self.assertRaises(FileNotFoundError):
                common.preflight_baselines(root, cases, 'module', 'support')
            runnable, skipped = common.split_baselines(root, cases, 'module', 'support')
            self.assertEqual([], runnable)
            self.assertEqual('missing_module_baseline', skipped[0]['reason'])

    def test_module_input_change_remains_incomparable(self):
        expected = self.module_snapshot()
        current = self.module_snapshot()
        current['input_fingerprints']['plates'][0]['fingerprints'][0]['fingerprint'] = 'changed-input'
        document = fingerprint.merge_module_baseline(None, expected)
        self.assertTrue(fingerprint.compare_module_input(fingerprint.select_module_baseline(document, 'support'), current))


if __name__ == '__main__':
    unittest.main()
