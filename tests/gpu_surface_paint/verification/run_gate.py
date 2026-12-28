"""Build, execute and audit GPU paint acceptance against one immutable input set.

The component suite is deliberately distinct from complete application acceptance.
Every incomplete required stage makes the full gate non-green.
"""
from __future__ import annotations

import argparse
import copy
import datetime as dt
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import traceback

from gate_support import (active_gui_processes, changed_inputs, gpu_exclusive, manifest_digest,
                          paint_environment, powershell_script, read_json, run_logged,
                          sha256, source_manifest, utc_now, write_json)


ROOT = Path(__file__).resolve().parents[3]
HERE = Path(__file__).resolve().parent


def require_success(result, label):
    if result['exit_code'] != 0 or result.get('timed_out'):
        raise RuntimeError(f'{label} failed; inspect {result["stdout"]} and {result["stderr"]}')


def binaries(build, configuration):
    return [build / 'src' / configuration / 'CrealityPrint.exe',
            build / 'src' / configuration / 'CrealityPrint_Slicer.dll',
            build / 'tests/gpu_surface_paint' / configuration / 'gpu_paint_legacy_approx_asset_probe.exe',
            *sorted((build / 'tests/gpu_surface_paint' / configuration).glob('gpu_paint_*_tests.exe'))]


def current_revision():
    result = subprocess.run(['git', 'rev-parse', 'HEAD'], cwd=ROOT, capture_output=True,
                            text=True, check=True).stdout.strip()
    if not re.fullmatch(r'[0-9a-fA-F]{40}|[0-9a-fA-F]{64}', result):
        raise RuntimeError('Git did not provide an unambiguous HEAD object ID.')
    return result.lower()


def _path_key(path):
    return os.path.normcase(str(Path(path).resolve()))


def _contained_file(raw, root, label):
    path = Path(raw)
    if not path.is_absolute():
        path = Path(root) / path
    path = path.resolve()
    try:
        path.relative_to(Path(root).resolve())
    except ValueError as error:
        raise RuntimeError(f'{label} escapes its accepted directory: {path}') from error
    if not path.is_file():
        raise RuntimeError(f'{label} is missing: {path}')
    return path


def effective_catalog(catalog, catalog_path, profile):
    """Validate the whole approved inventory before selecting feedback scope."""
    from verify_regression import Verifier
    validator = Verifier(Path(catalog_path).parent / 'unused-report.json', catalog_path)
    validator.catalog = catalog
    specifications, counts = validator.catalog_tests()
    if validator.findings.status != 'passed':
        raise RuntimeError('Invalid approved catalog: ' + json.dumps(validator.findings.items))
    result = copy.deepcopy(catalog)
    if profile != 'fast':
        return result
    selected = [entry for entry in result['tests']
                if entry['execution'] not in ('real_gl', 'native_gpu')
                and not {'real_gl', 'long'}.intersection(entry.get('tags', []) + entry.get('labels', []))
                and not entry.get('long', False)
                and entry.get('profile', {}).get('policy') != 'balanced_zero_required']
    if not selected:
        raise RuntimeError('The approved catalog did not select any fast feedback tests.')
    result['catalog_id'] = str(catalog.get('catalog_id', 'approved-inventory')) + '-fast-feedback'
    result['selection'] = {'profile': 'fast', 'full_catalog_id': catalog.get('catalog_id'),
                           'full_catalog_sha256': sha256(catalog_path),
                           'full_required_counts': counts,
                           'scope': 'Strict evidence verification for selected CPU/component feedback; not full acceptance.'}
    result['tests'] = selected
    result['required_counts'] = {
        'tests': len(selected), 'metrics_suites': sum(entry.get('metrics') is not None for entry in selected),
        'metric_cases': sum(len(entry['metrics']['case_ids']) for entry in selected if entry.get('metrics')),
        'gl_profiles': sum(entry['execution'] == 'real_gl' for entry in selected),
    }
    return result


def bind_component_executables(report_path, provenance, build_directory):
    """Bind both discovery and actual invocation receipts to hashed build bytes."""
    report_path = Path(report_path).resolve()
    report = read_json(report_path)
    manifest_path = report_path.parent / 'ctest-manifest.json'
    manifest = read_json(manifest_path)
    if (not isinstance(report, dict) or not isinstance(manifest, dict)
            or manifest.get('kind') != 'ctestInfo'
            or report.get('configuration') != provenance.get('configuration')
            or report.get('revision') != provenance.get('revision')):
        raise RuntimeError('Component report/discovery configuration or revision is not this build provenance.')
    approved = {}
    for raw, digest in provenance.get('executables', {}).items():
        path = _contained_file(raw, build_directory, 'Provenance runtime')
        key = _path_key(path)
        if key in approved or not re.fullmatch(r'[0-9a-fA-F]{64}', str(digest)):
            raise RuntimeError('Duplicate or invalid executable provenance entry.')
        approved[key] = str(digest).lower()
    if not approved:
        raise RuntimeError('Executable provenance is empty.')
    receipts = {}
    checked = {}
    for label, document in (('executed', report), ('ctest', manifest)):
        rows = document.get('tests')
        if not isinstance(rows, list) or not rows:
            raise RuntimeError(f'No {label} invocation receipts were recorded.')
        names = {}
        for row in rows:
            name, command = row.get('name'), row.get('command')
            if (not isinstance(name, str) or not name or name in names
                    or not isinstance(command, list) or not command or not isinstance(command[0], str)
                    or not Path(command[0]).is_absolute()):
                raise RuntimeError(f'Malformed or duplicate {label} invocation receipt.')
            executable = _contained_file(command[0], build_directory, label + ' executable')
            key = _path_key(executable)
            if executable.suffix.lower() != '.exe' or key not in approved:
                raise RuntimeError(f'{label} executable is absent from build provenance: {executable}')
            if key not in checked:
                actual = sha256(executable)
                if actual != approved[key]:
                    raise RuntimeError(f'{label} executable bytes changed from the built provenance: {executable}')
                checked[key] = actual
            names[name] = key
        receipts[label] = names
    if receipts['executed'] != receipts['ctest']:
        raise RuntimeError('CTest discovery and actual executed executable identities differ.')
    return {'status': 'passed', 'tests': len(receipts['executed']),
            'executables': checked, 'report': str(report_path), 'report_sha256': sha256(report_path),
            'ctest_manifest': str(manifest_path), 'ctest_manifest_sha256': sha256(manifest_path)}


def _shader_key(raw):
    if not isinstance(raw, str) or not raw:
        raise RuntimeError('Shader manifest has an empty relative path.')
    key = raw.replace('\\', '/')
    if key.startswith('/') or ':' in key or any(part in ('', '.', '..') for part in key.split('/')):
        raise RuntimeError('Shader manifest contains an unsafe relative path: ' + raw)
    return key


def verify_shader_stage(manifest_path, provenance, run_root, previous=None):
    """Verify copied bytes actually consumed; manifest hashes alone are insufficient."""
    manifest_path = _contained_file(manifest_path, run_root, 'Staged shader manifest')
    manifest_digest_now = sha256(manifest_path)
    if previous is not None and manifest_digest_now != previous['manifest_sha256']:
        raise RuntimeError('The staged shader manifest changed after its first verification.')
    staged = read_json(manifest_path)
    if not isinstance(staged, dict) or _path_key(staged.get('source', '')) != _path_key(ROOT / 'resources/shaders'):
        raise RuntimeError('Staged shader manifest does not name the accepted source tree.')
    destination = Path(staged.get('destination', '')).resolve()
    try:
        destination.relative_to(Path(run_root).resolve())
    except ValueError as error:
        raise RuntimeError('The staged shader directory is outside this gate output.') from error
    if not destination.is_dir():
        raise RuntimeError('The staged shader directory is missing.')
    expected = {_shader_key(name): value.lower() for name, value in provenance.get('shaders', {}).items()}
    if not expected or len(expected) != len(provenance.get('shaders', {})):
        raise RuntimeError('The build shader inventory is empty or contains duplicate normalized paths.')
    rows = staged.get('files')
    if not isinstance(rows, list) or len(rows) != len(expected):
        raise RuntimeError('The staged shader manifest has incomplete file coverage.')
    found = {}
    for row in rows:
        key = _shader_key(row.get('relative_path'))
        if key in found or key not in expected:
            raise RuntimeError('Duplicate or unreviewed staged shader: ' + key)
        path = _contained_file(destination / Path(key), destination, 'Staged shader')
        digest = sha256(path)
        if (type(row.get('bytes')) is not int or row['bytes'] != path.stat().st_size
                or row.get('source_readable_sha256', '').lower() != expected[key]
                or row.get('staged_readable_sha256', '').lower() != expected[key]
                or digest != expected[key]):
            raise RuntimeError('Staged shader bytes differ from build provenance: ' + key)
        found[key] = digest
    actual_files = {path.relative_to(destination).as_posix() for path in destination.rglob('*') if path.is_file()}
    if actual_files != set(expected):
        raise RuntimeError('The staged shader directory has missing or additional files.')
    return {'status': 'passed', 'manifest': str(manifest_path), 'manifest_sha256': manifest_digest_now,
            'destination': str(destination), 'file_count': len(found),
            'shader_manifest_sha256': manifest_digest(found), 'actual_bytes_verified': True}


def bind_component_shaders(report_path, catalog, provenance):
    report_path = Path(report_path).resolve()
    report = read_json(report_path)
    stage = report.get('shader_resource_stage', {})
    if stage.get('enabled') is not True:
        raise RuntimeError('The component run did not stage and pin its shader resources.')
    witness = verify_shader_stage(stage.get('manifest', ''), provenance, report_path.parent)
    resource_root = Path(stage.get('resource_directory', '')).resolve()
    if (resource_root / 'shaders').resolve() != Path(witness['destination']):
        raise RuntimeError('The component resource directory differs from its shader manifest destination.')
    if type(stage.get('files')) is not int or stage['files'] != witness['file_count']:
        raise RuntimeError('The component stage summary does not cover the full shader inventory.')
    by_name = {test['name']: test for test in report['tests']}
    arguments = {}
    for spec in catalog['tests']:
        index = spec.get('shader_resource_argument')
        if index is None:
            continue
        command = by_name[spec['id']]['command']
        if type(index) is not int or index < 1 or index >= len(command):
            raise RuntimeError('The registered shader resource argument is missing.')
        used = Path(command[index]).resolve()
        if not used.is_dir():
            raise RuntimeError('The executed shader resource argument is not a directory.')
        try:
            used.relative_to(resource_root)
        except ValueError as error:
            raise RuntimeError('The executed shader path points to an old or external resource tree.') from error
        if used != resource_root and used != Path(witness['destination']) and used.parent != Path(witness['destination']):
            raise RuntimeError('The executed shader resource argument does not select the staged shader tree.')
        arguments[spec['id']] = str(used)
    witness['consumer_arguments'] = arguments
    return witness


def _evidence_inventory(directory):
    directory = Path(directory).resolve()
    if not directory.is_dir():
        raise RuntimeError('The audited evidence directory is missing.')
    files = {}
    for current, directories, filenames in os.walk(directory):
        directories[:] = [name for name in directories if name not in ('data', 'shader-resources')]
        for name in filenames:
            artifact = Path(current) / name
            _contained_file(artifact, directory, 'Audited stage evidence')
            files[str(artifact)] = sha256(artifact)
    return files


def final_input_verification(before, provenance, shader_witnesses, evidence_hashes, output,
                             application_shaders=(), evidence_witnesses=()):
    final_revision = current_revision()
    changes = changed_inputs(before, source_manifest(ROOT))
    runtime_changes = [path for path, value in provenance['executables'].items() if sha256(path) != value]
    evidence_changes = [path for path, value in evidence_hashes.items() if sha256(path) != value]
    for witness in shader_witnesses:
        verify_shader_stage(witness['manifest'], provenance, output, previous=witness)
    for witness in application_shaders:
        if application_shader_binding(witness['executable'], provenance) != witness:
            raise RuntimeError('Application shader inputs changed after their acceptance stage.')
    for witness in evidence_witnesses:
        if _evidence_inventory(witness['directory']) != witness['files']:
            raise RuntimeError('The audited stage evidence changed after independent verification.')
    result = {'status': 'passed', 'source_changes': changes, 'runtime_changes': runtime_changes,
              'evidence_changes': evidence_changes, 'source_files': len(before),
              'initial_revision': provenance['revision'], 'final_revision': final_revision,
              'staged_shader_trees_verified': len(shader_witnesses),
              'application_shader_trees_verified': len(application_shaders)}
    if changes or runtime_changes or evidence_changes or final_revision != provenance['revision']:
        raise RuntimeError('The tested HEAD/source/runtime/evidence changed while acceptance was running: ' + json.dumps(result))
    return result


def gui_stage(build, directory, env, source_digest, component_report):
    from gui_gate import audit_gui_report
    driver = HERE / 'gui_gate.py'
    if not driver.is_file():
        return {'status': 'incomplete', 'reason': 'The production GUI lifecycle driver has not been installed.'}
    result = run_logged([sys.executable, driver, '--application', build / 'src/Release/CrealityPrint.exe',
                         '--output', directory, '--source-digest', source_digest,
                         '--component-report', component_report], ROOT, env,
                        directory.parent, 'gui-driver')
    report_path = directory / 'gui-report.json'
    if not report_path.is_file():
        return {'status': 'failed', 'reason': 'GUI driver did not produce its report.', 'execution': result}
    report = read_json(report_path)
    report['execution'] = result
    report['independent_audit'] = audit_gui_report(report, source_digest,
                                                sha256(build / 'src/Release/CrealityPrint.exe'))
    if report['independent_audit']['status'] != 'passed':
        report['status'] = 'failed'
    if result['exit_code'] or result.get('timed_out'):
        report['status'] = 'failed' if report.get('status') == 'passed' else report.get('status', 'failed')
    return report


def large_height_stage(build, directory, env, args, provenance):
    """Run all four real large-model GUI lifecycles and independently audit them."""
    from large_height_gate import ASSET_ID, IncompleteEvidence, audit_report, validate_asset
    driver, manifest = HERE / 'large_height_gate.py', HERE / 'assets_manifest.json'
    if not driver.is_file():
        return {'status': 'incomplete', 'reason': 'The required production large Height driver is missing.'}
    asset_map = read_json(args.asset_map) if args.asset_map else {}
    specification = next(row for row in read_json(manifest)['assets'] if row['id'] == ASSET_ID)
    value = asset_map.get(ASSET_ID) or env.get(specification['path_env'])
    if not value:
        return {'status': 'incomplete', 'reason': 'Required original STL is missing; set '+specification['path_env']}
    try:
        asset = validate_asset(value, manifest)
    except IncompleteEvidence as error:
        return {'status': 'incomplete', 'reason': str(error)}
    executable = build / 'src/Release/CrealityPrint.exe'
    digest = sha256(executable)
    accepted = next((value for path, value in provenance['executables'].items()
                     if _path_key(path) == _path_key(executable)), None)
    if accepted != digest:
        return {'status': 'failed', 'reason': 'Large Height executable differs from the current build provenance.'}
    result = run_logged([sys.executable, driver, '--application', executable,
                         '--stl', asset['path'], '--asset-manifest', manifest,
                         '--output', directory, '--source-digest', provenance['source_manifest_sha256'],
                         '--parent-gate-lock'], ROOT, env, directory.parent, 'large-height-driver')
    report_path = directory / 'large-height-report.json'
    if not report_path.is_file():
        return {'status': 'failed', 'reason': 'Large Height driver did not produce its mandatory report.',
                'execution': result, 'input_asset': asset}
    report = read_json(report_path)
    issues = []
    if (report.get('scenario') != 'actual_gui_original_8m_height8_exit_v1' or
            report.get('asset') != asset or report.get('asset_manifest_sha256') != sha256(manifest) or
            report.get('executable_sha256') != digest):
        issues.append('Large Height source asset, scenario, manifest or executable identity differs from this run.')
    for case in report.get('cases', []):
        try:
            expected = directory / ('h'+str(case['stroke_count']))
            if _path_key(case['artifact_directory']) != _path_key(expected):
                raise RuntimeError('Large Height case artifacts are outside this new gate directory.')
            _contained_file(case['saved_project'], expected, 'Large Height saved project')
            _contained_file(case['process_memory_evidence']['path'], expected, 'Large Height CPU memory samples')
            for geometry in case['geometry']:
                for frame in (geometry['before'], geometry['after']):
                    _contained_file(frame['rgba_path'], expected, 'Large Height raw color')
                    _contained_file(frame['depth_path'], expected, 'Large Height raw depth')
        except Exception as error:
            issues.append(str(error))
    report['independent_audit'] = audit_report(report, provenance['source_manifest_sha256'], digest)
    if report['independent_audit']['status'] != 'passed':
        issues.extend(report['independent_audit']['issues'])
    report.update(execution=result, input_asset=asset, report_path=str(report_path), report_sha256=sha256(report_path),
                  input_binding={'status': 'failed' if issues else 'passed', 'issues': issues,
                                 'source_manifest_sha256': provenance['source_manifest_sha256'],
                                 'asset_sha256': asset['sha256'], 'executable_sha256': digest})
    if issues or report.get('stage_complete') is not True:
        report['status'] = 'failed' if report.get('status') == 'passed' or report.get('status') == 'failed' else 'incomplete'
    if result['exit_code'] != 0 or result.get('timed_out'):
        report['status'] = 'failed' if report.get('status') == 'passed' else report.get('status', 'failed')
    return report


def application_shader_binding(executable, provenance):
    """Bind the ordinary application's actual resource tree, including junctions."""
    directory = (Path(executable).parent / 'resources/shaders').resolve()
    expected = {_shader_key(name): digest.lower() for name, digest in provenance.get('shaders', {}).items()}
    actual = {path.relative_to(directory).as_posix() for path in directory.rglob('*') if path.is_file()}
    if not expected or len(expected) != len(provenance.get('shaders', {})) or actual != set(expected):
        raise RuntimeError('Application shader inventory differs from the current build provenance.')
    files = {}
    for name, digest in expected.items():
        path = _contained_file(directory / name, directory, 'Application shader')
        if sha256(path) != digest:
            raise RuntimeError('Application shader bytes differ from the current build provenance: ' + name)
        files[str(path)] = digest
    return {'status': 'passed', 'executable': str(Path(executable).resolve()),
            'directory': str(directory), 'files': files,
            'shader_manifest_sha256': manifest_digest(expected), 'actual_bytes_verified': True}


def cross_target_stage(build, directory, env, args, provenance):
    """Run and independently bind the original-STL MMU -> Fuzzy lifecycle."""
    directory = Path(directory)
    accepted_directory = directory.resolve()
    driver, manifest = HERE / 'cross_target_gate.py', HERE / 'assets_manifest.json'
    if not driver.is_file():
        return {'status': 'incomplete', 'reason': 'The required production cross-target driver is missing.'}
    from cross_target_gate import audit_report
    from large_height_gate import ASSET_ID, IncompleteEvidence, validate_asset
    if directory.exists():
        return {'status': 'failed', 'reason': 'Cross-target acceptance requires a new stage directory.'}
    asset_map = read_json(args.asset_map) if args.asset_map else {}
    specification = next(row for row in read_json(manifest)['assets'] if row['id'] == ASSET_ID)
    value = asset_map.get(ASSET_ID) or env.get(specification['path_env'])
    if not value:
        return {'status': 'incomplete', 'reason': 'Required original STL is missing; set '+specification['path_env']}
    try:
        asset = validate_asset(value, manifest)
    except IncompleteEvidence as error:
        return {'status': 'incomplete', 'reason': str(error)}
    executable = build / 'src/Release/CrealityPrint.exe'
    digest = sha256(executable)
    accepted = next((value for path, value in provenance['executables'].items()
                     if _path_key(path) == _path_key(executable)), None)
    if accepted != digest:
        return {'status': 'failed', 'reason': 'Cross-target executable differs from the current build provenance.'}
    runtime_shaders = application_shader_binding(executable, provenance)
    result = run_logged([sys.executable, driver, '--application', executable,
                         '--asset', asset['path'], '--asset-manifest', manifest,
                         '--output', directory, '--source-digest', provenance['source_manifest_sha256'],
                         '--parent-gate-lock'], ROOT, env, directory.parent, 'cross-target-driver')
    if directory.resolve() != accepted_directory:
        return {'status': 'failed', 'reason': 'Cross-target stage directory was redirected outside this run.',
                'execution': result, 'input_asset': asset}
    report_path = directory / 'cross-target-report.json'
    if not report_path.is_file():
        return {'status': 'failed', 'reason': 'Cross-target driver did not produce its mandatory report.',
                'execution': result, 'input_asset': asset}
    report = read_json(_contained_file(report_path, accepted_directory, 'Cross-target stage report'))
    issues = []
    if (report.get('schema_version') != 1 or
            report.get('scenario') != 'actual_gui_original_8m_mmu_height_brush_fuzzy_exit_v1' or
            _path_key(report.get('output', '')) != _path_key(accepted_directory) or
            _path_key(report.get('asset_manifest', '')) != _path_key(manifest) or
            report.get('source_manifest_sha256') != provenance['source_manifest_sha256'] or
            report.get('asset') != asset or report.get('asset_manifest_sha256') != sha256(manifest) or
            report.get('executable_sha256') != digest):
        issues.append('Cross-target source, asset, scenario, manifest or executable identity differs from this run.')
    try:
        case, expected = report['case'], directory / 'cross'
        expected.resolve().relative_to(accepted_directory)
        if _path_key(case['artifact_directory']) != _path_key(expected):
            raise RuntimeError('Cross-target artifacts are outside this new gate directory.')
        for name in ('protocol.jsonl', 'paint.profile.log'):
            _contained_file(expected / name, expected, 'Cross-target raw business evidence')
        _contained_file(case['saved_project'], expected, 'Cross-target saved project')
        _contained_file(case['process_memory_evidence']['path'], expected, 'Cross-target CPU memory samples')
        frames = [case['frames'][kind][view] for kind in ('source', 'mmu', 'final')
                  for view in ('front', 'right', 'iso_front_right')]
        frames.extend(case['first_fuzzy_frames'][when] for when in ('before', 'after'))
        for frame in frames:
            _contained_file(frame['rgba_path'], expected, 'Cross-target raw color')
            _contained_file(frame['depth_path'], expected, 'Cross-target raw depth')
        if application_shader_binding(executable, provenance) != runtime_shaders or sha256(executable) != digest:
            raise RuntimeError('Cross-target runtime inputs changed during execution.')
    except Exception as error:
        issues.append(str(error))
    report['independent_audit'] = audit_report(report, provenance['source_manifest_sha256'], digest)
    if report['independent_audit'].get('status') != 'passed' or report['independent_audit'].get('stage_complete') is not True:
        issues.extend(report['independent_audit'].get('issues') or ['Cross-target independent audit is incomplete.'])
    report.update(execution=result, input_asset=asset, report_path=str(report_path), report_sha256=sha256(report_path),
                  runtime_shader_binding=runtime_shaders,
                  input_binding={'status': 'failed' if issues else 'passed', 'issues': issues,
                                 'source_manifest_sha256': provenance['source_manifest_sha256'],
                                 'asset_sha256': asset['sha256'], 'executable_sha256': digest,
                                 'shader_manifest_sha256': runtime_shaders['shader_manifest_sha256']})
    if issues or report.get('stage_complete') is not True:
        report['status'] = 'failed' if report.get('status') in ('passed', 'failed') else 'incomplete'
    if result['exit_code'] != 0 or result.get('timed_out'):
        report['status'] = 'failed' if report.get('status') == 'passed' else report.get('status', 'failed')
    if not issues and report['independent_audit'].get('status') == 'passed':
        report['evidence_binding'] = {'directory': str(accepted_directory),
                                      'files': _evidence_inventory(directory)}
    return report


def penup_stage(build, directory, env, args, provenance):
    """Run both original assets; bind and independently audit all six deadlines."""
    from large_height_gate import ASSET_ID, IncompleteEvidence, validate_asset
    from penup_evidence import audit_report, load_fixture
    driver, fixture = HERE/'penup_gate.py', HERE/'cone-three-drag-60points-v1.json'
    manifest = HERE/'assets_manifest.json'
    if directory.exists() or not driver.is_file() or not fixture.is_file():
        return {'status': 'incomplete', 'reason': 'Pen-up requires its driver, fixed fixture and a new output directory.'}
    accepted_directory = directory.resolve()
    mapping = read_json(args.asset_map) if args.asset_map else {}
    cone_id = 'cone_painted_722_3mf_v1'
    cone_path = mapping.get(cone_id) or env.get('GPU_PAINT_VERIFY_ASSET_CONE_722_3MF')
    stl_path = mapping.get(ASSET_ID) or env.get('GPU_PAINT_VERIFY_ASSET_8M_STL')
    if not cone_path or not stl_path:
        return {'status': 'incomplete', 'reason': 'Both original pen-up assets are required; provide '+cone_id+' and '+ASSET_ID+' in the asset map.'}
    try:
        cone_spec = load_fixture(fixture)['asset']
        cone = Path(cone_path).resolve()
        if not cone.is_file() or cone.stat().st_size != cone_spec['bytes'] or sha256(cone) != cone_spec['sha256']:
            raise IncompleteEvidence('The original painted 722-facet cone bytes differ.')
        assets = [dict(id=cone_id, path=str(cone), bytes=cone_spec['bytes'], sha256=cone_spec['sha256']),
                  validate_asset(stl_path, manifest)]
    except IncompleteEvidence as error:
        return {'status': 'incomplete', 'reason': str(error)}
    executable = build/'src/Release/CrealityPrint.exe'
    digest = sha256(executable)
    accepted = next((value for path, value in provenance['executables'].items()
                     if _path_key(path) == _path_key(executable)), None)
    if accepted != digest:
        return {'status': 'failed', 'reason': 'Pen-up executable differs from the accepted build.'}
    shaders = application_shader_binding(executable, provenance)
    result = run_logged([sys.executable, driver, '--application', executable, '--cone', cone,
        '--stl', assets[1]['path'], '--asset-manifest', manifest, '--output', directory,
        '--source-digest', provenance['source_manifest_sha256'], '--parent-gate-lock'],
        ROOT, env, directory.parent, 'penup-driver')
    report_path = directory/'penup-report.json'
    if directory.resolve() != accepted_directory or not report_path.is_file():
        return {'status': 'failed', 'reason': 'Pen-up output is missing or redirected.', 'execution': result}
    report = read_json(_contained_file(report_path, accepted_directory, 'Pen-up report'))
    issues = []
    if report.get('asset_manifest_sha256') != sha256(manifest):
        issues.append('Pen-up assets manifest differs from the accepted source inputs.')
    try:
        for case, kind, asset in zip(report['cases'], ('cone', 'height'), assets):
            expected = directory/kind
            expected.resolve().relative_to(accepted_directory)
            if _path_key(case['artifact_directory']) != _path_key(expected) or (
                _path_key(case['asset']['path']) != _path_key(asset['path']) or
                case['asset']['sha256'] != asset['sha256']):
                raise RuntimeError('Pen-up case or asset leaves this owned stage.')
            for name in ('protocol.jsonl', 'paint.profile.log'):
                _contained_file(expected/name, expected, 'Pen-up raw evidence')
            _contained_file(case['memory']['path'], expected, 'Pen-up memory')
            for frame in case['frames'].values():
                for key in ('rgba_path', 'depth_path'):
                    _contained_file(frame[key], expected, 'Pen-up raw frame')
        audit = audit_report(report, provenance['source_manifest_sha256'], digest)
        if audit.get('status') != 'passed':
            issues.append('Independent pen-up audit did not pass all six deadlines and history/frame checks.')
        if application_shader_binding(executable, provenance) != shaders or sha256(executable) != digest:
            raise RuntimeError('Pen-up runtime inputs changed during execution.')
    except Exception as error:
        issues.append(str(error))
        audit = {'status': 'failed', 'issues': issues}
    report.update(execution=result, independent_audit=audit, input_assets=assets,
        report_path=str(report_path), report_sha256=sha256(report_path), runtime_shader_binding=shaders,
        input_binding={'status': 'failed' if issues else 'passed', 'issues': issues,
            'source_manifest_sha256': provenance['source_manifest_sha256'], 'executable_sha256': digest,
            'fixture_sha256': sha256(fixture), 'assets_manifest_sha256': sha256(manifest),
            'asset_sha256': [asset['sha256'] for asset in assets]})
    if issues or report.get('stage_complete') is not True or result['exit_code'] != 0 or result.get('timed_out'):
        report['status'] = 'failed'
    if not issues:
        report['evidence_binding'] = {'directory': str(accepted_directory), 'files': _evidence_inventory(directory)}
    return report


def strict_depth_stage(build, directory, env, args, provenance):
    """Separate mandatory strict pixel regression; original GUI cases stay intact."""
    from strict_depth_evidence import audit_report
    cone_id = 'cone_painted_722_3mf_v1'
    mapping = read_json(args.asset_map) if args.asset_map else {}
    value = mapping.get(cone_id) or env.get('GPU_PAINT_VERIFY_ASSET_CONE_722_3MF')
    if not value:
        return {'status':'incomplete', 'reason':'Strict depth requires the original painted cone: '+cone_id}
    directory = Path(directory).resolve()
    if directory.exists() or not directory.is_relative_to(ROOT/'out'):
        return {'status':'incomplete', 'reason':'Strict depth requires a fresh workspace out directory for its owned Job.'}
    owned_names = ('strict-depth-job.json','strict-depth-job-result.json','strict-depth.stdout.log',
                   'strict-depth.stderr.log','strict-depth-launcher.stdout.log','strict-depth-launcher.stderr.log')
    if any((directory.parent/name).exists() for name in owned_names):
        return {'status':'incomplete', 'reason':'Strict depth owned Job/log paths must all be fresh; old evidence is preserved.'}
    asset = Path(value).resolve()
    fixture = read_json(HERE/'cone-three-drag-60points-v1.json')['asset']
    if not asset.is_file() or asset.stat().st_size != fixture['bytes'] or sha256(asset) != fixture['sha256']:
        return {'status':'incomplete', 'reason':'Strict depth painted cone bytes differ from the approved original.'}
    executable = build/'src/Release/CrealityPrint.exe'
    digest = sha256(executable)
    if next((value for path,value in provenance['executables'].items()
             if _path_key(path) == _path_key(executable)),None) != digest:
        return {'status':'failed', 'reason':'Strict depth executable differs from this build provenance.'}
    shaders = application_shader_binding(executable, provenance)
    command = [str(sys.executable),str(HERE/'strict_depth_gui.py'),'--application',str(executable),
        '--project',str(asset),'--output',str(directory),'--source-digest',provenance['source_manifest_sha256'],
        '--parent-gate-lock']
    manifest_path = directory.parent/'strict-depth-job.json'
    job_result = directory.parent/'strict-depth-job-result.json'
    manifest = dict(schema='obs27_owned_gui_job_v1',command=command,cwd=str(ROOT),timeout_ms=330000,sample_ms=50,
        stdout=str(directory.parent/'strict-depth.stdout.log'),stderr=str(directory.parent/'strict-depth.stderr.log'),
        result=str(job_result))
    write_json(manifest_path,manifest)
    execution = run_logged(powershell_script(HERE/'run_owned_gui.ps1',['-ManifestPath',manifest_path]),
        ROOT,env,directory.parent,'strict-depth-launcher',timeout=380)
    if not (directory/'report.json').is_file() or not job_result.is_file():
        return {'status':'failed','reason':'Strict depth lacks actual driver/owned Job evidence.','execution':execution}
    report = read_json(directory/'report.json')
    job = read_json(job_result)
    audit = audit_report(report,directory,provenance['source_manifest_sha256'],digest,job,asset)
    issues = list(audit['issues'])
    if (job.get('command') != command or job.get('cwd') != str(ROOT)
            or job.get('stdout') != manifest['stdout'] or job.get('stderr') != manifest['stderr']
            or report.get('case',{}).get('command') != [str(executable),'test#157369','--datadir',str(directory/'app/data')]
            or application_shader_binding(executable,provenance) != shaders or sha256(executable) != digest
            or execution['exit_code'] != 0 or execution.get('timed_out')):
        issues.append('Strict depth owned command/runtime/shader/execution binding differs or failed.')
    report.update(status='passed' if not issues else 'failed',stage_complete=not issues,
        execution=execution,owned_job=job,independent_audit=audit,
        reader=audit.get('reader',report.get('reader',{})),runtime_shader_binding=shaders,
        input_asset=dict(id=cone_id,path=str(asset),sha256=fixture['sha256'],bytes=fixture['bytes']),
        report_path=str(directory/'report.json'),report_sha256=sha256(directory/'report.json'),
        input_binding=dict(status='passed' if not issues else 'failed',issues=issues,
            source_manifest_sha256=provenance['source_manifest_sha256'],executable_sha256=digest,
            asset_sha256=fixture['sha256'],job_manifest_sha256=sha256(manifest_path),job_result_sha256=sha256(job_result)))
    if not issues:
        report['evidence_binding'] = {'directory':str(directory),'files':_evidence_inventory(directory)}
    return report


def a4_observation_stage(build, directory, env, args, provenance):
    """Mandatory A4 observation proof; the existing owned runner stays in its module."""
    from a4_observation_gate import run_stage
    stage_args = copy.copy(args)
    stage_args.manifest = HERE / 'a4_observation_assets.json'
    return run_stage(build, directory, env, stage_args, provenance)


def full_stage_status(stages):
    """Missing, focused or unbound large-model evidence can never certify full."""
    from strict_depth_evidence import strict_depth_status
    names = ('gui', 'strict_depth', 'a4_observation', 'large_height', 'cross_target', 'penup', 'performance')
    if any(not isinstance(stages.get(name), dict) for name in names):
        return {'status': 'incomplete', 'acceptance_complete': False, 'required_stages': list(names)}
    a4 = stages['a4_observation']
    def a4_proof_status(name):
        value = a4.get(name)
        return value.get('status') if isinstance(value, dict) else None
    a4_statuses = (a4.get('depth_oracle_status'), a4_proof_status('independent_audit'),
                   a4_proof_status('input_binding'))
    if (any(stages[name].get('status') == 'failed' for name in names)
            or 'failed' in a4_statuses
            or strict_depth_status(stages['strict_depth'].get('reader',{})) == 'failed'):
        return {'status': 'failed', 'acceptance_complete': False, 'required_stages': list(names)}
    complete = (all(stages[name].get('status') == 'passed' for name in names) and
                all(stages[name].get('stage_complete') is True and
                    stages[name].get('independent_audit', {}).get('status') == 'passed' and
                    stages[name].get('input_binding', {}).get('status') == 'passed'
                    for name in ('strict_depth', 'large_height', 'cross_target', 'penup'))
                and a4.get('stage_complete') is True and all(value == 'passed' for value in a4_statuses)
                and a4.get('N1_verified') is True and a4.get('I1_verified') is True
                and a4.get('strict_scale_qualified') is False
                and strict_depth_status(stages['strict_depth'].get('reader',{})) == 'passed')
    return {'status': 'passed' if complete else 'incomplete', 'acceptance_complete': complete,
            'required_stages': list(names)}


def performance_stage(build, directory, env, args, provenance):
    from run_camera_probe import capture_runs
    from performance_gate import capture_baseline_candidate, verify_gate
    asset_map = read_json(args.asset_map) if args.asset_map else {}
    runs = capture_runs(build, directory, env, provenance, asset_map)
    shader_witnesses = [verify_shader_stage(Path(run).parent / 'shader-resource-manifest.json',
                                            provenance, directory) for run in runs]
    manifest = HERE / 'assets_manifest.json'
    if args.capture_performance_baseline:
        result = capture_baseline_candidate(manifest, runs, candidate_id='bootstrap-' + directory.parent.name,
                                            asset_paths=asset_map)
        write_json(directory / 'baseline-candidate.json', result)
        candidate = result.get('status') == 'candidate'
        return {'status': 'incomplete' if candidate else result.get('status', 'failed'),
                'reason': ('A candidate baseline was captured; it is not automatically approved.' if candidate
                           else 'Performance capture did not satisfy the evidence requirements.'),
                'candidate': str(directory / 'baseline-candidate.json'), 'capture': result,
                'shader_stage_verification': shader_witnesses}
    result = verify_gate(manifest, Path(args.baseline).resolve(), runs, asset_paths=asset_map)
    result['shader_stage_verification'] = shader_witnesses
    write_json(directory / 'performance-report.json', result)
    return result


def execute(args, report, output):
    if os.name != 'nt':
        report['status'] = 'incomplete'
        raise RuntimeError('This gate currently targets the Windows production application and real OpenGL suite.')
    build = Path(args.build_dir).resolve()
    if not (build / 'CMakeCache.txt').is_file():
        report['status'] = 'incomplete'
        raise RuntimeError('Provide a configured build directory with the project dependencies. No global toolchain settings are changed.')
    env, removed = paint_environment()
    report['removed_inherited_paint_environment_names'] = removed
    report['preflight'] = {'existing_gui_processes': active_gui_processes()}
    if report['preflight']['existing_gui_processes']:
        report['status'] = 'incomplete'
        raise RuntimeError('A CrealityPrint GUI is running. Save/close it before an isolated gate; no process was terminated.')
    report['revision'] = current_revision()
    before = source_manifest(ROOT)
    digest = manifest_digest(before)
    report['source_manifest_sha256'] = digest
    write_json(output / 'source-inputs.json', before)
    stages = report['stages']
    tests = run_logged([sys.executable, HERE / 'self_tests.py'],
                       ROOT, env, output, 'verification-self-tests')
    stages['verification_self_tests'] = tests
    require_success(tests, 'Verification self-tests')
    configure = run_logged(['cmake', '-S', ROOT, '-B', build, '-DSLIC3R_BUILD_GPU_PAINT_TESTS=ON',
                            '-DGPU_PAINT_ARCHIVE_GL_TESTS=ON'], ROOT, env, output, 'configure')
    stages['configure'] = configure
    require_success(configure, 'Configure')
    build_command = ['cmake', '--build', build, '--config', 'Release', '--target',
                     'CrealityPrint_Slicer', 'CrealityPrint_app_gui', 'gpu_paint_regression_tests',
                     '--parallel', '2', '--', '/p:CL_MPCount=3', '/nodeReuse:false']
    built = run_logged(build_command, ROOT, env, output, 'build')
    stages['build'] = built
    require_success(built, 'Production and test build')
    after_build = source_manifest(ROOT)
    if changed_inputs(before, after_build):
        raise RuntimeError('Source inputs changed during build: ' + ', '.join(changed_inputs(before, after_build)))
    runtime = binaries(build, 'Release')
    for path in runtime:
        if not path.is_file():
            raise RuntimeError(f'Required runtime is missing: {path}')
    shader_manifest = {str(path.relative_to(ROOT / 'resources/shaders')): sha256(path)
                       for path in sorted((ROOT / 'resources/shaders').rglob('*')) if path.is_file()}
    catalog_path = ROOT / 'tests/gpu_surface_paint/regression_catalog.json'
    catalog = effective_catalog(read_json(catalog_path), catalog_path, args.profile)
    selected_catalog_path = output / 'effective-catalog.json'
    write_json(selected_catalog_path, catalog)
    report['catalog_selection'] = {
        'approved_catalog': str(catalog_path), 'approved_catalog_sha256': sha256(catalog_path),
        'effective_catalog': str(selected_catalog_path), 'effective_catalog_sha256': sha256(selected_catalog_path),
        'required_counts': catalog['required_counts'],
    }
    provenance = {'schema_version': 1, 'revision': report['revision'], 'configuration': 'Release',
                  'source_manifest_sha256': digest, 'source_files': before,
                  'executables': {str(path): sha256(path) for path in runtime}, 'shaders': shader_manifest,
                   'shader_manifest_sha256': manifest_digest(shader_manifest), 'build_command': [str(arg) for arg in build_command],
                  'build_exit_code': built['exit_code'], 'build_log_sha256': built['stdout_sha256'],
                   'build_finished_utc': built['finished_utc'],
                   'approved_catalog_sha256': sha256(catalog_path),
                   'effective_catalog_sha256': sha256(selected_catalog_path)}
    write_json(output / 'provenance.json', provenance)
    report['provenance_file'] = str(output / 'provenance.json')
    report['provenance_sha256'] = sha256(output / 'provenance.json')
    regex = '^gpu_paint_'
    if args.profile == 'fast':
        names = [entry['id'] for entry in catalog['tests']]
        regex = '^(' + '|'.join(re.escape(name) for name in names) + ')$'
    component = output / 'functional'
    command = powershell_script(ROOT / 'tests/gpu_surface_paint/run_regression.ps1',
                                ['-BuildDirectory', build, '-Configuration', 'Release', '-OutputDirectory', component,
                                 '-TestRegex', regex, '-SkipBuild', '-ExternalBuildLog', built['stdout'], '-StageShaderResources']
                                 + (['-IsolateHeightCompactRecipeData'] if args.profile != 'fast' else []))
    execution = run_logged(command, ROOT, env, output, 'functional-runner')
    stages['functional_execution'] = execution
    require_success(execution, 'Functional regression')
    component_report = component / 'regression-report.json'
    executable_binding = bind_component_executables(component_report, provenance, build)
    shader_binding = bind_component_shaders(component_report, catalog, provenance)
    stages['functional_provenance_binding'] = {'status': 'passed', 'executables': executable_binding,
                                                'staged_shaders': shader_binding}
    shader_witnesses = [shader_binding]
    application_shaders = []
    evidence_witnesses = []
    verify = run_logged([sys.executable, HERE / 'verify_regression.py', '--report', component_report,
                         '--catalog', selected_catalog_path,
                         '--output', output / 'functional-verification.json'], ROOT, env, output, 'functional-verifier')
    require_success(verify, 'Functional artifact verification')
    verification_path = output / 'functional-verification.json'
    verified = read_json(verification_path)
    if (verified.get('status') != 'passed' or verified.get('verification_passed') is not True
            or verified.get('report_sha256') != executable_binding['report_sha256']
            or verified.get('catalog_sha256') != sha256(selected_catalog_path)):
        raise RuntimeError('The component verifier did not certify this exact report and effective catalog.')
    verified['provenance_verified_by_gate'] = False  # Final input guard must also finish.
    stages['functional_verification'] = verified
    evidence_hashes = {
        str(component_report): executable_binding['report_sha256'],
        executable_binding['ctest_manifest']: executable_binding['ctest_manifest_sha256'],
        str(verification_path): sha256(verification_path),
        str(selected_catalog_path): sha256(selected_catalog_path),
        str(output / 'provenance.json'): report['provenance_sha256'],
    }
    if args.profile == 'fast':
        report['status'] = 'passed_feedback_only'
        report['acceptance_complete'] = False
    elif args.profile == 'functional':
        report['status'] = 'passed_functional_scope'
        report['acceptance_complete'] = False
    else:
        stages['gui'] = gui_stage(build, output / 'gui', env, digest, component_report)
        stages['strict_depth'] = strict_depth_stage(build, output / 'd0', env, args, provenance)
        stages['a4_observation'] = a4_observation_stage(build, output / 'a4_observation', env, args, provenance)
        stages['large_height'] = large_height_stage(build, output / 'large_height', env, args, provenance)
        stages['cross_target'] = cross_target_stage(build, output / 'cross_target', env, args, provenance)
        stages['penup'] = penup_stage(build, output / 'penup', env, args, provenance)
        cross_evidence = stages['cross_target'].get('evidence_binding')
        if cross_evidence:
            evidence_hashes.update(cross_evidence['files'])
            evidence_witnesses.append(cross_evidence)
        penup_evidence = stages['penup'].get('evidence_binding')
        if penup_evidence:
            evidence_hashes.update(penup_evidence['files'])
            evidence_witnesses.append(penup_evidence)
        strict_evidence = stages['strict_depth'].get('evidence_binding')
        if strict_evidence:
            evidence_hashes.update(strict_evidence['files'])
            evidence_witnesses.append(strict_evidence)
        a4_evidence = stages['a4_observation'].get('evidence_binding')
        if a4_evidence:
            evidence_hashes.update(a4_evidence['files'])
            evidence_witnesses.append(a4_evidence)
        stages['performance'] = performance_stage(build, output / 'performance', env, args, provenance)
        # Pin the actual GUI/probe products as well as their summaries. Isolated
        # GUI profile copies are inputs, not acceptance artifacts, and are large.
        for folder in (output / 'gui', output / 'large_height', output / 'performance'):
            for current, directories, filenames in os.walk(folder):
                # Do not traverse staged resource junctions back into the repo.
                directories[:] = [name for name in directories if name not in ('data', 'shader-resources')]
                for name in filenames:
                    artifact = Path(current) / name
                    evidence_hashes[str(artifact)] = sha256(artifact)
        for stage in ('large_height', 'cross_target'):
            asset = stages[stage].get('input_asset')
            if asset:
                evidence_hashes[asset['path']] = asset['sha256']
        evidence_hashes.update(stages['cross_target'].get('runtime_shader_binding', {}).get('files', {}))
        if stages['cross_target'].get('runtime_shader_binding'):
            application_shaders.append(stages['cross_target']['runtime_shader_binding'])
        for asset in stages['penup'].get('input_assets', []):
            evidence_hashes[asset['path']] = asset['sha256']
        if stages['penup'].get('runtime_shader_binding'):
            application_shaders.append(stages['penup']['runtime_shader_binding'])
        strict = stages['strict_depth']
        if strict.get('input_asset'):
            evidence_hashes[strict['input_asset']['path']] = strict['input_asset']['sha256']
        if strict.get('runtime_shader_binding'):
            evidence_hashes.update(strict['runtime_shader_binding']['files'])
            application_shaders.append(strict['runtime_shader_binding'])
        a4 = stages['a4_observation']
        if a4.get('input_asset'):
            evidence_hashes[a4['input_asset']['path']] = a4['input_asset']['sha256']
        if a4.get('runtime_shader_binding'):
            evidence_hashes.update(a4['runtime_shader_binding']['files'])
            application_shaders.append(a4['runtime_shader_binding'])
        for path in (output/'strict-depth-job.json',output/'strict-depth-job-result.json',
                     output/'strict-depth.stdout.log',output/'strict-depth.stderr.log',
                     output/'strict-depth-launcher.stdout.log',output/'strict-depth-launcher.stderr.log'):
            if path.is_file():
                evidence_hashes[str(path)] = sha256(path)
        shader_witnesses.extend(stages['performance'].get('shader_stage_verification', []))
        required = full_stage_status(stages)
        report.update(status=required['status'], acceptance_complete=required['acceptance_complete'])
        report['required_stage_verification'] = required
    report['final_input_verification'] = final_input_verification(
        before, provenance, shader_witnesses, evidence_hashes, output, application_shaders, evidence_witnesses)
    stages['functional_verification']['provenance_verified_by_gate'] = True
    report['provenance_verified'] = True


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', required=True)
    parser.add_argument('--profile', choices=['fast', 'functional', 'full', 'nightly'], default='full',
                        help='nightly currently runs exactly the full workload; no additional hardware/cycle matrix')
    parser.add_argument('--output')
    parser.add_argument('--asset-map')
    parser.add_argument('--baseline', default=str(HERE / 'performance_baselines.json'))
    parser.add_argument('--capture-performance-baseline', action='store_true')
    args = parser.parse_args(argv)
    name = dt.datetime.now().strftime('%Y%m%d-%H%M%S-%f')
    output = Path(args.output).resolve() if args.output else ROOT / 'out/gpu-paint-acceptance' / name
    if output.exists():
        parser.error('Acceptance requires a new output directory; old artifacts are never reused.')
    output.mkdir(parents=True)
    report = {'schema_version': 1, 'profile': args.profile, 'started_utc': utc_now(), 'status': 'failed',
              'acceptance_complete': False, 'output': str(output), 'stages': {}, 'errors': [],
              'coverage_notes': ['Fast/functional scopes do not certify the complete application or performance.',
                                 'One tested GPU/driver does not certify an untested hardware matrix.']}
    report['profile_scope'] = {'requested': args.profile, 'effective': 'full' if args.profile == 'nightly' else args.profile,
                               'nightly_extensions': [],
                               'note': 'nightly is currently an alias for full; no extra cycles or hardware coverage are claimed.'}
    try:
        with gpu_exclusive():
            execute(args, report, output)
            if args.profile in ('full', 'nightly') and report.get('status') == 'passed':
                required = full_stage_status(report.get('stages', {}))
                if not required['acceptance_complete']:
                    raise RuntimeError('Full acceptance lacks required GUI, strict depth, large Height, cross-target, pen-up or performance evidence: '+json.dumps(required))
    except Exception as error:
        report['acceptance_complete'] = False
        report['provenance_verified'] = False
        if report['status'] != 'incomplete':
            report['status'] = 'failed'
        report['errors'].append({'type': type(error).__name__, 'message': str(error)})
        (output / 'gate-error.log').write_text(traceback.format_exc(), encoding='utf-8')
    finally:
        report['finished_utc'] = utc_now()
        write_json(output / 'gate-report.json', report)
        print(json.dumps({'status': report['status'], 'acceptance_complete': report['acceptance_complete'],
                          'report': str(output / 'gate-report.json')}, ensure_ascii=False))
    return 0 if report['status'] in ('passed', 'passed_feedback_only', 'passed_functional_scope') else 1


if __name__ == '__main__':
    sys.exit(main())
