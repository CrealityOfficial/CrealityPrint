"""Offline package contracts: never starts a model or records real baselines."""
import contextlib
import io
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock
import common
import main
import scalability
import stability


class CasePackTests(unittest.TestCase):
    def make_pack(self, root):
        pack = root / 'pack'
        (pack / 'inputs').mkdir(parents=True)
        (pack / 'baselines').mkdir()
        model = pack / 'inputs/small.3mf'
        model.write_bytes(b'offline fixture')
        entry = dict(name='box', input='inputs/small.3mf', plate=1,
                     modules=['support'], input_sha256=common.sha256_file(model),
                     performance={'metrics': {'path.support.total': {'relative': .05, 'absolute_ms': 50}}})
        common.write_json(pack/'manifest.json', dict(cases=[entry]))
        for suffix in ['gcode', 'module', 'performance']:
            value = {'schema_version': 2, 'modules': {'support': {'input_fingerprints': {}, 'output_fingerprints': {}}}} if suffix == 'module' else {}
            common.write_json(pack/'baselines'/f'box.{suffix}-baseline.json', value)
        return pack

    def invoke(self, args):
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            return main.main(args)

    def test_repository_pack(self):
        cases = common.pack_cases(common.DEFAULT_CASE_PACK)
        self.assertEqual(15, len(cases))
        self.assertTrue(all(c['input'].startswith('inputs/') for c in cases))
        self.assertEqual(15, len(list((common.DEFAULT_CASE_PACK/'inputs').glob('*.3mf'))))
        self.assertFalse({'simple-box', 'multi-color', 't-command'} & {c['name'] for c in cases})
        self.assertTrue(all({'wall','infill'}.issubset(c.get('modules', [])) for c in cases))
        additions = {c['name']: c for c in cases if c['name'] in {'dragon-i8-multicolor', 'no-wipe-tower'}}
        self.assertEqual({'dragon-i8-multicolor', 'no-wipe-tower'}, set(additions))
        self.assertEqual('inputs/dragon-i8.3mf', additions['dragon-i8-multicolor']['input'])
        self.assertEqual('inputs/no-wipe-tower.3mf', additions['no-wipe-tower']['input'])
        self.assertTrue(all(c['plate'] == 1 and c.get('input_sha256') for c in additions.values()))
        self.assertEqual(['--allow-newer-file'], additions['no-wipe-tower']['args'])
        self.assertEqual(Path(additions['no-wipe-tower']['input']).stem, additions['no-wipe-tower']['name'])
        self.assertTrue({'support-gojira','support-gojira-hybrid'}.issubset({c['name'] for c in cases}))
        # Git does not preserve an empty directory before the first record.
        baselines = common.DEFAULT_CASE_PACK/'baselines'
        self.assertTrue(not baselines.exists() or baselines.is_dir())
        self.assertTrue(all(c.get('performance', {}).get('metrics') for c in cases))

    def test_performance_without_module_includes_non_support_cases(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            pack = self.make_pack(root)
            manifest = common.load_manifest(pack/'manifest.json')
            generic = dict(manifest['cases'][0], name='generic', modules=[],
                           performance=dict(metrics={'path.slice.process': {}, 'path.gcode.export': {}}))
            manifest['cases'].append(generic)
            common.write_json(pack/'manifest.json', manifest)
            common.write_json(pack/'baselines/generic.performance-baseline.json', {})
            with mock.patch.object(common, 'DEFAULT_CASE_PACK', pack), mock.patch('performance.run', return_value=0) as run:
                self.assertEqual(0, self.invoke(['performance-test', '--slicer', sys.executable, '--work-dir', str(root/'out')]))
            self.assertEqual({'box', 'generic'}, {c['name'] for c in run.call_args.args[4]})
            self.assertIsNone(run.call_args.args[0].module)

    def test_default_all_commands(self):
        with tempfile.TemporaryDirectory() as tmp:
            root=Path(tmp); pack=self.make_pack(root)
            for command, runner in [('gcode-test','fingerprint.run_gcode'), ('gcode-record','fingerprint.run_gcode'),
                                    ('module-test','fingerprint.run_module'), ('module-record','fingerprint.run_module'),
                                    ('performance-test','performance.run'), ('performance-record','performance.run')]:
                extra=[] if command.startswith('gcode') else ['--module','support']
                if command.startswith('gcode'):
                    extra += ['--case-pack', str(pack)]
                defaults = contextlib.nullcontext() if command.startswith('gcode') else mock.patch.object(common,'DEFAULT_CASE_PACK',pack)
                with self.subTest(command=command), defaults, mock.patch(runner,return_value=0) as run:
                    self.assertEqual(0,self.invoke([command,'--slicer',sys.executable,'--work-dir',str(root/'out'),*extra]))
                    self.assertEqual(pack/'manifest.json',run.call_args.args[1])
                    self.assertEqual(pack/'baselines',run.call_args.args[3])

    def test_multiple_external_packs_override_default_and_isolate_same_names(self):
        with tempfile.TemporaryDirectory() as tmp:
            root=Path(tmp); a=self.make_pack(root/'a'); b=self.make_pack(root/'b')
            with mock.patch('fingerprint.run_gcode',side_effect=[1,0]) as run:
                self.assertEqual(1,self.invoke(['gcode-test','--case-pack',str(a),'--case-pack',str(b),'--slicer',sys.executable,'--work-dir',str(root/'out')]))
                self.assertEqual(2,run.call_count)
                self.assertNotEqual(run.call_args_list[0].args[5],run.call_args_list[1].args[5])
                self.assertEqual([a/'manifest.json',b/'manifest.json'],[c.args[1] for c in run.call_args_list])

    def test_preflight_second_pack_failure_stops_all_models(self):
        with tempfile.TemporaryDirectory() as tmp:
            root=Path(tmp); a=self.make_pack(root/'a'); b=self.make_pack(root/'b')
            for broken in ['input','hash','unknown-case']:
                with self.subTest(broken=broken):
                    extra=[]; target=b/'inputs/small.3mf'; original=target.read_bytes()
                    baseline=b/'baselines/box.gcode-baseline.json'
                    if broken=='input': target.unlink()
                    if broken=='hash': target.write_bytes(b'changed')
                    if broken=='unknown-case': extra=['--case','missing']
                    with mock.patch('fingerprint.run_gcode') as run, self.assertRaises(SystemExit) as e:
                        self.invoke(['gcode-test','--case-pack',str(a),'--case-pack',str(b),'--slicer',sys.executable,*extra])
                    self.assertEqual(2,e.exception.code); run.assert_not_called()
                    target.write_bytes(original); common.write_json(baseline,{})

    def test_missing_baselines_skip_and_report_for_all_regression_kinds(self):
        with tempfile.TemporaryDirectory() as tmp:
            root=Path(tmp); a=self.make_pack(root/'a'); b=self.make_pack(root/'b')
            for command, runner, suffix in [('gcode-test','fingerprint.run_gcode','gcode'),
                                             ('module-test','fingerprint.run_module','module'),
                                             ('performance-test','performance.run','performance')]:
                (b/'baselines'/f'box.{suffix}-baseline.json').unlink()
                extra=[] if command.startswith('gcode') else ['--module','support']
                opts=[command,'--case-pack',str(a),'--case-pack',str(b),'--slicer',sys.executable,'--work-dir',str(root/'out'),*extra]
                with self.subTest(command=command), mock.patch(runner,return_value=0) as run:
                    self.assertEqual(0,self.invoke(opts)); run.assert_called_once()
                    summary=common.read_json(root/'out/case-pack-summary.json')
                    self.assertEqual('completed_with_skips',summary['status'])
                    self.assertEqual(1,summary['skipped_cases'])
                    self.assertEqual('missing_baseline',summary['packs'][1]['skipped'][0]['reason'])
                (a/'baselines'/f'box.{suffix}-baseline.json').unlink()
                with mock.patch(runner) as run:
                    self.assertEqual(0,self.invoke(opts)); run.assert_not_called()
                    self.assertEqual('skipped',common.read_json(root/'out/case-pack-summary.json')['status'])

    def test_skip_does_not_hide_real_failure(self):
        with tempfile.TemporaryDirectory() as tmp:
            root=Path(tmp); a=self.make_pack(root/'a'); b=self.make_pack(root/'b')
            (b/'baselines/box.gcode-baseline.json').unlink()
            with mock.patch('fingerprint.run_gcode',return_value=1):
                self.assertEqual(1,self.invoke(['gcode-test','--case-pack',str(a),'--case-pack',str(b),'--slicer',sys.executable]))

    def test_repository_has_no_gcode_baselines_or_default_gcode_dispatch(self):
        self.assertEqual([], list((common.DEFAULT_CASE_PACK/'baselines').glob('*.gcode-baseline.json')))
        for command in ('gcode-test', 'gcode-record'):
            for extra in ([], ['--case-pack', str(common.DEFAULT_CASE_PACK)]):
                with mock.patch('fingerprint.run_gcode') as run, self.assertRaises(SystemExit) as error:
                    self.invoke([command, '--slicer', sys.executable, *extra])
                self.assertEqual(2, error.exception.code)
                run.assert_not_called()

    def test_duplicates_unsafe_output_old_options(self):
        with tempfile.TemporaryDirectory() as tmp:
            pack=self.make_pack(Path(tmp))
            for extra in [['--case-pack',str(pack),'--case-pack',str(pack)],
                          ['--case-pack',str(pack),'--work-dir',str(pack/'out')],
                          ['--manifest',str(pack/'manifest.json')], ['--baseline-dir',str(pack/'baselines')]]:
                with mock.patch('fingerprint.run_gcode') as run, self.assertRaises(SystemExit):
                    self.invoke(['gcode-test','--slicer',sys.executable,*extra])
                run.assert_not_called()

    def test_performance_preflight_uses_generic_baseline_filename(self):
        with tempfile.TemporaryDirectory() as tmp:
            pack = self.make_pack(Path(tmp))
            cases = common.pack_cases(pack, module='support')
            common.preflight_baselines(pack, cases, 'performance', 'support')
            runnable, skipped = common.split_baselines(pack, cases, 'performance', 'support')
            self.assertEqual(['box'], [c['name'] for c in runnable])
            self.assertEqual([], skipped)
            (pack/'baselines/box.performance-baseline.json').rename(pack/'baselines/box.support-performance-baseline.json')
            with self.assertRaises(FileNotFoundError):
                common.preflight_baselines(pack, cases, 'performance', 'support')
            runnable, skipped = common.split_baselines(pack, cases, 'performance', 'support')
            self.assertEqual([], runnable)
            self.assertTrue(skipped[0]['baseline'].endswith('box.performance-baseline.json'))

    def test_analysis_entrypoints(self):
        with tempfile.TemporaryDirectory() as tmp:
            root=Path(tmp); a=self.make_pack(root/'a'); b=self.make_pack(root/'b')
            opts=['--case-pack',str(a),'--case-pack',str(b),'--slicer',sys.executable,'--work-dir',str(root/'out')]
            with contextlib.redirect_stdout(io.StringIO()), mock.patch('stability.run_experiment',return_value=0) as run:
                self.assertEqual(0,stability.main(opts)); self.assertEqual(2,run.call_count)
                self.assertIsNone(run.call_args.args[0].baseline_dir)
            with contextlib.redirect_stdout(io.StringIO()), mock.patch('stability.run_experiment',return_value=0) as run:
                self.assertEqual(0,stability.main([*opts,'--compare-baseline']))
                self.assertEqual(b/'baselines',run.call_args.args[0].baseline_dir)
            with contextlib.redirect_stdout(io.StringIO()), mock.patch('scalability.run_pack',return_value=0) as run:
                self.assertEqual(0,scalability.main(opts)); self.assertEqual(2,run.call_count)

    def test_input_escape_rejected(self):
        with tempfile.TemporaryDirectory() as tmp:
            pack=self.make_pack(Path(tmp)); m=common.load_manifest(pack/'manifest.json')
            m['cases'][0]['input']='../outside.3mf'; common.write_json(pack/'manifest.json',m)
            with self.assertRaises(ValueError): common.pack_cases(pack)


if __name__ == '__main__': unittest.main()
