"""Focused original 菜狗.3mf fallback / staged approximate-input GUI diagnostic.

The converter must already have finished. This runner never overwrites either
input, invokes a converter, changes a user's profile, or certifies the full gate.
All actions use the existing production wx test transport in owned processes.

Historical scope: run this conversion-specific diagnostic only against binaries
from before native adaptive (2/3/4-child) import. Its conversion-worker/history
assertions intentionally remain unchanged. Current entry, cancellation and
brush history are covered by production_node_budget_gui.py; adaptive paint,
CPU/GPU switching and save/reopen by ../page_hover/production_adaptive_subdivision_gui.py.
The historical multi-volume conversion cancellation stages are not current
native-import acceptance evidence.
"""
from __future__ import annotations

import argparse
from array import array
import json
import math
import os
from pathlib import Path
import re
import socket
import sys
import time
import zipfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
sys.path.insert(0, str(HERE.parent / 'verification'))
from gate_support import (active_gui_processes, gpu_exclusive, manifest_digest,
                          read_json, sha256, source_manifest, utc_now, write_json)
from gui_gate import (Application, close_after_case, identity, paint_annotations,
                      require, require_gpu_stroke, require_unchanged_channels)
from large_height_gate import ProcessSampler, native_records

SCHEMA = 'cabbage_legacy_approx_owned_gui_v1'
ORIGINAL_SHA256 = '8c5a7641da94b44440629136fecc77c1723ad5280538cc4f156bac5adea9a451'


def validate_inputs(original, converted, conversion_path, expected_sha, *, object_index=0):
    original, converted, conversion_path = (Path(p).resolve() for p in
                                             (original, converted, conversion_path))
    require(original.name == '菜狗.3mf', 'Original must be the named 菜狗.3mf asset')
    require(all(p.is_file() for p in (original, converted, conversion_path)),
            'Original, staged converted input, and converter report must exist')
    require(original != converted and not os.path.samefile(original, converted),
            'Converted staging input must be a separate file')
    require(re.fullmatch(r'[0-9a-fA-F]{64}', expected_sha) is not None,
            'Original asset requires an explicit pinned SHA256')
    before = {str(p): sha256(p) for p in (original, converted, conversion_path)}
    require(before[str(original)] == expected_sha.lower(), 'Original asset SHA256 differs from pinned bytes')
    require(before[str(original)] != before[str(converted)], 'Converted staging input has unchanged original bytes')
    report = read_json(conversion_path)
    require(report.get('status') == 'passed_component_scope' and
            report.get('original_file_preserved') is True and report.get('converted_reload_verified') is True,
            'Converter did not report preserved original and verified production reload')
    require(report.get('actual_gui') is False and report.get('actual_gpu') is False and
            report.get('acceptance_complete') is False, 'Converter report scope is not explicit')
    require(all(isinstance(report.get(key), str) and Path(report[key]).is_absolute() and
                Path(report[key]).resolve() == expected for key, expected in
                (('original', original), ('converted', converted))),
            'Converter report paths do not bind these exact original/staged files')
    tolerance = report.get('tolerance_mm')
    require(type(tolerance) in (int, float) and math.isfinite(tolerance) and tolerance > 0,
            'Converter approximation tolerance is missing or invalid')
    volumes = report.get('volumes')
    require(isinstance(volumes, list) and volumes and all(isinstance(v, dict) for v in volumes),
            'Converter volume inventory is missing')
    require(all(type(v.get('object_index')) is int and v['object_index'] >= 0 and
                type(v.get('volume_index')) is int and v['volume_index'] >= 0 and
                v.get('converted_import', {}).get('accepted') is True for v in volumes),
            'Converted production strict import did not accept every reported volume')
    rejected = [v for v in volumes if v.get('original_import', {}).get('accepted') is False]
    require(rejected, 'Converter has no original rejected legacy volume to reproduce')
    rejected_objects = sorted({v['object_index'] for v in rejected})
    require(type(object_index) is int and object_index in rejected_objects,
            'Selected object index must identify a reported rejected original legacy object')
    require(len({(v['object_index'], v['volume_index']) for v in volumes}) == len(volumes),
            'Converter inventory repeats a model volume')
    for path in (original, converted):
        with zipfile.ZipFile(path) as archive:
            require(archive.testzip() is None, 'Input 3MF ZIP CRC failed: ' + str(path))
    return dict(original=str(original), converted=str(converted), conversion_report=str(conversion_path),
                file_sha256=before, selected_object_index=object_index, rejected_object_indices=rejected_objects,
                staged_input_is_original=False, converter_report=report)


def annotation_values(state):
    """Content only, in persistent model order; object IDs change on cold reopen."""
    paint_annotations(state)
    return [v['paint_annotations']['paint']['annotation_hash'] for v in state['volumes']]


def selected_object(state):
    meshes = state.get('painter', {}).get('meshes', [])
    ids = {m['volume_id'] for m in meshes}
    owners = {v['object_id'] for v in state.get('volumes', []) if v['volume_id'] in ids}
    require(ids and len(owners) == 1, 'Actual painter does not own exactly one selected object')
    owner = next(iter(owners))
    rows = [v for v in state['scene_volumes'] if int(v.get('n1_target', {}).get('object', '0'), 16) == owner]
    indexes = {v['object_index'] for v in rows}
    require(len(indexes) == 1 and ids <= {int(v['n1_target']['volume'], 16) for v in rows},
            'Selected painter meshes do not bind the actual scene object')
    return next(iter(indexes)), ids


def candidate_points(state, *, painting):
    """Bounded projected-box grid; real picks/commits establish actual hits."""
    canvas = state['canvas']
    width, height = canvas['client_width'], canvas['client_height']
    require(0 < width <= 8192 and 0 < height <= 8192, 'Canvas dimensions exceed diagnostic bounds')
    corners = state.get('selection_projected_corners', [])
    if corners:
        require(len(corners) == 8 and all(len(p) == 2 and all(math.isfinite(x) for x in p) for p in corners),
                'Actual selected-object projection is invalid')
        sx, sy = width / canvas['render_width'], height / canvas['render_height']
        left, right = min(p[0] for p in corners)*sx, max(p[0] for p in corners)*sx
        top, bottom = min(p[1] for p in corners)*sy, max(p[1] for p in corners)*sy
    else:
        require(not painting, 'Actual selected-object projection is unavailable for a brush hit')
        left, right, top, bottom = width*.15, width*.95, height*.15, height*.85
    if painting:
        visible = [r for r in state['ui']['rects'].values() if r.get('visible')]
        require(visible, 'Actual painter UI rectangles are unavailable')
        left = max(left, max(r['right'] for r in visible)+12)
    left, right = max(10, left), min(width-10, right)
    top, bottom = max(65, top), min(height-65, bottom)
    require(right-left >= 4 and bottom-top >= 4, 'Selected surface is hidden by the actual paint panel or canvas edge')
    # Prefer right-hand central pixels without assuming the model is a cube.
    return list(dict.fromkeys((round(left+(right-left)*x), round(top+(bottom-top)*y))
                             for y in (.5, .35, .65, .2, .8)
                             for x in (.7, .5, .9, .3, .1)))


class CabbageApplication(Application):
    def __init__(self, *args, timeout_seconds=900, cancel_file=None, **kwargs):
        self.deadline = time.monotonic()+timeout_seconds
        self.cancel_file, self.sampler = cancel_file, None
        super().__init__(*args, **kwargs)

    def request(self, command, value, *, timeout=60, allow_error=False):
        if self.process is not None and self.sampler is None:
            self.sampler = ProcessSampler(self.process, self.directory/'process-memory.jsonl')
            self.sampler.start()
        if not self.closing:
            require(not (self.cancel_file and self.cancel_file.exists()), 'Cancellation file observed')
            require(time.monotonic() < self.deadline, 'Owned GUI diagnostic deadline exceeded')
            require(self.sampler is None or not self.sampler.memory_guard_failure,
                    'Owned-process private memory safety limit failed')
            timeout = min(timeout, max(.01, self.deadline-time.monotonic()))
        return super().request(command, value, timeout=timeout, allow_error=allow_error)

    def op(self, name, **arguments):
        payload = super().op(name, **arguments)
        self.last_request_id = payload.get('request_id')
        return payload

    def close(self):
        try:
            super().close()
        finally:
            if self.sampler:
                safety = self.report['process_safety'] = self.sampler.close()
                require(safety['samples'] > 0 and not safety['query_errors'] and
                        not safety['sampler_errors'] and not safety['memory_guard_failure'],
                        'Owned-process memory sampling is incomplete or its safety guard failed')


def enter_one_object(app, object_index):
    app.op('view', direction='front', fit='all'); app.op('render')
    initial = app.settled(paint=False)
    attempts = app.report.setdefault('object_pick_attempts', [])
    for x, y in candidate_points(initial, painting=False):
        app.op('mouse', event='move', x=x, y=y); app.op('render')
        app.op('mouse', event='left_down', x=x, y=y)
        try:
            app.op('render')
        finally:
            app.op('mouse', event='left_up', x=x, y=y)
        app.op('render')
        attempt = dict(x=x, y=y); attempts.append(attempt)
        try:
            app.op('gizmo', target='paint')
        except RuntimeError as error:
            attempt['activation_error'] = str(error)
            continue
        entered = app.settled(paint=True)
        actual, ids = selected_object(entered)
        attempt.update(object_index=actual, selected_volume_ids=sorted(ids))
        if actual == object_index:
            app.op('view', direction='front', fit='selection')
            return app.settled(paint=True)
        app.op('gizmo', target='none')
        app.settled(paint=False, logical_closed=True)
    raise RuntimeError('Bounded real canvas picks did not select requested legacy object '+str(object_index))


def visible_candidates(app, state):
    """Depth rejects background; only the subsequent production hit proves paint."""
    shot = app.op('snapshot', prefix=str(app.directory/f'surface-pick-{app.sequence:05d}'))['snapshot']
    require(shot.get('schema') == 'actual_gui_preswap_rgba8_depth_f32_v1' and
            shot.get('row_origin') == 'bottom_left', 'Actual pre-swap depth snapshot is unavailable')
    width, height = shot['width'], shot['height']
    require(0 < width <= 8192 and 0 < height <= 8192, 'Snapshot dimensions exceed bounds')
    depth_path = Path(shot['depth_path']).resolve()
    require(depth_path.parent == app.directory.resolve(), 'Depth artifact escaped the owned case')
    depth = array('f'); depth.frombytes(depth_path.read_bytes())
    require(len(depth) == width*height, 'Actual depth artifact size differs from snapshot')
    candidates = []
    for x, y in candidate_points(state, painting=True):
        rx = min(width-1, round(x*width/state['canvas']['client_width']))
        ry = min(height-1, round(y*height/state['canvas']['client_height']))
        value = depth[(height-1-ry)*width+rx]
        if math.isfinite(value) and 0 < value < 1:
            candidates.append((x, y))
    require(candidates, 'No visible depth samples lie inside the selected object projection')
    app.report['surface_pick'] = dict(snapshot=shot, candidates=candidates,
        qualification='Selected bounds and actual depth reject background; production wx stroke proves the selected-mesh hit')
    return candidates


def actual_stroke(app, gpu, palettes=('palette.2', 'palette.1')):
    app.click('tool.sphere')
    state = app.state()
    require(state['ui']['rects']['tool.sphere']['selected'], 'Real Sphere brush was not selected')
    before = identity(state) if gpu else annotation_values(state)
    attempts = app.report.setdefault('stroke_attempts', [])
    points = visible_candidates(app, state)
    for palette in palettes:
        app.click(palette)
        for x, y in points:
            app.op('mouse', event='move', x=x, y=y); app.op('render')
            down = app.op('mouse', event='left_down', x=x, y=y)
            try:
                app.op('render')
            finally:
                up = app.op('mouse', event='left_up', x=x, y=y)
            committed = app.settled(paint=True)
            changed = (identity(committed) if gpu else annotation_values(committed)) != before
            receipt = dict(x=x, y=y, palette=palette, down_request_id=down['request_id'],
                up_request_id=up['request_id'], committed_request_id=app.last_request_id,
                stroke=committed['painter']['last_stroke'], changed=changed)
            attempts.append(receipt)
            if changed:
                if gpu:
                    require_gpu_stroke(committed)
                    require(committed['painter']['last_stroke']['commit_route'] == 'page_native',
                            'Converted case requires an actual Page-native commit')
                    require(any(m.get('page_native') and m.get('residency_semantic_valid')
                                for m in committed['painter']['meshes']), 'No actual committed Page residency')
                else:
                    profile = committed['painter']['last_stroke']
                    require(profile['commit_route'] not in ('page_native', 'gpu_readback') and
                            (not profile['gpu_supported_scope'] or profile['fallback_count'] > 0),
                            'Original legacy stroke did not reproduce actual CPU fallback')
                app.report['stroke_receipt'] = receipt
                return state, committed
    raise RuntimeError('Bounded Sphere clicks did not change selected-object painting')


def native_page_receipt(profile, pid, state):
    stroke = state['painter']['last_stroke']['stroke_id']
    rows = native_records(profile, pid)
    bound = [r for r in rows if r.get('stroke_id') == str(stroke)]
    ready = [r for r in bound if r.get('phase') == 'gpu_paint_page_native_authority_commit' and r.get('result') == 'ready']
    require(len(ready) == 1 and ready[0].get('cpu_vectors_mutated') == '0',
            'Raw native profile lacks a unique Page commit with zero CPU vector mutation')
    hashes = identity(state)
    require(int(ready[0].get('semantic_visible_hash', '-1')) in hashes,
            'Native committed Page hash differs from actual settled residency')
    summaries = [r for r in bound if r.get('phase') == 'stroke_summary']
    require(summaries and all(r.get('gpu_commit_route') == 'page_native' and
                             r.get('gpu_fallback_count') == '0' and
                             r.get('gpu_commit_fallback_count') == '0' for r in summaries),
            'Raw native Sphere summary does not prove zero CPU fallback')
    require(not any(r.get('result') == 'cpu_fallback' for r in rows),
            'Converted process recorded a CPU fallback')
    return dict(native_pid=pid, stroke_id=stroke, commit=ready[0], summaries=summaries,
                semantic_hashes=hashes, full_gui_fps_tested=False)


def native_original_receipt(profile, pid, state):
    stroke = state['painter']['last_stroke']
    rows = native_records(profile, pid)
    summaries = [r for r in rows if r.get('phase') == 'stroke_summary' and
                 r.get('stroke_id') == str(stroke['stroke_id'])]
    fallback = [r for r in rows if (r.get('phase') == 'gpu_paint_entry_import' and r.get('result') == 'cpu_fallback') or
                (r.get('phase') == 'gpu_paint_entry_fallback' and r.get('result') == 'admitted') or
                (r.get('phase') == 'gpu_paint_page_baseline_admission' and r.get('result') == 'unavailable')]
    require(summaries and all(r.get('gpu_commit_route') not in ('page_native', 'gpu_readback') for r in summaries),
            'Raw native profile did not record the original CPU Sphere outcome')
    require(fallback or stroke.get('support_reason') == 'gpu_first_display_mixed_source_facet_fallback',
            'Original CPU outcome lacks a legacy baseline admission/fallback trace')
    return dict(native_pid=pid, stroke_id=stroke['stroke_id'], summaries=summaries,
                baseline_admission=fallback, support_reason=stroke.get('support_reason'))


def finish_case(app, directory, row):
    # Preserve business and cleanup failures while allowing the independent case.
    try:
        close_after_case(app, row)
    except Exception as error:
        row.update(status='failed'); row.setdefault('cleanup_error', str(error))
    for name in ('protocol.jsonl', 'paint.profile.log', 'application.stdout.log', 'application.stderr.log'):
        path = directory/name
        if path.is_file():
            row.setdefault('raw_artifacts_sha256', {})[name] = sha256(path)


def run_case(executable, directory, row, project, object_index, *, gpu, timeout_seconds, cancel_file):
    app = CabbageApplication.__new__(CabbageApplication)
    try:
        app.__init__(executable, directory, row, timeout_seconds=timeout_seconds, cancel_file=cancel_file)
        row['actual_gui_verified'] = True
        row['requires_gpu_lifetime_evidence'] = gpu
        loaded = app.request('trigger_load_project2', {'file': str(project), 'discard_preset_changes': True}, timeout=180)
        require(loaded['payload']['status'] == 'loaded', 'Actual production project load did not finish')
        initial = enter_one_object(app, object_index)
        require(initial['object_count'] == 4, 'Pinned cabbage must retain all four top-level objects')
        row['initial_state'] = initial
        baseline, committed = actual_stroke(app, gpu)
        row['committed_state'] = committed
        fingerprint = identity if gpu else annotation_values
        changed = fingerprint(committed)
        require(changed != fingerprint(baseline), 'Real Sphere stroke did not change content')
        app.op('undo'); undone = app.settled(paint=True)
        require(fingerprint(undone) == fingerprint(baseline), 'Actual Plater Undo did not restore Sphere baseline')
        app.op('redo'); redone = app.settled(paint=True)
        require(fingerprint(redone) == changed, 'Actual Plater Redo did not restore Sphere result')
        app.op('gizmo', target='none'); published = app.settled(paint=False, logical_closed=True)
        require_unchanged_channels(paint_annotations(initial), paint_annotations(published), 'paint')
        before = {v['volume_id']: v['annotation_hash'] for v in initial['volumes']}
        after = {v['volume_id']: v['annotation_hash'] for v in published['volumes']}
        require(before.keys() == after.keys(), 'Sphere lifecycle changed the ModelVolume inventory')
        changed_ids = {key for key in before if before[key] != after[key]}
        _, selected_ids = selected_object(initial)
        require(changed_ids and changed_ids <= selected_ids,
                'Published annotation change is missing or escaped the selected object')
        row['changed_annotation_volume_ids'] = sorted(changed_ids)
        row['published_state'] = published
        app.op('gizmo', target='paint'); resumed = app.settled(paint=True)
        require(fingerprint(resumed) == changed, 'Actual exit/reentry changed the Sphere result')
        if gpu:
            row['native_page_commit_receipt'] = native_page_receipt(directory/'paint.profile.log', app.process.pid, committed)
        else:
            row['native_original_fallback_receipt'] = native_original_receipt(directory/'paint.profile.log', app.process.pid, committed)
        app.op('gizmo', target='none'); final = app.settled(paint=False, logical_closed=True)
        saved = directory/'sphere-saved.3mf'
        result = app.op('save', path=str(saved))
        require(result.get('saved_path') == str(saved) and saved.is_file(), 'Actual production Save did not produce its owned artifact')
        with zipfile.ZipFile(saved) as archive:
            require(archive.testzip() is None, 'Saved 3MF ZIP CRC failed')
        row.update(status='passed_diagnostic_scope', saved_project=str(saved), saved_sha256=sha256(saved),
                   final_annotation_values=annotation_values(final), final_page_identity=changed if gpu else None,
                   checks=['one_actual_object_selected', 'real_sphere_wx_click', 'actual_annotation_change',
                           'actual_plater_undo_redo', 'actual_toolbar_exit_reentry', 'actual_production_3mf_save'])
    except Exception as error:
        row.update(status='failed', error=str(error))
    finally:
        finish_case(app, directory, row)


def run_reopen(executable, directory, row, source, object_index, timeout_seconds, cancel_file):
    app = CabbageApplication.__new__(CabbageApplication)
    try:
        app.__init__(executable, directory, row, timeout_seconds=timeout_seconds, cancel_file=cancel_file)
        row['actual_gui_verified'] = True
        row['requires_gpu_lifetime_evidence'] = True
        saved = Path(source['saved_project'])
        require(sha256(saved) == source['saved_sha256'], 'Saved-project bytes changed before cold reopen')
        loaded = app.request('trigger_load_project2', {'file': str(saved), 'discard_preset_changes': True}, timeout=180)
        require(loaded['payload']['status'] == 'loaded', 'Independent process did not load actual saved 3MF')
        state = app.state()
        require(annotation_values(state) == source['final_annotation_values'], 'Cold load changed persisted annotation content')
        restored = enter_one_object(app, object_index)
        require(identity(restored) == source['final_page_identity'], 'Cold reopen changed painted Page semantic content')
        row.update(status='passed_diagnostic_scope', restored_state=restored, source_saved_sha256=sha256(saved),
                   checks=['independent_cold_gui_process', 'production_3mf_load', 'annotation_hash_parity', 'page_semantic_parity'])
    except Exception as error:
        row.update(status='failed', error=str(error))
    finally:
        finish_case(app, directory, row)


def shader_manifest(directory):
    require(directory.is_dir(), 'Application shader directory is missing: '+str(directory))
    return {p.relative_to(directory).as_posix(): sha256(p) for p in sorted(directory.rglob('*')) if p.is_file()}


def runtime_binary_manifest(executable, *, expected=None):
    executable = Path(executable).resolve()
    main = executable.with_name('CrealityPrint_Slicer.dll')
    require(executable.is_file(), 'Production application executable is missing')
    require(main.is_file(), 'Required application logic binary is missing: '+str(main))
    paths = {executable, main} | {p.resolve() for p in executable.parent.glob('CrealityPrint*.dll') if p.is_file()}
    current = {str(p): sha256(p) for p in sorted(paths)}
    require(expected is None or current == expected, 'Runtime application binaries changed during diagnostic')
    return current


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('original', 'converted', 'conversion-report', 'application', 'output'):
        parser.add_argument('--'+name, type=Path, required=True)
    parser.add_argument('--original-sha256', default=ORIGINAL_SHA256)
    parser.add_argument('--object-index', type=int, default=0,
                        help='One converter-reported rejected original object, reused in every independent GUI process')
    parser.add_argument('--timeout-seconds', type=int, default=900, choices=range(60, 3601), metavar='60..3600')
    parser.add_argument('--cancel-file', type=Path)
    args = parser.parse_args(argv)
    output = args.output.resolve()
    require(not output.exists(), 'Diagnostic output must be a new owned directory')
    output.mkdir(parents=True)
    report = dict(schema=SCHEMA, status='failed', focused_diagnostic=True, acceptance_complete=False,
                  actual_gui=False, actual_gpu=False, full_gui_fps_tested=False, started_utc=utc_now(), cases=[],
                  scope='Original legacy fallback versus converted staged input; this is not the full GPU gate')
    binding = None
    source_before = runtime_before = binaries_before = None
    try:
        binding = validate_inputs(args.original, args.converted, args.conversion_report, args.original_sha256,
                                  object_index=args.object_index)
        report['input_binding'] = binding
        write_json(output/'converter-report.json', binding['converter_report'])
        executable = args.application.resolve()
        binaries_before = runtime_binary_manifest(executable)
        source_before = source_manifest(ROOT)
        write_json(output/'source-manifest.json', source_before)
        source_shaders = shader_manifest(ROOT/'resources/shaders')
        runtime_before = shader_manifest(executable.parent/'resources/shaders')
        require(runtime_before == source_shaders, 'Deployed application shaders differ from current source shaders')
        report.update(source_manifest_sha256=manifest_digest(source_before), executable=str(executable),
                      executable_sha256=binaries_before[str(executable)], runtime_binaries=binaries_before,
                      runtime_binaries_manifest_sha256=manifest_digest(binaries_before), runtime_shaders=runtime_before,
                      runtime_shader_manifest_sha256=manifest_digest(runtime_before))
        require(os.name == 'nt', 'Owned production GUI diagnostic requires Windows')
        with gpu_exclusive():
            require(not active_gui_processes(), 'Existing user GUI prevents serial diagnostic; none was terminated')
            with socket.socket() as check:
                check.bind(('127.0.0.1', 12345))
            for name, project, gpu in (('original', Path(binding['original']), False),
                                        ('converted', Path(binding['converted']), True)):
                row = dict(id=name, status='failed', input_project=str(project), input_sha256=sha256(project),
                           input_kind='converted_staging_copy' if gpu else 'unchanged_original')
                report['cases'].append(row)
                require(not active_gui_processes(), 'Another GUI prevents independent serial case; none was terminated')
                run_case(executable, output/name, row, project, binding['selected_object_index'], gpu=gpu,
                         timeout_seconds=args.timeout_seconds, cancel_file=args.cancel_file)
            converted = report['cases'][-1]
            reopened = dict(id='converted_saved_cold_reopen', status='incomplete')
            report['cases'].append(reopened)
            if converted['status'] == 'passed_diagnostic_scope':
                require(not active_gui_processes(), 'Another GUI prevents independent cold reopen; none was terminated')
                run_reopen(executable, output/'reopen', reopened, converted, binding['selected_object_index'],
                           args.timeout_seconds, args.cancel_file)
            else:
                reopened['reason'] = 'Converted Sphere lifecycle/Save prerequisite did not pass'
        pids = [row.get('native_pid') for row in report['cases'] if row.get('native_pid')]
        require(len(set(pids)) == len(pids), 'Independent diagnostic cases reused a GUI process')
        report['actual_gui'] = bool(pids)
        report['actual_gpu'] = bool(converted.get('native_page_commit_receipt'))
        if all(row['status'] == 'passed_diagnostic_scope' for row in report['cases']):
            report['status'] = 'passed_diagnostic_scope'
    except Exception as error:
        report.setdefault('error', str(error))
    finally:
        report['actual_gui'] = any(row.get('actual_gui_verified') is True for row in report['cases'])
        report['actual_gpu'] = any(row.get('native_page_commit_receipt') for row in report['cases'])
        report['gui_lifecycle_complete'] = len(report['cases']) == 3 and all(
            row['status'] == 'passed_diagnostic_scope' for row in report['cases'])
        try:
            if binding:
                report['input_files_unchanged'] = all(Path(p).is_file() and sha256(p) == h
                                                     for p, h in binding['file_sha256'].items())
                require(report['input_files_unchanged'], 'Original/staged/converter input changed during diagnostic')
            if source_before is not None:
                report['source_unchanged'] = source_manifest(ROOT) == source_before
                require(report['source_unchanged'], 'Source changed while GUI diagnostic was running')
            if runtime_before is not None:
                require(shader_manifest(args.application.resolve().parent/'resources/shaders') == runtime_before,
                        'Deployed shaders changed during diagnostic')
            if binaries_before is not None:
                runtime_binary_manifest(args.application, expected=binaries_before)
                report['runtime_binaries_unchanged'] = True
        except Exception as error:
            report.update(status='failed', final_input_verification_error=str(error))
        report['finished_utc'] = utc_now()
        write_json(output/'report.json', report)
    print(json.dumps(dict(status=report['status'], acceptance_complete=False, report=str(output/'report.json'))))
    return 0 if report['status'] == 'passed_diagnostic_scope' else 1


if __name__ == '__main__':
    sys.exit(main())
