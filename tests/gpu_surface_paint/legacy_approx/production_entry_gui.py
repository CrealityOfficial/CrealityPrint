"""Original legacy 3MF through automatic production conversion and history.

Two serial owned processes load the same unmodified input: disabled
acceleration first, then production GPU entry, an actual stroke and Undo/Redo. No staged
conversion, test converter or selection override is used.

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
import json
import math
from pathlib import Path
import sys
import traceback
import zipfile

import run_cabbage_gpu as cabbage
from gate_support import changed_inputs, gpu_exclusive, manifest_digest, sha256, source_manifest, utc_now, write_json
from gui_gate import identity, paint_annotations, require, require_unchanged_channels
from large_height_gate import native_records

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
sys.path.insert(0, str(HERE.parent/'page_hover/hierarchy'))
sys.path.insert(0, str(HERE.parent/'page_hover'))
from cpu_page_fill_batch_gui import page_value
from run_native_component import read_process_metadata, verify_gui_policy


def bind_original(path, *, expected_sha=cabbage.ORIGINAL_SHA256):
    path = Path(path).resolve()
    require(path.is_file() and path.suffix.lower() == '.3mf', 'original 3MF is unavailable')
    require(sha256(path) == expected_sha, 'original cabbage bytes differ from pinned asset')
    with zipfile.ZipFile(path) as archive:
        require(archive.testzip() is None, 'original 3MF ZIP CRC failed')
    return dict(path=str(path), sha256=expected_sha, original_input=True, staged_conversion=False)


def annotation_content(state):
    paint_annotations(state)
    # Undo deliberately advances timestamps; compare every persisted content
    # field independently of epochs and serialized annotation object identity.
    fields = ('annotation_hash', 'annotation_empty', 'annotation_mapping_count',
              'annotation_bitstream_bits', 'annotation_used_state_bits')
    return [{"volume": v['volume_id'], 'object': v['object_id'], 'facets': v['source_facets'],
             'channels': {name: {key: channel[key] for key in fields}
                          for name, channel in v['paint_annotations'].items()}}
            for v in state['volumes']]


def profile_rows(app):
    path = app.directory/'paint.profile.log'
    return native_records(path, app.process.pid) if path.is_file() else []


def conversion_receipts(rows, after_seq):
    return [row for row in rows if int(row.get('seq', 0)) > after_seq and
            row.get('phase') == 'gpu_paint_legacy_conversion' and row.get('result') == 'adopted']


def verify_cpu_entry(state, original, conversions):
    require(state.get('acceleration_enabled') is False, 'CPU entry did not disable actual acceleration')
    require(annotation_content(state) == annotation_content(original),
            'CPU entry changed original annotation content')
    selectors = state.get('painter', {}).get('selectors', [])
    require(state.get('paint_on') is True and selectors and
            all(selector.get('source_geometry_deferred') is False and
                selector.get('paint_state_deferred') is False for selector in selectors),
            'CPU entry lacks actual materialized painting selectors')
    meshes = state.get('painter', {}).get('meshes', [])
    require(all(not mesh.get('page_native') and not mesh.get('residency_semantic_valid') and
                not mesh.get('last_render_used_gpu') for mesh in meshes),
            'CPU entry unexpectedly gained GPU Page authority or rendering')
    require(not conversions, 'CPU entry adopted a converted annotation')


def cpu_selected_object(state):
    # The existing opt-in metadata binds the actual Selection and painter object,
    # even when disabled acceleration has created no GPU stroke resources.
    metadata = state.get('i1_pre_down_metadata', {})
    targets = metadata.get('targets', [])
    require(metadata.get('source_binding_available') is True and targets and
            all(int(target['project'], 16) == state['project_id'] for target in targets),
            'CPU selection lacks current project source binding')
    owners = {int(target['object'], 16) for target in targets}
    ids = {int(target['volume'], 16) for target in targets}
    require(len(owners) == 1 and len(ids) == len(targets), 'CPU selection does not bind one object')
    owner = next(iter(owners))
    require(ids <= {volume['volume_id'] for volume in state['volumes'] if volume['object_id'] == owner},
            'CPU selection does not bind current Model volumes')
    rows = [row for row in state['scene_volumes']
            if int(row.get('n1_target', {}).get('object', '0'), 16) == owner]
    indices = {row['object_index'] for row in rows}
    require(len(indices) == 1 and ids <= {int(row['n1_target']['volume'], 16) for row in rows},
            'CPU selection does not bind the actual scene object')
    return next(iter(indices)), ids


def verify_converted_entry(converted, original, volume_ids, receipts):
    require(annotation_content(converted) != annotation_content(original),
            'automatic conversion changed no original annotation')
    before = {v['volume_id']: v['annotation_hash'] for v in original['volumes']}
    after = {v['volume_id']: v['annotation_hash'] for v in converted['volumes']}
    changed = {key for key in before if before[key] != after.get(key)}
    require(before.keys() == after.keys() and changed and changed <= volume_ids,
            'conversion escaped the actually selected object')
    require_unchanged_channels(paint_annotations(original), paint_annotations(converted), 'paint')
    require({int(row['volume_id']) for row in receipts} == changed and len(receipts) == len(changed),
            'production conversion receipts do not bind the changed selected volumes')
    require(all(row.get('undo_snapshot') == '1' and row.get('source_token_reused') == '0' and
                math.isclose(float(row.get('tolerance_mm', 'nan')), .05) for row in receipts),
            'adoption lacks its real history snapshot and fixed conversion tolerance')
    meshes = converted.get('painter', {}).get('meshes', [])
    require(converted.get('acceleration_enabled') is True and meshes and
            all(mesh.get('page_native') is True and mesh.get('residency_semantic_valid') is True for mesh in meshes),
            'automatic conversion did not enter production GPU Page authority')
    return changed


def verify_history_state(state, original, expected_page, conversions, label):
    require(not conversions, label+' unexpectedly requested a fresh lossy conversion')
    if expected_page is None:
        require(annotation_content(state) == annotation_content(original),
                'Undo conversion did not restore every original legacy annotation')
    else:
        require(page_value(state) == expected_page, label+' did not restore its complete production Page')
    require_unchanged_channels(paint_annotations(original), paint_annotations(state), 'paint')


def stroke_receipt(path, pid, state, *, after_seq):
    stroke = state['painter']['last_stroke']['stroke_id']
    rows = [row for row in native_records(path, pid) if int(row.get('seq', 0)) > after_seq]
    bound = [row for row in rows if row.get('stroke_id') == str(stroke)]
    commits = [row for row in bound if row.get('phase') == 'gpu_paint_page_native_authority_commit' and
               row.get('result') == 'ready']
    require(len(commits) == 1 and commits[0].get('cpu_vectors_mutated') == '0' and
            int(commits[0].get('semantic_visible_hash', '-1')) in identity(state),
            'post-conversion GPU stroke lacks a unique current Page commit')
    summaries = [row for row in bound if row.get('phase') == 'stroke_summary']
    require(summaries and all(row.get('gpu_commit_route') == 'page_native' and
            row.get('gpu_fallback_count') == '0' and row.get('gpu_commit_fallback_count') == '0'
            for row in summaries) and not any(row.get('result') == 'cpu_fallback' for row in rows),
            'post-conversion GPU brush used CPU fallback')
    return dict(native_pid=pid, stroke_id=stroke, after_conversion_seq=after_seq,
                commit=commits[0], summaries=summaries, page_identity=identity(state))


def cpu_entry(app, original_state, object_index, report):
    app.op('view', direction='front', fit='all'); app.op('render')
    initial = app.settled(paint=False)
    attempts = report.setdefault('object_pick_attempts', [])
    for x, y in cabbage.candidate_points(initial, painting=False):
        app.op('mouse', event='move', x=x, y=y); app.op('render')
        app.op('mouse', event='left_down', x=x, y=y)
        try:
            app.op('render')
        finally:
            app.op('mouse', event='left_up', x=x, y=y)
        entry_start_seq = max((int(row.get('seq', 0)) for row in profile_rows(app)), default=0)
        try:
            app.op('gizmo', target='paint')
        except RuntimeError as error:
            attempts.append(dict(x=x, y=y, activation_error=str(error)))
            continue
        app.settled(paint=True, timeout=150)
        entered = app.state(i1_metadata=True)
        actual, volume_ids = cpu_selected_object(entered)
        attempts.append(dict(x=x, y=y, actual_object_index=actual, volume_ids=sorted(volume_ids)))
        verify_cpu_entry(entered, original_state, conversion_receipts(profile_rows(app), entry_start_seq))
        if actual == object_index:
            report['cpu_entry'] = dict(state=entered, acceleration_disabled=True,
                                      entry_start_seq=entry_start_seq, original_annotation_equal=True)
            return entered, volume_ids
        app.op('gizmo', target='none'); app.settled(paint=False, logical_closed=True)
    raise RuntimeError('real canvas picks did not select the requested legacy object')


def converted_entry(app, original_state, object_index, report):
    entry_start_seq = max((int(row.get('seq', 0)) for row in profile_rows(app)), default=0)
    converted = cabbage.enter_one_object(app, object_index)
    actual, volume_ids = cabbage.selected_object(converted)
    require(actual == object_index, 'GPU phase selected a different original object')
    # Include every pick attempt: an earlier conversion of another object must
    # fail the selected-volume check, even if a later pick reaches the target.
    receipts = conversion_receipts(profile_rows(app), entry_start_seq)
    changed = verify_converted_entry(converted, original_state, volume_ids, receipts)
    report['converted'] = dict(state=converted, automatic=True, adoption_receipts=receipts,
                              entry_start_seq=entry_start_seq, changed_volume_ids=sorted(changed),
                              page_identity=identity(converted), complete_page=page_value(converted))
    return converted


def history_phase(app, original_state, converted, report):
    before, painted = cabbage.actual_stroke(app, gpu=True)
    require(page_value(before) == page_value(converted), 'GPU brush baseline differs from converted Page')
    report['stroke'] = dict(state=painted, native_receipt=stroke_receipt(
        app.directory/'paint.profile.log', app.process.pid, painted,
        after_seq=max(int(row['seq']) for row in report['converted']['adoption_receipts'])))
    stages = report['history'] = []
    for operation, label, expected in (
            ('undo', 'undo_brush', page_value(converted)), ('undo', 'undo_conversion', None),
            ('redo', 'redo_conversion', page_value(converted)), ('redo', 'redo_brush', page_value(painted))):
        start_seq = max((int(row.get('seq', 0)) for row in profile_rows(app)), default=0)
        app.op(operation)
        restored = app.settled(paint=True, timeout=150)
        conversions = conversion_receipts(profile_rows(app), start_seq)
        verify_history_state(restored, original_state, expected, conversions, label)
        stages.append(dict(action=operation, label=label, state=restored, adoption_receipts=conversions,
                           original_annotation_equal=expected is None, complete_page=expected))
    report['original_data_restored_by_actual_undo'] = True
    start_seq = max((int(row.get('seq', 0)) for row in profile_rows(app)), default=0)
    app.op('gizmo', target='none'); app.settled(paint=False, logical_closed=True)
    app.op('gizmo', target='paint')
    reentered = app.settled(paint=True, timeout=150)
    conversions = conversion_receipts(profile_rows(app), start_seq)
    verify_history_state(reentered, original_state, page_value(painted), conversions, 'reentry_after_redo')
    report['reentered'] = dict(state=reentered, adoption_receipts=conversions,
                              complete_page=page_value(reentered), repeated_conversion=False)


def exercise(app, original, object_index, report, *, gpu):
    app.op('acceleration', enabled=gpu)
    loaded = app.request('trigger_load_project2', dict(file=str(original), discard_preset_changes=True), timeout=180)
    require(loaded['payload']['status'] == 'loaded', 'production load of original 3MF did not complete')
    original_state = app.settled(paint=False, timeout=150)
    require(original_state['object_count'] == 4, 'original cabbage must contain four objects')
    report['gpu_original_state' if gpu else 'original_state'] = original_state
    if gpu:
        converted = converted_entry(app, original_state, object_index, report)
        history_phase(app, original_state, converted, report)
    else:
        cpu_entry(app, original_state, object_index, report)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('original', 'application', 'output'):
        parser.add_argument('--'+name, type=Path, required=True)
    parser.add_argument('--object-index', type=int, default=3, choices=range(4))
    parser.add_argument('--coexist-with-pid', type=int)
    parser.add_argument('--cancel-file', type=Path)
    args = parser.parse_args(argv)
    original = bind_original(args.original)
    output, executable = args.output.resolve(), args.application.resolve()
    require(output.is_relative_to(ROOT/'out') and not output.exists(), 'fresh output inside repository out is required')
    output.mkdir(parents=True)
    source = source_manifest(ROOT); binaries = cabbage.runtime_binary_manifest(executable)
    shaders = cabbage.shader_manifest(executable.parent/'resources/shaders')
    require(shaders == cabbage.shader_manifest(ROOT/'resources/shaders'), 'runtime/source shaders differ')
    write_json(output/'source-manifest.json', source)
    report = dict(schema='legacy_production_entry_gui_v2', status='failed', acceptance_complete=False,
        performance_qualified=False, started_utc=utc_now(), original=original,
        cpu_case=dict(id='legacy_cpu_entry'), case=dict(id='legacy_auto_entry'),
        source_sha256=manifest_digest(source), runtime_binaries=binaries, runtime_shaders=shaders,
        original_data_restored_by_actual_undo=False, scope='original CPU entry with acceleration disabled, automatic GPU conversion, actual brush, two-step Undo/Redo and reentry')
    coexist = read_process_metadata(args.coexist_with_pid) if args.coexist_with_pid else None
    with gpu_exclusive():
        report['external_before'] = verify_gui_policy(coexist)
        try:
            for directory, gpu, case in ((output/'cpu', False, report['cpu_case']),
                                         (output/'app', True, report['case'])):
                app = cabbage.CabbageApplication.__new__(cabbage.CabbageApplication)
                try:
                    app.__init__(executable, directory, case, timeout_seconds=600, cancel_file=args.cancel_file)
                    case['requires_gpu_lifetime_evidence'] = gpu
                    exercise(app, Path(original['path']), args.object_index, report, gpu=gpu)
                    case['status'] = 'passed'
                except Exception as error:
                    case.update(status='failed', error=str(error))
                    raise
                finally:
                    cabbage.finish_case(app, directory, case)
                    if case.get('cleanup_error'):
                        report['cleanup_error'] = case['cleanup_error']
                    write_json(output/'report.json', report)
                require(not case.get('cleanup_error'), 'owned phase cleanup failed before next process')
            report['status'] = 'passed_targeted_gui'
        except Exception as error:
            report.update(error=str(error), traceback=traceback.format_exc())
        finally:
            write_json(output/'report.json', report)
            try:
                report['external_after'] = verify_gui_policy(coexist)
                report['changed_inputs'] = changed_inputs(source, source_manifest(ROOT))
                require(not report['changed_inputs'], 'source changed during production entry test')
                cabbage.runtime_binary_manifest(executable, expected=binaries)
                require(shaders == cabbage.shader_manifest(executable.parent/'resources/shaders'), 'runtime shaders changed')
                require(sha256(original['path']) == original['sha256'], 'original project bytes were changed')
                report['original_file_preserved'] = True
            except Exception as error:
                report.update(status='failed', identity_error=str(error))
            report['finished_utc'] = utc_now(); write_json(output/'report.json', report)
    print(json.dumps({key: report.get(key) for key in ('status', 'error', 'cleanup_error')}))
    return 0 if report['status'] == 'passed_targeted_gui' else 1


if __name__ == '__main__':
    raise SystemExit(main())
