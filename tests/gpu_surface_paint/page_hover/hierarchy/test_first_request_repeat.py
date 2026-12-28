"""Sequential first-request sample aggregation contract, without processes or GL."""
import contextlib
import copy
import importlib
import io
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import run_cpu_sparse_page as driver


class FirstRequestRepeat(unittest.TestCase):
    def module(self):
        path = Path(__file__).with_name('run_first_request_repeat.py')
        self.assertTrue(path.is_file(), 'first-request repeat driver is absent')
        return importlib.import_module('run_first_request_repeat')

    def test_all_three_samples_are_used_and_nonfinite_or_partial_sets_are_rejected(self):
        module = self.module()
        result = module.summarize([300., 100., 200.])
        self.assertEqual(result, dict(count=3, samples_ms=[300., 100., 200.],
            min_ms=100., median_ms=200., max_ms=300., mean_ms=200., sample_stddev_ms=100.))
        for values in ([100., 200.], [100., 200., 300., 400.], [100., float('nan'), 300.],
                       [100., float('inf'), 300.], [100., 0., 300.], [100., True, 300.]):
            with self.subTest(values=values), self.assertRaises(RuntimeError): module.summarize(values)

    def test_main_runs_serially_stops_on_failure_and_keeps_incomplete_evidence(self):
        module = self.module()
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary); output = root/'out/repeat'; build = root/'build'
            frozen = dict(source_files={}, bindings={}, source_manifest_sha256='a'*64, executable_sha256='b'*64)
            calls = []
            def run(args):
                calls.append(args)
                return 0 if len(calls) == 1 else 1
            sample = dict(native_pid=1, cpu_selection_ms=100., setup_total_ms=1000., report='first', report_sha256='c'*64)
            with patch.object(module.native, 'ROOT', root), patch.object(module, 'freeze_inputs', return_value=frozen), \
                 patch.object(module.native, 'bookend'), patch.object(module.driver, 'verify_gui_policy', return_value={}), \
                 patch.object(module.driver, 'main', side_effect=run), \
                 patch.object(module, 'collect_run', return_value=sample), contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(module.main(['--build-dir', str(build), '--output', str(output)]), 1)
            report = module.native.read_json(output/'report.json')
            self.assertEqual(len(calls), 2)
            self.assertEqual(len(report['runs']), 1)
            self.assertEqual(report['status'], 'recorded_incomplete')
            self.assertIsNone(report['statistics'])
            self.assertFalse(report['correctness_qualified'])
            self.assertFalse(report['acceptance_complete'])
            self.assertTrue(all('--single-page-first-request' in args for args in calls))
            self.assertNotEqual(calls[0][calls[0].index('--output')+1], calls[1][calls[1].index('--output')+1])

    def test_collect_refuses_identity_partial_process_gui_and_safety_changes(self):
        module = self.module()
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary); output = root/'run-01'; output.mkdir()
            shared = {str(root/'runtime.dll'): 'c'*64}
            frozen = dict(source_files={}, bindings=shared.copy(), source_manifest_sha256='a'*64, executable_sha256='b'*64)
            freeze = dict(source_files={}, bindings=shared.copy(), source_manifest_sha256='a'*64,
                large_cost=True, single_page_first_request=True, encoding_granularity_experiments=False,
                cache_check_experiments=False, memoized_page_experiments=False, coexisting_gui=None)
            worker = dict(status='recorded_complete', correctness_qualified=True, selection_complete=True,
                native_pid=13, natural_native_exit=True, native_exit_code=0, inputs_unchanged=True,
                nonexclusive_diagnostic=False, performance_qualified=False, acceptance_complete=False,
                gui_tested=False, gpu_outline_tested=False,
                native_metrics=dict(setup_total_ms=1000., queries=[dict(cpu_selection_ms=100.)]))
            gui = dict(gui_processes=[], external_instance=None)
            report = dict(worker, schema=driver.SCHEMA, source_manifest_sha256='a'*64, executable_sha256='b'*64,
                coexisting_gui_requested_pid=None, coexisting_gui_frozen=None,
                execution=dict(exit_code=0, timed_out=False),
                owned_job=dict(exit_code=0, timed_out=False, ownership='existing NativeRunner suspended child assigned to KILL_ON_JOB_CLOSE Job before resume'),
                process_safety=dict(samples=2, query_errors=[], sampler_errors=[], memory_guard_failure=None),
                artifact_hashes={}, external_instance_before_staging=gui,
                external_instance_before_native=gui, external_instance_after_native=gui, external_instance_final=gui)
            def write():
                module.native.write_json(output/'execution-freeze.json', freeze)
                report['execution_freeze_sha256'] = module.native.sha256(output/'execution-freeze.json')
                module.native.write_json(output/'metrics.json', worker['native_metrics'])
                module.native.write_json(output/'worker-report.json', worker)
                module.native.write_json(output/'owned-job-result.json', report['owned_job'])
                report['artifact_hashes'] = {str(output/name): module.native.sha256(output/name)
                    for name in ('metrics.json','worker-report.json','owned-job-result.json','execution-freeze.json')}
                module.native.write_json(output/'report.json', report)
            write()
            with patch.object(module.native, 'bookend'), patch.object(module.driver, 'validate_closed_evidence', return_value=worker):
                result = module.collect_run(output, frozen, set())
                self.assertEqual(result['native_pid'], 13)
                mutations = (('correctness_qualified', False), ('selection_complete', False),
                    ('natural_native_exit', False), ('native_exit_code', 1), ('inputs_unchanged', False),
                    ('nonexclusive_diagnostic', True), ('gui_tested', True), ('acceptance_complete', True),
                    ('source_manifest_sha256', 'd'*64), ('executable_sha256', 'd'*64),
                    ('external_instance_final', dict(gui_processes=[{'Id': 77}], external_instance=None)),
                    ('process_safety', dict(samples=2, query_errors=[], sampler_errors=[], memory_guard_failure='pressure')))
                for key, value in mutations:
                    original = report[key]; report[key] = value; write()
                    with self.subTest(key=key), self.assertRaises(RuntimeError): module.collect_run(output, frozen, set())
                    report[key] = original
                write()
                with self.assertRaises(RuntimeError): module.collect_run(output, frozen, {13})
                freeze['bindings'][str(root/'runtime.dll')] = 'd'*64; write()
                with self.assertRaises(RuntimeError): module.collect_run(output, frozen, set())
                freeze['bindings'] = shared.copy()
                freeze['single_page_first_request'] = False; write()
                with self.assertRaises(RuntimeError): module.collect_run(output, frozen, set())


if __name__ == '__main__': unittest.main()
