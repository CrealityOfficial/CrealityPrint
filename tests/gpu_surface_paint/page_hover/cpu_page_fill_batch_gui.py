"""Actual original-model GUI regression for multi-sample CPU Page fill gestures."""
from __future__ import annotations

import argparse
from pathlib import Path
import json
import math
import re
import shutil
import struct
import sys
import time
import traceback

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
sys.path.insert(0, str(HERE.parent/'verification'))
import cpu_page_gui as original
from cpu_page_fill_click_gui import hover
from cpu_page_lifecycle_gui import arm, enter_tool, click_item, deferred_selectors
from gui_assertions import capture, hover_state
from gui_gate import require, verify_notifications
from gate_support import (changed_inputs, gpu_exclusive, manifest_digest, sha256,
                          source_manifest, utc_now, write_json)
from page_fill_live_observation import LiveFillObservation
from run_native_component import read_process_metadata, verify_gui_policy


def page_value(state):
    values = []
    for mesh in state['painter']['meshes']:
        require(mesh.get('residency_semantic_valid') is True, 'complete canonical Page value is unavailable')
        value = mesh['residency_semantic']
        values.append({key: value[key] for key in
                       ('version', 'roots', 'nodes', 'default_state', 'structure_hash', 'visible_hash')})
    require(values, 'no canonical paint mesh was observed')
    return values


def profile_evidence(path):
    fills, sealed, ready, rejected, paused = set(), {}, [], [], []
    exact = 0
    with path.open(encoding='utf-8', errors='replace') as stream:
        for line in stream:
            fields = dict(re.findall(r'(\w+)=([^\s]+)', line))
            phase = fields.get('phase')
            if phase == 'gpu_paint_region_queue' and fields.get('result') == 'accepted' and fields.get('operation') == '1':
                fills.add(int(fields['queue_id']))
            if phase == 'gpu_paint_queue' and fields.get('result') == 'sealed':
                sealed[int(fields['queue_id'])] = dict(fields)
            if phase == 'gpu_paint_test_page_fill':
                if fields.get('result') == 'ready':
                    ready.append(dict(fields))
                if fields.get('result') == 'rejected':
                    rejected.append(line.strip())
            if phase == 'gpu_paint_queue' and fields.get('result') == 'paused':
                paused.append(line.strip())
            exact += phase in ('gpu_paint_fill_exact_prepare', 'gpu_paint_hierarchy_legacy_selector_preflight')
    return dict(fill_seals=[sealed[k] for k in sorted(fills) if k in sealed], ready=ready,
                rejected=rejected, paused=paused, exact_selector_prepares=exact)


def gesture(app, live, points):
    require(len(points) >= 2, 'multi-sample gesture requires at least two screen points')
    x, y = points[0]
    live.op(app, 'mouse', event='move', x=x, y=y, owned=True)
    live.op(app, 'mouse', event='left_down', x=x, y=y, owned=True)
    live.op(app, 'render')
    for x, y in points[1:]:
        live.op(app, 'mouse', event='drag', x=x, y=y, left=True, owned=True)
        live.op(app, 'render')
    live.op(app, 'mouse', event='left_up', x=x, y=y, owned=True)


def brush(app, live, report, x, y, label):
    click_item(app, 'palette.3')
    click_item(app, 'tool.sphere')
    live.op(app, 'mouse', event='move', x=x, y=y, owned=True)
    live.op(app, 'mouse', event='left_down', x=x, y=y, owned=True)
    live.op(app, 'render')
    for dx in (1, 2, 3):
        live.op(app, 'mouse', event='drag', x=x+dx, y=y, left=True, owned=True)
        live.op(app, 'render')
    live.op(app, 'mouse', event='left_up', x=x+3, y=y, owned=True)
    return live.wait_settled(app, report, label)


def resolved_stats(app, *, minimum_samples=2, expected_cells=None, expected_queries=None,
                   require_covered=False, all_noop=False):
    state = hover_state(app)
    require(state.get('armed') is True and state.get('engine') == 'cpu_page',
            'batch resolver lost the armed CPU Page route')
    value = state['page_fill']
    require(value.get('completed', 0) > 0 and value.get('live_query') is False and
            value.get('selector_materialized') is False and not value.get('error') and
            value['host_peak_bytes'] <= value['host_limit_bytes'],
            'batch resolver did not complete within its original ownership/budget contract')
    require(type(value.get('input_samples')) is int and value['input_samples'] >= minimum_samples,
            'resolver did not consume the actual frozen multi-sample input')
    for key in ('queries', 'covered_seeds', 'noop_seeds'):
        require(type(value.get(key)) is int and value[key] >= 0, 'missing native batch counter: '+key)
    if expected_cells is not None:
        require(value['selected'] == expected_cells, 'native unique cell union differs from independent per-seed exports')
    if expected_queries is not None:
        require(value['queries'] == expected_queries, 'native component query count differs')
    if require_covered:
        require(value['covered_seeds'] >= 1, 'same-component jitter was queried again rather than covered')
    if all_noop:
        require(value['selected'] == 0 and value['queries'] == 0 and value['noop_seeds'] == value['input_samples'],
                'same-color multi-point input did not remain an exact empty no-op')
    return value


def export_keys(app, x, y, output):
    value = hover(app, x, y, 3)
    exported = app.op('page_hover', action='export', request=value['request'], directory=str(output),
                      observation='activity')['page_hover']
    require(exported.get('complete') is True and exported.get('gpu_payload_audited') is True and
            exported.get('material') == 3 and exported.get('request') == value['request'],
            'independent seed export is not the complete current drawn selection')
    payload = Path(exported['members_path']).read_bytes()
    require(len(payload) == 16*exported['member_count'], 'invalid exported member byte count')
    rows = list(struct.iter_unpack('<4I', payload));keys = set(rows)
    require(keys and len(keys) == len(rows) == value['selected'], 'exported source component is empty or duplicated')
    return value, exported, keys


def different_component_case(app, shaders, output, report, live, first_pixel, first_xy):
    # Pick the second physical point from the independent original orange oracle,
    # before painting or asking the candidate for any region connectivity.
    _, image, depth = capture(app, output/'two-spots-before')
    points = json.loads((output/'projected-oracle-points.json').read_text(encoding='utf-8'))
    candidates = [point for point in points if
                  40 <= math.hypot(point['x']-first_pixel['x'], point['y']-first_pixel['y']) <= 140 and
                  abs(point['y']-first_pixel['y']) <= 10]
    second_pixel = original.choose_projected_seed(candidates, image, depth)
    activity = app.op('state', observation='activity')['activity']
    second_xy = original.to_client(second_pixel, activity, image)
    report['distinct_points'] = dict(first=list(first_xy), second=list(second_xy),
                                     first_source=first_pixel, second_source=second_pixel)
    brush(app, live, report, *first_xy, 'after_distinct_brush_a')
    before = brush(app, live, report, *second_xy, 'after_distinct_brush_b')
    before_identity = page_value(before)
    click_item(app, 'palette.4');click_item(app, 'tool.fill');click_item(app, 'fill.same_color')
    source_a, export_a, keys_a = export_keys(app, *first_xy, output/'distinct-source-a')
    source_b, export_b, keys_b = export_keys(app, *second_xy, output/'distinct-source-b')
    require(source_a['source_commit_revision'] == source_b['source_commit_revision'] and
            source_a['source_mesh_revision'] == source_b['source_mesh_revision'],
            'independent component exports came from different frozen Page versions')
    require(keys_a.isdisjoint(keys_b), 'two painted source fixtures are connected; this cannot prove a multi-component union')
    expected = keys_a | keys_b
    require(page_value(app.state()) == before_identity, 'independent hover/export mutated the Page')
    report['distinct_oracle'] = dict(a=export_a, b=export_b, members_a=len(keys_a), members_b=len(keys_b),
                                     intersection=0, expected_unique_cells=len(expected),
                                     source_commit_revision=source_a['source_commit_revision'])
    gesture(app, live, [first_xy, second_xy])
    filled = live.wait_settled(app, report, 'after_distinct_batch')
    batch_identity = page_value(filled)
    require(batch_identity != before_identity, 'different-component batch did not change the complete Page')
    report['distinct_batch_resolver'] = resolved_stats(app, expected_cells=len(expected), expected_queries=2)
    report['distinct_after_a'] = hover(app, *first_xy, 4)
    report['distinct_after_b'] = hover(app, *second_xy, 4)
    deferred_selectors(app.state())
    gesture(app, live, [first_xy, second_xy])
    noop = live.wait_settled(app, report, 'after_distinct_batch_noop')
    require(page_value(noop) == batch_identity, 'different-point same-color no-op changed the complete Page')
    report['distinct_noop_resolver'] = resolved_stats(app, expected_cells=0, expected_queries=0, all_noop=True)
    live.op(app, 'undo')
    undone = live.wait_settled(app, report, 'after_distinct_batch_undo')
    require(page_value(undone) == before_identity, 'batch Undo did not restore both source components')
    report['distinct_undo_a'] = hover(app, *first_xy, 3)
    report['distinct_undo_b'] = hover(app, *second_xy, 3)
    live.op(app, 'redo')
    redone = live.wait_settled(app, report, 'after_distinct_batch_redo')
    require(page_value(redone) == batch_identity, 'batch Redo did not restore both filled components')
    report['distinct_redo_a'] = hover(app, *first_xy, 4)
    report['distinct_redo_b'] = hover(app, *second_xy, 4)
    # Compare the entire Page with two independent single-seed commits after
    # restoring the same source, so merely ignoring the second seed cannot pass.
    live.op(app, 'undo')
    restored = live.wait_settled(app, report, 'before_independent_single_fills')
    require(page_value(restored) == before_identity, 'independent single-fill reference source differs')
    for label, point, count in (('a', first_xy, len(keys_a)), ('b', second_xy, len(keys_b))):
        hover(app, *point, 3)
        x, y = point
        live.op(app, 'mouse', event='left_down', x=x, y=y, owned=True)
        live.op(app, 'render')
        live.op(app, 'mouse', event='left_up', x=x, y=y, owned=True)
        single = live.wait_settled(app, report, 'after_reference_single_'+label)
        report['reference_single_'+label] = resolved_stats(app, minimum_samples=1, expected_cells=count, expected_queries=1)
    require(page_value(single) == batch_identity, 'batch result differs from the complete Page produced by two independent single fills')
    report['distinct_union_undo_redo_and_full_page_reference_passed'] = True


def exercise(app, shaders, output, report, micro_only):
    app.op('select_all')
    loaded = app.settled(paint=False, timeout=180)
    require(len(loaded['volumes']) == 1 and loaded['volumes'][0]['source_facets'] == 8461756 and
            not loaded['volumes'][0]['annotation_empty'], 'original painted model differs')
    report['arm_before_entry'] = arm(app, shaders)
    deferred_selectors(enter_tool(app))
    app.op('render')
    _, image, depth = capture(app, output/'initial')
    members = original.read_reference(original.REFERENCE/'members.jsonl')
    pixel = original.project_seed(app, members, image, depth, output)
    activity = app.op('state', observation='activity')['activity']
    x, y = original.to_client(pixel, activity, image)
    report['point'] = dict(x=x, y=y, source=pixel)
    live = LiveFillObservation('activity', verify_notifications=verify_notifications)
    before = brush(app, live, report, x, y, 'after_brush')
    click_item(app, 'palette.4')
    click_item(app, 'tool.fill')
    click_item(app, 'fill.same_color')
    queried = hover(app, x, y, 3)
    report['micro_hover'] = queried
    report['micro_export'] = app.op('page_hover', action='export', request=queried['request'],
                                   directory=str(output/'micro-before-cells'),
                                   observation='activity')['page_hover']
    # Preserve an actual one-pixel Drag event while the button is held. A pure
    # Down/Up test misses the hand jitter that creates a second frozen sample.
    report['micro_points'] = [[x, y], [x+1, y]]
    gesture(app, live, report['micro_points'])
    after = live.wait_settled(app, report, 'after_micro_fill')
    require(page_value(after) != page_value(before), 'multi-sample fill did not change the actual complete Page')
    filled_identity, before_identity = page_value(after), page_value(before)
    current = hover(app, x, y, 4)
    report['micro_after_hover'] = current
    require(current['page_fill']['selector_materialized'] is False and
            current['page_fill']['host_peak_bytes'] <= current['page_fill']['host_limit_bytes'],
            'batch fill exceeded its budget or materialized a selector')
    report['micro_resolver'] = resolved_stats(app, expected_cells=queried['selected'],
                                             expected_queries=1, require_covered=True)
    deferred_selectors(app.state())
    report['micro_fill_passed'] = True
    if micro_only:
        return
    gesture(app, live, report['micro_points'])
    noop = live.wait_settled(app, report, 'after_micro_noop')
    require(page_value(noop) == filled_identity, 'multi-point same-color no-op changed the complete Page')
    report['micro_noop_passed'] = True
    report['micro_noop_resolver'] = resolved_stats(app, expected_cells=0, expected_queries=0, all_noop=True)
    live.op(app, 'undo')
    undone = live.wait_settled(app, report, 'after_micro_undo')
    require(page_value(undone) == before_identity, 'batch Undo did not restore the complete pre-fill Page')
    report['micro_undo_hover'] = hover(app, x, y, 3)
    live.op(app, 'redo')
    redone = live.wait_settled(app, report, 'after_micro_redo')
    require(page_value(redone) == filled_identity, 'batch Redo did not restore the complete filled Page')
    report['micro_redo_hover'] = hover(app, x, y, 4)
    report['micro_undo_redo_passed'] = True
    different_component_case(app, shaders, output, report, live, pixel, (x, y))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--application', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--micro-only', action='store_true')
    parser.add_argument('--coexist-with-pid', type=int)
    args = parser.parse_args()
    output, executable = args.output.resolve(), args.application.resolve()
    require(output.is_relative_to(ROOT/'out') and not output.exists(), 'fresh owned output required')
    require(sha256(original.PROJECT) == original.ASSET_SHA, 'original painted asset differs')
    for name, digest in original.REFERENCE_HASHES.items():
        require(sha256(original.REFERENCE/name) == digest, 'independent reference changed: '+name)
    output.mkdir(parents=True)
    shaders = output/'shaders'; shaders.mkdir()
    shutil.copy2(HERE/'resident_contour.vs', shaders/'resident_contour.vs')
    frozen = source_manifest(ROOT)
    write_json(output/'source_manifest.json', frozen)
    shader_manifest = {str(p.relative_to(ROOT)): sha256(p)
                       for p in sorted((ROOT/'resources/shaders').rglob('*')) if p.is_file()}
    write_json(output/'shader_manifest.json', shader_manifest)
    report = dict(schema='cpu_page_fill_batch_gui_v1', status='failed', acceptance_complete=False,
                  performance_qualified=False, micro_only=args.micro_only, started_utc=utc_now(), case={},
                  source_sha256=manifest_digest(frozen), shader_sha256=manifest_digest(shader_manifest),
                  executable_sha256=sha256(executable), slicer_sha256=sha256(executable.with_name('CrealityPrint_Slicer.dll')),
                  asset_sha256=original.ASSET_SHA)
    write_json(output/'report.json', report)
    coexist = read_process_metadata(args.coexist_with_pid) if args.coexist_with_pid else None
    app = None
    with gpu_exclusive():
        report['external_before'] = verify_gui_policy(coexist)
        try:
            app = original.CpuPageApplication(executable, output/'app', report['case'])
            loaded = app.request('trigger_load_project2', dict(file=str(original.PROJECT), discard_preset_changes=True), timeout=180)
            require(loaded['payload']['status'] == 'loaded', 'original project import failed')
            exercise(app, shaders, output, report, args.micro_only)
            report['status'] = 'passed_targeted_gui'
        except Exception as error:
            report['error'], report['traceback'] = str(error), traceback.format_exc()
        finally:
            write_json(output/'report.json', report)
            if app is not None:
                try:
                    if app.process is not None and app.process.poll() is None and app.channel is not None:
                        if app.state().get('paint_on'):
                            if app.state()['painter']['failed']:
                                app.op('undo')
                                app.settled(paint=True, timeout=120)
                            app.op('gizmo', target='none')
                            app.settled(paint=False, logical_closed=True, timeout=180)
                    app.close()
                    evidence = profile_evidence(output/'app/paint.profile.log')
                    report['profile_evidence'] = evidence
                    multis = [v for v in evidence['fill_seals'] if int(v['samples']) >= 2]
                    singles = [v for v in evidence['fill_seals'] if int(v['samples']) == 1]
                    require(len(multis) >= (1 if args.micro_only else 4) and
                            (args.micro_only or len(singles) == 2),
                            'actual production Fill did not retain all multi-sample gestures and independent single references')
                    require(not evidence['paused'] and not evidence['rejected'] and
                            evidence['exact_selector_prepares'] == 0,
                            'batch returned to a rejected/paused/legacy-selector path')
                except Exception as error:
                    report['cleanup_error'] = str(error); report['status'] = 'failed'
            try:
                report['external_after'] = verify_gui_policy(coexist)
                report['changed_inputs'] = changed_inputs(frozen, source_manifest(ROOT))
                require(not report['changed_inputs'] and sha256(executable) == report['executable_sha256'] and
                        sha256(executable.with_name('CrealityPrint_Slicer.dll')) == report['slicer_sha256'],
                        'source or executable changed during batch regression')
            except Exception as error:
                report['source_identity_error'] = str(error); report['status'] = 'failed'
            report['finished_utc'] = utc_now(); write_json(output/'report.json', report)
    print(json.dumps({k: report.get(k) for k in ('status', 'error', 'cleanup_error')}))
    return 0 if report['status'] == 'passed_targeted_gui' else 1


if __name__ == '__main__':
    raise SystemExit(main())
