"""Offline checks for the compact performance baseline policy."""
import contextlib
import copy
import io
from pathlib import Path
import tempfile
import unittest
from unittest import mock
from types import SimpleNamespace

import performance


class PerformanceSummaryTests(unittest.TestCase):
    def reports(self):
        def metric(path, value):
            return dict(path=path, call_count=1, span_ns=value * 1_000_000,
                        sum_ns=value * 1_000_000, samples=[], plate_spans=[])
        return [dict(measurements=[
            metric('path.slice.process', process),
            metric('path.gcode.export', export),
            metric('path.support.total', 4),
            metric('path.wall.total', 2),
            metric('path.infill.total', 3),
            metric('path.support.organic.create_nodes', 1),
        ]) for process, export in [(10, 100), (20, 30), (100, 20)]]

    def summarize(self, reports, **kwargs):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            model = root/'model.3mf'
            model.write_bytes(b'fixture')
            exe = root/'CrealityPrint.exe'
            exe.write_bytes(b'fixture')
            return performance.summarize(
                dict(name='fixture', input='model.3mf', plate=1), model, exe,
                'support', dict(input_fingerprints={}), reports, **kwargs)

    def test_baseline_stores_major_metrics_and_derives_total_without_mutation(self):
        reports = self.reports()
        original = copy.deepcopy(reports)
        summary = self.summarize(reports)
        self.assertEqual(original, reports)
        detailed = self.summarize(copy.deepcopy(reports), include_details=True)
        compact = performance.measurement_map(summary)
        full = performance.measurement_map(detailed)
        self.assertEqual(set(performance.SUMMARY_PATHS), {m['path'] for m in summary['measurements']})
        self.assertNotIn('path.engine.total', {m['path'] for m in detailed['measurements']})
        self.assertEqual(set(performance.DISPLAY_PATHS), set(compact))
        self.assertIn('path.support.organic.create_nodes', full)
        for path in performance.DISPLAY_PATHS:
            self.assertEqual(full[path], compact[path])
        # Sum each run first: median(110, 50, 120) != median(10, 20, 100) + median(100, 30, 20).
        self.assertEqual([110, 50, 120], compact['path.engine.total']['samples_ms'])
        self.assertEqual(110, compact['path.engine.total']['median_ms'])

    def test_print_summary_does_not_expand_detailed_paths(self):
        summary = self.summarize(self.reports(), include_details=True)
        stream = io.StringIO()
        with contextlib.redirect_stdout(stream):
            performance.print_metric_summary(summary, dict(performance=dict(metrics={
                'path.support.organic.create_nodes': {}})))
        output = stream.getvalue()
        for path in performance.SUMMARY_PATHS:
            self.assertIn(path, output)
        self.assertNotIn('path.support.organic.create_nodes', output)

    def test_existing_threshold_comparison_is_unchanged(self):
        expected = self.summarize(self.reports())
        actual = copy.deepcopy(expected)
        metric = next(m for m in actual['measurements'] if m['path'] == 'path.support.total')
        metric['median_ms'] = 100
        case = dict(performance=dict(metrics={'path.support.total': dict(relative=.05, absolute_ms=50)}))
        self.assertEqual(1, len(performance.compare_performance_metrics(expected, actual, case)))

    def test_old_capture_protocol_is_not_silently_mixed_with_new(self):
        current = self.summarize(self.reports())
        old = copy.deepcopy(current)
        old['environment'].pop('capture_protocol')
        old['environment'].pop('system_tracing')
        differences = performance.compare_performance_context(old, current)
        self.assertTrue(any('capture_protocol' in d for d in differences))
        self.assertTrue(any('system_tracing' in d for d in differences))

    def test_derived_total_rejects_missing_or_misaligned_runs(self):
        report = self.summarize(self.reports())
        process = next(m for m in report['measurements'] if m['path'] == 'path.slice.process')
        process['samples_ms'].pop()
        with self.assertRaises(ValueError):
            performance.measurement_map(report)

    def test_legacy_stored_total_is_not_trusted(self):
        report = self.summarize(self.reports())
        report['measurements'].append(dict(path='path.engine.total', median_ms=999999))
        self.assertEqual(110, performance.measurement_map(report)['path.engine.total']['median_ms'])

    def test_total_threshold_works_without_a_stored_total(self):
        expected = self.summarize(self.reports())
        actual = copy.deepcopy(expected)
        export = next(m for m in actual['measurements'] if m['path'] == 'path.gcode.export')
        export['samples_ms'] = [v + 100 for v in export['samples_ms']]
        export['sum_samples_ms'] = [v + 100 for v in export['sum_samples_ms']]
        case = dict(performance=dict(metrics={'path.engine.total': dict(relative=.05, absolute_ms=50)}))
        self.assertEqual(1, len(performance.compare_performance_metrics(expected, actual, case)))

    def test_scalability_reads_a_derived_total(self):
        import json
        import scalability
        report = self.summarize(self.reports())
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp)/'report.json'
            path.write_text(json.dumps(report), encoding='utf-8')
            self.assertEqual(110, scalability.read_measurements(path)['path.engine.total']['median_ms'])

    def test_generic_performance_does_not_require_support_fingerprints(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            model, exe = root/'model.3mf', root/'slicer.exe'
            model.write_bytes(b'fixture')
            exe.write_bytes(b'fixture')
            tools = root/'tools'
            tools.mkdir()
            for name in ('tracy-capture.exe', 'tracy-csvexport.exe'):
                (tools/name).touch()
            case = dict(name='generic', input=model.name, plate=1,
                        performance=dict(metrics={'path.slice.process': {}, 'path.gcode.export': {}}))
            args = SimpleNamespace(mode='record', module=None, selected_cases=None,
                                   threads=None, count=1, timeout=1)
            measurements = [m for m in self.reports()[0]['measurements'] if m['path'] in {'path.slice.process', 'path.gcode.export'}]
            with mock.patch.object(performance.common, 'DEFAULT_TRACY_TOOLS', tools), \
                    mock.patch.object(performance.fingerprint, 'run_case') as precheck, \
                    mock.patch.object(performance, 'run_slicer'), \
                    mock.patch.object(performance, 'capture_run', return_value=root/'trace.tracy'), \
                    mock.patch.object(performance, 'export_trace', return_value=root/'trace.csv'), \
                    mock.patch.object(performance, 'parse_trace_csv', return_value=measurements), \
                    contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(0, performance.run(args, root/'manifest.json', exe, root/'baselines', [case], root/'runs'))
            precheck.assert_not_called()
            report = performance.common.read_json(root/'baselines/generic.performance-baseline.json')
            self.assertIsNone(report['module'])
            self.assertNotIn('input_fingerprints', report)
            self.assertEqual([], performance.compare_performance_context(report, report))
            self.assertEqual({'path.slice.process', 'path.gcode.export'}, {m['path'] for m in report['measurements']})

    def test_record_writes_generic_performance_baseline_filename(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root/'model.3mf').write_bytes(b'offline fixture')
            exe = root/'slicer.exe'
            exe.write_bytes(b'offline fixture')
            tools = root/'tools'
            tools.mkdir()
            for name in ('tracy-capture.exe', 'tracy-csvexport.exe'):
                (tools/name).write_bytes(b'offline fixture')
            baseline = root/'baselines'
            baseline.mkdir()
            case = dict(name='fixture', input='model.3mf', plate=1,
                        performance=dict(metrics={'path.support.total': dict(relative=.05, absolute_ms=50)}))
            args = SimpleNamespace(mode='record', module='support', selected_cases=None,
                                   threads=None, count=1, timeout=1)
            measurements = self.reports()[0]['measurements']
            with mock.patch.object(performance.common, 'DEFAULT_TRACY_TOOLS', tools), \
                    mock.patch.object(performance.fingerprint, 'run_case', return_value=(None, {}, .01)), \
                    mock.patch.object(performance.fingerprint, 'create_module_input_snapshot', return_value={'input_fingerprints': {}}), \
                    mock.patch.object(performance, 'run_slicer'), \
                    mock.patch.object(performance, 'capture_run', return_value=root/'trace.tracy'), \
                    mock.patch.object(performance, 'export_trace', return_value=root/'trace.csv'), \
                    mock.patch.object(performance, 'parse_trace_csv', side_effect=[
                        [m for m in measurements if m['path'] != 'path.gcode.export'], measurements]), \
                    contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(0, performance.run(args, root/'manifest.json', exe, baseline, [case], root/'runs'))
            self.assertEqual({'fixture.performance-baseline.json'}, {p.name for p in baseline.iterdir()})
            self.assertTrue((root/'runs/fixture/run-01/attempt-01').is_dir())
            self.assertTrue((root/'runs/fixture/run-01/attempt-02').is_dir())


if __name__ == '__main__':
    unittest.main()
