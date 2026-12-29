"""CPU-only granularity contract, bounded evidence, and full-oracle regressions."""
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
from test_cpu_sparse_page_memo import metrics as memo_metrics


VARIANTS = (('baseline', 4096, False), ('span64', 64, False), ('page1', 1, False),
    ('profiled', 1, True), ('new_stroke', 1, False))
GRANULAR_COUNTERS = ('canonical_requests', 'fallback_requests', 'successful_fills',
    'span_hits', 'span_misses', 'span_refills', 'span_evictions', 'generated_pages',
    'unique_generated_pages', 'unique_requested_pages', 'unique_spans', 'unique_blocks',
    'original_block_revisits', 'cache_peak_bytes', 'encoding_ns', 'lookup_ns', 'failures',
    'diagnostic_bytes', 'diagnostic_peak_bytes')


def metrics():
    data = memo_metrics(); source_rows = data['queries']
    data['schema'] = 'gpu_fill_current_page_granularity_v1'; data['queries'] = []
    for name, width, profile in VARIANTS:
        row = copy.deepcopy(source_rows[-1 if name == 'new_stroke' else 3 if profile else 2])
        row.update(name=name, encoding_pages=width, validation_batch=256,
            profile_enabled=profile, canonical_available=True, origin_index_prepared=False,
            fallback_cache_blocks=32 if name == 'baseline' else 8,
            host_peak_bytes=16*1024*1024,
            source_content_peak_bytes=4*1024*1024, configured_source_content_bytes=15*1024*1024,
            cpu_selection_ms=dict(baseline=8, span64=4, page1=2, profiled=3, new_stroke=1)[name])
        row.update({'granular_'+key: 0 for key in GRANULAR_COUNTERS})
        if name != 'new_stroke':
            row.update(members_path='large-'+name+'-members.bin', boundary_path='large-'+name+'-boundary.bin',
                granular_canonical_requests=20, granular_successful_fills=10,
                granular_span_misses=10, granular_generated_pages=12,
                granular_unique_generated_pages=10, granular_unique_requested_pages=8,
                granular_unique_spans=8, granular_span_refills=2,
                granular_unique_blocks=2, granular_cache_peak_bytes=1024)
        data['queries'].append(row)
    return data


def incomplete_metrics():
    data = metrics(); data['status'] = 'recorded_incomplete'
    for row in data['queries']:
        row.update(complete=False, error='Host allocation refused', canonical_available=False,
            children_memo_bytes=0, children_memo_hits=0, children_memo_entries=0,
            host_peak_bytes=0, source_content_peak_bytes=0, cursor_cache_peak_bytes=0,
            page_reads=0, registered_groups=0, member_count=0, boundary_count=0)
        row.update({'granular_'+key: 0 for key in GRANULAR_COUNTERS})
        row.pop('members_path', None); row.pop('boundary_path', None)
        if row['profile_enabled']: row['costs'] = {key: 0 for key in driver.COST_FIELDS}
    return data


class GranularityParser(unittest.TestCase):
    def test_flag_is_explicit_and_requires_large_cost_and_excludes_other_modes(self):
        base = ['--build-dir', '.', '--output', 'out/new']
        self.assertIs(getattr(driver.parse_args(base), 'encoding_granularity_experiments', None), False)
        self.assertTrue(driver.parse_args(base+['--large-cost', '--encoding-granularity-experiments']).encoding_granularity_experiments)
        for flags in (['--encoding-granularity-experiments'],
            ['--large-cost', '--encoding-granularity-experiments', '--cache-check-experiments'],
            ['--large-cost', '--encoding-granularity-experiments', '--memoized-page-experiments']):
            with self.subTest(flags=flags), contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                driver.parse_args(base+flags)

    def test_new_schema_stays_diagnostic_and_old_schemas_stay_strict(self):
        result = driver.validate_granularity_metrics(metrics())
        self.assertTrue(result['selection_complete'])
        for key in ('correctness_qualified', 'performance_qualified', 'acceptance_complete', 'gui_tested'):
            self.assertIs(result[key], False)
        self.assertTrue(driver.validate_memo_metrics(memo_metrics())['selection_complete'])
        with self.assertRaises(RuntimeError): driver.validate_memo_metrics(metrics())
        with self.assertRaises(RuntimeError): driver.validate_experiment_metrics(metrics())
        with self.assertRaises(RuntimeError): driver.validate_granularity_metrics(memo_metrics())

    def test_all_five_ordered_options_and_global_terminal_proofs_are_required(self):
        for key, value in [('wire_roots_disjoint', False), ('work_prefix_drained', False),
            ('work_applied_segments', 2), ('history_transactions', 2), ('canonical_nodes', 1),
            ('full_snapshot_prepared', True), ('original_annotation_retained', False)]:
            data = metrics(); data[key] = value
            with self.subTest(key=key), self.assertRaises(RuntimeError): driver.validate_granularity_metrics(data)
        for index in range(5):
            for key, value in [('encoding_pages', 2), ('cache_blocks_requested', 8),
                ('cache_blocks_selected', True), ('validation_batch', 1), ('children_memo_enabled', False),
                ('children_memo_capacity', 0), ('profile_enabled', not VARIANTS[index][2]),
                ('fallback_cache_blocks', 16), ('origin_index_prepared', True), ('canonical_available', 1)]:
                data = metrics(); data['queries'][index][key] = value
                with self.subTest(index=index, key=key), self.assertRaises(RuntimeError):
                    driver.validate_granularity_metrics(data)
        for mutation in ('missing', 'order', 'material', 'seed', 'exports', 'profile'):
            data = metrics()
            if mutation == 'missing': data['queries'].pop()
            elif mutation == 'order': data['queries'][1:3] = reversed(data['queries'][1:3])
            elif mutation == 'material': data['queries'][1]['material'] = 5
            elif mutation == 'seed': data['queries'][1]['seed'][0] += 1
            elif mutation == 'exports': del data['queries'][2]['members_path']
            else: data['queries'][1]['costs'] = data['queries'][3]['costs']
            with self.subTest(mutation=mutation), self.assertRaises(RuntimeError):
                driver.validate_granularity_metrics(data)

    def test_granular_counters_are_unsigned_and_complete_originals_prove_canonical_activity(self):
        for key in GRANULAR_COUNTERS:
            for value in (None, True, -1):
                data = metrics(); data['queries'][0]['granular_'+key] = value
                with self.subTest(key=key, value=value), self.assertRaises(RuntimeError):
                    driver.validate_granularity_metrics(data)
        for index in range(4):
            for key, value in [('canonical_available', False), ('granular_canonical_requests', 0),
                ('granular_generated_pages', 0), ('granular_unique_requested_pages', 11),
                ('granular_unique_generated_pages', 13), ('granular_unique_spans', 11),
                ('granular_span_refills', 3), ('granular_unique_blocks', 9)]:
                data = metrics(); data['queries'][index][key] = value
                with self.subTest(index=index, key=key), self.assertRaises(RuntimeError):
                    driver.validate_granularity_metrics(data)

    def test_materialized_new_stroke_needs_no_fabricated_canonical_activity(self):
        data = metrics(); data['queries'][-1].update(canonical_available=False,
            children_memo_hits=0, children_memo_entries=0)
        self.assertTrue(driver.validate_granularity_metrics(data)['selection_complete'])

    def test_diagnostic_allocations_use_host_cap_separately_from_content_cap(self):
        data = metrics(); row = data['queries'][0]
        row.update(host_peak_bytes=128*1024*1024, granular_diagnostic_bytes=17*1024*1024,
            granular_diagnostic_peak_bytes=18*1024*1024)
        driver.validate_granularity_metrics(data)
        row['granular_diagnostic_bytes'] = 18*1024*1024+1
        with self.assertRaises(RuntimeError): driver.validate_granularity_metrics(data)
        row.update(granular_diagnostic_bytes=0, granular_diagnostic_peak_bytes=128*1024*1024+1)
        with self.assertRaises(RuntimeError): driver.validate_granularity_metrics(data)

    def test_combined_content_and_host_caps_cover_memo_fallback_spans_and_metadata(self):
        data = metrics(); row = data['queries'][0]
        row.update(host_peak_bytes=128*1024*1024, source_content_peak_bytes=16*1024*1024,
            configured_source_content_bytes=16*1024*1024)
        driver.validate_granularity_metrics(data)
        for key, value in [('source_content_peak_bytes', 16*1024*1024+1),
            ('configured_source_content_bytes', 16*1024*1024+1), ('host_peak_bytes', 128*1024*1024+1),
            ('source_content_peak_bytes', 2621472+1024-1),
            ('configured_source_content_bytes', 4*1024*1024-1),
            ('cursor_cache_allocated_blocks', 33)]:
            data = metrics(); data['queries'][0][key] = value
            with self.subTest(key=key, value=value), self.assertRaises(RuntimeError):
                driver.validate_granularity_metrics(data)
        data = metrics(); data['queries'][1].update(cursor_cache_peak_bytes=1000,
            source_content_peak_bytes=2621472+1024+999)
        with self.assertRaises(RuntimeError): driver.validate_granularity_metrics(data)
        data = metrics(); data['queries'][1]['cursor_cache_allocated_blocks'] = 9
        with self.assertRaises(RuntimeError): driver.validate_granularity_metrics(data)

    def test_constructor_failure_all_zero_stats_is_valid_but_cannot_export_or_promote(self):
        data = incomplete_metrics()
        for row in data['queries']: row['configured_source_content_bytes'] = 0
        result = driver.granularity_observation(data,
            dict(large_reference={'members.jsonl': 'unused', 'boundary.jsonl': 'unused'}), Path('.'))
        self.assertFalse(result['selection_complete']); self.assertFalse(result['correctness_qualified'])
        self.assertEqual(result['record_comparisons'], {})
        for key in ('span64_vs_baseline_ratio', 'page1_vs_baseline_ratio', 'profile_probe_overhead_ratio'):
            self.assertIsNone(result[key])
        for mutation in ('export', 'promotion', 'memo_bytes', 'profile_calls'):
            changed = copy.deepcopy(data)
            if mutation == 'export': changed['queries'][1]['members_path'] = 'partial.bin'
            elif mutation == 'promotion': changed['status'] = 'recorded_complete'
            elif mutation == 'memo_bytes': changed['queries'][0]['children_memo_bytes'] = 1
            else: changed['queries'][3]['costs']['page_calls'] = 1
            with self.subTest(mutation=mutation), self.assertRaises(RuntimeError):
                driver.validate_granularity_metrics(changed)

    def test_main_writes_boolean_mode_to_config_and_execution_freeze(self):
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
                        '--large-cost']+(['--encoding-granularity-experiments'] if enabled else [])), 1)
                for key in ('freeze', 'config'):
                    self.assertIs(captured[key]['encoding_granularity_experiments'], enabled)
                    self.assertIs(captured[key]['memoized_page_experiments'], False)
                    self.assertIs(captured[key]['cache_check_experiments'], False)

    def test_worker_and_closed_reader_dispatch_frozen_mode_without_promoting_partial(self):
        data = incomplete_metrics()
        with tempfile.TemporaryDirectory() as temporary:
            output = Path(temporary)
            freeze = dict(output=str(output), build=str(output), bindings={}, source_files={},
                native_command=['unexecuted-fixture'], deadline_monotonic_s=time.monotonic()+30,
                large_cost=True, cache_check_experiments=False, memoized_page_experiments=False,
                encoding_granularity_experiments=True,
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
                report['correctness_qualified'] = True; driver.native.write_json(output/'worker-report.json', report)
                with self.assertRaises(RuntimeError): driver.validate_closed_evidence(output, freeze)
                report['correctness_qualified'] = False; driver.native.write_json(output/'worker-report.json', report)
                freeze['encoding_granularity_experiments'] = False
                with self.assertRaises(RuntimeError): driver.validate_closed_evidence(output, freeze)


class GranularityOracle(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temporary = tempfile.TemporaryDirectory(); cls.root = Path(cls.temporary.name)
        cls.data = metrics(); reference = cls.root/'reference'; reference.mkdir()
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
        cls.freeze = dict(large_cost=True, encoding_granularity_experiments=True,
            large_reference={name: str(reference/name) for name in ('members.jsonl', 'boundary.jsonl')})

    @classmethod
    def tearDownClass(cls):
        cls.temporary.cleanup()

    def test_four_full_oracles_qualify_only_bounded_diagnostic_ratios(self):
        result = driver.granularity_observation(self.data, self.freeze, self.root)
        self.assertTrue(result['correctness_qualified'])
        self.assertEqual(list(result['record_comparisons']), ['baseline', 'span64', 'page1', 'profiled'])
        self.assertTrue(all(row['all_records_equal'] and row['member_count'] == 137147 and
            row['normalized_boundary_count'] == 47870 for row in result['record_comparisons'].values()))
        self.assertEqual(result['span64_vs_baseline_ratio'], .5)
        self.assertEqual(result['page1_vs_baseline_ratio'], .25)
        self.assertEqual(result['profile_probe_overhead_ratio'], 1.5)
        self.assertFalse(result['performance_qualified']); self.assertFalse(result['acceptance_complete'])

    def test_every_original_is_compared_and_equal_wrong_oracle_counts_fail(self):
        changed = self.root/'large-corrupt-members.bin'
        try:
            changed.write_bytes(struct.pack('<4I', 200000, 0, 0, 0))
            for index in range(4):
                data = copy.deepcopy(self.data); data['queries'][index]['members_path'] = str(changed)
                with self.subTest(index=index), self.assertRaises(RuntimeError):
                    driver.granularity_observation(data, self.freeze, self.root)
            with tempfile.TemporaryDirectory() as temporary:
                reference = Path(temporary)/'tiny.jsonl'; reference.write_text('[200000,0,0,0]\n', encoding='ascii')
                freeze = copy.deepcopy(self.freeze); freeze['large_reference']['members.jsonl'] = str(reference)
                data = copy.deepcopy(self.data); data['queries'][0]['members_path'] = str(changed)
                with self.assertRaisesRegex(RuntimeError, 'oracle count'):
                    driver.granularity_observation(data, freeze, self.root)
        finally:
            changed.unlink()

    def test_incomplete_original_or_new_stroke_suppresses_correctness_and_all_ratios(self):
        for index in (1, 4):
            data = copy.deepcopy(self.data); data['status'] = 'recorded_incomplete'
            row = data['queries'][index]; row.update(complete=False, error='request deadline')
            row.pop('members_path', None); row.pop('boundary_path', None)
            result = driver.granularity_observation(data, self.freeze, self.root)
            self.assertEqual(len(result['record_comparisons']), 3 if index == 1 else 4)
            self.assertFalse(result['correctness_qualified'])
            for key in ('span64_vs_baseline_ratio', 'page1_vs_baseline_ratio', 'profile_probe_overhead_ratio'):
                self.assertIsNone(result[key])


if __name__ == '__main__':
    unittest.main()
