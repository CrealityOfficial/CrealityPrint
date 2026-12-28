"""Real wx Triangle regression through the default production Page route."""
from __future__ import annotations

import argparse
import json
import math
from pathlib import Path
import re
import time
import traceback

import production_fill_gui as common
from cpu_page_fill_batch_gui import page_value
from cpu_page_large_parent_gui import click_item, hide_and_capture, paint
from cpu_page_lifecycle_gui import enter_tool, deferred_selectors
from cpu_page_predicate_gui import stationary_input
from page_fill_live_observation import LiveFillObservation
from page_fill_upload_metrics import parse_commit_window
from gui_assertions import capture
from gui_gate import require, verify_notifications
from gate_support import changed_inputs, gpu_exclusive, manifest_digest, sha256, source_manifest, utc_now, write_json
from run_native_component import read_process_metadata, verify_gui_policy

ROOT = common.ROOT


def validate_triangle_ready(value, *, facets=8461756, newer_than=None):
    common.validate_ready(value, newer_than=newer_than)
    require(value.get('selection_mode') == 'triangle' and value['selected'] == 1 and value['edges'] == 3,
            'Triangle must draw exactly one physical leaf and three edges')
    require(type(facets) is int and 0 <= value['facet'] < facets, 'Triangle hit is outside the actual source mesh')
    require(all(type(value.get(key)) is int and value[key] == 0 for key in
                ('cache_builds', 'cache_queries', 'cache_bytes')),
            'Triangle unexpectedly built or queried a connected-component cache')
    return value


def validate_triangle_profile(text, pid):
    records = []
    for line in text.splitlines():
        fields = dict(re.findall(r'\b(\w+)=([^\s]+)', line))
        if fields.get('pid') != str(pid):
            continue
        require(fields.get('phase') not in ('gpu_paint_fill_exact_prepare',
            'gpu_paint_hierarchy_legacy_selector_preflight', 'gpu_paint_test_page_fill'),
            'default Triangle used a legacy selector or experimental route: '+line)
        require(not (fields.get('phase') == 'gpu_paint_queue' and fields.get('result') == 'paused'),
                'Triangle paused the paint queue: '+line)
        require(not (fields.get('phase') == 'gpu_paint_page_fill' and fields.get('result') == 'rejected'),
                'production Page query rejected: '+line)
        records.append(fields)
    return records


def validate_wheel_reply(reply, pid, point, rotation):
    value = reply.get('mouse_dispatch', {})
    expected = dict(schema='native_wx_mouse_dispatch_v1', clock='steady_clock_us', native_pid=pid,
        event='wheel', x=point[0], y=point[1], rotation=rotation, delta=120,
        wheel_axis='vertical', alt=True, control=False, shift=False, owned=True, owned_event=True)
    require(rotation in (-120, 120) and all(type(value.get(k)) is type(v) and value[k] == v
            for k, v in expected.items()), 'Triangle Alt wheel is not the actual owned native input')
    require(type(value.get('started_us')) is int and type(value.get('finished_us')) is int and
            0 <= value['started_us'] <= value['finished_us'], 'invalid actual wheel clock')
    before, after = value.get('fill_parameters_before', {}), value.get('fill_parameters_after', {})
    require(before.get('mode') == after.get('mode') == 'triangle' and all(
            type(parameters.get(k)) in (int, float) and math.isfinite(parameters[k])
            for parameters in (before, after) for k in ('clip_ratio', 'angle_degrees')),
            'Triangle wheel parameters unavailable')
    wanted = min(1., max(0., before['clip_ratio'] + (.01 if rotation > 0 else -.01)))
    require(abs(after['clip_ratio']-wanted) <= 1e-6 and after['angle_degrees'] == before['angle_degrees'],
            'Triangle Alt wheel changed the wrong parameter or step')
    require(all(reply.get('activity', {}).get('painter', {}).get(k) == v for k, v in after.items()),
            'actual wheel result differs from live painter parameters')
    return value


def triangle_commit_evidence(text, pid, after_seq, *, target, minimum_samples=1, minimum_selected=1):
    rows = validate_triangle_profile(text, pid)
    accepted = [r for r in rows if r.get('phase') == 'gpu_paint_region_queue' and
                r.get('result') == 'accepted' and r.get('operation') == '4' and int(r.get('seq', 0)) > after_seq]
    require(len(accepted) == 1, 'one actual Triangle gesture/queue is required')
    queue = int(accepted[0]['queue_id'])
    metrics = parse_commit_window(text, queue_id=queue, native_pid=pid)
    sealed = [r for r in rows if r.get('phase') == 'gpu_paint_queue' and
              r.get('result') == 'sealed' and r.get('queue_id') == str(queue)]
    resolved = [r for r in rows if r.get('phase') == 'gpu_paint_page_fill' and
                r.get('result') == 'ready' and r.get('queue_id') == str(queue)]
    require(len(sealed) == len(resolved) == 1, 'Triangle has no unique seal and production resolver receipt')
    seal, receipt = sealed[0], resolved[0]
    committed = next(r for r in rows if r.get('phase') == 'gpu_paint_queue' and
        r.get('result') == 'committed' and r.get('queue_id') == str(queue))
    accepted_row = accepted[0]
    require(rows.index(accepted_row) < rows.index(seal) < rows.index(receipt) < rows.index(committed) and
            accepted_row.get('clock') == receipt.get('clock') == 'steady_us' and
            int(accepted_row.get('seq', 0)) < metrics['sealed_seq'] < int(receipt.get('seq', 0)) < metrics['committed_seq'] and
            0 <= int(accepted_row.get('ts_us', -1)) <= metrics['sealed_us'] <= int(receipt.get('ts_us', -1)) <= metrics['committed_us'],
            'Triangle receipt lies outside its actual native input/commit order or clock')
    require(int(seal.get('target', -1)) == target and int(seal.get('samples', 0)) >= minimum_samples,
            'actual Triangle target or retained sample count differs')
    require(receipt.get('mode') == 'triangle' and receipt.get('selector_materialized') == '0' and
            int(receipt.get('input_samples', 0)) == int(seal['samples']) and
            int(receipt.get('queries', 0)) > 0 and int(receipt.get('selected', 0)) >= minimum_selected and
            0 < int(receipt.get('host_peak_bytes', 0)) <= 128*1024*1024,
            'Triangle did not resolve its actual frozen samples through the bounded production Page route')
    return dict(native_commit=metrics, resolver_receipt=receipt, sealed=seal)


def ready(app, point, facets, *, newer_than=None, move=True, allow_miss=False):
    if move:
        app.op('mouse', event='move', x=point[0], y=point[1], owned=True, observation='activity')
    deadline = min(app.deadline, time.monotonic()+35)
    while time.monotonic() < deadline:
        response = app.op('render', observation='activity')
        verify_notifications(response['activity'])
        require(not response['activity']['painter']['failed'], 'Triangle hover paused painting')
        value = common.observation(app)
        require(value['state'] != 'rejected' and not value.get('error'), 'Triangle hover rejected: '+str(value))
        if value['state'] == 'ready':
            validate_triangle_ready(value, facets=facets, newer_than=newer_than)
            # Activity deliberately omits selectors and full Page checksums.
            # Keep the expensive checkpoint outside the polling/draw interval.
            deferred_selectors(app.state())
            return value
        if allow_miss and value['state'] == 'inactive' and value.get('mesh') == -1:
            require(value.get('selected') == value.get('edges') == 0, 'clipped Triangle retained a stale leaf')
            if common.contour_retired(value):
                deferred_selectors(app.state())
                return value
        time.sleep(.02)
    raise RuntimeError('Triangle did not produce a current physical-leaf contour')


def profile_text(app):
    return (app.directory/'paint.profile.log').read_text(encoding='utf-8', errors='replace')


def gesture(app, live, report, label, points, source, *, target, shift=False):
    rows = validate_triangle_profile(profile_text(app), app.process.pid)
    before_seq = max((int(r.get('seq', 0)) for r in rows), default=0)
    began, request = time.monotonic(), f'r{app.sequence+1:05d}'
    x, y = points[0]
    live.op(app, 'mouse', event='move', x=x, y=y, owned=True)
    try:
        live.op(app, 'mouse', event='left_down', x=x, y=y, shift=shift, owned=True)
        live.op(app, 'render')
        for x, y in points[1:]:
            live.op(app, 'mouse', event='drag', x=x, y=y, left=True, shift=shift, owned=True)
            live.op(app, 'render')
    finally:
        live.op(app, 'mouse', event='left_up', x=x, y=y, shift=shift, owned=True)
    after = live.wait_settled(app, report, label, seconds=90, began=began, start_request_id=request)
    deferred_selectors(after)
    require(page_value(after) != source, 'actual Triangle gesture did not change complete Page data: '+label)
    evidence = triangle_commit_evidence(profile_text(app), app.process.pid, before_seq, target=target,
        minimum_samples=2 if len(points) > 1 else 1, minimum_selected=2 if len(points) > 1 else 1)
    report.setdefault('gestures', {})[label] = dict(evidence, points=points, shift=shift,
        complete_page=page_value(after), live_timing=report['live_ready_fences'][label], performance_qualified=False)
    return after


def history_pair(app, live, report, label, before, after):
    live.op(app, 'undo')
    undone = live.wait_settled(app, report, label+'_undo')
    deferred_selectors(undone)
    require(page_value(undone) == before, 'one Undo did not restore the complete pre-gesture Page: '+label)
    live.op(app, 'redo')
    redone = live.wait_settled(app, report, label+'_redo')
    deferred_selectors(redone)
    require(page_value(redone) == after, 'one Redo did not restore the complete post-gesture Page: '+label)
    report.setdefault('history', {})[label] = dict(undo_complete_page_equal=True, redo_complete_page_equal=True)


def alt_clip(app, output, report, point, facets):
    source = page_value(app.state())
    _, base_image, base_depth = hide_and_capture(app, output/'clip-zero')
    baseline = ready(app, point, facets)
    events, probes = [], []
    previous = baseline
    changed = 0
    for batch in range(10):
        for _ in range(5):
            response = app.op('mouse', event='wheel', x=point[0], y=point[1], rotation=120,
                delta=120, alt=True, owned=True, observation='activity')
            events.append(validate_wheel_reply(response, app.process.pid, point, 120))
            stationary_input(response['activity'], dict(x=point[0], y=point[1]))
            app.op('render', observation='activity')
        clipped = ready(app, point, facets, newer_than=previous, move=False, allow_miss=True)
        shot, _, depth = capture(app, output/f'clip-{batch:02d}')
        changed = common.changed_model_depth(base_depth, depth, base_image.size)
        probes.append(dict(hover=clipped, snapshot=shot, changed_model_depth_pixels=changed))
        previous = clipped
        if changed >= 30:
            break
    require(changed >= 30, 'stationary Alt wheel did not clip actual model depth within 50 notches')
    for _ in events:
        response = app.op('mouse', event='wheel', x=point[0], y=point[1], rotation=-120,
            delta=120, alt=True, owned=True, observation='activity')
        restored = validate_wheel_reply(response, app.process.pid, point, -120)
        stationary_input(response['activity'], dict(x=point[0], y=point[1]))
        app.op('render', observation='activity')
    require(abs(restored['fill_parameters_after']['clip_ratio']) <= 1e-6, 'reverse wheel did not restore zero clip')
    recovered = ready(app, point, facets, newer_than=previous, move=False)
    require(recovered['facet'] == baseline['facet'] and recovered['commit_revision'] == baseline['commit_revision'],
            'zero clip failed to repick the original physical source facet')
    require(page_value(app.state()) == source, 'read-only Triangle clipping changed complete Page data')
    report['alt_clip'] = dict(baseline=baseline, dispatches=events, probes=probes, recovered=recovered,
        mouse_moved_during_wheel=False, read_only_complete_page_equal=True, actual_depth_changed=True,
        independent_clipped_membership_oracle=False)


def exercise(app, output, report):
    live = LiveFillObservation('activity', verify_notifications=verify_notifications)
    app.op('select_all')
    loaded = app.settled(paint=False, timeout=180)
    require(len(loaded['volumes']) == 1 and loaded['volumes'][0]['source_facets'] == 8461756 and
            not loaded['volumes'][0]['annotation_empty'], 'original painted model differs')
    facets = loaded['volumes'][0]['source_facets']
    initial = enter_tool(app); deferred_selectors(initial)
    report['first_entry'] = common.observation(app)
    click_item(app, 'tool.triangle'); click_item(app, 'palette.2')
    before = app.state(); deferred_selectors(before)
    _, image, depth = hide_and_capture(app, output/'before-hover')
    pixel = common.visible_orange_seed(image, depth, interior_radius=8)
    point = common.original.to_client(pixel, app.op('state', observation='activity')['activity'], image)
    report['seed'] = dict(pixel=pixel, client=point)
    selected = ready(app, point, facets)
    report['first_hover'] = selected
    report['first_hover_snapshot'] = capture(app, output/'first-hover')[0]
    require(page_value(app.state()) == page_value(before), 'Triangle hover changed complete Page data')
    clicked = gesture(app, live, report, 'triangle_click', [point], page_value(before), target=2)
    history_pair(app, live, report, 'triangle_click', page_value(before), page_value(clicked))

    click_item(app, 'palette.3')
    path = [(point[0]+offset, point[1]) for offset in (0, 4, 8, 12)]
    path_hits = [ready(app, p, facets) for p in path]
    require(len({v['facet'] for v in path_hits}) > 1, 'drag fixture did not cross actual source facets')
    report['drag_preflight'] = path_hits
    dragged = gesture(app, live, report, 'triangle_drag', path, page_value(clicked), target=3)
    history_pair(app, live, report, 'triangle_drag', page_value(clicked), page_value(dragged))
    erased = gesture(app, live, report, 'triangle_shift_erase', [point], page_value(dragged), target=0, shift=True)
    history_pair(app, live, report, 'triangle_shift_erase', page_value(dragged), page_value(erased))

    transitions = report['tool_transitions'] = []
    for tool in ('tool.fill', 'tool.circle', 'tool.triangle'):
        click_item(app, tool)
        if tool == 'tool.fill':
            click_item(app, 'fill.same_color')
            hover = common.ready(app, point)
            require(hover.get('selection_mode') == 'connected', 'Fill did not use its production connected mode')
        elif tool == 'tool.circle':
            hover = common.wait_contour_retired(app)
        else:
            hover = ready(app, point, facets)
        state = app.state(); deferred_selectors(state)
        require(page_value(state) == page_value(erased), 'tool switch changed complete Page data')
        transitions.append(dict(tool=tool, hover=hover, read_only_complete_page_equal=True))
    before_brush = ready(app, point, facets)
    brushed = paint(app, live, report, point, 'version_changing_brush', 4, large=False)
    deferred_selectors(brushed)
    require(page_value(brushed) != page_value(erased), 'actual brush did not change Page version')
    click_item(app, 'tool.triangle')
    report['after_brush_hover'] = ready(app, point, facets)
    require(report['after_brush_hover']['commit_revision'] > before_brush['commit_revision'],
            'Triangle retained its pre-brush source version')
    alt_clip(app, output, report, point, facets)

    stable = page_value(app.state())
    app.op('gizmo', target='none'); app.settled(paint=False, logical_closed=True, timeout=180)
    report['after_exit'] = common.observation(app)
    require(report['after_exit']['state'] == 'inactive', 'exit retained a Triangle hover')
    reentered = enter_tool(app); deferred_selectors(reentered)
    click_item(app, 'tool.triangle')
    report['reentry_hover'] = ready(app, point, facets)
    require(page_value(app.state()) == stable, 'exit/reentry changed complete Page semantics')
    validate_triangle_profile(profile_text(app), app.process.pid)
    report.update(lifecycle_complete=True, behavior_complete=True,
        profile_evidence=dict(legacy_selector_prepares=0, paused=0, experimental_route=False),
        pixel_correctness_qualified=False, physical_leaf_oracle_scope='separate production native regressions')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--application', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--coexist-with-pid', type=int)
    args = parser.parse_args()
    output, executable = args.output.resolve(), args.application.resolve()
    project = common.original.PROJECT
    require(output.is_relative_to(ROOT/'out') and not output.exists(), 'fresh owned output required')
    require(sha256(project) == common.original.ASSET_SHA, 'original painted asset changed')
    output.mkdir(parents=True)
    frozen = source_manifest(ROOT)
    shaders = common.bind_runtime_shaders(executable, ROOT/'resources/shaders')
    binaries = common.runtime_binary_manifest(executable)
    write_json(output/'source_manifest.json', frozen); write_json(output/'shader_manifest.json', shaders)
    report = dict(schema='production_triangle_page_gui_v1', status='failed', acceptance_complete=False,
        performance_qualified=False, started_utc=utc_now(), case=dict(id='production_triangle_page', requires_gpu_lifetime_evidence=True),
        source_sha256=manifest_digest(frozen), shader_sha256=manifest_digest(shaders),
        executable_sha256=sha256(executable), slicer_sha256=sha256(executable.with_name('CrealityPrint_Slicer.dll')),
        asset_sha256=common.original.ASSET_SHA, runtime_binaries=binaries,
        default_route=True, arm_commands_allowed=False)
    coexist = read_process_metadata(args.coexist_with_pid) if args.coexist_with_pid else None
    app = None
    with gpu_exclusive():
        report['external_before'] = verify_gui_policy(coexist)
        try:
            app = common.ProductionApplication.__new__(common.ProductionApplication)
            app.__init__(executable, output/'app', report['case'])
            loaded = app.request('trigger_load_project2', dict(file=str(project), discard_preset_changes=True), timeout=180)
            require(loaded['payload']['status'] == 'loaded', 'original project import failed')
            exercise(app, output, report)
            report['status'] = 'passed_targeted_gui'
        except Exception as error:
            report['error'], report['traceback'] = str(error), traceback.format_exc()
        finally:
            write_json(output/'report.json', report)
            if app is not None:
                app.closing = True
                try:
                    if app.process is not None and app.process.poll() is None and app.channel is not None:
                        state = app.state()
                        if state.get('paint_on'):
                            if state['painter']['failed']:
                                app.op('undo'); app.settled(paint=True, timeout=120)
                            app.op('gizmo', target='none'); app.settled(paint=False, logical_closed=True, timeout=180)
                except Exception as error:
                    report['cleanup_error'] = str(error); report['status'] = 'failed'
                finally:
                    try:
                        app.close()
                    except Exception as error:
                        report['close_error'] = str(error); report['status'] = 'failed'
            try:
                report['external_after'] = verify_gui_policy(coexist)
                report['changed_inputs'] = changed_inputs(frozen, source_manifest(ROOT))
                current_shaders = common.bind_runtime_shaders(executable, ROOT/'resources/shaders')
                common.runtime_binary_manifest(executable, expected=binaries)
                require(not report['changed_inputs'] and shaders == current_shaders and
                        sha256(project) == report['asset_sha256'] and
                        sha256(executable) == report['executable_sha256'] and
                        sha256(executable.with_name('CrealityPrint_Slicer.dll')) == report['slicer_sha256'],
                        'source/asset/executable/shader changed during Triangle GUI test')
            except Exception as error:
                report['identity_error'] = str(error); report['status'] = 'failed'
            report['finished_utc'] = utc_now(); write_json(output/'report.json', report)
    print(json.dumps({k:report.get(k) for k in ('status', 'error', 'cleanup_error')}))
    return 0 if report['status'] == 'passed_targeted_gui' else 1


if __name__ == '__main__':
    raise SystemExit(main())
