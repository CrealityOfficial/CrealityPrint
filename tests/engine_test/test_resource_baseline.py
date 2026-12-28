"""Resource baselines and isolation checks; no GUI launch and no compilation."""
import contextlib
import copy
import io
import json
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch, MagicMock
from zipfile import ZipFile
from xml.etree import ElementTree as ET

sys.dont_write_bytecode = True
import common
import main
import gui_resources as gui
import resource_baseline as baseline
from xlsx_report import write_summary

ROOT = common.PROJECT_ROOT


def sample_data():
    case = {'name': 'model', 'input': 'model.3mf', 'plate': 1}
    settings = {'count': 3, 'interval_ms': 500}
    build = {'configuration': 'Release', 'executable_sha256': 'old'}
    ctx = baseline.context(case, 'model-hash', settings, {'host': 'machine'}, build, ['model'])
    rows, runs = [], []
    for number in range(1, 4):
        row = {'case': 'model', 'round': number, 'stage': '按钮执行至预览帧完成',
               'elapsed_ms': 1000., 'plate': 1}
        for key in ('cpu_pct', 'working_set_mib', 'gpu_pct'):
            row.update({key + '_max': 100., key + '_min': 0., key + '_mean': 50., key + '_n': 2})
        rows.append(row)
        runs.append({'case': 'model', 'round': number, 'project_configuration_sha256': 'a' * 64, 'status': 'completed', 'settings': settings, 'plate': 1})
    return case, build, ctx, rows, runs


class ResourceBaselineTests(unittest.TestCase):
    def setUp(self):
        self.case, self.build, self.ctx, self.rows, self.runs = sample_data()
        self.rules = baseline.rules_for(self.case)
        self.report = baseline.make_report(self.ctx, self.rules, self.rows, self.runs, self.build)

    def test_only_three_means_are_compared(self):
        result = baseline.compare(self.report, self.report)
        self.assertEqual({c['metric'] for c in result['comparisons']}, set(baseline.METRICS))
        self.assertEqual(len(result['comparisons']), 3)
        self.assertFalse(result['observations'])
        self.assertEqual(result['status'], 'passed')

    def test_weighted_mean_matches_report_not_median(self):
        for row,value,weight in zip(self.rows,(0.,100.,100.),(1.,4.,5.)):
            row['cpu_pct_mean']=value
            row['cpu_pct_weight_seconds']=weight
        actual=baseline.make_report(self.ctx,self.rules,self.rows,self.runs,self.build)
        self.assertEqual(actual['metrics']['cpu_pct_mean']['mean'],90.)
        self.assertEqual(baseline.compare(self.report,actual)['comparisons'][0]['current'],90.)

    def test_comparison_columns_survive_failed_first_case(self):
        runs = copy.deepcopy(self.runs)
        runs.insert(0, dict(runs[0], case='failed-first', status='failed'))
        result = baseline.compare(self.report, self.report)
        with tempfile.TemporaryDirectory() as tmp:
            with patch.object(gui, 'write_summary') as writer:
                gui.write_reports(Path(tmp), self.rows, runs, {'model': result})
            records = writer.call_args.args[1]
            self.assertEqual(list(records[0]), list(records[1]))
            self.assertEqual(records[1]['CPU（%）结论'], '通过')

    def test_unchanged_and_improved_pass(self):
        self.assertEqual(baseline.compare(self.report, self.report)['status'], 'passed')
        actual = copy.deepcopy(self.report)
        actual['metrics']['cpu_pct_mean']['mean'] = 40.
        self.assertEqual(baseline.compare(self.report, actual)['status'], 'passed')

    def test_threshold_and_regression(self):
        actual = copy.deepcopy(self.report)
        actual['metrics']['cpu_pct_mean']['mean'] = 52.5
        self.assertEqual(baseline.compare(self.report, actual)['status'], 'passed')
        actual['metrics']['cpu_pct_mean']['mean'] = 52.501
        self.assertEqual(baseline.compare(self.report, actual)['status'], 'regressed')

    def test_environment_input_and_rule_mismatches_rejected(self):
        for key in ('plate', 'input_sha256', 'count', 'interval_ms', 'environment', 'batch_inputs', 'build_configuration'):
            ctx = dict(self.ctx, **{key: 'different'})
            with self.assertRaises(ValueError):
                baseline.check_context(self.report, ctx, self.rules)
        with self.assertRaises(ValueError):
            baseline.check_context(self.report, self.ctx, {})

    def test_different_executable_version_is_allowed(self):
        actual = copy.deepcopy(self.report)
        actual['build']['executable_sha256'] = 'new-version'
        self.assertEqual(baseline.compare(self.report, actual)['status'], 'passed')

    def test_peak_and_time_do_not_affect_mean_comparison(self):
        rows = copy.deepcopy(self.rows)
        rows[2]['working_set_mib_max'] = 300
        rows[2]['elapsed_ms'] = 999999
        actual = baseline.make_report(self.ctx, self.rules, rows, self.runs, self.build)
        result = baseline.compare(self.report, actual)
        self.assertEqual(result['status'], 'passed')
        self.assertEqual(result['comparisons'][1]['current'], 50)

    def test_directory_name_is_not_a_build_configuration(self):
        ctx = baseline.context(self.case, 'model-hash', {'count': 3, 'interval_ms': 500},
                               {'host': 'machine'}, {'configuration': 'old-version-6039'}, ['model'])
        baseline.check_context(self.report, ctx, self.rules)

    def test_excel_merges_round_means_by_duration(self):
        for row, value, duration in zip(self.rows, (0., 100., 100.), (1., 4., 5.)):
            row['cpu_pct_mean'] = value
            row['cpu_pct_weight_seconds'] = duration
        with tempfile.TemporaryDirectory() as tmp:
            with patch.object(gui, 'write_summary') as writer:
                gui.write_reports(Path(tmp), self.rows, self.runs)
            self.assertEqual(writer.call_args.args[1][0]['CPU（%）平均值'], 90.)

    def test_incomplete_rounds_cannot_record(self):
        with self.assertRaises(ValueError):
            baseline.make_report(self.ctx, self.rules, self.rows[:-1], self.runs[:-1], self.build)
        self.runs[1]['status'] = 'failed'
        with self.assertRaises(ValueError):
            baseline.make_report(self.ctx, self.rules, self.rows, self.runs, self.build)

    def test_missing_requested_gpu_does_not_become_zero(self):
        rules = baseline.rules_for({'resource': {'metrics': {'gpu_pct_mean': {'absolute': 5}}}})
        self.rows[0]['gpu_pct_mean'] = None
        with self.assertRaises(ValueError):
            baseline.make_report(self.ctx, rules, self.rows, self.runs, self.build)
        self.rows[0]['gpu_pct_mean'] = 0.
        baseline.make_report(self.ctx, rules, self.rows, self.runs, self.build)

    def test_decrease_and_both_direction(self):
        for direction, current in [('decrease', 0.), ('both', 200.)]:
            rules = baseline.rules_for({'resource': {'metrics': {'cpu_pct_mean': {'direction': direction, 'absolute': 5}}}})
            before = baseline.make_report(self.ctx, rules, self.rows, self.runs, self.build)
            after = copy.deepcopy(before)
            after['metrics']['cpu_pct_mean']['mean'] = current
            self.assertEqual(baseline.compare(before, after)['status'], 'regressed')

    def test_invalid_thresholds_rejected(self):
        for value in (-1, float('nan'), True, '5'):
            with self.assertRaises(ValueError):
                baseline.rules_for({'resource': {'metrics': {'cpu_pct_mean': {'absolute': value}}}})

    def test_resource_file_roundtrip_preserves_other_baselines(self):
        with tempfile.TemporaryDirectory(dir=ROOT / 'tests') as temp:
            directory = Path(temp)
            legacy = directory / 'model.support-performance-baseline.json'
            legacy.write_text('untouched', encoding='utf-8')
            path = baseline.baseline_path(directory, 'model')
            baseline.save(path, self.report)
            self.assertEqual(baseline.load(path), self.report)
            baseline.compare(baseline.load(path), self.report)
            self.assertEqual(legacy.read_text(), 'untouched')
            with self.assertRaises(ValueError):
                baseline.save(legacy, self.report)
            corrupt = copy.deepcopy(self.report)
            corrupt['metrics']['cpu_pct_mean']['mean'] = 0
            common.write_json(path, corrupt)
            with self.assertRaises(ValueError):
                baseline.load(path)

    def test_fixed_layout_is_same_for_collect_and_compare(self):
        from xlsx_report import REPORT_COLUMNS
        self.assertEqual(len(REPORT_COLUMNS), 18)
        self.assertEqual(REPORT_COLUMNS[:3], ('项目名称', '盘', '次序'))
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            layouts = []
            for comparisons in (None, {'model': baseline.compare(self.report, self.report)}):
                gui.write_reports(root, self.rows, self.runs, comparisons)
                with ZipFile(root / 'summary.xlsx') as z:
                    ns = {'s': 'http://schemas.openxmlformats.org/spreadsheetml/2006/main'}
                    sheet = ET.fromstring(z.read('xl/worksheets/sheet1.xml'))
                    layouts.append([ET.tostring(r) for r in sheet.findall('s:sheetData/s:row', ns)[:2]])
            self.assertEqual(layouts[0], layouts[1])

    def test_excel_one_sheet_numeric_values_and_comparison(self):
        with tempfile.TemporaryDirectory(dir=ROOT / 'tests') as temp:
            root = Path(temp)
            gui.write_reports(root, self.rows, self.runs, {'model': baseline.compare(self.report, self.report)})
            with ZipFile(root / 'summary.xlsx') as z:
                ns = {'s': 'http://schemas.openxmlformats.org/spreadsheetml/2006/main'}
                self.assertEqual(len(ET.fromstring(z.read('xl/workbook.xml')).findall('s:sheets/s:sheet', ns)), 1)
                sheet = ET.fromstring(z.read('xl/worksheets/sheet1.xml'))
                self.assertEqual(sheet.find('.//s:c[@r="D3"]/s:v', ns).text, '100.0')
                self.assertEqual(sheet.find('.//s:c[@r="R3"]/s:is/s:t', ns).text, '通过')
                self.assertEqual(sheet.find('.//s:c[@r="C3"]/s:is/s:t', ns).text, '3/3')
                self.assertEqual(sheet.find('s:dimension', ns).get('ref'), 'A1:R3')
                self.assertEqual(sheet.find('.//s:c[@r="A1"]/s:is/s:t', ns).text, '项目名称')
                self.assertEqual(sheet.find('.//s:c[@r="B3"]/s:is/s:t', ns).text, '盘1')


    def test_record_compare_and_collect_dispatch(self):
        for command, extra, mode in [('resource-record', [], 'record'), ('resource-test', [], 'check'),
                                     ('resource-test', ['--collect-only'], 'collect')]:
            parser = main.create_parser()
            args = parser.parse_args([command, '--work-dir', 'results'] + extra)
            main.validate_mode(parser, args)
            self.assertEqual(args.mode, mode)
            self.assertEqual(args.count, 3)


class RunnerLifecycleTests(unittest.TestCase):

    def test_result_directory_collision_preserves_existing_results(self):
        with tempfile.TemporaryDirectory(dir=ROOT / 'tests') as temp:
            requested = Path(temp) / 'batch'
            with contextlib.redirect_stdout(io.StringIO()) as output:
                self.assertEqual(gui.create_result_directory(requested), requested)
                (requested / 'summary.xlsx').write_bytes(b'previous result')
                requested.with_name('batch-001').write_bytes(b'existing file')
                actual = gui.create_result_directory(requested)
            self.assertEqual(actual.name, 'batch-002')
            self.assertTrue(actual.is_dir())
            self.assertEqual((requested / 'summary.xlsx').read_bytes(), b'previous result')
            self.assertIn(str(actual), output.getvalue())


    def test_record_check_regression_and_failure_preserve_baseline(self):
        with tempfile.TemporaryDirectory(dir=ROOT / 'tests') as temp:
            root = Path(temp)
            model = root / 'model.3mf'
            model.write_bytes(b'model')
            exe = root / 'Release' / 'CrealityPrint.exe'
            exe.parent.mkdir()
            exe.write_bytes(b'executable')
            directory = root / 'baselines'
            _, _, _, rows, runs = sample_data()
            state = {'factor': 1, 'fail': False}
            visited = []
            def fake_round(client, sampler, case, model, number, folder, settings, pid):
                (folder / case['name'] / f'run-{number:02d}').mkdir(parents=True)
                row, run = copy.deepcopy(rows[number - 1]), copy.deepcopy(runs[number - 1])
                row['cpu_pct_mean'] *= state['factor']
                run['settings'] = settings
                row['case'] = run['case'] = case['name']
                visited.append((case['name'], number))
                if state['fail'] and case['name'] == 'model' and number == 2:
                    run['status'] = 'failed'
                return [row], run
            def invoke(command, label, input_path=None):
                parser = main.create_parser()
                args = parser.parse_args([command, '--input', str(input_path or model), '--slicer', str(exe),
                    '--count', '3', '--baseline-dir', str(directory), '--work-dir', str(root / label)])
                main.validate_mode(parser, args)
                with contextlib.redirect_stdout(io.StringIO()):
                    return gui.run(args, parser)
            process = MagicMock(pid=123)
            process.poll.return_value = 0
            with patch.object(gui.subprocess, 'Popen', return_value=process) as launch, \
                 patch.object(gui, 'connect_application', return_value=MagicMock()), \
                 patch.object(gui, 'Sampler', return_value=MagicMock()), \
                 patch.object(gui.socket, 'socket', return_value=MagicMock()), \
                 patch.object(baseline, 'environment_info', return_value={'host': 'machine'}), \
                 patch.object(gui, 'run_round', side_effect=fake_round):
                self.assertEqual(invoke('resource-record', 'record'), 0)
                saved = baseline.baseline_path(directory, 'model').read_bytes()
                self.assertNotIn('C3D_RESOURCE_TEST_PROTOCOL', launch.call_args.kwargs['env'])
                self.assertEqual(invoke('resource-test', 'check'), 0)
                state['factor'] = 2
                self.assertEqual(invoke('resource-test', 'regressed'), 1)
                self.assertEqual(baseline.baseline_path(directory, 'model').read_bytes(), saved)
                state['fail'] = True
                self.assertEqual(invoke('resource-record', 'failed'), 1)
                self.assertEqual(baseline.baseline_path(directory, 'model').read_bytes(), saved)
                (root / 'next.3mf').write_bytes(b'next model')
                visited.clear()
                launch.reset_mock()
                process.poll.return_value = None
                self.assertEqual(invoke('resource-record', 'continue-batch', root), 1)
                self.assertEqual(visited, [('model', 1), ('model', 2), ('next', 1), ('next', 2), ('next', 3)])
                self.assertEqual(launch.call_count, 2)
                process.terminate.assert_called_once()
                process.wait.assert_called_once_with(timeout=15)
                self.assertEqual(baseline.baseline_path(directory, 'model').read_bytes(), saved)
                self.assertTrue(baseline.baseline_path(directory, 'next').exists())
                saved_next = baseline.baseline_path(directory, 'next').read_bytes()
                # The first model's incompatible baseline must not prevent the
                # next model from completing all rounds and being compared.
                state['fail'] = False
                visited.clear()
                self.assertEqual(invoke('resource-test', 'check-after-skip', root), 1)
                self.assertEqual(visited, [('next', 1), ('next', 2), ('next', 3)])
                actual = common.read_json(root / 'check-after-skip/report.json')
                self.assertEqual(actual['baseline']['next']['status'], 'passed')
                self.assertEqual(baseline.baseline_path(directory, 'next').read_bytes(), saved_next)
                skipped = common.read_json(root / 'continue-batch' / 'skipped.json')
                self.assertEqual([r['case'] for r in skipped], ['model'])

    def test_locked_excel_does_not_stop_reporting(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _, _, _, rows, runs = sample_data()
            def locked(path, summaries):
                if path.name in ('summary.xlsx', 'summary-latest.xlsx'):
                    raise PermissionError('open in Excel')
                write_summary(path, summaries)
            with patch.object(gui, 'write_summary', side_effect=locked):
                with contextlib.redirect_stdout(io.StringIO()):
                    gui.write_reports(root, rows, runs)
            latest = common.read_json(root / 'report-location.json')['excel']
            self.assertEqual(latest, 'summary-latest-001.xlsx')
            self.assertTrue((root / latest).is_file())
            self.assertEqual(len(common.read_json(root / 'report.json')['runs']), 3)

    def test_effective_config_mismatch_rejected(self):
        _, build, ctx, rows, runs = sample_data()
        rules = baseline.rules_for({})
        before = baseline.make_report(ctx, rules, rows, runs, build)
        runs[0]['project_configuration_sha256'] = 'b' * 64
        with self.assertRaises(ValueError):
            baseline.make_report(ctx, rules, rows, runs, build)
        for run in runs:
            run['project_configuration_sha256'] = 'b' * 64
        after = baseline.make_report(ctx, rules, rows, runs, build)
        with self.assertRaises(ValueError):
            baseline.compare(before, after)


class IsolationTests(unittest.TestCase):
    def test_legacy_options_keep_their_meaning(self):
        for command in ('gcode-record', 'gcode-test', 'module-record', 'module-test',
                        'performance-record', 'performance-test'):
            with self.subTest(command=command):
                argv = [command]
                if command.startswith(('module', 'performance')):
                    argv += ['--module', 'support']
                defaults = main.create_parser().parse_args(argv)
                self.assertIsNone(defaults.case_packs)
                self.assertEqual(defaults.slicer, common.DEFAULT_SLICER)
                self.assertEqual(defaults.timeout, 900)
                self.assertEqual(defaults.mode, 'record' if command.endswith('record') else 'check')
                self.assertEqual(defaults.report_type, command.split('-')[0])
                if command.startswith('performance'):
                    self.assertEqual(defaults.count, 5)
                args = main.create_parser().parse_args(argv + [
                    '--case-pack', 'cases',
                    '--case', 'test', '--work-dir', 'results'])
                self.assertEqual(args.case_packs, [Path('cases')])
                self.assertEqual(args.selected_cases, ['test'])
                self.assertEqual(args.work_dir, Path('results'))

    def test_legacy_commands_dispatch_to_existing_runners(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            slicer = root / 'slicer.exe'
            slicer.touch()
            pack = root / 'pack'
            pack.mkdir()
            (pack / 'model.3mf').touch()
            (pack / 'baselines').mkdir()
            for suffix in ('gcode', 'module', 'performance'):
                value = {'schema_version': 2, 'modules': {'support': {'input_fingerprints': {}, 'output_fingerprints': {}}}} if suffix == 'module' else {}
                (pack / 'baselines' / ('test.' + suffix + '-baseline.json')).write_text(json.dumps(value))
            manifest = pack / 'manifest.json'
            manifest.write_text(json.dumps({'cases': [
                {'name': 'test', 'input': 'model.3mf', 'modules': ['support'], 'performance': {'metrics': ['test']}}]}))
            for kind, owner, name in (
                    ('gcode', main.fingerprint, 'run_gcode'),
                    ('module', main.fingerprint, 'run_module'),
                    ('performance', main.performance, 'run')):
                for mode in ('record', 'test'):
                    with self.subTest(kind=kind, mode=mode):
                        argv = [kind + '-' + mode, '--slicer', str(slicer),
                                '--case-pack', str(pack), '--work-dir', str(root / 'out')]
                        if kind != 'gcode':
                            argv += ['--module', 'support']
                        with contextlib.redirect_stdout(io.StringIO()), \
                             patch.object(main, 'configure_console'), \
                             patch.object(owner, name, return_value=17) as runner, \
                             patch.object(gui, 'run') as resource_runner:
                            self.assertEqual(main.main(argv), 17)
                            runner.assert_called_once()
                            resource_runner.assert_not_called()
                            self.assertEqual(runner.call_args.args[4][0]['name'], 'test')

    def test_resource_commands_do_not_dispatch_to_legacy_runner(self):
        for command, extras, mode in (
                ('resource-record', [], 'record'),
                ('resource-test', [], 'check'),
                ('resource-test', ['--collect-only'], 'collect')):
            with self.subTest(command=command, mode=mode):
                with patch.object(main, 'configure_console'), \
                     patch.object(main, 'run_regression') as legacy_runner, \
                     patch.object(gui, 'run', return_value=19) as resource_runner:
                    self.assertEqual(main.main([command, '--input', 'model.3mf',
                                                '--work-dir', 'out', *extras]), 19)
                    legacy_runner.assert_not_called()
                    resource_runner.assert_called_once()
                    self.assertEqual(resource_runner.call_args.args[0].mode, mode)


if __name__ == '__main__':
    unittest.main()
