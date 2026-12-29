"""CPU contract controls; optional real native parser tests never create GL."""
import copy
import contextlib
import importlib.util
import io
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


HERE = Path(__file__).resolve().parent


def config_marker(stdout):
    markers = [json.loads(line) for line in stdout.splitlines() if line.lstrip().startswith('{')]
    if len(markers) != 1:
        raise AssertionError('native config check must emit exactly one JSON marker')
    return markers[0]


class NativeWindowControls(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        path = HERE / 'run_native_blocks.py'
        if not path.is_file():
            raise AssertionError('native window driver is missing')
        spec = importlib.util.spec_from_file_location('native_blocks_driver', path)
        cls.driver = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(cls.driver)

    def config(self):
        return dict(schema='gpu_fill_native_window_v1', shader_directory=str(HERE.resolve()),
                    budget_mib=32, block_roots=256, root_begin=100, root_count=256,
                    max_blocks=2, deadline_ms=30000, output=str((HERE/'native-window.json').resolve()))

    def native(self):
        source = dict(identity=[1, 8461756, 7], borrowed_gpu_bytes=4096,
                      cpu_source_prepare_ms=0.5, cpu_selector_prepared=False, cpu_leaf_graph_prepared=False)
        window = dict(source_root_begin=100, source_root_end=356, next_source_root=228,
                      processed_source_roots=128, block_roots=256, max_blocks=2, deadline_ms=30000,
                      complete_range=False, complete_scan=False, stop_reason='bounded block count',
                      budget_bytes=33554432, owned_live_bytes=1024, owned_peak_bytes=2048,
                      blocks=2, native_gpu_interval_ms=1.25, scan_wall_ms=2.5,
                      outline_generated=False, acceptance_complete=False, source=source)
        return dict(schema='gpu_fill_native_window_v1', native_pid=73, gui_started=False,
                    hidden_context=True, source_facets=8461756, annotation_token=15439889346104766820,
                    annotation_unchanged=True, neighbor_input='borrowed_production_facet_topology',
                    source_origin='StoreProjection', arm_source=copy.deepcopy(source), block_window=window,
                    retirement=dict(pending_batches=0, collected_bytes=1024, deleted_buffers=16))

    def test_total_deadline_never_restarts_for_another_wait(self):
        self.assertEqual(self.driver.remaining(100, now=90), 10)
        for now in (100, 101):
            with self.assertRaises(RuntimeError):
                self.driver.remaining(100, now=now)

    def test_native_config_stdout_allows_startup_trace_and_rejects_duplicate_markers(self):
        marker = '{"schema":"gpu_fill_native_window_v1","config_valid":true}\n'
        self.assertEqual(config_marker('[trace] Initializing StaticPrintConfigs\n'+marker),
                         dict(schema='gpu_fill_native_window_v1', config_valid=True))
        for stdout in ('[trace] Initializing StaticPrintConfigs\n', marker+marker):
            with self.assertRaises(AssertionError): config_marker(stdout)

    def test_cli_rejects_out_of_model_and_unbounded_windows(self):
        base = ['--build-dir', '.', '--output', 'out/new']
        for extra in (['--root-begin', '-1'], ['--root-count', '0'],
                      ['--root-begin', '8461755', '--root-count', '2'],
                      ['--max-blocks', '65'], ['--deadline-ms', '30001']):
            with self.subTest(extra=extra), contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                self.driver.parse_args(base+extra)

    def test_diagnostic_cli_is_explicit_and_retention_requires_diagnostics(self):
        base = ['--build-dir', '.', '--output', 'out/new']
        args = self.driver.parse_args(base+['--diagnostics', '--retain-valid'])
        self.assertTrue(args.diagnostics)
        self.assertTrue(args.retain_valid)
        injected = self.driver.parse_args(base+['--diagnostics', '--fail-export-once'])
        self.assertTrue(injected.fail_export_once)
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
            self.driver.parse_args(base+['--retain-valid'])
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
            self.driver.parse_args(base+['--fail-export-once'])

    def test_final_partition_requires_exact_bounded_coverage(self):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp)/'ranges.json'
            path.write_text('[[100,128],[228,128]]', encoding='utf-8')
            self.assertEqual(self.driver.load_final_ranges(path, 100, 256, 256), [[100,128],[228,128]])
            for ranges in ([], [[100,0]], [[100,True]], [[100,257]], [[101,255]],
                           [[100,128]], [[100,128],[227,128]], [[100,128],[228,-1]]):
                path.write_text(json.dumps(ranges), encoding='utf-8')
                with self.subTest(ranges=ranges), self.assertRaises(RuntimeError):
                    self.driver.load_final_ranges(path, 100, 256, 256)
        base = ['--build-dir', '.', '--output', 'out/new', '--final-ranges', str(path)]
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
            self.driver.parse_args(base+['--diagnostics'])

    def test_incomplete_bounded_window_is_healthy_diagnostic(self):
        self.assertEqual(self.driver.validate_native(self.native(), self.config(), 73),
                         'recorded_partial_window_diagnostic')
        full = self.native()
        full['block_window'].update(next_source_root=356, processed_source_roots=256,
                                    complete_range=True, stop_reason='')
        self.assertEqual(self.driver.validate_native(full, self.config(), 73),
                         'recorded_complete_window_diagnostic')

    def test_no_progress_and_construction_failures_are_failed_diagnostics(self):
        for reason in ('bounded scan deadline', 'GPU construction error 65544 at root 100',
                       'invalid borrowed topology', 'budget probe only', ''):
            item = self.native()
            item['block_window'].update(stop_reason=reason)
            if reason == 'bounded scan deadline':
                item['block_window'].update(blocks=0, next_source_root=100, processed_source_roots=0)
            with self.subTest(reason=reason), self.assertRaises(RuntimeError):
                self.driver.validate_native(item, self.config(), 73)

    def test_worker_hashes_only_closed_native_artifacts(self):
        with tempfile.TemporaryDirectory() as temp:
            output = Path(temp)
            for name in ('native.stdout.log', 'native.stderr.log', 'metrics.json', 'native-window.json',
                         'owned.stdout.log', 'owned.stderr.log', 'owned-launcher.stdout.log',
                         'owned-launcher.stderr.log', 'worker-report.json'):
                (output/name).write_text(name, encoding='utf-8')
            hashes = self.driver.closed_native_artifacts(output)
            self.assertEqual({Path(path).name for path in hashes},
                             {'native.stdout.log', 'native.stderr.log', 'metrics.json', 'native-window.json'})
            (output/'owned-launcher.stdout.log').write_text('late launcher output', encoding='utf-8')
            self.assertEqual(hashes, self.driver.closed_native_artifacts(output))

    def test_worker_hashes_actual_packed_artifacts_and_rejects_nested_directories(self):
        with tempfile.TemporaryDirectory() as temp:
            output = Path(temp); artifacts = output/'artifacts'; artifacts.mkdir()
            path = artifacts/'attempt-0.packed'; path.write_bytes(b'actual packed bytes')
            hashes = self.driver.closed_native_artifacts(output)
            self.assertEqual(hashes, {str(path): self.driver.sha256(path)})
            (artifacts/'nested').mkdir()
            with self.assertRaises(RuntimeError): self.driver.closed_native_artifacts(output)

    def test_wrong_source_gui_budget_retirement_and_stale_window_are_rejected(self):
        mutations = [('native_pid', 72), ('gui_started', True), ('hidden_context', False),
                     ('native_error', 'retained summary budget rejected'), ('native_state', 'rejected'),
                     ('annotation_unchanged', False), ('annotation_token', 0),
                     ('source_facets', 42), ('neighbor_input', 'copied'), ('source_origin', 'fixture')]
        for key, value in mutations:
            item = self.native(); item[key] = value
            with self.subTest(key=key), self.assertRaises(RuntimeError):
                self.driver.validate_native(item, self.config(), 73)
        for key, value in [('budget_bytes', 134217728), ('owned_peak_bytes', 33554433),
                           ('source_root_begin', 0), ('next_source_root', 357),
                           ('processed_source_roots', 129), ('complete_scan', True),
                           ('complete_range', True), ('max_blocks', 64),
                           ('native_gpu_interval_ms', float('nan')), ('blocks', True)]:
            item = self.native(); item['block_window'][key] = value
            with self.subTest(key=key), self.assertRaises(RuntimeError):
                self.driver.validate_native(item, self.config(), 73)
        item = self.native(); item['retirement']['pending_batches'] = 1
        with self.assertRaises(RuntimeError): self.driver.validate_native(item, self.config(), 73)
        item = self.native(); item['block_window']['source']['identity'] = [9]
        with self.assertRaises(RuntimeError): self.driver.validate_native(item, self.config(), 73)

    def test_actual_native_config_parser_and_topology_adapter(self):
        exe = os.environ.get('GPU_FILL_NATIVE_PROBE')
        if not exe:
            self.skipTest('set GPU_FILL_NATIVE_PROBE after building; CPU native modes only')
        with tempfile.TemporaryDirectory() as temp:
            env = self.driver.runtime_environment(Path(os.environ['GPU_FILL_NATIVE_BUILD']), Path(temp)/'paint.profile.log')
            result = subprocess.run([exe, '--block-self-test'], env=env, cwd=temp,
                                    capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout+result.stderr)
            config = self.config()
            config.update(shader_directory=str(HERE), output=str(Path(temp)/'native-window.json'))
            path = Path(temp)/'config.json'
            path.write_text(json.dumps(config), encoding='utf-8')
            result = subprocess.run([exe, '--block-config-check', str(path)], env=env,
                                    cwd=temp, capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout+result.stderr)
            self.assertEqual(config_marker(result.stdout), dict(schema='gpu_fill_native_window_v1', config_valid=True))
            for key, value in [('root_count', 8461757), ('budget_mib', 33), ('root_begin', True),
                               ('root_count', 1.5), ('max_blocks', 65), ('deadline_ms', 30001),
                               ('output', 'relative.json'), ('schema', 'fixture')]:
                invalid = dict(config, **{key: value})
                path.write_text(json.dumps(invalid), encoding='utf-8')
                with self.subTest(key=key, value=value):
                    result = subprocess.run([exe, '--block-config-check', str(path)], env=env,
                                            cwd=temp, capture_output=True, text=True, timeout=30)
                    self.assertEqual(result.returncode, 2, result.stdout+result.stderr)

    def test_actual_native_diagnostic_configuration(self):
        exe = os.environ.get('GPU_FILL_NATIVE_PROBE')
        if not exe:
            self.skipTest('set GPU_FILL_NATIVE_PROBE after building; CPU native modes only')
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            artifact = root/'artifacts'; artifact.mkdir()
            config = self.config()
            config.update(shader_directory=str(HERE), output=str(root/'native-window.json'),
                          diagnostics=dict(retain_valid=True, artifact_directory=str(artifact), final_ranges=[]))
            path = root/'config.json'
            env = self.driver.runtime_environment(Path(os.environ['GPU_FILL_NATIVE_BUILD']), root/'paint.profile.log')
            def check_config(value):
                path.write_text(json.dumps(value), encoding='utf-8')
                return subprocess.run([exe, '--block-config-check', str(path)], env=env,
                                      cwd=temp, capture_output=True, text=True, timeout=30)
            result = check_config(config)
            self.assertEqual(result.returncode, 0, result.stdout+result.stderr)
            invalids = [True, dict(retain_valid=1, artifact_directory=str(artifact), final_ranges=[]),
                        dict(retain_valid=False, artifact_directory='relative', final_ranges=[]),
                        dict(retain_valid=False, artifact_directory=str(root), final_ranges=[]),
                        dict(retain_valid=False, artifact_directory=str(artifact), final_ranges=[[100, 0]]),
                        dict(retain_valid=False, artifact_directory=str(artifact), final_ranges=[[101, 255]]),
                        dict(retain_valid=False, artifact_directory=str(artifact), final_ranges=[[100, True]]),
                        dict(retain_valid=False, artifact_directory=str(artifact), final_ranges=[[100, 257]]),
                        dict(retain_valid=False, artifact_directory=str(artifact), final_ranges=[], unknown=True)]
            for invalid in invalids:
                with self.subTest(invalid=invalid):
                    self.assertEqual(check_config(dict(config, diagnostics=invalid)).returncode, 2)
            for invalid in (json.dumps(dict(config, unexpected=True)),
                            json.dumps(config)[:-1]+',"root_count":256}'):
                path.write_text(invalid, encoding='utf-8')
                with self.subTest(invalid=invalid):
                    result = subprocess.run([exe, '--block-config-check', str(path)], env=env,
                                            cwd=temp, capture_output=True, text=True, timeout=30)
                    self.assertEqual(result.returncode, 2, result.stdout+result.stderr)


if __name__ == '__main__':
    unittest.main()
