"""CPU-only memo experiment contract, ownership, and full-oracle regressions."""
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
from test_cpu_sparse_page_experiments import metrics as cache_metrics


VARIANTS = (('baseline', 1, False, False), ('memo32', 1, True, False),
    ('batch_memo32', 256, True, False), ('profiled', 256, True, True),
    ('new_stroke', 256, True, False))


def metrics():
    data = cache_metrics()
    source_rows = data['queries']
    data['schema'] = 'gpu_fill_current_page_memo_v1'
    data['queries'] = []
    for name, batch, memo, profile in VARIANTS:
        row = copy.deepcopy(source_rows[-1 if name == 'new_stroke' else 4 if profile else 0])
        row.update(name=name, cache_blocks_requested=32, cache_blocks_selected=32,
            validation_batch=batch, profile_enabled=profile, registered_groups=64684,
            children_memo_enabled=memo, children_memo_capacity=131072 if memo else 0,
            children_memo_bytes=2621472 if memo else 0, children_memo_hits=1000 if memo else 0,
            children_memo_entries=64 if memo else 0,
            cpu_selection_ms=dict(baseline=8, memo32=4, batch_memo32=2, profiled=3, new_stroke=1)[name])
        if name != 'new_stroke':
            row.update(members_path='large-'+name+'-members.bin', boundary_path='large-'+name+'-boundary.bin')
        else:
            row['children_memo_hits'] = 0
        data['queries'].append(row)
    return data


def incomplete_metrics():
    data = metrics(); data['status'] = 'recorded_incomplete'
    for row in data['queries']:
        row.update(complete=False, error='Host allocation refused', children_memo_bytes=0,
            children_memo_hits=0, children_memo_entries=0)
        row.pop('members_path', None); row.pop('boundary_path', None)
        if row['profile_enabled']: row['costs'] = {key: 0 for key in driver.COST_FIELDS}
    return data


class MemoParser(unittest.TestCase):
    def test_memo_flag_is_explicit_requires_large_cost_and_excludes_cache_mode(self):
        base = ['--build-dir', '.', '--output', 'out/new']
        self.assertIs(getattr(driver.parse_args(base), 'memoized_page_experiments', None), False)
        self.assertTrue(driver.parse_args(base+['--large-cost', '--memoized-page-experiments']).memoized_page_experiments)
        for flags in (['--memoized-page-experiments'],
            ['--large-cost', '--memoized-page-experiments', '--cache-check-experiments']):
            with self.subTest(flags=flags), contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                driver.parse_args(base+flags)

    def test_memo_schema_is_strict_and_cannot_replace_prior_six_row_mode(self):
        result = driver.validate_memo_metrics(metrics())
        self.assertTrue(result['selection_complete'])
        self.assertFalse(result['correctness_qualified'])
        self.assertFalse(result['performance_qualified'])
        self.assertFalse(result['acceptance_complete'])
        self.assertTrue(driver.validate_experiment_metrics(cache_metrics())['selection_complete'])
        with self.assertRaises(RuntimeError): driver.validate_memo_metrics(cache_metrics())
        with self.assertRaises(RuntimeError): driver.validate_experiment_metrics(metrics())
        for mutation in ('order', 'missing', 'work', 'profile', 'slots', 'batch', 'export'):
            data = metrics()
            if mutation == 'order': data['queries'][1:3] = reversed(data['queries'][1:3])
            elif mutation == 'missing': data['queries'].pop()
            elif mutation == 'work': data['work_applied_segments'] = 2
            elif mutation == 'profile': data['queries'][1]['profile_enabled'] = True
            elif mutation == 'slots': data['queries'][1]['cache_blocks_selected'] = 48
            elif mutation == 'batch': data['queries'][2]['validation_batch'] = 1
            else: del data['queries'][2]['boundary_path']
            with self.subTest(mutation=mutation), self.assertRaises(RuntimeError):
                driver.validate_memo_metrics(data)

    def test_memo_capacity_bytes_and_reuse_proof_are_required(self):
        for key in ('children_memo_enabled', 'children_memo_capacity', 'children_memo_bytes',
            'children_memo_hits', 'children_memo_entries'):
            data = metrics(); del data['queries'][1][key]
            with self.subTest(missing=key), self.assertRaises(RuntimeError): driver.validate_memo_metrics(data)
        for key, values in {
            'children_memo_enabled': [False, 1], 'children_memo_capacity': [0, 131071, True, -1],
            'children_memo_bytes': [0, 2621440, 2621471, True, -1], 'children_memo_hits': [0, True, -1],
            'children_memo_entries': [0, True, -1, 64685, 131073],
        }.items():
            for value in values:
                data = metrics(); data['queries'][1][key] = value
                with self.subTest(key=key, value=value), self.assertRaises(RuntimeError):
                    driver.validate_memo_metrics(data)
        for key in ('children_memo_capacity', 'children_memo_bytes', 'children_memo_hits', 'children_memo_entries'):
            data = metrics(); data['queries'][0][key] = 1
            with self.subTest(baseline=key), self.assertRaises(RuntimeError): driver.validate_memo_metrics(data)

    def test_combined_content_and_host_caps_are_enforced_at_the_boundary(self):
        data = metrics(); row = data['queries'][1]
        row.update(cursor_cache_peak_bytes=16*1024*1024-2621472, host_peak_bytes=128*1024*1024)
        driver.validate_memo_metrics(data)
        row['cursor_cache_peak_bytes'] += 1
        with self.assertRaises(RuntimeError): driver.validate_memo_metrics(data)
        row['cursor_cache_peak_bytes'] -= 1; row['host_peak_bytes'] += 1
        with self.assertRaises(RuntimeError): driver.validate_memo_metrics(data)
        data = metrics(); data['queries'][1].update(cache_blocks_requested=48, cache_blocks_selected=48)
        with self.assertRaises(RuntimeError): driver.validate_memo_metrics(data)

    def test_incomplete_constructor_failure_retains_zero_bytes_but_never_exports(self):
        data = incomplete_metrics()
        result = driver.memo_observation(data, dict(large_reference={'members.jsonl': 'unused', 'boundary.jsonl': 'unused'}), Path('.'))
        self.assertEqual(result['status'], 'recorded_incomplete')
        self.assertFalse(result['selection_complete'])
        self.assertFalse(result['correctness_qualified'])
        self.assertEqual(result['record_comparisons'], {})
        for key in ('memo32_vs_baseline_ratio', 'batch_memo32_vs_memo32_ratio', 'profile_probe_overhead_ratio'):
            self.assertIsNone(result[key])
        for mutation in ('export', 'promotion', 'capacity', 'bytes'):
            changed = copy.deepcopy(data)
            if mutation == 'export': changed['queries'][1]['members_path'] = 'partial.bin'
            elif mutation == 'promotion': changed['status'] = 'recorded_complete'
            elif mutation == 'capacity': changed['queries'][1]['children_memo_capacity'] = 0
            else: changed['queries'][1]['children_memo_bytes'] = 1
            with self.subTest(mutation=mutation), self.assertRaises(RuntimeError):
                driver.validate_memo_metrics(changed)

    def test_main_writes_boolean_memo_mode_to_config_and_freeze(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary); build = root/'build'; output = root/'out/new'
            executable = build/'tests/gpu_surface_paint/Release/gpu_paint_working_page_cache_gl_tests.exe'
            executable.parent.mkdir(parents=True); executable.write_bytes(b'unexecuted fixture')
            project = root/'original.3mf'
            with project.open('wb') as stream: stream.truncate(163589588)
            reference = root/'out/cpu-sparse-original-final-02/reference'; reference.mkdir(parents=True)
            hashes = {}
            for name in ('members.jsonl', 'boundary.jsonl'):
                path = reference/name; path.write_text('[]\n', encoding='ascii'); hashes[name] = driver.native.sha256(path)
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
                self.assertEqual(driver.main(['--build-dir', str(build), '--output', str(output),
                    '--large-cost', '--memoized-page-experiments']), 1)
            for key in ('freeze', 'config'):
                self.assertIs(captured[key]['memoized_page_experiments'], True)
                self.assertIs(captured[key]['cache_check_experiments'], False)

    def test_worker_and_closed_reader_use_frozen_memo_mode(self):
        data = incomplete_metrics()
        with tempfile.TemporaryDirectory() as temporary:
            output = Path(temporary)
            freeze = dict(output=str(output), build=str(output), bindings={}, source_files={},
                native_command=['unexecuted-fixture'], deadline_monotonic_s=time.monotonic()+30,
                large_cost=True, cache_check_experiments=False, memoized_page_experiments=True,
                large_reference={'members.jsonl': 'unused', 'boundary.jsonl': 'unused'})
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
                sampler.return_value.close.return_value = dict(samples=2, query_errors=[], sampler_errors=[], memory_guard_failure=None)
                self.assertEqual(driver.run_worker(output/'freeze.json'), 0)
                report = driver.validate_closed_evidence(output, freeze)
                self.assertEqual(report['status'], 'recorded_incomplete')
                self.assertFalse(report['correctness_qualified'])
                report['correctness_qualified'] = True
                driver.native.write_json(output/'worker-report.json', report)
                with self.assertRaises(RuntimeError): driver.validate_closed_evidence(output, freeze)
                report['correctness_qualified'] = False
                driver.native.write_json(output/'worker-report.json', report)
                freeze['memoized_page_experiments'] = False
                with self.assertRaises(RuntimeError): driver.validate_closed_evidence(output, freeze)


class MemoOracle(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temporary = tempfile.TemporaryDirectory(); cls.root = Path(cls.temporary.name)
        cls.data = metrics()
        reference = cls.root/'reference'; reference.mkdir()
        members = cls.root/'members.bin'; boundary = cls.root/'boundary.bin'
        with members.open('wb') as binary, (reference/'members.jsonl').open('w', encoding='ascii') as expected:
            for root in range(137147):
                binary.write(struct.pack('<4I', root, 0, 0, 0)); expected.write(json.dumps([root, 0, 0, 0])+'\n')
        with boundary.open('wb') as binary, (reference/'boundary.jsonl').open('w', encoding='ascii') as expected:
            for root in range(47870):
                binary.write(struct.pack('<8I', root, 0, 0, 0, 0, 0, 1 << 31, 0xffffffff))
                expected.write(json.dumps([root, 0, 1, 0, 0, 0, 1 << 31, 0xffffffff])+'\n')
        for row in cls.data['queries'][:4]:
            for key, original in (('members_path', members), ('boundary_path', boundary)):
                path = cls.root/row[key]; shutil.copyfile(original, path); row[key] = str(path)
        cls.freeze = dict(large_cost=True, memoized_page_experiments=True,
            large_reference={name: str(reference/name) for name in ('members.jsonl', 'boundary.jsonl')})

    @classmethod
    def tearDownClass(cls):
        cls.temporary.cleanup()

    def test_all_four_full_oracles_qualify_the_independent_memo_batch_profile_pairs(self):
        result = driver.memo_observation(self.data, self.freeze, self.root)
        self.assertTrue(result['correctness_qualified'])
        self.assertEqual(list(result['record_comparisons']), ['baseline', 'memo32', 'batch_memo32', 'profiled'])
        self.assertTrue(all(row['all_records_equal'] and row['member_count'] == 137147 and
            row['normalized_boundary_count'] == 47870 for row in result['record_comparisons'].values()))
        self.assertEqual(result['memo32_vs_baseline_ratio'], .5)
        self.assertEqual(result['batch_memo32_vs_memo32_ratio'], .5)
        self.assertEqual(result['profile_probe_overhead_ratio'], 1.5)
        self.assertFalse(result['acceptance_complete'])

    def test_memo_variant_mismatch_and_equal_wrong_oracle_count_are_rejected(self):
        changed = self.root/'large-corrupt-members.bin'
        try:
            changed.write_bytes(struct.pack('<4I', 200000, 0, 0, 0))
            data = copy.deepcopy(self.data); data['queries'][1]['members_path'] = str(changed)
            with self.assertRaises(RuntimeError): driver.memo_observation(data, self.freeze, self.root)
            with tempfile.TemporaryDirectory() as temporary:
                reference = Path(temporary)/'tiny.jsonl'; reference.write_text('[200000,0,0,0]\n', encoding='ascii')
                freeze = copy.deepcopy(self.freeze); freeze['large_reference']['members.jsonl'] = str(reference)
                data['queries'][0]['members_path'] = str(changed)
                with self.assertRaisesRegex(RuntimeError, 'oracle count'): driver.memo_observation(data, freeze, self.root)
        finally:
            changed.unlink()

    def test_incomplete_new_stroke_cannot_qualify_even_with_all_four_oracles(self):
        data = copy.deepcopy(self.data); data['status'] = 'recorded_incomplete'
        data['queries'][-1].update(complete=False, error='request deadline')
        result = driver.memo_observation(data, self.freeze, self.root)
        self.assertEqual(len(result['record_comparisons']), 4)
        self.assertFalse(result['correctness_qualified'])
        self.assertIsNone(result['profile_probe_overhead_ratio'])


if __name__ == '__main__':
    unittest.main()
