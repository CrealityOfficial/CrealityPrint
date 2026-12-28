"""Protect the gate's failure semantics using mocks only; never start processes."""

from __future__ import annotations

import contextlib
import copy
import io
import json
import sys
import types
from pathlib import Path
import tempfile
import unittest
from unittest import mock

import run_gate
import self_tests
from test_verify_regression import EvidenceFixture, write_json


REVISION = 'a' * 40


def complete_full_stage_fixture():
    comparison = {'status':'passed','pixels':4,'changed_pixels':0,'epsilon':1e-5,
                  'allowance':0,'all_pixels_including_background':True,'maximum_absolute_difference':0.}
    strict_reader = {'status':'passed','comparison_complete':True,'epsilon':1e-5,'allowance':0,
                     'artifacts_verified':4,'state_differences':{'M':[],'W':[]},
                     'comparisons':{'M':dict(comparison),'W':dict(comparison)}}
    return {'gui': {'status': 'passed'}, 'performance': {'status': 'passed'},
            'strict_depth': {'status':'passed','stage_complete':True,'reader':strict_reader,
                             'independent_audit':{'status':'passed'},'input_binding':{'status':'passed'}},
            'a4_observation': {'status':'passed','stage_complete':True,
                               'independent_audit':{'status':'passed'},'input_binding':{'status':'passed'},
                               'depth_oracle_status':'passed','N1_verified':True,'I1_verified':True,
                               'strict_scale_qualified':False},
            'large_height': {'status': 'passed', 'stage_complete': True,
                             'independent_audit': {'status': 'passed'}, 'input_binding': {'status': 'passed'}},
            'penup': {'status': 'passed', 'stage_complete': True,
                      'independent_audit': {'status': 'passed'}, 'input_binding': {'status': 'passed'}},
            'cross_target': {'status': 'passed', 'stage_complete': True,
                             'independent_audit': {'status': 'passed'}, 'input_binding': {'status': 'passed'}}}


class GateFailureContractTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.output = self.root / "new-run"
        # A missing mock must fail loudly instead of starting CMake, a GUI or GL.
        self.start_patch = mock.patch.object(run_gate.subprocess, "Popen", side_effect=AssertionError("process creation forbidden"))
        self.run_patch = mock.patch.object(run_gate.subprocess, "run", side_effect=AssertionError("process execution forbidden"))
        self.start_mock = self.start_patch.start()
        self.run_mock = self.run_patch.start()
        self.addCleanup(self.start_patch.stop)
        self.addCleanup(self.run_patch.stop)

    def invoke(self, execute, profile="full", exclusive=None):
        self.stdout = io.StringIO()
        self.stderr = io.StringIO()
        exclusive = exclusive or (lambda: contextlib.nullcontext())
        with mock.patch.object(run_gate, "execute", side_effect=execute) as execution, \
                mock.patch.object(run_gate, "gpu_exclusive", side_effect=exclusive) as resource, \
                contextlib.redirect_stdout(self.stdout), contextlib.redirect_stderr(self.stderr):
            result = run_gate.main(["--build-dir", str(self.root / "preconfigured-build"),
                                    "--profile", profile, "--output", str(self.output)])
        self.start_mock.assert_not_called()
        self.run_mock.assert_not_called()
        return result, execution, resource

    def report(self):
        return json.loads((self.output / "gate-report.json").read_text(encoding="utf-8"))

    def test_exception_after_full_pass_revokes_acceptance_and_fails_exit(self):
        def late_failure(args, report, output):
            report.update(status="passed", acceptance_complete=True)
            raise RuntimeError("final input guard failed after stages passed")

        code, execution, resource = self.invoke(late_failure)
        self.assertEqual(1, code)
        execution.assert_called_once()
        resource.assert_called_once()
        report = self.report()
        self.assertEqual("failed", report["status"])
        self.assertFalse(report["acceptance_complete"])
        self.assertEqual("RuntimeError", report["errors"][0]["type"])
        self.assertIn("final input guard", report["errors"][0]["message"])
        self.assertIn("final input guard", (self.output / "gate-error.log").read_text(encoding="utf-8"))
        self.assertFalse(json.loads(self.stdout.getvalue())["acceptance_complete"])

    def test_feedback_and_functional_scopes_cannot_swallow_final_errors(self):
        for profile, passed in (("fast", "passed_feedback_only"), ("functional", "passed_functional_scope")):
            with self.subTest(profile=profile):
                self.output = self.root / profile

                def late_failure(args, report, output):
                    report.update(status=passed, acceptance_complete=False)
                    raise OSError("final runtime digest could not be read")

                code, _, _ = self.invoke(late_failure, profile)
                self.assertEqual(1, code)
                report = self.report()
                self.assertEqual("failed", report["status"])
                self.assertFalse(report["acceptance_complete"])
                self.assertEqual("OSError", report["errors"][0]["type"])

    def test_source_manifest_read_error_after_pass_is_not_green(self):
        def source_guard_failure(args, report, output):
            report.update(status="passed", acceptance_complete=True)
            # Reproduce failure while reading the final manifest, not just an
            # explicit false comparison in execute's normal guard branch.
            run_gate.source_manifest(run_gate.ROOT)

        with mock.patch.object(run_gate, "source_manifest", side_effect=PermissionError("source manifest unreadable")) as guard:
            code, _, _ = self.invoke(source_guard_failure)
        guard.assert_called_once_with(run_gate.ROOT)
        self.assertEqual(1, code)
        report = self.report()
        self.assertEqual("failed", report["status"])
        self.assertFalse(report["acceptance_complete"])
        self.assertEqual("PermissionError", report["errors"][0]["type"])

    def test_incomplete_preflight_remains_nonzero_and_cannot_retain_acceptance(self):
        def incomplete(args, report, output):
            report.update(status="incomplete", acceptance_complete=True)
            raise RuntimeError("required asset or interactive GPU worker missing")

        code, _, _ = self.invoke(incomplete)
        self.assertEqual(1, code)
        report = self.report()
        self.assertEqual("incomplete", report["status"])
        self.assertFalse(report["acceptance_complete"])
        self.assertTrue(report["errors"])

    def test_exclusive_resource_failure_does_not_run_execute(self):
        @contextlib.contextmanager
        def occupied():
            raise RuntimeError("another GPU gate owns the resource")
            yield  # pragma: no cover -- makes this a contextmanager without entering it.

        code, execution, _ = self.invoke(mock.Mock(), exclusive=occupied)
        self.assertEqual(1, code)
        execution.assert_not_called()
        report = self.report()
        self.assertEqual("failed", report["status"])
        self.assertFalse(report["acceptance_complete"])

    def test_existing_output_is_rejected_without_overwriting_old_evidence(self):
        self.output.mkdir()
        old_report = self.output / "gate-report.json"
        original = b'{"status":"passed","sentinel":"old report"}\n'
        old_report.write_bytes(original)
        with mock.patch.object(run_gate, "execute") as execution, \
                mock.patch.object(run_gate, "gpu_exclusive") as resource, \
                contextlib.redirect_stderr(io.StringIO()):
            with self.assertRaises(SystemExit) as stopped:
                run_gate.main(["--build-dir", str(self.root / "build"), "--output", str(self.output)])
        self.assertEqual(2, stopped.exception.code)
        self.assertEqual(original, old_report.read_bytes())
        execution.assert_not_called()
        resource.assert_not_called()
        self.assertFalse((self.output / "gate-error.log").exists())

    def test_existing_file_cannot_be_used_as_an_output_directory(self):
        self.output.write_text("do not replace this file", encoding="utf-8")
        with mock.patch.object(run_gate, "execute") as execution, contextlib.redirect_stderr(io.StringIO()):
            with self.assertRaises(SystemExit) as stopped:
                run_gate.main(["--build-dir", str(self.root / "build"), "--output", str(self.output)])
        self.assertEqual(2, stopped.exception.code)
        self.assertEqual("do not replace this file", self.output.read_text(encoding="utf-8"))
        execution.assert_not_called()

    def test_return_without_a_pass_does_not_default_to_success(self):
        code, _, _ = self.invoke(lambda args, report, output: None)
        self.assertEqual(1, code)
        self.assertEqual("failed", self.report()["status"])
        self.assertFalse(self.report()["acceptance_complete"])

    def test_successful_scopes_preserve_explicit_acceptance_boundary(self):
        for profile, status, complete in (("full", "passed", True),
                                          ("functional", "passed_functional_scope", False),
                                          ("fast", "passed_feedback_only", False)):
            with self.subTest(profile=profile):
                self.output = self.root / profile

                def successful(args, report, output):
                    report.update(status=status, acceptance_complete=complete, stages=complete_full_stage_fixture())

                code, _, _ = self.invoke(successful, profile)
                self.assertEqual(0, code)
                report = self.report()
                self.assertEqual(status, report["status"])
                self.assertEqual(complete, report["acceptance_complete"])
                self.assertEqual([], report["errors"])

    def test_zero_discovered_self_tests_are_an_error(self):
        with mock.patch.object(self_tests.unittest.defaultTestLoader, "discover", return_value=unittest.TestSuite()), \
                contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(2, self_tests.main())

    def test_nightly_explicitly_reports_full_alias_without_extra_coverage(self):
        def successful(args, report, output):
            report.update(status='passed', acceptance_complete=True, stages=complete_full_stage_fixture())

        code, _, _ = self.invoke(successful, profile='nightly')
        self.assertEqual(0, code)
        scope = self.report()['profile_scope']
        self.assertEqual('nightly', scope['requested'])
        self.assertEqual('full', scope['effective'])
        self.assertEqual([], scope['nightly_extensions'])

    def test_full_pass_claim_without_large_stage_is_rejected_at_final_boundary(self):
        def incomplete(args, report, output):
            report.update(status='passed', acceptance_complete=True,
                          stages={'gui': {'status': 'passed'}, 'performance': {'status': 'passed'}})
        code, _, _ = self.invoke(incomplete)
        self.assertEqual(code, 1)
        self.assertFalse(self.report()['acceptance_complete'])
        self.assertIn('large Height', self.report()['errors'][0]['message'])

    def test_focused_large_height_cannot_certify_full_even_with_passed_status(self):
        def incomplete(args, report, output):
            stages = complete_full_stage_fixture(); stages['large_height']['stage_complete'] = False
            report.update(status='passed', acceptance_complete=True, stages=stages)
        code, _, _ = self.invoke(incomplete)
        self.assertEqual(code, 1)
        self.assertFalse(self.report()['acceptance_complete'])

    def test_full_pass_claim_without_cross_target_is_rejected_at_final_boundary(self):
        def incomplete(args, report, output):
            stages = complete_full_stage_fixture()
            stages.pop('cross_target', None)
            report.update(status='passed', acceptance_complete=True, stages=stages)
        code, _, _ = self.invoke(incomplete)
        self.assertEqual(code, 1)
        self.assertFalse(self.report()['acceptance_complete'])
        self.assertIn('cross-target', self.report()['errors'][0]['message'])

    def test_self_test_discovery_requires_the_large_height_contracts(self):
        suite = unittest.TestSuite([unittest.FunctionTestCase(lambda: None)])
        with mock.patch.object(self_tests.unittest.defaultTestLoader, 'discover', return_value=suite), \
                contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(self_tests.main(), 2)

    @staticmethod
    def discovered_contract_suite(cross_target_count):
        counts = {module: minimum for module, minimum in self_tests.REQUIRED_CONTRACT_CASE_MINIMUMS.items()
                  if module != 'tests_cross_target_gate'}
        counts['tests_cross_target_gate'] = cross_target_count
        suite = unittest.TestSuite()
        for module, count in counts.items():
            case = type('DiscoveredContract', (unittest.TestCase,),
                        {'__module__': module, 'runTest': lambda self: None})
            suite.addTests(case() for _ in range(count))
        return suite

    def test_self_test_discovery_rejects_missing_cross_target_contract_module(self):
        suite = self.discovered_contract_suite(0)
        with mock.patch.object(self_tests.unittest.defaultTestLoader, 'discover', return_value=suite), \
                contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(self_tests.main(), 2)

    def test_self_test_discovery_requires_at_least_three_cross_target_contracts(self):
        for count, expected in ((2, 2), (3, 0)):
            with self.subTest(discovered_cross_target_contracts=count):
                suite = self.discovered_contract_suite(count)
                with mock.patch.object(self_tests.unittest.defaultTestLoader, 'discover', return_value=suite), \
                        contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                    self.assertEqual(self_tests.main(), expected)


class ProvenanceFixture:
    def __init__(self, root):
        self.root = root
        self.source = root / 'source'
        self.build = root / 'build'
        self.output = root / 'run'
        self.component = self.output / 'functional'
        self.component.mkdir(parents=True)
        self.build.mkdir()
        (self.build / 'CMakeCache.txt').write_text('configured test cache', encoding='utf-8')
        self.exe = self.build / 'tests/Release/cpu_tests.exe'
        self.other_exe = self.build / 'tests/Release/other_tests.exe'
        self.exe.parent.mkdir(parents=True)
        self.exe.write_bytes(b'current built executable')
        self.other_exe.write_bytes(b'another current built executable')
        self.shader_source = self.source / 'resources/shaders'
        self.resource = self.component / 'shader-resources'
        self.destination = self.resource / 'shaders'
        rows, hashes = [], {}
        for name, data in [('140/a.vs', b'production shader a'), ('140/b.fs', b'production shader b')]:
            source, destination = self.shader_source / name, self.destination / name
            source.parent.mkdir(parents=True, exist_ok=True)
            destination.parent.mkdir(parents=True, exist_ok=True)
            source.write_bytes(data)
            destination.write_bytes(data)
            digest = run_gate.sha256(source)
            hashes[name] = digest
            rows.append({'relative_path': name, 'bytes': len(data), 'source_readable_sha256': digest,
                         'staged_readable_sha256': digest})
        self.shader_manifest = self.component / 'shader-resource-manifest.json'
        self.shader_document = {'source': str(self.shader_source), 'destination': str(self.destination), 'files': rows}
        write_json(self.shader_manifest, self.shader_document)
        self.provenance = {'revision': REVISION, 'configuration': 'Release',
                           'executables': {str(self.exe): run_gate.sha256(self.exe),
                                           str(self.other_exe): run_gate.sha256(self.other_exe)},
                           'shaders': hashes}
        self.report_path = self.component / 'regression-report.json'
        self.manifest_path = self.component / 'ctest-manifest.json'
        self.report = {'configuration': 'Release', 'revision': REVISION,
                       'tests': [{'name': 'cpu', 'command': [str(self.exe)]}],
                       'shader_resource_stage': {'enabled': True, 'manifest': str(self.shader_manifest),
                                                 'resource_directory': str(self.resource), 'files': 2}}
        self.manifest = {'kind': 'ctestInfo', 'tests': copy.deepcopy(self.report['tests'])}
        self.save()

    def save(self):
        write_json(self.report_path, self.report)
        write_json(self.manifest_path, self.manifest)


class GateProvenanceBindingTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.fixture = ProvenanceFixture(self.root)
        self.root_patch = mock.patch.object(run_gate, 'ROOT', self.fixture.source)
        self.root_patch.start()
        self.addCleanup(self.root_patch.stop)
        self.process_patch = mock.patch.object(run_gate.subprocess, 'Popen', side_effect=AssertionError('no process permitted'))
        self.run_patch = mock.patch.object(run_gate.subprocess, 'run', side_effect=AssertionError('no process permitted'))
        self.process_mock, self.run_mock = self.process_patch.start(), self.run_patch.start()
        self.addCleanup(self.process_patch.stop)
        self.addCleanup(self.run_patch.stop)

    def binding(self):
        f = self.fixture
        return run_gate.bind_component_executables(f.report_path, f.provenance, f.build)

    def shader_binding(self, catalog=None):
        return run_gate.bind_component_shaders(self.fixture.report_path, catalog or {'tests': []}, self.fixture.provenance)

    def test_executed_and_discovered_executable_bytes_are_bound(self):
        result = self.binding()
        self.assertEqual('passed', result['status'])
        self.assertEqual(1, result['tests'])
        self.assertEqual({run_gate._path_key(self.fixture.exe): run_gate.sha256(self.fixture.exe)}, result['executables'])
        self.process_mock.assert_not_called()
        self.run_mock.assert_not_called()

    def test_external_executable_is_rejected_even_with_identical_bytes(self):
        external = self.root / 'old-tests.exe'
        external.write_bytes(self.fixture.exe.read_bytes())
        for document in (self.fixture.report, self.fixture.manifest):
            document['tests'][0]['command'][0] = str(external)
        self.fixture.save()
        with self.assertRaisesRegex(RuntimeError, 'escapes'):
            self.binding()

    def test_unlisted_inside_build_executable_is_rejected(self):
        self.fixture.provenance['executables'].pop(str(self.fixture.exe))
        with self.assertRaisesRegex(RuntimeError, 'absent from build provenance'):
            self.binding()

    def test_changed_current_executable_cannot_reuse_old_provenance_hash(self):
        original_sha256 = run_gate.sha256

        def changed_target_digest(path):
            if Path(path).resolve() == self.fixture.exe.resolve():
                return '0' * 64
            return original_sha256(path)

        # Avoid immediately rewriting a fresh .exe while Windows scanners or
        # filesystem filters may still hold it. Exercise the real binding's
        # comparison with a changed executable digest and real hashes elsewhere.
        with mock.patch.object(run_gate, 'sha256', side_effect=changed_target_digest) as digest:
            with self.assertRaisesRegex(RuntimeError, 'bytes changed'):
                self.binding()
        self.assertTrue(any(Path(call.args[0]).resolve() == self.fixture.exe.resolve()
                            for call in digest.call_args_list))

    def test_ctest_and_invocation_must_name_same_approved_executable(self):
        self.fixture.manifest['tests'][0]['command'][0] = str(self.fixture.other_exe)
        self.fixture.save()
        with self.assertRaisesRegex(RuntimeError, 'identities differ'):
            self.binding()

    def test_report_revision_cannot_be_from_another_build(self):
        self.fixture.report['revision'] = 'b' * 40
        self.fixture.save()
        with self.assertRaisesRegex(RuntimeError, 'not this build provenance'):
            self.binding()

    def test_shader_copy_actual_bytes_and_manifest_are_both_checked(self):
        result = self.shader_binding()
        self.assertEqual(2, result['file_count'])
        self.assertTrue(result['actual_bytes_verified'])
        (self.fixture.destination / '140/a.vs').write_bytes(b'changed copied bytes only')
        with self.assertRaisesRegex(RuntimeError, 'bytes differ'):
            self.shader_binding()

    def test_forged_shader_manifest_cannot_override_source_provenance(self):
        changed = self.fixture.destination / '140/a.vs'
        changed.write_bytes(b'new unapproved shader')
        row = self.fixture.shader_document['files'][0]
        row.update(bytes=changed.stat().st_size, source_readable_sha256=run_gate.sha256(changed),
                   staged_readable_sha256=run_gate.sha256(changed))
        write_json(self.fixture.shader_manifest, self.fixture.shader_document)
        with self.assertRaisesRegex(RuntimeError, 'bytes differ'):
            self.shader_binding()

    def test_shader_manifest_traversal_duplicate_and_extra_bytes_fail(self):
        original = copy.deepcopy(self.fixture.shader_document)
        self.fixture.shader_document['files'][0]['relative_path'] = '../old.fs'
        write_json(self.fixture.shader_manifest, self.fixture.shader_document)
        with self.assertRaisesRegex(RuntimeError, 'unsafe relative path'):
            self.shader_binding()
        self.fixture.shader_document = copy.deepcopy(original)
        self.fixture.shader_document['files'][1] = copy.deepcopy(original['files'][0])
        write_json(self.fixture.shader_manifest, self.fixture.shader_document)
        with self.assertRaisesRegex(RuntimeError, 'Duplicate'):
            self.shader_binding()
        write_json(self.fixture.shader_manifest, original)
        (self.fixture.destination / 'unreviewed.fs').write_bytes(b'additional shader')
        with self.assertRaisesRegex(RuntimeError, 'additional files'):
            self.shader_binding()

    def test_consumers_cannot_point_to_old_source_shader_directory(self):
        self.fixture.report['tests'][0]['command'].append(str(self.fixture.shader_source / '140'))
        self.fixture.save()
        catalog = {'tests': [{'id': 'cpu', 'shader_resource_argument': 1}]}
        with self.assertRaisesRegex(RuntimeError, 'old or external'):
            self.shader_binding(catalog)
        self.fixture.report['tests'][0]['command'][1] = str(self.fixture.destination / '140')
        self.fixture.save()
        self.assertIn('cpu', self.shader_binding(catalog)['consumer_arguments'])

    def test_final_head_change_fails_even_with_identical_source_tree(self):
        with mock.patch.object(run_gate, 'current_revision', return_value='b' * 40), \
                mock.patch.object(run_gate, 'source_manifest', return_value={}):
            with self.assertRaisesRegex(RuntimeError, 'HEAD/source/runtime/evidence changed'):
                run_gate.final_input_verification({}, self.fixture.provenance, [], {}, self.fixture.output)

    def test_final_shader_manifest_or_staged_bytes_change_is_detected(self):
        witness = self.shader_binding()
        with mock.patch.object(run_gate, 'current_revision', return_value=REVISION), \
                mock.patch.object(run_gate, 'source_manifest', return_value={}):
            self.fixture.shader_manifest.write_text(self.fixture.shader_manifest.read_text(encoding='utf-8') + '\n', encoding='utf-8')
            with self.assertRaisesRegex(RuntimeError, 'manifest changed'):
                run_gate.final_input_verification({}, self.fixture.provenance, [witness], {}, self.fixture.output)

    def test_final_report_replacement_or_source_read_error_cannot_pass(self):
        expected = {str(self.fixture.report_path): run_gate.sha256(self.fixture.report_path)}
        self.fixture.report_path.write_text('{}', encoding='utf-8')
        with mock.patch.object(run_gate, 'current_revision', return_value=REVISION), \
                mock.patch.object(run_gate, 'source_manifest', return_value={}):
            with self.assertRaisesRegex(RuntimeError, 'evidence changed'):
                run_gate.final_input_verification({}, self.fixture.provenance, [], expected, self.fixture.output)
        with mock.patch.object(run_gate, 'current_revision', return_value=REVISION), \
                mock.patch.object(run_gate, 'source_manifest', side_effect=PermissionError('cannot read sources')):
            with self.assertRaises(PermissionError):
                run_gate.final_input_verification({}, self.fixture.provenance, [], {}, self.fixture.output)

    def test_fast_catalog_recounts_cases_and_excludes_gl_and_long(self):
        seed = self.root / 'seed'
        seed.mkdir()
        fixture = EvidenceFixture(seed)
        selected = run_gate.effective_catalog(fixture.catalog, fixture.catalog_path, 'fast')
        self.assertEqual(['cpu'], [entry['id'] for entry in selected['tests']])
        self.assertEqual({'tests': 1, 'metrics_suites': 1, 'metric_cases': 2, 'gl_profiles': 0}, selected['required_counts'])
        fixture.catalog['tests'][0]['tags'] = ['long']
        with self.assertRaisesRegex(RuntimeError, 'did not select any'):
            run_gate.effective_catalog(fixture.catalog, fixture.catalog_path, 'fast')

    def test_fast_selection_still_rejects_corrupt_full_catalog(self):
        seed = self.root / 'seed'
        seed.mkdir()
        fixture = EvidenceFixture(seed)
        fixture.catalog['required_counts']['metric_cases'] = 1
        with self.assertRaisesRegex(RuntimeError, 'Invalid approved catalog'):
            run_gate.effective_catalog(fixture.catalog, fixture.catalog_path, 'fast')

    def test_gui_driver_receives_this_component_report(self):
        driver_directory = self.root / 'driver'
        driver_directory.mkdir()
        (driver_directory / 'gui_gate.py').write_text('# mocked driver', encoding='utf-8')
        directory = self.fixture.output / 'gui'
        directory.mkdir()
        executable = self.fixture.build / 'src/Release/CrealityPrint.exe'
        executable.parent.mkdir(parents=True, exist_ok=True)
        executable.write_bytes(b'owned mock GUI executable')
        write_json(directory / 'gui-report.json', {'status': 'passed'})
        with mock.patch.object(run_gate, 'HERE', driver_directory), \
                mock.patch.object(run_gate, 'run_logged', return_value={'exit_code': 0, 'timed_out': False}) as logged:
            result = run_gate.gui_stage(self.fixture.build, directory, {}, 'source-digest', self.fixture.report_path)
        command = logged.call_args.args[0]
        self.assertEqual(self.fixture.report_path, command[command.index('--component-report') + 1])
        self.assertEqual('failed', result['status'])
        self.assertEqual('failed', result['independent_audit']['status'])


class LargeHeightStageBindingTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix='height-stage-binding-')
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.driver = self.root/'drivers'; self.driver.mkdir()
        (self.driver/'large_height_gate.py').write_text('# offline subprocess double')
        self.asset = self.root/'original.stl'; self.asset.write_bytes(b'pinned fixture bytes')
        self.asset_row = {'id': 'test_orient_3_stl_8461756_v1', 'path_env': 'GPU_PAINT_VERIFY_ASSET_8M_STL',
                          'bytes': self.asset.stat().st_size, 'sha256': run_gate.sha256(self.asset)}
        self.manifest = self.driver/'assets_manifest.json'
        write_json(self.manifest, {'assets': [self.asset_row]})
        self.build = self.root/'build'; self.exe = self.build/'src/Release/CrealityPrint.exe'
        self.exe.parent.mkdir(parents=True); self.exe.write_bytes(b'current production exe')
        self.output = self.root/'new-large-stage'; self.output.mkdir()
        self.provenance = {'source_manifest_sha256': 'current-source',
                           'executables': {str(self.exe): run_gate.sha256(self.exe)}}
        self.args = type('Args', (), {'asset_map': None})()
        self.start = mock.patch.object(run_gate.subprocess, 'Popen', side_effect=AssertionError('No real subprocess'))
        self.run = mock.patch.object(run_gate.subprocess, 'run', side_effect=AssertionError('No real process'))
        self.start.start(); self.run.start()
        self.addCleanup(self.start.stop); self.addCleanup(self.run.stop)

    def report(self):
        from large_height_gate import validate_asset
        report = {'scenario': 'actual_gui_original_8m_height8_exit_v1', 'status': 'passed', 'stage_complete': True,
                  'source_manifest_sha256': 'current-source', 'executable_sha256': run_gate.sha256(self.exe),
                  'asset_manifest_sha256': run_gate.sha256(self.manifest),
                  'asset': validate_asset(self.asset, self.manifest), 'cases': []}
        for count in (1, 2, 3, 4):
            folder = self.output/('h'+str(count)); folder.mkdir(exist_ok=True)
            saved, memory = folder/'paint.3mf', folder/'memory.jsonl'
            saved.write_bytes(b'owned mock project'); memory.write_text('[]')
            report['cases'].append({'stroke_count': count, 'artifact_directory': str(folder),
                                    'saved_project': str(saved), 'process_memory_evidence': {'path': str(memory)},
                                    'geometry': []})
        return report

    def invoke(self, document=None, *, audit=None, env=None, execution=None):
        if document is not None:
            write_json(self.output/'large-height-report.json', document)
        with mock.patch.object(run_gate, 'HERE', self.driver), \
                mock.patch.object(run_gate, 'run_logged', return_value=execution or {'exit_code': 0, 'timed_out': False}) as logged, \
                mock.patch('large_height_gate.audit_report', return_value=audit or {'status': 'passed', 'issues': []}):
            value = run_gate.large_height_stage(self.build, self.output,
                {'GPU_PAINT_VERIFY_ASSET_8M_STL': str(self.asset)} if env is None else env,
                self.args, self.provenance)
        return value, logged

    def test_complete_stage_is_bound_to_source_executable_asset_and_owned_directories(self):
        value, logged = self.invoke(self.report())
        self.assertEqual(value['status'], 'passed')
        self.assertEqual(value['input_binding']['status'], 'passed')
        command = logged.call_args.args[0]
        self.assertIn('--parent-gate-lock', command)
        self.assertNotIn('--strokes', command)  # Full four-process inventory, never focused.
        self.assertEqual(command[command.index('--source-digest')+1], 'current-source')
        self.assertEqual(command[command.index('--stl')+1], str(self.asset))

    def test_missing_external_asset_is_incomplete_without_starting_driver(self):
        value, logged = self.invoke(env={})
        self.assertEqual(value['status'], 'incomplete'); logged.assert_not_called()

    def test_asset_map_selects_the_pinned_original_stl(self):
        mapping = self.root/'assets.json'; write_json(mapping, {self.asset_row['id']: str(self.asset)})
        self.args.asset_map = str(mapping)
        value, logged = self.invoke(self.report(), env={})
        self.assertEqual(value['status'], 'passed'); logged.assert_called_once()

    def test_executable_changed_after_build_is_rejected_without_starting_driver(self):
        self.exe.write_bytes(b'new unbuilt bytes')
        value, logged = self.invoke()
        self.assertEqual(value['status'], 'failed'); logged.assert_not_called()

    def test_missing_mandatory_report_is_failed_even_after_exit_zero(self):
        value, _ = self.invoke()
        self.assertEqual(value['status'], 'failed')

    def test_changed_report_asset_is_rejected(self):
        report = self.report(); report['asset']['sha256'] = '0'*64
        value, _ = self.invoke(report)
        self.assertEqual(value['status'], 'failed')
        self.assertEqual(value['input_binding']['status'], 'failed')

    def test_external_case_artifacts_cannot_satisfy_current_gate(self):
        report = self.report(); report['cases'][2]['artifact_directory'] = str(self.root)
        value, _ = self.invoke(report)
        self.assertEqual(value['status'], 'failed')

    def test_independent_raw_evidence_audit_overrules_child_green_claim(self):
        value, _ = self.invoke(self.report(), audit={'status': 'failed', 'issues': ['raw depth lost source geometry']})
        self.assertEqual(value['status'], 'failed')
        self.assertIn('raw depth lost source geometry', value['input_binding']['issues'])

    def test_focused_or_incomplete_stage_is_never_green(self):
        report = self.report(); report['stage_complete'] = False
        value, _ = self.invoke(report)
        self.assertEqual(value['status'], 'failed')

    def test_native_driver_failure_cannot_remain_green(self):
        value, _ = self.invoke(self.report(), execution={'exit_code': 1, 'timed_out': False})
        self.assertEqual(value['status'], 'failed')


class CrossTargetStageBindingTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix='cross-stage-binding-')
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.driver = self.root/'drivers'; self.driver.mkdir()
        (self.driver/'cross_target_gate.py').write_text('# offline subprocess double')
        self.asset = self.root/'original.stl'; self.asset.write_bytes(b'pinned fixture bytes')
        self.asset_row = {'id': 'test_orient_3_stl_8461756_v1', 'path_env': 'GPU_PAINT_VERIFY_ASSET_8M_STL',
                          'bytes': self.asset.stat().st_size, 'sha256': run_gate.sha256(self.asset)}
        self.manifest = self.driver/'assets_manifest.json'
        write_json(self.manifest, {'assets': [self.asset_row]})
        self.build = self.root/'build'; self.exe = self.build/'src/Release/CrealityPrint.exe'
        self.exe.parent.mkdir(parents=True); self.exe.write_bytes(b'current production exe')
        self.shader = self.exe.parent/'resources/shaders/surface_paint/current.fs'
        self.shader.parent.mkdir(parents=True); self.shader.write_bytes(b'current production shader')
        self.output = self.root/'new-cross-stage'
        self.provenance = {'source_manifest_sha256': 'current-source',
                           'executables': {str(self.exe): run_gate.sha256(self.exe)},
                           'shaders': {'surface_paint/current.fs': run_gate.sha256(self.shader)}}
        self.args = type('Args', (), {'asset_map': None})()

    def report(self):
        from large_height_gate import validate_asset
        folder = self.output/'cross'
        frames = {kind: {view: {'rgba_path': str(folder/(kind+'-'+view+'.rgba8')),
                               'depth_path': str(folder/(kind+'-'+view+'.depth-f32'))}
                         for view in ('front', 'right', 'iso_front_right')}
                  for kind in ('source', 'mmu', 'final')}
        return {'schema_version': 1, 'scenario': 'actual_gui_original_8m_mmu_height_brush_fuzzy_exit_v1',
                'output': str(self.output), 'asset_manifest': str(self.manifest),
                'status': 'passed', 'stage_complete': True, 'source_manifest_sha256': 'current-source',
                'executable_sha256': run_gate.sha256(self.exe), 'asset_manifest_sha256': run_gate.sha256(self.manifest),
                'asset': validate_asset(self.asset, self.manifest),
                'case': {'artifact_directory': str(folder), 'saved_project': str(folder/'paint.3mf'),
                         'process_memory_evidence': {'path': str(folder/'memory.jsonl')}, 'frames': frames,
                         'first_fuzzy_frames': {when: {'rgba_path': str(folder/(when+'.rgba8')),
                                                       'depth_path': str(folder/(when+'.depth-f32'))}
                                                for when in ('before', 'after')}}}

    def invoke(self, document=None, *, audit=None, env=None, execution=None, after_child=None):
        def child(*arguments, **keywords):
            if document is not None:
                folder = self.output/'cross'; folder.mkdir(parents=True)
                for name in ('protocol.jsonl', 'paint.profile.log', 'paint.3mf', 'memory.jsonl', 'case-report.json'):
                    (folder/name).write_bytes(b'owned evidence')
                for kind in ('source', 'mmu', 'final'):
                    for view in ('front', 'right', 'iso_front_right'):
                        for suffix in ('.rgba8', '.depth-f32'):
                            (folder/(kind+'-'+view+suffix)).write_bytes(b'owned raw frame')
                for when in ('before', 'after'):
                    for suffix in ('.rgba8', '.depth-f32'):
                        (folder/(when+suffix)).write_bytes(b'owned raw frame')
                write_json(self.output/'cross-target-report.json', document)
            if after_child is not None:
                after_child()
            return execution or {'exit_code': 0, 'timed_out': False}
        with mock.patch.object(run_gate, 'HERE', self.driver), \
                mock.patch.object(run_gate, 'run_logged', side_effect=child) as logged, \
                mock.patch('cross_target_gate.audit_report', return_value=audit if audit is not None else
                           {'status': 'passed', 'stage_complete': True, 'issues': []}), \
                mock.patch.object(run_gate.subprocess, 'Popen', side_effect=AssertionError('No real subprocess')), \
                mock.patch.object(run_gate.subprocess, 'run', side_effect=AssertionError('No real process')):
            value = run_gate.cross_target_stage(self.build, self.output,
                {'GPU_PAINT_VERIFY_ASSET_8M_STL': str(self.asset)} if env is None else env,
                self.args, self.provenance)
        return value, logged

    def test_complete_cross_target_stage_binds_actual_runtime_and_owned_raw_evidence(self):
        value, logged = self.invoke(self.report())
        self.assertEqual(value['status'], 'passed')
        self.assertEqual(value['input_binding']['status'], 'passed')
        self.assertEqual(value['runtime_shader_binding']['files'], {str(self.shader.resolve()): run_gate.sha256(self.shader)})
        files = value['evidence_binding']['files']
        for name in ('cross/protocol.jsonl', 'cross/paint.profile.log', 'cross/paint.3mf',
                     'cross/memory.jsonl', 'cross/case-report.json', 'cross-target-report.json'):
            self.assertEqual(files[str(self.output/name)], run_gate.sha256(self.output/name))
        self.assertNotIn('evidence_binding', json.loads((self.output/'cross-target-report.json').read_text()))
        command = logged.call_args.args[0]
        self.assertIn('--parent-gate-lock', command)
        self.assertEqual(command[command.index('--asset')+1], str(self.asset))
        self.assertEqual(command[command.index('--source-digest')+1], 'current-source')

    def test_final_guard_rejects_cross_target_bytes_changed_after_independent_audit(self):
        for name in ('cross/protocol.jsonl', 'cross/paint.profile.log', 'cross/source-front.rgba8',
                     'cross/paint.3mf', 'cross-target-report.json'):
            with self.subTest(artifact=name):
                self.output = self.root/('stage-'+str(len(list(self.root.glob('stage-*')))))
                value, _ = self.invoke(self.report())
                report_hash = value['report_sha256']
                evidence = value.get('evidence_binding', {}).get('files', {})
                (self.output/name).write_bytes(b'changed during the later performance stage')
                self.assertEqual(value['report_sha256'], report_hash)
                with mock.patch.object(run_gate, 'current_revision', return_value=REVISION), \
                        mock.patch.object(run_gate, 'source_manifest', return_value={}):
                    with self.assertRaisesRegex(RuntimeError, 'evidence changed'):
                        run_gate.final_input_verification({}, dict(self.provenance, revision=REVISION),
                                                          [], evidence, self.root)

    def test_final_guard_checks_the_frozen_cross_target_inventory(self):
        for change in ('unchanged', 'added', 'deleted'):
            with self.subTest(change=change):
                self.output = self.root/change
                value, _ = self.invoke(self.report())
                binding = value['evidence_binding']
                if change == 'added':
                    (self.output/'cross/unreviewed.rgba8').write_bytes(b'not in the audited inventory')
                elif change == 'deleted':
                    (self.output/'cross/source-front.rgba8').unlink()
                def verify():
                    return run_gate.final_input_verification({}, dict(self.provenance, revision=REVISION),
                        [], binding['files'], self.root, evidence_witnesses=[binding])
                with mock.patch.object(run_gate, 'current_revision', return_value=REVISION), \
                        mock.patch.object(run_gate, 'source_manifest', return_value={}):
                    if change == 'unchanged':
                        self.assertEqual(verify()['status'], 'passed')
                    else:
                        with self.assertRaises((RuntimeError, FileNotFoundError)):
                            verify()

    def test_final_input_guard_rejects_shader_inventory_added_after_cross_target(self):
        binding = run_gate.application_shader_binding(self.exe, self.provenance)
        (self.shader.parent/'unreviewed.fs').write_bytes(b'new runtime shader')
        provenance = dict(self.provenance, revision=REVISION)
        with mock.patch.object(run_gate, 'current_revision', return_value=REVISION), \
                mock.patch.object(run_gate, 'source_manifest', return_value={}):
            with self.assertRaisesRegex(RuntimeError, 'Application shader inventory'):
                run_gate.final_input_verification({}, provenance, [], binding['files'], self.root, [binding])

    def test_missing_cross_target_driver_or_asset_never_starts_a_process(self):
        value, logged = self.invoke(env={})
        self.assertEqual(value['status'], 'incomplete'); logged.assert_not_called()
        (self.driver/'cross_target_gate.py').unlink()
        value, logged = self.invoke()
        self.assertEqual(value['status'], 'incomplete'); logged.assert_not_called()

    def test_cross_target_asset_map_selects_the_pinned_original(self):
        mapping = self.root/'assets.json'; write_json(mapping, {self.asset_row['id']: str(self.asset)})
        self.args.asset_map = str(mapping)
        value, logged = self.invoke(self.report(), env={})
        self.assertEqual(value['status'], 'passed'); logged.assert_called_once()

    def test_cross_target_runtime_drift_is_rejected_before_launch(self):
        self.exe.write_bytes(b'new executable')
        value, logged = self.invoke()
        self.assertEqual(value['status'], 'failed'); logged.assert_not_called()
        self.provenance['executables'][str(self.exe)] = run_gate.sha256(self.exe)
        self.shader.write_bytes(b'unreviewed shader')
        with self.assertRaisesRegex(RuntimeError, 'Application shader bytes differ'):
            self.invoke()

    def test_missing_cross_target_report_is_failed_after_exit_zero(self):
        value, _ = self.invoke()
        self.assertEqual(value['status'], 'failed')

    def test_cross_target_report_cannot_rebind_another_source_asset_or_runtime(self):
        for key in ('source_manifest_sha256', 'executable_sha256', 'asset_manifest_sha256', 'scenario', 'asset'):
            with self.subTest(key=key):
                self.output = self.root/('changed-'+key)
                report = self.report(); report[key] = {} if key == 'asset' else 'different'
                value, _ = self.invoke(report)
                self.assertEqual(value['status'], 'failed')
                self.assertEqual(value['input_binding']['status'], 'failed')

    def test_cross_target_evidence_must_belong_to_this_new_case_directory(self):
        for field in ('artifact_directory', 'saved_project', 'memory', 'scene_frame', 'first_fuzzy_frame'):
            with self.subTest(field=field):
                self.output = self.root/('foreign-'+field)
                report = self.report(); case = report['case']; external = str(self.root/'older-evidence')
                if field == 'memory': case['process_memory_evidence']['path'] = external
                elif field == 'scene_frame': case['frames']['final']['front']['depth_path'] = external
                elif field == 'first_fuzzy_frame': case['first_fuzzy_frames']['after']['rgba_path'] = external
                else: case[field] = external
                value, _ = self.invoke(report)
                self.assertEqual(value['status'], 'failed')
                self.assertEqual(value['input_binding']['status'], 'failed')

    def test_preexisting_cross_target_output_cannot_supply_a_report(self):
        self.output.mkdir()
        write_json(self.output/'cross-target-report.json', self.report())
        value, logged = self.invoke()
        self.assertEqual(value['status'], 'failed'); logged.assert_not_called()

    def test_cross_target_directory_links_cannot_redirect_current_evidence(self):
        probe = self.root/'symlink-probe'
        try:
            probe.symlink_to(self.root, target_is_directory=True)
        except OSError as error:
            self.skipTest('Directory symlinks unavailable: '+str(error))
        probe.unlink()
        for name in ('stage', 'case'):
            with self.subTest(name=name):
                self.output = self.root/('redirected-'+name)
                def redirect():
                    folder = self.output if name == 'stage' else self.output/'cross'
                    older = self.root/('older-'+name)
                    folder.rename(older)
                    folder.symlink_to(older, target_is_directory=True)
                value, _ = self.invoke(self.report(), after_child=redirect)
                self.assertEqual(value['status'], 'failed')

    def test_cross_target_partial_or_missing_independent_audit_cannot_stay_green(self):
        for index, audit in enumerate(({}, {'status': 'passed'}, {'status': 'failed', 'issues': ['raw depth lost geometry']})):
            with self.subTest(audit=audit):
                self.output = self.root/('audit-'+str(index))
                value, _ = self.invoke(self.report(), audit=audit)
                self.assertEqual(value['status'], 'failed')
                self.assertEqual(value['input_binding']['status'], 'failed')
        self.output = self.root/'focused'; report = self.report(); report['stage_complete'] = False
        value, _ = self.invoke(report)
        self.assertEqual(value['status'], 'failed')

    def test_cross_target_driver_failure_or_timeout_overrules_green_report(self):
        for index, execution in enumerate(({'exit_code': 1, 'timed_out': False}, {'exit_code': 0, 'timed_out': True})):
            with self.subTest(execution=execution):
                self.output = self.root/('execution-'+str(index))
                value, _ = self.invoke(self.report(), execution=execution)
                self.assertEqual(value['status'], 'failed')


class MandatoryFullStageTests(unittest.TestCase):
    def test_full_pass_without_three_stroke_penup_evidence_is_incomplete(self):
        stages = complete_full_stage_fixture()
        stages.pop('penup', None)
        self.assertFalse(run_gate.full_stage_status(stages)['acceptance_complete'])

    def test_penup_completion_audit_and_binding_are_mandatory(self):
        for key in ('stage_complete', 'independent_audit', 'input_binding'):
            with self.subTest(key=key):
                stages = complete_full_stage_fixture()
                stages['penup'] = {'status': 'passed', 'stage_complete': True,
                    'independent_audit': {'status': 'passed'}, 'input_binding': {'status': 'passed'}}
                stages['penup'].pop(key)
                self.assertFalse(run_gate.full_stage_status(stages)['acceptance_complete'])

    def test_all_seven_required_stages_can_complete(self):
        result = run_gate.full_stage_status(complete_full_stage_fixture())
        self.assertEqual(result['status'], 'passed'); self.assertTrue(result['acceptance_complete'])
        self.assertEqual(result['required_stages'], ['gui', 'strict_depth', 'a4_observation', 'large_height', 'cross_target', 'penup', 'performance'])

    def test_any_missing_required_stage_is_incomplete(self):
        for name in ('gui', 'strict_depth', 'a4_observation', 'large_height', 'cross_target', 'penup', 'performance'):
            with self.subTest(name=name):
                stages = complete_full_stage_fixture(); del stages[name]
                result = run_gate.full_stage_status(stages)
                self.assertEqual(result['status'], 'incomplete'); self.assertFalse(result['acceptance_complete'])

    def test_partial_large_stage_cannot_certify_full(self):
        stages = complete_full_stage_fixture(); stages['large_height']['stage_complete'] = False
        self.assertFalse(run_gate.full_stage_status(stages)['acceptance_complete'])

    def test_large_audit_and_binding_are_mandatory(self):
        for key in ('independent_audit', 'input_binding'):
            with self.subTest(key=key):
                stages = complete_full_stage_fixture(); stages['large_height'][key]['status'] = 'failed'
                self.assertFalse(run_gate.full_stage_status(stages)['acceptance_complete'])

    def test_cross_target_completion_audit_and_binding_are_mandatory(self):
        for key in ('stage_complete', 'independent_audit', 'input_binding'):
            with self.subTest(key=key):
                stages = complete_full_stage_fixture(); stages['cross_target'].pop(key)
                self.assertFalse(run_gate.full_stage_status(stages)['acceptance_complete'])

    def test_A4_pass_requires_every_current_qualified_proof(self):
        paths = [('stage_complete',), ('independent_audit','status'), ('input_binding','status'),
                 ('depth_oracle_status',), ('N1_verified',), ('I1_verified',), ('strict_scale_qualified',)]
        for path in paths:
            for bad in ('missing', None, False, 1, 1.):
                if path == ('strict_scale_qualified',) and bad is False:
                    continue
                with self.subTest(path=path,bad=bad):
                    stages=complete_full_stage_fixture();holder=stages['a4_observation']
                    for key in path[:-1]:holder=holder[key]
                    if bad=='missing':holder.pop(path[-1])
                    else:holder[path[-1]]=bad
                    self.assertFalse(run_gate.full_stage_status(stages)['acceptance_complete'])
        stages=complete_full_stage_fixture();stages['a4_observation']['strict_scale_qualified']=True
        self.assertFalse(run_gate.full_stage_status(stages)['acceptance_complete'])

    def test_A4_numeric_or_independent_failure_forces_failed_full(self):
        for path in (('depth_oracle_status',),('independent_audit','status'),('input_binding','status')):
            with self.subTest(path=path):
                stages=complete_full_stage_fixture();holder=stages['a4_observation']
                for key in path[:-1]:holder=holder[key]
                holder[path[-1]]='failed'
                result=run_gate.full_stage_status(stages)
                self.assertEqual(result['status'],'failed');self.assertFalse(result['acceptance_complete'])

    def test_A4_stage_calls_the_existing_owned_stage_interface(self):
        stage={'status':'incomplete'};callee=mock.Mock(return_value=stage)
        args=[object(),object(),object(),types.SimpleNamespace(asset_map='same-map'),object()]
        with mock.patch.dict(sys.modules,{'a4_observation_gate':types.SimpleNamespace(run_stage=callee)}):
            self.assertIs(run_gate.a4_observation_stage(*args),stage)
        callee.assert_called_once()
        actual=callee.call_args.args
        self.assertEqual(actual[:3],tuple(args[:3]));self.assertIs(actual[4],args[4])
        self.assertIsNot(actual[3],args[3]);self.assertEqual(vars(args[3]),dict(asset_map='same-map'))
        self.assertEqual(vars(actual[3]),dict(asset_map='same-map',manifest=run_gate.HERE/'a4_observation_assets.json'))

    def test_performance_baseline_incomplete_prevents_full_pass(self):
        stages = complete_full_stage_fixture(); stages['performance']['status'] = 'incomplete'
        result = run_gate.full_stage_status(stages)
        self.assertEqual(result['status'], 'incomplete'); self.assertFalse(result['acceptance_complete'])


class StrictFastOrchestrationTests(unittest.TestCase):
    """Exercise actual execute() with simulated processes and real offline verifier."""

    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.fixture = ProvenanceFixture(self.root)
        seed_dir = self.root / 'seed'
        seed_dir.mkdir()
        self.seed = EvidenceFixture(seed_dir)
        catalog_path = self.fixture.source / 'tests/gpu_surface_paint/regression_catalog.json'
        catalog_path.parent.mkdir(parents=True)
        write_json(catalog_path, self.seed.catalog)
        self.output = self.root / 'gate-output'
        self.corrupt_metrics = False
        self.observed = []
        self.observed_commands = {}

    def simulate_process(self, command, cwd, env, directory, name, timeout=None):
        self.observed.append(name)
        self.observed_commands[name] = [str(value) for value in command]
        directory = Path(directory)
        directory.mkdir(parents=True, exist_ok=True)
        stdout, stderr = directory / (name + '.stdout.log'), directory / (name + '.stderr.log')
        stdout.write_text('simulated process output\n', encoding='utf-8')
        stderr.write_text('', encoding='utf-8')
        code = 0
        if name == 'functional-runner':
            component = self.output / 'functional'
            component.mkdir()
            fixture = EvidenceFixture(component)
            fixture.report['tests'] = fixture.report['tests'][:1]
            fixture.report.update(expected_tests=1, discovered_tests=1, passed=1, revision=REVISION)
            fixture.report['tests'][0]['command'][0] = str(self.fixture.exe)
            fixture.manifest['tests'] = fixture.manifest['tests'][:1]
            fixture.manifest['tests'][0]['command'][0] = str(self.fixture.exe)
            # Use the prepared two-file stage and pin it inside THIS run.
            resource = component / 'shader-resources'
            destination = resource / 'shaders'
            for source in self.fixture.destination.rglob('*'):
                if source.is_file():
                    target = destination / source.relative_to(self.fixture.destination)
                    target.parent.mkdir(parents=True, exist_ok=True)
                    target.write_bytes(source.read_bytes())
            shader_document = copy.deepcopy(self.fixture.shader_document)
            shader_document['destination'] = str(destination)
            stage_manifest = component / 'shader-resource-manifest.json'
            write_json(stage_manifest, shader_document)
            fixture.report['shader_resource_stage'] = {'enabled': True, 'manifest': str(stage_manifest),
                                                       'resource_directory': str(resource), 'files': 2}
            if self.corrupt_metrics:
                fixture.metrics['cases'][0]['failure'] = 'real CPU contract failed despite runner exit 0'
                fixture.save_metrics()
            fixture.save_report()
            write_json(fixture.manifest_path, fixture.manifest)
        elif name == 'functional-verifier':
            from verify_regression import verify
            command = [str(arg) for arg in command]
            result = verify(command[command.index('--report') + 1], command[command.index('--catalog') + 1])
            write_json(Path(command[command.index('--output') + 1]), result)
            code = 0 if result['verification_passed'] else 1
        return {'exit_code': code, 'timed_out': False, 'stdout': str(stdout), 'stderr': str(stderr),
                'stdout_sha256': run_gate.sha256(stdout), 'finished_utc': '2026-10-21T00:00:00+00:00'}

    def invoke(self, profile='fast', *, full_stages=None):
        full_stages = full_stages or {}
        with mock.patch.object(run_gate, 'ROOT', self.fixture.source), \
                mock.patch.object(run_gate, 'current_revision', return_value=REVISION), \
                mock.patch.object(run_gate, 'source_manifest', return_value={}), \
                mock.patch.object(run_gate, 'active_gui_processes', return_value=[]), \
                mock.patch.object(run_gate, 'binaries', return_value=[self.fixture.exe, self.fixture.other_exe]), \
                mock.patch.object(run_gate, 'run_logged', side_effect=self.simulate_process), \
                mock.patch.object(run_gate, 'gpu_exclusive', return_value=contextlib.nullcontext()), \
                mock.patch.object(run_gate, 'gui_stage', side_effect=full_stages.get('gui', AssertionError('fast cannot run GUI'))), \
                mock.patch.object(run_gate, 'strict_depth_stage', side_effect=full_stages.get('strict_depth', AssertionError('partial feedback cannot run strict depth GUI'))), \
                mock.patch.object(run_gate, 'a4_observation_stage', side_effect=full_stages.get('a4_observation', AssertionError('partial feedback cannot run A4 GUI')), create=True), \
                mock.patch.object(run_gate, 'large_height_stage', side_effect=full_stages.get('large_height', AssertionError('fast cannot run large GUI'))), \
                mock.patch.object(run_gate, 'cross_target_stage', side_effect=full_stages.get('cross_target', AssertionError('partial feedback cannot run cross-target GUI'))), \
                mock.patch.object(run_gate, 'penup_stage', side_effect=full_stages.get('penup', AssertionError('partial feedback cannot run pen-up GUI'))), \
                mock.patch.object(run_gate, 'performance_stage', side_effect=full_stages.get('performance', AssertionError('fast cannot run GPU'))), \
                mock.patch.object(run_gate.subprocess, 'Popen', side_effect=AssertionError('no real process')), \
                mock.patch.object(run_gate.subprocess, 'run', side_effect=AssertionError('no real process')), \
                contextlib.redirect_stdout(io.StringIO()):
            return run_gate.main(['--build-dir', str(self.fixture.build), '--profile', profile,
                                  '--output', str(self.output)])

    def test_only_nonfast_component_runs_request_existing_height_data_isolation(self):
        catalog=self.fixture.source/'tests/gpu_surface_paint/regression_catalog.json'
        write_json(catalog,run_gate.effective_catalog(self.seed.catalog,self.seed.catalog_path,'fast'))
        for profile in ('fast','functional','full'):
            with self.subTest(profile=profile):
                self.output=self.root/('isolation-'+profile);stages=complete_full_stage_fixture()
                mocks={name:(lambda *a,_name=name:stages[_name]) for name in stages}
                self.assertEqual(self.invoke(profile=profile,full_stages=mocks),0)
                command=' '.join(self.observed_commands['functional-runner'])
                self.assertEqual('-IsolateHeightCompactRecipeData' in command,profile!='fast')

    def test_fast_uses_formal_verifier_and_preserves_partial_scope(self):
        self.assertEqual(0, self.invoke())
        result = json.loads((self.output / 'gate-report.json').read_text(encoding='utf-8'))
        self.assertIn('functional-verifier', self.observed)
        self.assertEqual('passed_feedback_only', result['status'])
        self.assertFalse(result['acceptance_complete'])
        self.assertEqual(2, result['stages']['functional_verification']['observed_counts']['metric_cases'])
        self.assertTrue(result['stages']['functional_verification']['provenance_verified_by_gate'])
        self.assertTrue(result['provenance_verified'])

    def test_fast_runner_exit_zero_cannot_override_failed_metrics(self):
        self.corrupt_metrics = True
        self.assertEqual(1, self.invoke())
        result = json.loads((self.output / 'gate-report.json').read_text(encoding='utf-8'))
        self.assertIn('functional-verifier', self.observed)
        self.assertEqual('failed', result['status'])
        self.assertFalse(result['acceptance_complete'])
        self.assertFalse(result['provenance_verified'])

    def test_functional_feedback_cannot_run_or_certify_cross_target(self):
        catalog_path = self.fixture.source/'tests/gpu_surface_paint/regression_catalog.json'
        write_json(catalog_path, run_gate.effective_catalog(self.seed.catalog, self.seed.catalog_path, 'fast'))
        self.assertEqual(0, self.invoke(profile='functional'))
        result = json.loads((self.output/'gate-report.json').read_text(encoding='utf-8'))
        self.assertEqual(result['status'], 'passed_functional_scope')
        self.assertFalse(result['acceptance_complete'])
        self.assertNotIn('cross_target', result['stages'])

    def test_full_cannot_relearn_cross_target_bytes_after_the_performance_stage(self):
        catalog_path = self.fixture.source/'tests/gpu_surface_paint/regression_catalog.json'
        write_json(catalog_path, run_gate.effective_catalog(self.seed.catalog, self.seed.catalog_path, 'fast'))
        for changed in (False, True):
            with self.subTest(changed_during_performance=changed):
                self.output = self.root/('full-changed' if changed else 'full-stable')
                stages = complete_full_stage_fixture()
                def cross_target(build, directory, *arguments):
                    directory.mkdir()
                    evidence = directory/'protocol.jsonl'
                    evidence.write_bytes(b'raw evidence independently audited before performance')
                    stages['cross_target']['evidence_binding'] = {
                        'directory': str(directory), 'files': {str(evidence): run_gate.sha256(evidence)}}
                    return stages['cross_target']
                def performance(*arguments):
                    if changed:
                        (self.output/'cross_target/protocol.jsonl').write_bytes(b'changed after the audit')
                    return stages['performance']
                code = self.invoke(profile='full', full_stages={
                    'gui': lambda *args: stages['gui'], 'large_height': lambda *args: stages['large_height'],
                    'strict_depth': lambda *args: stages['strict_depth'],
                    'a4_observation': lambda *args: stages['a4_observation'],
                    'cross_target': cross_target, 'penup': lambda *args: stages['penup'], 'performance': performance})
                self.assertEqual(code, int(changed))
                report = json.loads((self.output/'gate-report.json').read_text(encoding='utf-8'))
                self.assertEqual(report['acceptance_complete'], not changed)
                if changed:
                    self.assertIn('evidence changed', report['errors'][0]['message'])


    def test_full_freezes_A4_raw_asset_and_shader_before_later_performance(self):
        catalog=self.fixture.source/'tests/gpu_surface_paint/regression_catalog.json'
        write_json(catalog,run_gate.effective_catalog(self.seed.catalog,self.seed.catalog_path,'fast'))
        for changed in (None,'raw','asset','shader'):
            with self.subTest(changed=changed):
                self.output=self.root/('a4-binding-'+str(changed));stages=complete_full_stage_fixture()
                files={}
                def a4(build,directory,*arguments):
                    directory.mkdir();files['raw']=directory/'owned-job-result.json';files['raw'].write_bytes(b'actual audited Job')
                    files['asset']=self.root/('asset-'+str(changed)+'.3mf');files['asset'].write_bytes(b'pinned observation fixture')
                    files['shader']=self.root/('shader-'+str(changed)+'.fs');files['shader'].write_bytes(b'actual runtime shader')
                    row=stages['a4_observation'];row['evidence_binding']={'directory':str(directory),'files':{str(files['raw']):run_gate.sha256(files['raw'])}}
                    row['input_asset']={'path':str(files['asset']),'sha256':run_gate.sha256(files['asset'])}
                    row['runtime_shader_binding']={'executable':str(self.fixture.exe),'files':{str(files['shader']):run_gate.sha256(files['shader'])}}
                    return row
                def performance(*arguments):
                    if changed:files[changed].write_bytes(b'changed after independent A4 audit')
                    return stages['performance']
                with mock.patch.object(run_gate,'application_shader_binding',side_effect=lambda executable,provenance:
                    {'executable':str(self.fixture.exe),'files':{str(files['shader']):run_gate.sha256(files['shader'])}}):
                    code=self.invoke(profile='full',full_stages={
                        'gui':lambda *a:stages['gui'],'strict_depth':lambda *a:stages['strict_depth'],
                        'a4_observation':a4,'large_height':lambda *a:stages['large_height'],
                        'cross_target':lambda *a:stages['cross_target'],'penup':lambda *a:stages['penup'],
                        'performance':performance})
                self.assertEqual(code,int(changed is not None))
                report=json.loads((self.output/'gate-report.json').read_text(encoding='utf-8'))
                self.assertEqual(report['acceptance_complete'],changed is None)


if __name__ == "__main__":
    unittest.main()
