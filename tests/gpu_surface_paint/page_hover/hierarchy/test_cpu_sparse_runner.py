"""CPU sparse diagnostic trust boundaries; no GPU or GUI is opened here."""
import contextlib
import copy
import io
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

from hierarchy import run_native_component as driver


def cpu_config(root):
    return dict(schema='gpu_fill_native_component_v1', shader_directory=str(root/'shaders'),
                output=str(root/'native-component.json'), artifact_directory=str(root/'artifacts'),
                budget_mib=32, host_budget_mib=128, deadline_ms=60000,
                seed=[1141818, 0, 0, 0], material=4, mode='same_color', clip='inactive')


def cpu_report():
    return dict(schema='gpu_fill_native_component_v1', native_pid=73,
        gui_started=False, hidden_context=True, source_facets=8461756,
        annotation_token=15439889346104766820, annotation_unchanged=True,
        source_origin='StoreProjection', neighbor_input='borrowed_production_facet_topology',
        ssbo_range_restore_verified=True, arm_source=dict(identity=[1, 8461756, 7]),
        component=dict(engine='cpu_sparse', complete=True, errors=0, stop_reason='',
            seed=[1141818, 0, 0, 0], material=4, mode='same_color', clip='inactive',
            cpu_selector_prepared=False, cpu_full_leaf_graph_prepared=False,
            cpu_sparse_traversal=True, gui_outline_tested=False,
            budget_bytes=33554432, owned_live_bytes=1024, owned_peak_bytes=2048,
            host_limit_bytes=134217728, host_live_bytes=4096, host_peak_bytes=8192,
            host_scope_valid=True, query_wall_ms=12.0, cold_ready_ms=12.0,
            draw_ready=True, contour_count=3, contour_payload_verified=True,
            cost_profile=dict(schema='gpu_fill_cpu_sparse_cost_v1',
                stage_wall_ms=dict(source_prepare=2.0, traversal=4.0, contour_upload=5.0),
                unattributed_wall_ms=1.0, api=dict(read_calls=4, read_bytes=1024, read_wall_ms=1.0),
                root_cache_hits=3, group_cache_hits=2, cache_misses=4, cache_evictions=0,
                summary_count=7, contact_count=9, operation_count=30)),
        retirement=dict(pending_batches=0, collected_bytes=1024, deleted_buffers=1))


class CpuSparseRunnerContract(unittest.TestCase):
    def config_tree(self, root):
        (root/'artifacts').mkdir(); (root/'shaders').mkdir()
        (root/'shaders'/'resident_contour.vs').write_bytes(b'vertex shader')
        return cpu_config(root)

    def validate(self, data, config=None):
        return driver.validate_native(data, config or cpu_config(Path.cwd()), 73, engine='cpu-sparse')

    def test_cli_admits_cpu_with_fixed_gpu_and_host_caps(self):
        base = ['--build-dir', '.', '--output', 'out/new', '--engine', 'cpu-sparse']
        args = driver.parse_args(base)
        self.assertEqual((args.engine, args.budget_mib, args.host_budget_mib), ('cpu-sparse', 32, 128))
        for extra in (['--budget-mib', '64'], ['--budget-mib', '128'], ['--host-budget-mib', '64'],
                      ['--stat-readback-mode', 'per_task'], ['--deadline-ms', '0']):
            with self.subTest(extra=extra), contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                driver.parse_args(base+extra)
        for engine in ('component', 'complete-groups'):
            with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                driver.parse_args(['--build-dir', '.', '--output', 'out/new', '--engine', engine,
                                   '--host-budget-mib', '128'])

    def test_cpu_config_needs_only_contour_shader_and_strict_fixed_request(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary); config = self.config_tree(root)
            driver.validate_config(config, engine='cpu-sparse')
            for key in config:
                bad = dict(config); del bad[key]
                with self.subTest(missing=key), self.assertRaises(RuntimeError):
                    driver.validate_config(bad, engine='cpu-sparse')
            for key, value in (('host_budget_mib', True), ('host_budget_mib', 128.0),
                ('host_budget_mib', 64), ('budget_mib', 64), ('budget_mib', True),
                ('deadline_ms', True), ('material', True), ('seed', [1141818, False, 0, 0]),
                ('seed', 'bad'), ('mode', 'angle'), ('clip', 'active'),
                ('stat_readback_mode', 'per_task'), ('unknown', 1), ('output', 'relative.json')):
                with self.subTest(key=key, value=value), self.assertRaises(RuntimeError):
                    driver.validate_config(dict(config, **{key: value}), engine='cpu-sparse')
            for engine in ('component', 'complete-groups'):
                with self.assertRaises(RuntimeError): driver.validate_config(config, engine=engine)
            (root/'shaders'/'resident_contour.vs').unlink()
            with self.assertRaises(RuntimeError): driver.validate_config(config, engine='cpu-sparse')

    def test_cpu_complete_has_own_metrics_and_remains_diagnostic(self):
        result = self.validate(cpu_report())
        self.assertEqual(result['status'], 'recorded_complete_component_diagnostic')
        self.assertFalse(result['correctness_qualified'])
        self.assertFalse(result['acceptance_complete'])
        self.assertFalse(result['gui_tested'])
        result = driver.validate_native(cpu_report(), cpu_config(Path.cwd()), 73,
                                        engine='cpu-sparse', nonexclusive_diagnostic=True)
        self.assertIsNone(result['cold_target_met'])
        self.assertFalse(result['performance_qualified'])

    def test_cpu_report_binds_engine_request_identity_and_memory(self):
        self.validate(cpu_report())
        changes = [(('native_pid',), 74), (('annotation_unchanged',), False),
            (('source_origin',), 'Page'), (('source_facets',), 1),
            (('annotation_token',), 1), (('neighbor_input',), 'copied_topology'),
            (('ssbo_range_restore_verified',), False), (('arm_source', 'identity'), []),
            (('component', 'engine'), 'complete_groups'), (('component', 'cpu_selector_prepared'), True),
            (('component', 'cpu_full_leaf_graph_prepared'), True), (('component', 'cpu_sparse_traversal'), False),
            (('component', 'gui_outline_tested'), True), (('component', 'seed'), [1141818, False, 0, 0]),
            (('component', 'stat_readback_mode'), 'per_task'),
            (('component', 'canonical_dispatches'), 0), (('component', 'fine_builds'), 0),
            (('component', 'material'), True), (('component', 'budget_bytes'), 67108864),
            (('component', 'owned_peak_bytes'), 33554433), (('component', 'owned_live_bytes'), 2049),
            (('component', 'host_limit_bytes'), 536870912), (('component', 'host_peak_bytes'), 134217729),
            (('component', 'host_live_bytes'), 8193), (('component', 'host_scope_valid'), False),
            (('retirement', 'pending_batches'), 1), (('retirement', 'collected_bytes'), 1023),
            (('retirement', 'deleted_buffers'), 0)]
        for path, value in changes:
            data = cpu_report(); target = data
            for name in path[:-1]: target = target[name]
            target[path[-1]] = value
            with self.subTest(path=path, value=value), self.assertRaises(RuntimeError): self.validate(data)
        for change in (dict(host_budget_mib=64), dict(host_budget_mib=True), dict(budget_mib=64),
                       dict(stat_readback_mode='per_task'), dict(seed=[1141818, False, 0, 0]),
                       dict(deadline_ms=True)):
            with self.subTest(change=change), self.assertRaises(RuntimeError):
                self.validate(cpu_report(), dict(cpu_config(Path.cwd()), **change))
        for engine in ('component', 'complete-groups'):
            with self.assertRaises(RuntimeError):
                driver.validate_native(cpu_report(), cpu_config(Path.cwd()), 73, engine=engine)

    def test_completion_requires_upload_endpoint_and_no_errors(self):
        self.validate(cpu_report())
        for key, value in (('draw_ready', False), ('contour_payload_verified', False),
            ('contour_payload_verified', 1), ('contour_count', True), ('cold_ready_ms', float('nan')),
            ('cold_ready_ms', 11), ('query_wall_ms', 11), ('errors', 1), ('complete', 1),
            ('stop_reason', 'cancelled')):
            data = cpu_report(); data['component'][key] = value
            with self.subTest(key=key, value=value), self.assertRaises(RuntimeError): self.validate(data)
        data = cpu_report(); data['component'].update(cold_ready_ms=60001, query_wall_ms=60001)
        data['component']['cost_profile']['unattributed_wall_ms'] = 59990
        with self.assertRaises(RuntimeError): self.validate(data)
        data = cpu_report(); data['component']['cost_profile']['stage_wall_ms']['contour_upload'] = 0
        data['component']['cost_profile']['unattributed_wall_ms'] = 6
        with self.assertRaises(RuntimeError): self.validate(data)

    def test_cpu_cost_stages_are_exclusive_and_nested_reads_do_not_add_to_wall(self):
        self.validate(cpu_report())
        for path, value in ((('schema',), 'gpu_fill_complete_group_cost_v1'),
            (('unattributed_wall_ms',), -0.01), (('stage_wall_ms', 'traversal'), 5),
            (('stage_wall_ms', 'source_prepare'), True), (('stage_wall_ms', 'contour_upload'), float('inf')),
            (('api', 'read_calls'), True), (('api', 'read_bytes'), -1), (('api', 'read_wall_ms'), float('nan')),
            (('root_cache_hits',), -1), (('group_cache_hits',), True), (('cache_misses',), 1.5),
            (('cache_evictions',), None), (('summary_count',), True), (('contact_count',), -1),
            (('operation_count',), 1.5)):
            data = cpu_report(); target = data['component']['cost_profile']
            for name in path[:-1]: target = target[name]
            target[path[-1]] = value
            with self.subTest(path=path, value=value), self.assertRaises(RuntimeError): self.validate(data)
        for field in ('source_prepare', 'traversal', 'contour_upload'):
            data = cpu_report(); del data['component']['cost_profile']['stage_wall_ms'][field]
            with self.assertRaises(RuntimeError): self.validate(data)
        data = cpu_report(); data['component']['cost_profile']['stage_wall_ms']['canonical'] = 0
        with self.assertRaises(RuntimeError): self.validate(data)

    def test_expected_incomplete_has_no_draw_ready_or_published_streams(self):
        for reason in ('deadline', 'cancelled', 'host budget', 'source changed'):
            data = cpu_report(); data['component'].update(complete=False, errors=1, stop_reason=reason,
                draw_ready=False, contour_count=0, contour_payload_verified=False,
                cold_ready_ms=60001, query_wall_ms=60001)
            data['component']['cost_profile']['unattributed_wall_ms'] = 59990
            result = self.validate(data)
            self.assertEqual(result['status'], 'recorded_incomplete_component_diagnostic')
            for change in (dict(draw_ready=True), dict(stop_reason=''), dict(members_path='partial.bin'),
                           dict(boundary_path='partial.bin')):
                bad = copy.deepcopy(data); bad['component'].update(change)
                with self.subTest(change=change), self.assertRaises(RuntimeError): self.validate(bad)

    def test_prepared_cpu_execution_stages_only_contour_and_binds_native_switch(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary); output = root/'out'/'cpu'; build = root/'build'
            executable = build/'tests/gpu_surface_paint/Release/gpu_paint_imported_scene_display_probe.exe'
            executable.parent.mkdir(parents=True); executable.write_bytes(b'probe')
            project = root/'saved.3mf'
            with project.open('wb') as stream: stream.truncate(163589588)
            real_sha = driver.native.sha256
            def digest(path):
                return driver.native.ASSET_SHA if Path(path) == project else real_sha(path)
            with patch.object(driver.native, 'ROOT', root), patch.object(driver.native, 'sha256', side_effect=digest), \
                patch.object(driver.native, 'source_manifest', return_value={}), \
                patch.object(driver.native, 'stage_resources', return_value={}), \
                patch.object(driver.native, '_prefixes', return_value=[]), \
                patch.object(driver.native, 'runtime_environment', return_value={}), \
                patch.object(driver.native, 'run_logged', side_effect=RuntimeError('launch boundary')):
                with contextlib.redirect_stdout(io.StringIO()):
                    self.assertEqual(driver.main(['--build-dir', str(build), '--project', str(project),
                                                  '--output', str(output), '--engine', 'cpu-sparse']), 1)
            frozen = json.loads((output/'execution-freeze.json').read_text())
            self.assertEqual(frozen['engine'], 'cpu-sparse')
            self.assertEqual(frozen['native_command'][-2:], ['--cpu-sparse', str(output/'config.json')])
            self.assertEqual(frozen['config']['host_budget_mib'], 128)
            self.assertEqual({p.name for p in (output/'shaders').iterdir()}, {'resident_contour.vs'})
            staged = output/'shaders'/'resident_contour.vs'
            self.assertEqual(staged.read_bytes(), (driver.HERE.parent/'resident_contour.vs').read_bytes())
            self.assertEqual(frozen['bindings'][str(staged)], real_sha(staged))

    def test_actual_native_cpu_parser_without_gl(self):
        executable = os.environ.get('GPU_FILL_NATIVE_PROBE')
        if not executable: self.skipTest('root runs rebuilt native parser checks')
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary); config = self.config_tree(root); path = root/'config.json'
            env = driver.native.runtime_environment(Path(os.environ['GPU_FILL_NATIVE_BUILD']), root/'paint.profile.log')
            def invoke(text, option='--cpu-sparse-config-check'):
                path.write_text(text, encoding='utf-8')
                return subprocess.run([executable, option, str(path)], env=env, cwd=root,
                                      capture_output=True, text=True, timeout=30)
            result = invoke(json.dumps(config))
            self.assertEqual(result.returncode, 0, result.stdout+result.stderr)
            for key, value in (('host_budget_mib', 64), ('host_budget_mib', True),
                ('host_budget_mib', 128.0), ('budget_mib', 64), ('deadline_ms', True),
                ('material', 3), ('seed', [1141818, False, 0, 0]), ('mode', 'angle'),
                ('clip', 'active'), ('stat_readback_mode', 'per_task'), ('unknown', 1)):
                result = invoke(json.dumps(dict(config, **{key: value})))
                self.assertEqual(result.returncode, 2, result.stdout+result.stderr)
            for key in config:
                bad = dict(config); del bad[key]
                result = invoke(json.dumps(bad)); self.assertEqual(result.returncode, 2, result.stdout+result.stderr)
            result = invoke(json.dumps(config)[:-1]+',"host_budget_mib":128}')
            self.assertEqual(result.returncode, 2, result.stdout+result.stderr)
            for option in ('--component-config-check', '--complete-groups-config-check'):
                result = invoke(json.dumps(config), option)
                self.assertEqual(result.returncode, 2, result.stdout+result.stderr)


if __name__ == '__main__': unittest.main()
