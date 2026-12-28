"""CPU-only regressions for explicit cache/check experiment evidence."""
import contextlib
import copy
import io
import json
from pathlib import Path
import shutil
import struct
import tempfile
import time
from types import SimpleNamespace
import unittest
from unittest.mock import patch

import run_cpu_sparse_page as driver
from test_cpu_sparse_page_large import metrics as legacy_metrics


VARIANTS = (('baseline', 8, 1, False), ('cache32', 32, 1, False),
            ('cache48', 48, 1, False), ('batch48', 48, 256, False),
            ('profiled', 48, 256, True), ('new_stroke', 48, 256, False))
COUNTERS = ('authority_checks', 'cursor_cache_hits', 'cursor_cache_misses',
    'cursor_cold_blocks', 'cursor_cold_read_bytes', 'cursor_encoded_blocks',
    'cursor_materialized_pages', 'cursor_cache_evictions', 'cursor_cache_allocated_blocks',
    'cursor_cache_admission_fallbacks', 'cursor_cache_failed_blocks',
    'cursor_cache_memory_denied_blocks', 'cursor_cache_allocation_failed_blocks',
    'cursor_encode_us', 'cursor_cold_read_us')


def metrics():
    data = legacy_metrics()
    data['schema'] = 'gpu_fill_current_page_experiments_v1'
    data['queries'] = []
    for name, blocks, batch, profile in VARIANTS:
        row = copy.deepcopy(legacy_metrics()['queries'][1 if profile else -1 if name == 'new_stroke' else 0])
        row.update(name=name, cache_blocks_requested=blocks, cache_blocks_selected=blocks,
            validation_batch=batch, profile_enabled=profile, member_count=137147,
            boundary_count=47870, cpu_selection_ms=dict(baseline=8, cache32=6, cache48=4,
                batch48=2, profiled=3, new_stroke=1)[name])
        row.update({key: 0 for key in COUNTERS})
        row['authority_checks'] = 1
        if name != 'new_stroke':
            row.update(members_path='large-'+name+'-members.bin', boundary_path='large-'+name+'-boundary.bin')
        else:
            row['limited_new_stroke_evidence'] = 'nonempty material5 component confined to changed roots; no independent oracle'
        data['queries'].append(row)
    return data


class ExperimentParser(unittest.TestCase):
    def test_explicit_flag_requires_large_cost_and_defaults_stay_off(self):
        base = ['--build-dir', '.', '--output', 'out/new']
        self.assertIs(getattr(driver.parse_args(base), 'cache_check_experiments', None), False)
        self.assertIs(getattr(driver.parse_args(base+['--large-cost']), 'cache_check_experiments', None), False)
        self.assertTrue(driver.parse_args(base+['--large-cost', '--cache-check-experiments']).cache_check_experiments)
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
            driver.parse_args(base+['--cache-check-experiments'])

    def test_exact_variants_are_diagnostic_until_records_are_compared(self):
        result = driver.validate_experiment_metrics(metrics())
        self.assertEqual(result['status'], 'recorded_complete')
        self.assertTrue(result['selection_complete'])
        for key in ('correctness_qualified', 'performance_qualified', 'acceptance_complete', 'gui_tested'):
            self.assertIs(result[key], False)

    def test_order_options_and_profile_cannot_change_the_comparison(self):
        changes = [('name', 'baseline'), ('cache_blocks_requested', 64),
            ('cache_blocks_selected', 32), ('validation_batch', 1), ('profile_enabled', True),
            ('cache_blocks_selected', True), ('profile_enabled', 0), ('material', 5),
            ('seed', [1141819, 0, 0, 0])]
        for key, value in changes:
            data = metrics(); data['queries'][3][key] = value
            with self.subTest(key=key, value=value), self.assertRaises(RuntimeError):
                driver.validate_experiment_metrics(data)
        for mutation in ('missing', 'swapped', 'costs'):
            data = metrics()
            if mutation == 'missing': data['queries'].pop()
            elif mutation == 'swapped': data['queries'][1:3] = reversed(data['queries'][1:3])
            else: data['queries'][3]['costs'] = data['queries'][4]['costs']
            with self.subTest(mutation=mutation), self.assertRaises(RuntimeError):
                driver.validate_experiment_metrics(data)

    def test_real_work_proof_and_complete_exports_are_required(self):
        for key, value in [('schema', 'gpu_fill_current_page_large_cost_v1'),
            ('wire_roots_disjoint', False), ('work_prefix_drained', False),
            ('work_applied_segments', 2), ('work_update_serial', 0),
            ('original_annotation_retained', False), ('history_transactions', 2)]:
            data = metrics(); data[key] = value
            with self.subTest(key=key), self.assertRaises(RuntimeError):
                driver.validate_experiment_metrics(data)
        for index in range(5):
            for key in ('members_path', 'boundary_path'):
                data = metrics(); del data['queries'][index][key]
                with self.subTest(index=index, key=key), self.assertRaises(RuntimeError):
                    driver.validate_experiment_metrics(data)

    def test_counters_and_memory_caps_cannot_be_faked_or_exceeded(self):
        data = metrics(); data['queries'][0].update(host_peak_bytes=128*1024*1024,
            cursor_cache_peak_bytes=16*1024*1024, cursor_cache_allocated_blocks=8)
        driver.validate_experiment_metrics(data)
        for key in COUNTERS:
            for invalid in (None, True, -1):
                data = metrics(); data['queries'][0][key] = invalid
                with self.subTest(key=key, invalid=invalid), self.assertRaises(RuntimeError):
                    driver.validate_experiment_metrics(data)
        for key, value in [('host_peak_bytes', 128*1024*1024+1),
            ('cursor_cache_peak_bytes', 16*1024*1024+1), ('cursor_cache_allocated_blocks', 9)]:
            data = metrics(); data['queries'][0][key] = value
            with self.subTest(key=key), self.assertRaises(RuntimeError):
                driver.validate_experiment_metrics(data)

    def test_incomplete_selection_retains_counters_but_cannot_export_or_promote(self):
        data = metrics(); data['status'] = 'recorded_incomplete'
        row = data['queries'][2]; row.update(complete=False, error='request deadline')
        del row['members_path']; del row['boundary_path']
        result = driver.validate_experiment_metrics(data)
        self.assertFalse(result['selection_complete'])
        self.assertFalse(result['correctness_qualified'])
        row['members_path'] = 'partial.bin'
        with self.assertRaises(RuntimeError): driver.validate_experiment_metrics(data)
        del row['members_path']; data['status'] = 'recorded_complete'
        with self.assertRaises(RuntimeError): driver.validate_experiment_metrics(data)

    def test_profiled_construction_failure_keeps_zero_cost_evidence_incomplete(self):
        data = metrics(); data['status'] = 'recorded_incomplete'
        row = data['queries'][4]
        row.update(complete=False, error='Host allocation refused', page_reads=0,
            costs={key: 0 for key in driver.COST_FIELDS})
        del row['members_path']; del row['boundary_path']
        try:
            result = driver.validate_experiment_metrics(data)
        except RuntimeError as error:
            self.fail('incomplete constructor-failure evidence was rejected: '+str(error))
        self.assertEqual(result['status'], 'recorded_incomplete')
        self.assertFalse(result['correctness_qualified'])

    def test_legacy_schema_stays_strict(self):
        self.assertTrue(driver.validate_large_metrics(legacy_metrics())['selection_complete'])
        with self.assertRaises(RuntimeError): driver.validate_large_metrics(metrics())
        with self.assertRaises(RuntimeError): driver.validate_experiment_metrics(legacy_metrics())

    def test_config_and_freeze_record_the_explicit_experiment_mode(self):
        for enabled in (False, True):
            with self.subTest(enabled=enabled), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary); build = root/'build'; output = root/'out/new'
                executable = build/'tests/gpu_surface_paint/Release/gpu_paint_working_page_cache_gl_tests.exe'
                executable.parent.mkdir(parents=True); executable.write_bytes(b'unexecuted fixture')
                project = root/'original.3mf'
                with project.open('wb') as stream: stream.truncate(163589588)
                reference = root/'out/cpu-sparse-original-final-02/reference'; reference.mkdir(parents=True)
                hashes = {}
                for name in ('members.jsonl', 'boundary.jsonl'):
                    path = reference/name; path.write_text('[]\n', encoding='ascii')
                    hashes[name] = driver.native.sha256(path)
                captured = {}
                def stop_before_launch(*args, **kwargs):
                    captured['freeze'] = driver.native.read_json(output/'execution-freeze.json')
                    captured['config'] = driver.native.read_json(output/'large-config.json')
                    raise RuntimeError('CPU fixture stops before process launch')
                with patch.object(driver.native, 'ROOT', root), patch.object(driver, 'LARGE_PROJECT', project), \
                     patch.object(driver, 'LARGE_PROJECT_SHA', driver.native.sha256(project)), \
                     patch.object(driver, 'REFERENCE_HASHES', hashes), \
                     patch.object(driver.native, 'source_manifest', return_value={}), \
                     patch.object(driver.native, '_prefixes', return_value=[]), \
                     patch.object(driver.native, 'stage_resources', return_value={}), \
                     patch.object(driver.native, 'runtime_environment', return_value={}), \
                     patch.object(driver, 'verify_gui_policy', return_value={}), \
                     patch.object(driver.native, 'run_logged', side_effect=stop_before_launch), \
                     contextlib.redirect_stdout(io.StringIO()):
                    args = ['--build-dir', str(build), '--output', str(output), '--large-cost']
                    self.assertEqual(driver.main(args+(['--cache-check-experiments'] if enabled else [])), 1)
                self.assertIs(captured['config']['cache_check_experiments'], enabled)
                self.assertIs(captured['freeze']['cache_check_experiments'], enabled)
                self.assertTrue(captured['freeze']['large_cost'])


class ExperimentOracle(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temporary = tempfile.TemporaryDirectory()
        cls.root = Path(cls.temporary.name)
        cls.data = metrics(); cls.freeze = dict(large_cost=True, cache_check_experiments=True, large_reference={})
        reference = cls.root/'reference'; reference.mkdir()
        members = cls.root/'members.bin'; boundary = cls.root/'boundary.bin'
        with members.open('wb') as binary, (reference/'members.jsonl').open('w', encoding='ascii') as expected:
            for root in range(137147):
                binary.write(struct.pack('<4I', root, 0, 0, 0))
                expected.write(json.dumps([root, 0, 0, 0])+'\n')
        with boundary.open('wb') as binary, (reference/'boundary.jsonl').open('w', encoding='ascii') as expected:
            for root in range(47870):
                binary.write(struct.pack('<8I', root, 0, 0, 0, 0, 0, 1 << 31, 0xffffffff))
                expected.write(json.dumps([root, 0, 1, 0, 0, 0, 1 << 31, 0xffffffff])+'\n')
        for row in cls.data['queries'][:5]:
            for key, original in (('members_path', members), ('boundary_path', boundary)):
                path = cls.root/row[key]; shutil.copyfile(original, path); row[key] = str(path)
        cls.freeze['large_reference'] = {name: str(reference/name) for name in ('members.jsonl', 'boundary.jsonl')}

    @classmethod
    def tearDownClass(cls):
        cls.temporary.cleanup()

    def test_all_five_full_oracles_and_batch_profile_pair_are_required(self):
        result = driver.experiment_observation(self.data, self.freeze, self.root)
        self.assertTrue(result['correctness_qualified'])
        self.assertEqual(list(result['record_comparisons']), ['baseline', 'cache32', 'cache48', 'batch48', 'profiled'])
        self.assertTrue(all(value['all_records_equal'] and value['member_count'] == 137147 and
            value['normalized_boundary_count'] == 47870 for value in result['record_comparisons'].values()))
        self.assertEqual(result['profile_probe_overhead_ratio'], 1.5)
        self.assertFalse(result['performance_qualified'])

    def test_nonbaseline_record_mismatch_and_equal_wrong_count_are_rejected(self):
        data = copy.deepcopy(self.data)
        with tempfile.TemporaryDirectory(dir=self.root) as temporary:
            # Candidate streams must remain directly in the isolated output.
            changed = self.root/'large-corrupt-members.bin'
            changed.write_bytes(struct.pack('<4I', 200000, 0, 0, 0))
            data['queries'][1]['members_path'] = str(changed)
            with self.assertRaises(RuntimeError): driver.experiment_observation(data, self.freeze, self.root)
            freeze = copy.deepcopy(self.freeze)
            tiny = Path(temporary)/'tiny.jsonl'; tiny.write_text('[200000,0,0,0]\n', encoding='ascii')
            freeze['large_reference']['members.jsonl'] = str(tiny)
            data['queries'][0]['members_path'] = str(changed)
            with self.assertRaisesRegex(RuntimeError, 'oracle count'):
                driver.experiment_observation(data, freeze, self.root)
            changed.unlink()

    def test_incomplete_query_skips_its_export_and_suppresses_ratios(self):
        data = copy.deepcopy(self.data); data['status'] = 'recorded_incomplete'
        for row in data['queries'][:5]:
            row.update(complete=False, error='request deadline')
            del row['members_path']; del row['boundary_path']
        result = driver.experiment_observation(data, self.freeze, self.root)
        self.assertEqual(result['status'], 'recorded_incomplete')
        self.assertEqual(result['record_comparisons'], {})
        self.assertFalse(result['correctness_qualified'])
        self.assertIsNone(result['profile_probe_overhead_ratio'])

    def test_closed_evidence_dispatches_by_frozen_mode_and_rejects_promotion(self):
        data = copy.deepcopy(self.data); data['status'] = 'recorded_incomplete'
        for row in data['queries']:
            row.update(complete=False, error='request deadline')
            row.pop('members_path', None); row.pop('boundary_path', None)
        with tempfile.TemporaryDirectory() as temporary:
            output = Path(temporary); freeze = dict(self.freeze, bindings={}, source_files={})
            worker = dict(schema=driver.SCHEMA, natural_native_exit=True, native_exit_code=0,
                native_pid=73, inputs_unchanged=True, native_metrics=data,
                process_safety=dict(samples=2, query_errors=[], sampler_errors=[], memory_guard_failure=None))
            worker.update(driver.experiment_observation(data, freeze, output))
            for name in driver.REQUIRED_ARTIFACTS:
                (output/name).write_text(json.dumps(data) if name == 'metrics.json' else 'closed', encoding='utf-8')
            worker['artifact_hashes'] = driver.closed_artifacts(output)
            driver.native.write_json(output/'worker-report.json', worker)
            with patch.object(driver.native, 'source_manifest', return_value={}):
                self.assertEqual(driver.validate_closed_evidence(output, freeze)['status'], 'recorded_incomplete')
                worker['correctness_qualified'] = True
                driver.native.write_json(output/'worker-report.json', worker)
                with self.assertRaises(RuntimeError): driver.validate_closed_evidence(output, freeze)
                worker['correctness_qualified'] = False
                driver.native.write_json(output/'worker-report.json', worker)
                freeze['cache_check_experiments'] = False
                with self.assertRaises(RuntimeError): driver.validate_closed_evidence(output, freeze)

    def test_owned_worker_dispatches_the_frozen_experiment_mode(self):
        data = copy.deepcopy(self.data); data['status'] = 'recorded_incomplete'
        for row in data['queries']:
            row.update(complete=False, error='request deadline')
            row.pop('members_path', None); row.pop('boundary_path', None)
        with tempfile.TemporaryDirectory() as temporary:
            output = Path(temporary)
            freeze = dict(self.freeze, output=str(output), build=str(output), bindings={},
                source_files={}, native_command=['unexecuted-fixture'], deadline_monotonic_s=time.monotonic()+30)
            driver.native.write_json(output/'freeze.json', freeze)
            driver.native.write_json(output/'metrics.json', data)
            (output/'process-memory.jsonl').write_text('{}\n', encoding='ascii')
            process = SimpleNamespace(pid=73, wait=lambda **kwargs: 0, poll=lambda: 0)
            with patch.object(driver.native, 'in_owned_job'), \
                 patch.object(driver.native, 'gpu_exclusive', side_effect=contextlib.nullcontext), \
                 patch.object(driver.native, 'source_manifest', return_value={}), \
                 patch.object(driver.native, 'runtime_environment', return_value={}), \
                 patch.object(driver, 'verify_gui_policy', return_value={}), \
                 patch.object(driver.subprocess, 'Popen', return_value=process), \
                 patch('large_height_gate.ProcessSampler') as sampler:
                sampler.return_value.close.return_value = dict(samples=2, query_errors=[],
                    sampler_errors=[], memory_guard_failure=None)
                self.assertEqual(driver.run_worker(output/'freeze.json'), 0)
            report = driver.native.read_json(output/'worker-report.json')
            self.assertEqual(report['status'], 'recorded_incomplete')
            self.assertFalse(report['correctness_qualified'])
            self.assertEqual(report['record_comparisons'], {})
            self.assertIsNone(report['profile_probe_overhead_ratio'])


if __name__ == '__main__':
    unittest.main()
