"""First native query contract and full original-oracle regression; no GL."""
import contextlib
import copy
import io
from pathlib import Path
import struct
import tempfile
import time
from types import SimpleNamespace
import unittest
from unittest.mock import patch

import run_cpu_sparse_page as driver
import test_cpu_sparse_page_granularity as granularity


def metrics():
    data = granularity.metrics()
    data.update(schema='gpu_fill_current_page_first_request_v1',
                prior_selection_queries=0, query_execution_order=['page1'])
    data['queries'] = [data['queries'][2]]
    data['queries'][0]['selection_query_ordinal'] = 0
    return data


class FirstRequestParser(unittest.TestCase):
    def validate(self, value):
        self.assertTrue(hasattr(driver, 'validate_first_request_metrics'), 'first-request validator is absent')
        return driver.validate_first_request_metrics(value)

    def test_cli_is_explicit_exclusive_and_requires_large_cost(self):
        base = ['--build-dir', '.', '--output', 'out/new']
        self.assertIs(getattr(driver.parse_args(base), 'single_page_first_request', None), False)
        with contextlib.redirect_stderr(io.StringIO()):
            try: args = driver.parse_args(base+['--large-cost', '--single-page-first-request'])
            except SystemExit: self.fail('first-request CLI is absent')
        self.assertTrue(args.single_page_first_request)
        for flags in (['--single-page-first-request'],
                      ['--large-cost', '--single-page-first-request', '--encoding-granularity-experiments'],
                      ['--large-cost', '--single-page-first-request', '--memoized-page-experiments'],
                      ['--large-cost', '--single-page-first-request', '--cache-check-experiments']):
            with self.subTest(flags=flags), contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                driver.parse_args(base+flags)

    def test_one_first_unprofiled_single_page_requires_real_terminal_proofs_and_caps(self):
        result = self.validate(metrics())
        self.assertTrue(result['selection_complete'])
        for key in ('correctness_qualified', 'performance_qualified', 'acceptance_complete', 'gui_tested'):
            self.assertIs(result[key], False)
        for key, value in (('prior_selection_queries', 1), ('prior_selection_queries', False),
                           ('query_execution_order', ['baseline', 'page1']),
                           ('original_annotation_retained', False), ('work_prefix_drained', False),
                           ('source_provenance', 2), ('full_snapshot_prepared', True)):
            data = metrics(); data[key] = value
            with self.subTest(key=key, value=value), self.assertRaises(RuntimeError): self.validate(data)
        for key, value in (('selection_query_ordinal', 1), ('selection_query_ordinal', False),
                           ('encoding_pages', 64), ('profile_enabled', True),
                           ('children_memo_enabled', False), ('validation_batch', 1),
                           ('host_peak_bytes', 128*1024*1024+1),
                           ('configured_source_content_bytes', 16*1024*1024+1),
                           ('canonical_available', False)):
            data = metrics(); data['queries'][0][key] = value
            with self.subTest(key=key, value=value), self.assertRaises(RuntimeError): self.validate(data)
        for count in (0, 2):
            data = metrics(); data['queries'] = data['queries']*count
            with self.subTest(count=count), self.assertRaises(RuntimeError): self.validate(data)
        with self.assertRaises(RuntimeError): self.validate(granularity.metrics())
        with self.assertRaises(RuntimeError): driver.validate_granularity_metrics(metrics())

    def test_partial_result_never_exports_or_qualifies(self):
        data = metrics(); data['status'] = 'recorded_incomplete'
        row = data['queries'][0]; row.update(complete=False, error='request cancellation')
        row.pop('members_path'); row.pop('boundary_path')
        self.assertFalse(self.validate(data)['selection_complete'])
        self.assertTrue(hasattr(driver, 'first_request_observation'))
        result = driver.first_request_observation(data, {'large_reference': {}}, Path('.'))
        self.assertFalse(result['correctness_qualified'])
        self.assertEqual(result['record_comparisons'], {})
        for mutation in ('export', 'promotion'):
            changed = copy.deepcopy(data)
            if mutation == 'export': changed['queries'][0]['members_path'] = 'partial.bin'
            else: changed['status'] = 'recorded_complete'
            with self.subTest(mutation=mutation), self.assertRaises(RuntimeError): self.validate(changed)

    def test_main_freezes_the_same_boolean_first_mode_in_native_config(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary); build = root/'build'; output = root/'out/new'
            executable = build/'tests/gpu_surface_paint/Release/gpu_paint_working_page_cache_gl_tests.exe'
            executable.parent.mkdir(parents=True); executable.write_bytes(b'unexecuted fixture')
            project = root/'original.3mf'
            with project.open('wb') as stream: stream.truncate(163589588)
            reference = root/'out/cpu-sparse-original-final-02/reference'; reference.mkdir(parents=True)
            hashes = {}
            for name in ('members.jsonl','boundary.jsonl'):
                path = reference/name; path.write_text('[]\n',encoding='ascii'); hashes[name] = driver.native.sha256(path)
            captured = {}
            def stop_before_launch(*args,**kwargs):
                captured['freeze'] = driver.native.read_json(output/'execution-freeze.json')
                captured['config'] = driver.native.read_json(output/'large-config.json')
                raise RuntimeError('CPU fixture stops before native launch')
            with patch.object(driver.native,'ROOT',root), patch.object(driver,'LARGE_PROJECT',project), \
                 patch.object(driver,'LARGE_PROJECT_SHA',driver.native.sha256(project)), \
                 patch.object(driver,'REFERENCE_HASHES',hashes), \
                 patch.object(driver.native,'source_manifest',return_value={}), \
                 patch.object(driver.native,'_prefixes',return_value=[]), \
                 patch.object(driver.native,'stage_resources',return_value={}), \
                 patch.object(driver.native,'runtime_environment',return_value={}), \
                 patch.object(driver,'verify_gui_policy',return_value={}), \
                 patch.object(driver.native,'run_logged',side_effect=stop_before_launch), \
                 contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(driver.main(['--build-dir',str(build),'--output',str(output),
                    '--large-cost','--single-page-first-request']),1)
            for name in ('freeze','config'):
                self.assertIs(captured[name]['single_page_first_request'],True)
                for key in ('encoding_granularity_experiments','memoized_page_experiments','cache_check_experiments'):
                    self.assertIs(captured[name][key],False)

    def test_worker_and_closed_reader_dispatch_the_frozen_first_request_mode(self):
        self.assertTrue(hasattr(driver, 'first_request_observation'), 'first-request observer is absent')
        data = metrics(); data['status'] = 'recorded_incomplete'
        row = data['queries'][0]; row.update(complete=False, error='deadline')
        row.pop('members_path'); row.pop('boundary_path')
        with tempfile.TemporaryDirectory() as temporary:
            output = Path(temporary)
            freeze = dict(output=str(output), build=str(output), bindings={}, source_files={},
                native_command=['unexecuted-fixture'], deadline_monotonic_s=time.monotonic()+30,
                large_cost=True, single_page_first_request=True, encoding_granularity_experiments=False,
                cache_check_experiments=False, memoized_page_experiments=False,
                large_reference={'members.jsonl': 'unused', 'boundary.jsonl': 'unused'})
            driver.native.write_json(output/'freeze.json', freeze); driver.native.write_json(output/'metrics.json', data)
            (output/'process-memory.jsonl').write_text('{}\n', encoding='ascii')
            process = SimpleNamespace(pid=73, wait=lambda **kwargs: 0, poll=lambda: 0)
            with patch.object(driver.native, 'in_owned_job'), \
                 patch.object(driver.native, 'gpu_exclusive', side_effect=contextlib.nullcontext), \
                 patch.object(driver.native, 'source_manifest', return_value={}), \
                 patch.object(driver.native, 'runtime_environment', return_value={}), \
                 patch.object(driver, 'verify_gui_policy', return_value={}), \
                 patch.object(driver.subprocess, 'Popen', return_value=process), \
                 patch('large_height_gate.ProcessSampler') as sampler:
                sampler.return_value.close.return_value = dict(samples=2, query_errors=[], sampler_errors=[], memory_guard_failure=None)
                self.assertEqual(driver.run_worker(output/'freeze.json'), 0)
                report = driver.validate_closed_evidence(output, freeze)
                self.assertEqual(report['status'], 'recorded_incomplete')
                self.assertFalse(report['correctness_qualified'])
                freeze['single_page_first_request'] = False
                with self.assertRaises(RuntimeError): driver.validate_closed_evidence(output, freeze)


class FirstRequestOracle(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        granularity.GranularityOracle.setUpClass()
        cls.root = granularity.GranularityOracle.root
        cls.data = metrics()
        cls.data['queries'][0].update({key: granularity.GranularityOracle.data['queries'][2][key]
                                      for key in ('members_path', 'boundary_path')})
        cls.freeze = copy.deepcopy(granularity.GranularityOracle.freeze)
        cls.freeze.update(encoding_granularity_experiments=False, single_page_first_request=True)

    @classmethod
    def tearDownClass(cls): granularity.GranularityOracle.tearDownClass()

    def test_full_original_oracle_is_required_and_late_corruption_is_rejected(self):
        self.assertTrue(hasattr(driver, 'first_request_observation'), 'first-request observer is absent')
        result = driver.first_request_observation(self.data, self.freeze, self.root)
        self.assertTrue(result['correctness_qualified'])
        self.assertEqual(result['record_comparisons'], {'page1': dict(all_records_equal=True,
            member_count=137147, normalized_boundary_count=47870)})
        for key in ('performance_qualified', 'acceptance_complete', 'gui_tested'):
            self.assertIs(result[key], False)
        for field, record, offset in (('members_path', struct.pack('<4I', 200000, 0, 0, 0), 16),
                                      ('boundary_path', struct.pack('<8I', 200000, 0, 0, 0, 0, 0, 1 << 31, 0xffffffff), 32)):
            original = Path(self.data['queries'][0][field]).read_bytes()
            path = self.root/('corrupt-'+Path(field).name+'.bin')
            path.write_bytes(original[:-offset]+record)
            changed = copy.deepcopy(self.data); changed['queries'][0][field] = str(path)
            with self.subTest(field=field), self.assertRaises(RuntimeError):
                driver.first_request_observation(changed, self.freeze, self.root)


if __name__ == '__main__': unittest.main()
