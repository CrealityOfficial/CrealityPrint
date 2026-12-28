"""Fail-closed current-Page diagnostic parsing; these tests open no GL context."""
import contextlib
import copy
import importlib.util
import io
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

HERE = Path(__file__).resolve().parent


def native_metrics():
    """Hand-checked shape of the native gpu_fill_current_page_v1 contract."""
    data = dict(schema='gpu_fill_current_page_v1', schema_version=1, status='passed', all_passed=True,
        source='current committed immutable working Page archive', endpoint='cpu_exact_selection',
        acceptance_complete=False, gui_tested=False, gpu_outline_ready=False, gpu_outline_tested=False,
        cpu_full_leaf_graph_prepared=False, cpu_selector_prepared_in_candidate=False, cpu_sparse_traversal=True,
        branch_replacement_verified=True, cancellation_verified=True, default_roots_verified=True,
        host_admission_verified=True, malformed_generation_kind_rejected=True, source_retained_on_failure=True,
        stale_during_traversal_rejected=True, undo_redo_aba_rejected=True)
    queries = ('brush', 'queued_capsule_drag', 'undo', 'redo', 'branch_replacement', 'height_range',
               'height_then_drag', 'height_then_drag_undo', 'height_then_drag_redo')
    data['cases'] = [dict(name=name, passed=True, source=data['source'], source_provenance=3,
        endpoint='cpu_exact_selection', archive_revision=2, commit_revision=2, cpu_selection_ms=1.25,
        cursor_cache_blocks=8, cursor_cache_evictions=0, cursor_cache_hits=0, cursor_cache_misses=0,
        cursor_cache_peak_bytes=0, cursor_cold_blocks=0, cursor_cold_read_bytes=0, cursor_encoded_blocks=0,
        cursor_materialized_pages=441, host_peak_bytes=11432, member_count=32, boundary_count=16,
        oracle_complete_members_equal=True, oracle_normalized_boundaries_equal=True,
        page_reads=441, registered_groups=26) for name in queries]
    data['cases'] += [dict(name=name, passed=True, endpoint='cpu_exact_selection') for name in
        ('default_roots', 'undo_redo_aba', 'stale_during_traversal', 'malformed_generation_kind',
         'cancellation', 'host_admission', 'production_host_policy', 'source_retained_on_failure')]
    return data


class CurrentPageDiagnostic(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.driver = None
        path = HERE/'run_cpu_sparse_page.py'
        if path.is_file():
            spec = importlib.util.spec_from_file_location('cpu_sparse_page_driver', path)
            cls.driver = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(cls.driver)

    def setUp(self):
        self.assertIsNotNone(self.driver, 'current Page runner has not been implemented')

    def rejected(self, data):
        with self.assertRaises((RuntimeError, ValueError, TypeError)):
            self.driver.validate_metrics(data)

    def test_complete_contract_qualifies_correctness_only(self):
        result = self.driver.validate_metrics(native_metrics())
        self.assertTrue(result['correctness_qualified'])
        self.assertEqual(result['query_cases'], 9)
        self.assertEqual(result['invariant_cases'], 8)
        for key in ('acceptance_complete', 'performance_qualified', 'gui_tested', 'gpu_outline_tested'):
            self.assertIs(result[key], False)

    def test_partial_missing_duplicate_unknown_and_failed_cases_rejected(self):
        data = native_metrics(); data['cases'].pop(); self.rejected(data)
        data = native_metrics(); data['cases'][-1] = copy.deepcopy(data['cases'][0]); self.rejected(data)
        data = native_metrics(); data['cases'][-1]['name'] = 'unknown'; self.rejected(data)
        for index in range(17):
            data = native_metrics(); data['cases'][index]['passed'] = False
            with self.subTest(index=index): self.rejected(data)

    def test_top_level_evidence_cannot_be_missing_or_inverted(self):
        baseline = native_metrics()
        for key, value in baseline.items():
            if key == 'cases': continue
            data = copy.deepcopy(baseline); del data[key]
            with self.subTest(missing=key): self.rejected(data)
            if type(value) is bool:
                data = copy.deepcopy(baseline); data[key] = not value
                with self.subTest(inverted=key): self.rejected(data)
        for key, value in [('schema', 'other'), ('schema_version', True), ('status', 'partial'),
                           ('endpoint', 'gpu_outline'), ('source', 'StoreProjection')]:
            data = native_metrics(); data[key] = value
            with self.subTest(key=key): self.rejected(data)

    def test_queries_require_complete_oracles_provenance_and_finite_positive_timing(self):
        for key in native_metrics()['cases'][0]:
            data = native_metrics(); del data['cases'][0][key]
            with self.subTest(missing=key): self.rejected(data)
        for key, values in {
            'source_provenance': [0, True, 2, 4], 'endpoint': ['gpu_outline'],
            'source': ['StoreProjection'], 'oracle_complete_members_equal': [False, 1],
            'oracle_normalized_boundaries_equal': [False, 1],
            'cpu_selection_ms': [0, -1, float('nan'), float('inf'), True, '1'],
            'archive_revision': [0, True], 'commit_revision': [0, True],
            'member_count': [-1, True], 'page_reads': [-1, True],
        }.items():
            for value in values:
                data = native_metrics(); data['cases'][0][key] = value
                with self.subTest(key=key, value=value): self.rejected(data)
        data = native_metrics(); data['cases'][0]['archive_revision'] = 3; self.rejected(data)

    def test_source_and_host_caps_enforced_without_rejecting_exact_caps(self):
        data = native_metrics(); data['cases'][0].update(cursor_cache_peak_bytes=16*1024*1024,
                                                       host_peak_bytes=128*1024*1024)
        self.driver.validate_metrics(data)
        for key, value in [('cursor_cache_peak_bytes', 16*1024*1024+1), ('host_peak_bytes', 128*1024*1024+1),
                           ('cursor_cache_blocks', 9)]:
            data = native_metrics(); data['cases'][0][key] = value
            with self.subTest(key=key): self.rejected(data)

    def test_coexistence_is_explicit_and_invalid_pid_rejected(self):
        self.assertIsNone(self.driver.parse_args(['--build-dir', '.', '--output', 'out/new']).coexist_with_pid)
        for pid in ('0', '-1', '4294967296'):
            with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                self.driver.parse_args(['--build-dir', '.', '--output', 'out/new', '--coexist-with-pid', pid])

    def closed(self, root):
        native = self.driver.native
        source = root/'source.cpp'; source.write_text('frozen source', encoding='utf-8')
        source_files = {'source.cpp': native.sha256(source)}
        freeze = dict(output=str(root), bindings={str(source): native.sha256(source)}, source_files=source_files)
        worker = dict(schema='gpu_fill_current_page_diagnostic_v1', status='recorded_current_page_diagnostic',
            correctness_qualified=True, natural_native_exit=True, native_exit_code=0, native_pid=73,
            performance_qualified=False, acceptance_complete=False, gui_tested=False, gpu_outline_tested=False,
            inputs_unchanged=True, process_safety=dict(samples=2, query_errors=[], sampler_errors=[], memory_guard_failure=None),
            native_metrics=native_metrics(), artifact_hashes={})
        for name in ('metrics.json', 'native.stdout.log', 'native.stderr.log', 'process-memory.jsonl'):
            path = root/name
            path.write_text(json.dumps(native_metrics()) if name == 'metrics.json' else 'closed evidence', encoding='utf-8')
            worker['artifact_hashes'][str(path)] = native.sha256(path)
        native.write_json(root/'worker-report.json', worker)
        return freeze, worker, source_files

    def test_closed_evidence_requires_all_files_natural_exit_and_safe_sampling(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary); freeze, worker, sources = self.closed(root)
            with patch.object(self.driver.native, 'ROOT', root), patch.object(self.driver.native, 'source_manifest', return_value=sources):
                self.driver.validate_closed_evidence(root, freeze)
                for key in ('natural_native_exit', 'inputs_unchanged', 'correctness_qualified'):
                    changed = copy.deepcopy(worker); changed[key] = False
                    self.driver.native.write_json(root/'worker-report.json', changed)
                    with self.subTest(key=key), self.assertRaises(RuntimeError):
                        self.driver.validate_closed_evidence(root, freeze)
                for key, value in [('samples', 0), ('query_errors', [5]), ('sampler_errors', ['failed']),
                                   ('memory_guard_failure', {'reason': 'low_memory'})]:
                    changed = copy.deepcopy(worker); changed['process_safety'][key] = value
                    self.driver.native.write_json(root/'worker-report.json', changed)
                    with self.subTest(key=key), self.assertRaises(RuntimeError):
                        self.driver.validate_closed_evidence(root, freeze)
                changed = copy.deepcopy(worker); changed['artifact_hashes'] = {}
                self.driver.native.write_json(root/'worker-report.json', changed)
                with self.assertRaises(RuntimeError): self.driver.validate_closed_evidence(root, freeze)

    def test_closed_worker_cannot_claim_gui_or_formal_acceptance(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary); freeze, worker, sources = self.closed(root)
            with patch.object(self.driver.native, 'ROOT', root), patch.object(self.driver.native, 'source_manifest', return_value=sources):
                for key in ('performance_qualified', 'acceptance_complete', 'gui_tested', 'gpu_outline_tested'):
                    changed = copy.deepcopy(worker); changed[key] = True
                    self.driver.native.write_json(root/'worker-report.json', changed)
                    with self.subTest(key=key), self.assertRaises(RuntimeError):
                        self.driver.validate_closed_evidence(root, freeze)

    def test_malformed_or_partial_worker_writes_failed_report(self):
        for raw_worker in ('{', '{"correctness_qualified":true}'):
            with self.subTest(worker=raw_worker), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary); build = root/'build'; output = root/'out'/'fresh'
                executable = build/'tests/gpu_surface_paint/Release/gpu_paint_working_page_cache_gl_tests.exe'
                executable.parent.mkdir(parents=True); executable.write_bytes(b'unexecuted fixture')
                def launch(*args, **kwargs):
                    job = self.driver.native.read_json(output/'owned-job.json')
                    self.driver.native.write_json(Path(job['result']), dict(schema='obs27_owned_gui_job_result_v1',
                        command=job['command'], cwd=str(root), timeout_ms=180000, timed_out=False, exit_code=0,
                        memory_samples=2, ownership='existing NativeRunner suspended child assigned to KILL_ON_JOB_CLOSE Job before resume'))
                    (output/'worker-report.json').write_text(raw_worker, encoding='utf-8')
                    return dict(exit_code=0, timed_out=False)
                with patch.object(self.driver.native, 'ROOT', root), \
                     patch.object(self.driver.native, 'source_manifest', return_value={}), \
                     patch.object(self.driver.native, 'stage_resources', return_value={}), \
                     patch.object(self.driver.native, 'runtime_environment', return_value={}), \
                     patch.object(self.driver, 'verify_gui_policy', return_value={}), \
                     patch.object(self.driver.native, 'run_logged', side_effect=launch), contextlib.redirect_stdout(io.StringIO()):
                    self.assertEqual(self.driver.main(['--build-dir', str(build), '--output', str(output)]), 1)
                report = self.driver.native.read_json(output/'report.json')
                self.assertFalse(report['correctness_qualified'])
                self.assertFalse(report['acceptance_complete'])
                self.assertFalse(report['performance_qualified'])

    def test_source_identity_membership_and_closed_metrics_changes_fail(self):
        for mutation in ('source', 'membership', 'metrics'):
            with self.subTest(mutation=mutation), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary); freeze, worker, sources = self.closed(root)
                if mutation == 'source': (root/'source.cpp').write_text('changed', encoding='utf-8')
                elif mutation == 'membership': sources = {**sources, 'added.cpp': 'a'*64}
                else: (root/'metrics.json').write_text('{}', encoding='utf-8')
                with patch.object(self.driver.native, 'ROOT', root), patch.object(self.driver.native, 'source_manifest', return_value=sources):
                    with self.assertRaises(RuntimeError): self.driver.validate_closed_evidence(root, freeze)


if __name__ == '__main__':
    unittest.main()
