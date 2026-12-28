"""Component runner contract; optional native parser checks open no GL context."""
import contextlib
import copy
import importlib.util
import io
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

HERE = Path(__file__).resolve().parent
COEXIST_PID = 27182  # Synthetic identity; never queries a running process in CPU tests.


class NativeComponentControls(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        path = HERE/'run_native_component.py'
        cls.driver = None
        if path.is_file():
            spec = importlib.util.spec_from_file_location('native_component_driver', path)
            cls.driver = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(cls.driver)

    def setUp(self):
        self.assertIsNotNone(self.driver, 'component runner has not been implemented')

    def config(self, root):
        return dict(schema='gpu_fill_native_component_v1', shader_directory=str(HERE),
                    output=str(root/'native-component.json'), artifact_directory=str(root/'artifacts'),
                    budget_mib=32, deadline_ms=60000, seed=[1141818, 0, 0, 0],
                    material=4, mode='same_color', clip='inactive')

    def native(self):
        return dict(schema='gpu_fill_native_component_v1', native_pid=73,
                    ssbo_range_restore_verified=True,
                    gui_started=False, hidden_context=True, source_facets=8461756,
                    annotation_token=15439889346104766820, annotation_unchanged=True,
                    source_origin='StoreProjection', neighbor_input='borrowed_production_facet_topology',
                    arm_source=dict(identity=[1, 8461756, 7]),
                    component=dict(complete=True, errors=0, stop_reason='', budget_bytes=33554432,
                                   owned_live_bytes=1024, owned_peak_bytes=2048, query_wall_ms=3500,
                                   preparation_wall_ms=0.1, canonical_dispatches=1, fine_builds=1,
                                   cpu_selector_prepared=False, cpu_leaf_graph_prepared=False,
                                   weighted_forest_dispatches=0, gui_outline_tested=False,
                                   seed=[1141818, 0, 0, 0], material=4, mode='same_color', clip='inactive'),
                    retirement=dict(pending_batches=0, collected_bytes=1024, deleted_buffers=3))

    def test_cli_rejects_budget_deadline_and_unimplemented_modes(self):
        base = ['--build-dir', '.', '--output', 'out/new']
        args = self.driver.parse_args(base)
        self.assertEqual(args.deadline_ms, 60000)
        for extra in (['--deadline-ms', '0'], ['--deadline-ms', '60001'], ['--budget-mib', '64'],
                      ['--mode', 'angle'], ['--clip', 'active'], ['--seed', '99']):
            with self.subTest(extra=extra), contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                self.driver.parse_args(base+extra)

    def test_complete_groups_route_has_separate_budgets_and_engine_validation(self):
        base = ['--build-dir', '.', '--output', 'out/new']
        self.assertEqual(self.driver.parse_args(base).engine, 'component')
        for budget in (32, 64, 128):
            args = self.driver.parse_args(base+['--engine', 'complete-groups', '--budget-mib', str(budget)])
            self.assertEqual(args.budget_mib, budget)
        for budget in (64, 128):
            with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                self.driver.parse_args(base+['--budget-mib', str(budget)])
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary); (root/'artifacts').mkdir()
            config = self.config(root); config['budget_mib'] = 64
            self.driver.validate_config(config, engine='complete-groups')
            with self.assertRaises(RuntimeError): self.driver.validate_config(config)
            data = self.native(); data['component'].update(engine='complete_groups', budget_bytes=64*1024*1024)
            from hierarchy.test_complete_group_costs import measured_component
            measured = measured_component()
            data['component'].update(query_wall_ms=measured['query_wall_ms'],
                stat_readback_mode=measured['stat_readback_mode'],
                preparation_wall_ms=measured['preparation_wall_ms'], cache_replays=measured['cache_replays'],
                canonical_dispatches=measured['canonical_dispatches'],
                cost_profile=measured['cost_profile'])
            self.driver.validate_native(data, config, 73, engine='complete-groups')
            data['component']['engine'] = 'component'
            with self.assertRaises(RuntimeError): self.driver.validate_native(data, config, 73, engine='complete-groups')

    def test_stat_readback_cli_is_explicit_and_complete_groups_only(self):
        base = ['--build-dir', '.', '--output', 'out/new']
        self.assertIsNone(getattr(self.driver.parse_args(base), 'stat_readback_mode', 'missing'))
        for mode in ('per_task', 'task_mask'):
            args = self.driver.parse_args(base+['--engine', 'complete-groups', '--stat-readback-mode', mode])
            self.assertEqual(args.stat_readback_mode, mode)
            with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                self.driver.parse_args(base+['--stat-readback-mode', mode])
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
            self.driver.parse_args(base+['--engine', 'complete-groups', '--stat-readback-mode', 'unknown'])

    def test_stat_readback_config_is_optional_strict_and_complete_groups_only(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary); (root/'artifacts').mkdir()
            config = self.config(root)
            self.driver.validate_config(config, engine='complete-groups')
            for mode in ('per_task', 'task_mask'):
                chosen = dict(config, stat_readback_mode=mode)
                self.driver.validate_config(chosen, engine='complete-groups')
                with self.assertRaises(RuntimeError): self.driver.validate_config(chosen)
                for missing in config:
                    bad = dict(chosen); del bad[missing]
                    with self.subTest(missing=missing), self.assertRaises(RuntimeError):
                        self.driver.validate_config(bad, engine='complete-groups')
            for value in ('unknown', '', None, True, 1, [], {}):
                with self.subTest(value=value), self.assertRaises(RuntimeError):
                    self.driver.validate_config(dict(config, stat_readback_mode=value), engine='complete-groups')

    def test_complete_groups_report_binds_effective_stat_readback_mode(self):
        from hierarchy.test_complete_group_costs import measured_component
        config = dict(budget_mib=32, deadline_ms=60000, seed=[1141818, 0, 0, 0],
                      material=4, mode='same_color', clip='inactive')
        for mode in ('per_task', 'task_mask'):
            chosen = dict(config, stat_readback_mode=mode)
            data = self.native(); data['component'].update(measured_component(), engine='complete_groups')
            data['component']['stat_readback_mode'] = mode
            if mode == 'task_mask': data['component']['cost_profile'].update(stat_read_calls=0, stat_read_bytes=0)
            self.driver.validate_native(data, chosen, 73, engine='complete-groups')
            if mode == 'per_task': self.driver.validate_native(data, config, 73, engine='complete-groups')
            for wrong in (None, True, 'unknown', 'task_mask' if mode == 'per_task' else 'per_task'):
                bad = copy.deepcopy(data)
                if wrong is None: del bad['component']['stat_readback_mode']
                else: bad['component']['stat_readback_mode'] = wrong
                with self.subTest(mode=mode, wrong=wrong), self.assertRaises(RuntimeError):
                    self.driver.validate_native(bad, chosen, 73, engine='complete-groups')

    def test_complete_groups_stages_expanded_contact_helpers(self):
        for name in ('complete_group_census.cs', 'complete_group_pack.cs'):
            payload = self.driver.shader_payload(name).decode('utf-8')
            self.assertNotIn('// SHARED_BLOCK_SOURCE_HELPERS', payload)
            self.assertNotIn('// SHARED_CONTACT_VALIDATION', payload)
            self.assertNotIn('// SHARED_PHYSICAL_CONTACTS', payload)
            self.assertIn('physical_contacts(', payload)

    def test_standalone_runner_expands_shaders_with_only_script_directory(self):
        script = ("import sys; sys.path[:] = [" + repr(str(HERE)) + "] + "
                  "[p for p in sys.path if p and 'site-packages' not in p]; "
                  "import run_native_component as runner; "
                  "assert str(runner.HERE.parent) in sys.path; "
                  "assert all(b'// SHARED_PHYSICAL_CONTACTS' not in runner.shader_payload(name) "
                  "for name in ('complete_group_census.cs', 'complete_group_pack.cs'))")
        with tempfile.TemporaryDirectory() as temporary:
            result = subprocess.run([sys.executable, '-I', '-c', script], cwd=temporary,
                                    capture_output=True, text=True, timeout=30)
        self.assertEqual(result.returncode, 0, result.stdout+result.stderr)

    def test_coexistence_cli_is_explicit_and_binds_one_positive_pid(self):
        base = ['--build-dir', '.', '--output', 'out/new']
        self.assertTrue(hasattr(self.driver.parse_args(base), 'coexist_with_pid'), 'coexistence CLI missing')
        self.assertIsNone(self.driver.parse_args(base).coexist_with_pid)
        self.assertEqual(self.driver.parse_args(base+['--coexist-with-pid', str(COEXIST_PID)]).coexist_with_pid, COEXIST_PID)
        for pid in ('0', '-1', '4294967296'):
            with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                self.driver.parse_args(base+['--coexist-with-pid', pid])

    def test_coexistence_freezes_read_only_real_process_metadata_and_executable_bytes(self):
        self.assertTrue(hasattr(self.driver, 'read_process_metadata'), 'process identity reader missing')
        with tempfile.TemporaryDirectory() as temporary:
            executable = Path(temporary)/'CrealityPrint.exe'; executable.write_bytes(b'external executable bytes')
            raw = dict(Id=COEXIST_PID, Name='CrealityPrint', Path=str(executable), CreationTimeUtc='2026-11-02T04:00:00.0000000Z')
            result = subprocess.CompletedProcess([], 0, stdout=json.dumps(raw), stderr='')
            with patch.object(self.driver.subprocess, 'run', return_value=result) as query:
                metadata = self.driver.read_process_metadata(COEXIST_PID)
            self.assertEqual(metadata['pid'], COEXIST_PID)
            self.assertEqual(metadata['executable'], str(executable.resolve()))
            self.assertEqual(metadata['executable_sha256'], self.driver.native.sha256(executable))
            self.assertEqual(metadata['creation_time_utc'], raw['CreationTimeUtc'])
            self.assertEqual(executable.read_bytes(), b'external executable bytes')
            self.assertIn('Get-Process -Id '+str(COEXIST_PID), query.call_args.args[0][-1])

    def test_coexistence_rejects_pid_reuse_stale_identity_and_unexpected_gui(self):
        self.assertTrue(hasattr(self.driver, 'verify_gui_policy'), 'coexistence verification missing')
        frozen = dict(pid=COEXIST_PID, process_name='CrealityPrint', executable=str((HERE/'CrealityPrint.exe').resolve()),
                      executable_sha256='a'*64, creation_time_utc='2026-11-02T04:00:00Z')
        gui = dict(Id=COEXIST_PID, Path=frozen['executable'])
        with patch.object(self.driver.native, 'active_gui_processes', return_value=[gui]), \
                patch.object(self.driver, 'read_process_metadata', return_value=frozen):
            self.assertEqual(self.driver.verify_gui_policy(frozen)['external_instance'], frozen)
            with self.assertRaises(RuntimeError): self.driver.verify_gui_policy(None)
        for key, value in (('pid', COEXIST_PID+1), ('creation_time_utc', '2026-11-02T05:00:00Z'),
                           ('executable_sha256', 'b'*64), ('executable', str(HERE/'different.exe'))):
            with self.subTest(key=key), patch.object(self.driver.native, 'active_gui_processes', return_value=[gui]), \
                    patch.object(self.driver, 'read_process_metadata', return_value=dict(frozen, **{key: value})), \
                    self.assertRaises(self.driver.GuiPolicyError) as failure:
                self.driver.verify_gui_policy(frozen)
            self.assertIn('error', failure.exception.observation)
            self.assertEqual(failure.exception.observation['external_instance'][key], value)
        for guis in ([], [gui, dict(Id=99, Path='unexpected.exe')], [dict(Id=COEXIST_PID, Path='stale.exe')]):
            with self.subTest(guis=guis), patch.object(self.driver.native, 'active_gui_processes', return_value=guis), \
                    patch.object(self.driver, 'read_process_metadata', return_value=frozen), self.assertRaises(RuntimeError):
                self.driver.verify_gui_policy(frozen)

    def test_nonexclusive_diagnostic_never_qualifies_timing(self):
        config = dict(budget_mib=32, deadline_ms=60000, seed=[1141818, 0, 0, 0],
                      material=4, mode='same_color', clip='inactive')
        data = self.native(); data['component']['query_wall_ms'] = 1
        self.assertTrue(self.driver.validate_native(data, config, 73)['cold_target_met'])
        self.assertTrue(hasattr(self.driver, 'diagnostic_qualification'), 'nonexclusive qualification missing')
        summary = self.driver.validate_native(data, config, 73, nonexclusive_diagnostic=True)
        self.assertTrue(summary['nonexclusive_diagnostic'])
        self.assertFalse(summary['performance_qualified'])
        self.assertIsNone(summary['cold_target_met'])
        self.assertFalse(summary['acceptance_complete'])

    def test_config_rejects_noninteger_predicates_and_outside_artifacts(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary); (root/'artifacts').mkdir()
            config = self.config(root)
            self.driver.validate_config(config)
            for key, value in (('schema', 'window'), ('budget_mib', True), ('deadline_ms', 60001),
                               ('deadline_ms', 1.5), ('material', True), ('material', 2), ('mode', 'angle'),
                               ('clip', 'active'), ('seed', [1141818, True, 0, 0]), ('seed', [9, 0, 0, 0]),
                               ('output', 'relative.json'), ('artifact_directory', str(root)), ('extra', 1)):
                with self.subTest(key=key, value=value), self.assertRaises(RuntimeError):
                    self.driver.validate_config(dict(config, **{key: value}))

    def test_native_complete_diagnostic_remains_unqualified_and_unmet_three_seconds(self):
        config = dict(budget_mib=32, deadline_ms=60000, seed=[1141818, 0, 0, 0],
                      material=4, mode='same_color', clip='inactive')
        summary = self.driver.validate_native(self.native(), config, 73)
        self.assertEqual(summary['status'], 'recorded_complete_component_diagnostic')
        self.assertFalse(summary['correctness_qualified'])
        self.assertFalse(summary['cold_target_met'])
        self.assertFalse(summary['acceptance_complete'])
        data = self.native(); data['component'].update(complete=False, errors=64, stop_reason='unsupported singleton')
        summary = self.driver.validate_native(data, config, 73)
        self.assertEqual(summary['status'], 'recorded_incomplete_component_diagnostic')

    def test_bad_native_identity_budget_retirement_and_nonfinite_timing_reject(self):
        config = dict(budget_mib=32, deadline_ms=60000, seed=[1141818, 0, 0, 0],
                      material=4, mode='same_color', clip='inactive')
        for path, value in ((('native_pid',), 74), (('annotation_unchanged',), False),
                            (('component', 'owned_peak_bytes'), 33554433),
                            (('component', 'query_wall_ms'), float('nan')),
                            (('component', 'query_wall_ms'), 60001),
                            (('component', 'cpu_selector_prepared'), True),
                            (('component', 'weighted_forest_dispatches'), 1),
                            (('component', 'seed'), [9, 0, 0, 0]),
                            (('retirement', 'pending_batches'), 1)):
            data = self.native(); target = data
            for name in path[:-1]: target = target[name]
            target[path[-1]] = value
            with self.subTest(path=path), self.assertRaises(RuntimeError):
                self.driver.validate_native(data, config, 73)

    def test_closed_evidence_includes_reference_streams_and_excludes_outer_live_logs(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary); (root/'reference').mkdir()
            for name in ('members.jsonl', 'boundary.jsonl', 'report.json'):
                (root/'reference'/name).write_text(name, encoding='ascii')
            (root/'owned.stdout.log').write_text('still changing', encoding='ascii')
            hashes = self.driver.closed_artifacts(root)
            self.assertEqual(set(hashes), {str(root/'reference'/name) for name in ('members.jsonl', 'boundary.jsonl', 'report.json')})

    def test_expired_preparation_must_not_allocate_or_dispatch_query_work(self):
        config = dict(budget_mib=32, deadline_ms=1, seed=[1141818, 0, 0, 0],
                      material=4, mode='same_color', clip='inactive')
        data = self.native()
        data['component'].update(complete=False, errors=64, stop_reason='bounded component deadline',
                                 query_wall_ms=2, preparation_wall_ms=1, owned_live_bytes=0,
                                 canonical_dispatches=0, fine_builds=0)
        self.assertEqual(self.driver.validate_native(data, config, 73)['status'],
                         'recorded_incomplete_component_diagnostic')
        for key, value in (('owned_live_bytes', 1), ('canonical_dispatches', 1), ('fine_builds', 1)):
            invalid = copy.deepcopy(data); invalid['component'][key] = value
            with self.subTest(key=key), self.assertRaises(RuntimeError):
                self.driver.validate_native(invalid, config, 73)
        # Work admitted before the deadline may later time out with its allocation still charged.
        data['component'].update(preparation_wall_ms=0.5, owned_live_bytes=1024,
                                 canonical_dispatches=1, fine_builds=1)
        self.assertEqual(self.driver.validate_native(data, config, 73)['status'],
                         'recorded_incomplete_component_diagnostic')

    def test_preparation_and_dispatch_evidence_is_mandatory_and_typed(self):
        config = dict(budget_mib=32, deadline_ms=60000, seed=[1141818, 0, 0, 0],
                      material=4, mode='same_color', clip='inactive')
        for key, value in (('preparation_wall_ms', float('nan')), ('preparation_wall_ms', -1),
                           ('canonical_dispatches', True), ('canonical_dispatches', -1),
                           ('fine_builds', 1.5)):
            data = self.native(); data['component'][key] = value
            with self.subTest(key=key, value=value), self.assertRaises(RuntimeError):
                self.driver.validate_native(data, config, 73)
        for key in ('preparation_wall_ms', 'canonical_dispatches', 'fine_builds'):
            data = self.native(); del data['component'][key]
            with self.subTest(missing=key), self.assertRaises(RuntimeError):
                self.driver.validate_native(data, config, 73)

    def test_native_ssbo_range_restoration_evidence_is_mandatory(self):
        config = dict(budget_mib=32, deadline_ms=60000, seed=[1141818, 0, 0, 0],
                      material=4, mode='same_color', clip='inactive')
        for value in (False, 1, None):
            data = self.native(); data['ssbo_range_restore_verified'] = value
            with self.subTest(value=value), self.assertRaises(RuntimeError):
                self.driver.validate_native(data, config, 73)
        data = self.native(); del data['ssbo_range_restore_verified']
        with self.assertRaises(RuntimeError): self.driver.validate_native(data, config, 73)

    def test_reference_admission_requires_live_physical_headroom(self):
        self.assertTrue(hasattr(self.driver, 'reference_admission'), 'reference headroom admission missing')
        for available in (0, 512*1024*1024, 576*1024*1024-1):
            with self.subTest(available=available), self.assertRaises(RuntimeError):
                self.driver.reference_admission(available)
        self.assertEqual(self.driver.reference_admission(576*1024*1024)['required_bytes'], 576*1024*1024)

    def test_failed_worker_and_native_ledger_are_preserved_before_job_validation(self):
        self.assertTrue(hasattr(self.driver, 'preserve_worker_evidence'), 'failed-worker evidence preservation missing')
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            worker = dict(status='failed_component_diagnostic', error='unsupported singleton')
            data = self.native(); data['component'].update(complete=False, errors=64, stop_reason='unsupported singleton')
            data['component'].update(cache_arena_bytes=8*1024*1024, cache_live_entries=123,
                                     cache_refreshes=17, cache_evicted_misses=2,
                                     stage_wall_ms=dict(fine=19.5, probe=1.25, claim_contacts=0.5))
            (root/'worker-report.json').write_text(json.dumps(worker), encoding='utf-8')
            (root/'native-component.json').write_text(json.dumps(data), encoding='utf-8')
            report = {}; self.driver.preserve_worker_evidence(report, root)
            self.assertEqual(report['worker_error'], 'unsupported singleton')
            self.assertEqual(report['native_component']['component']['stop_reason'], 'unsupported singleton')
            self.assertEqual(report['native_component']['component'], data['component'])

    def test_source_manifest_is_hashed_only_after_close_and_binds_raw_source(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary); artifacts = root/'artifacts'; artifacts.mkdir()
            files = {}
            for name, size in (('labels', 1), ('mixed_roots', 0), ('groups', 0), ('topology', 24)):
                path = artifacts/(name+'.bin'); path.write_bytes(bytes(size))
                files[name] = dict(path=path.name, bytes=size)
            manifest = dict(schema='gpu_fill_component_source_v1', source_facets=1, group_count=0,
                            mixed_count=0, annotation_token=7, source_identity=[1], seed=[0, 0, 0, 0],
                            material=4, mode='same_color', clip='inactive', files=files)
            path = artifacts/'source-manifest.json'; path.write_text(json.dumps(manifest), encoding='utf-8')
            result = self.driver.finalize_snapshot(path, expected_facets=1, expected_token=7,
                                                   expected_identity=[1], expected_seed=[0, 0, 0, 0])
            self.assertEqual(set(result['files']), set(files))
            self.assertEqual(result['files']['labels']['sha256'], self.driver.native.sha256(artifacts/'labels.bin'))
            (artifacts/'labels.bin').write_bytes(b'changed')
            with self.assertRaises(RuntimeError):
                self.driver.finalize_snapshot(path, expected_facets=1, expected_token=7,
                                               expected_identity=[1], expected_seed=[0, 0, 0, 0])

    def test_all_record_comparison_finds_duplicate_member_and_boundary_mismatch(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            members, boundary = root/'candidate-members.bin', root/'candidate-boundary.bin'
            members.write_bytes(struct.pack('<4I', 0, 0, 0, 0)); boundary.write_bytes(b'')
            rm, rb = root/'members.jsonl', root/'boundary.jsonl'
            rm.write_text('[0,0,0,0]\n', encoding='ascii'); rb.write_text('', encoding='ascii')
            reference = dict(complete=True, members_path=str(rm), boundary_path=str(rb))
            component = dict(members_path=str(members), boundary_path=str(boundary))
            compared = self.driver.compare_records(component, reference, root)
            self.assertTrue(compared['all_records_equal'])
            members.write_bytes(members.read_bytes()*2)
            with self.assertRaises(RuntimeError): self.driver.compare_records(component, reference, root)
            members.write_bytes(struct.pack('<4I', 0, 0, 0, 0))
            boundary.write_bytes(struct.pack('<8I', 0, 0, 0, 0, 0, 0, 1 << 31, 1))
            with self.assertRaises(RuntimeError): self.driver.compare_records(component, reference, root)
            rb.write_text('[0,0,1,0,0,0,2147483648,1]\n', encoding='ascii')
            self.assertTrue(self.driver.compare_records(component, reference, root)['all_records_equal'])
            boundary.write_bytes(struct.pack('<8I', 0, 0, 0, 0, 0, 0, 1 << 31, 999))
            with self.assertRaises(RuntimeError): self.driver.compare_records(component, reference, root)

    def test_actual_native_parser_without_gl(self):
        executable = os.environ.get('GPU_FILL_NATIVE_PROBE')
        if not executable:
            self.skipTest('set GPU_FILL_NATIVE_PROBE after root build; parser mode opens no GL')
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary); (root/'artifacts').mkdir()
            config = self.config(root); path = root/'config.json'
            env = self.driver.native.runtime_environment(Path(os.environ['GPU_FILL_NATIVE_BUILD']), root/'paint.profile.log')
            def invoke(text, option='--component-config-check'):
                path.write_text(text, encoding='utf-8')
                return subprocess.run([executable, option, str(path)], env=env,
                                      cwd=root, capture_output=True, text=True, timeout=30)
            result = invoke(json.dumps(config))
            self.assertEqual(result.returncode, 0, result.stdout+result.stderr)
            markers = [json.loads(line) for line in result.stdout.splitlines() if line.startswith('{')]
            self.assertEqual(markers, [dict(schema='gpu_fill_native_component_v1', config_valid=True)])
            invalids = [dict(config, budget_mib=True), dict(config, budget_mib=64),
                        dict(config, deadline_ms=60001), dict(config, deadline_ms=1.5),
                        dict(config, seed=[1141818, True, 0, 0]), dict(config, material=3),
                        dict(config, mode='angle'), dict(config, clip='active'), dict(config, unknown=True)]
            for invalid in invalids:
                result = invoke(json.dumps(invalid))
                self.assertEqual(result.returncode, 2, result.stdout+result.stderr)
            result = invoke(json.dumps(config)[:-1]+',"material":4}')
            self.assertEqual(result.returncode, 2, result.stdout+result.stderr)
            for budget in (32, 64, 128):
                result = invoke(json.dumps(dict(config, budget_mib=budget)), '--complete-groups-config-check')
                self.assertEqual(result.returncode, 0, result.stdout+result.stderr)
            for budget in (16, 33, 256, True):
                result = invoke(json.dumps(dict(config, budget_mib=budget)), '--complete-groups-config-check')
                self.assertEqual(result.returncode, 2, result.stdout+result.stderr)
            for mode in ('per_task', 'task_mask'):
                selected = dict(config, stat_readback_mode=mode)
                result = invoke(json.dumps(selected), '--complete-groups-config-check')
                self.assertEqual(result.returncode, 0, result.stdout+result.stderr)
                result = invoke(json.dumps(selected))
                self.assertEqual(result.returncode, 2, result.stdout+result.stderr)
                duplicate = json.dumps(selected)[:-1]+',"stat_readback_mode":"'+mode+'"}'
                result = invoke(duplicate, '--complete-groups-config-check')
                self.assertEqual(result.returncode, 2, result.stdout+result.stderr)
                for missing in config:
                    bad = dict(selected); del bad[missing]
                    result = invoke(json.dumps(bad), '--complete-groups-config-check')
                    self.assertEqual(result.returncode, 2, result.stdout+result.stderr)
            for value in ('unknown', '', None, True, 1, [], {}):
                result = invoke(json.dumps(dict(config, stat_readback_mode=value)), '--complete-groups-config-check')
                self.assertEqual(result.returncode, 2, result.stdout+result.stderr)
            for other in ('--component', '--group-census', '--block-window'):
                result = subprocess.run([executable, 'resources', 'app', 'asset', 'metrics',
                                         '--complete-groups', str(path), other, str(path)],
                                        env=env, cwd=root, capture_output=True, text=True, timeout=30)
                self.assertEqual(result.returncode, 2, result.stdout+result.stderr)


    @unittest.skipUnless(os.name == 'nt', 'registered owned launcher preflight requires Windows')
    def test_actual_registered_launcher_accepts_executable_and_driver_before_cwd_check(self):
        # Missing cwd is checked before child creation, so this regression opens no GPU/GUI.
        with tempfile.TemporaryDirectory(prefix='component-launch-contract-', dir=self.driver.native.ROOT/'out') as temporary:
            root = Path(temporary)
            command = self.driver.owned_worker_command(root/'execution-freeze.json')
            manifest = dict(schema='obs27_owned_gui_job_v1', command=command, cwd=str(root/'missing-cwd'),
                            timeout_ms=600000, sample_ms=50, stdout=str(root/'owned.stdout.log'),
                            stderr=str(root/'owned.stderr.log'), result=str(root/'result.json'))
            path = root/'owned-job.json'; path.write_text(json.dumps(manifest), encoding='utf-8')
            result = subprocess.run(self.driver.native.powershell_script(
                self.driver.native.VERIFY/'run_owned_gui.ps1', ['-ManifestPath', path]),
                capture_output=True, text=True, timeout=30)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn('Owned GUI Job working directory is missing.', result.stderr)
            self.assertNotIn('absolute existing executable and driver', result.stderr)
            self.assertFalse((root/'result.json').exists())


if __name__ == '__main__':
    unittest.main()
