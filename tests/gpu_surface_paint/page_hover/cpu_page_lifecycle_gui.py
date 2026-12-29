"""Owned GUI lifecycle regression for the opt-in CPU Page fill route."""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import shutil
import sys
import time

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
sys.path.insert(0, str(HERE.parent / 'verification'))
import cpu_page_gui as original
from gui_gate import identity, require, verify_notifications
from gui_assertions import capture, hover_state, unchanged_paint, visible_contour
from gate_support import (changed_inputs, gpu_exclusive, manifest_digest, sha256,
                          source_manifest, utc_now, write_json)
from page_fill_live_observation import LiveFillObservation
from run_native_component import read_process_metadata, verify_gui_policy


def arm(app, shaders):
    return app.op('page_hover', action='arm', engine='cpu_page', predicates=True,
                  reuse=True, page_fill=True, parent_page_reuse=True,
                  persistent_session=True, directory=str(shaders),
                  observation='activity')['page_hover']


def enter_tool(app):
    # Entry preparation is outside hover timing and can exceed the ordinary
    # small-model Application.enter() timeout on this original large project.
    app.op('select_all')
    app.op('render')
    app.op('gizmo', target='paint')
    app.op('view', direction='front', fit='selection')
    app.settled(paint=True, timeout=240)
    app.op('render')
    return app.state()


def click_item(app, item):
    # Settlement can finish after this frame's disabled UI was recorded.
    app.op('render', observation='activity')
    app.click(item)


def lifecycle(state, *, attached, strict=True):
    require(state.get('armed') is True,
            'CPU Page route lost its opt-in across a real tool lifecycle: '+str(state))
    value = state.get('lifecycle')
    if not strict and value is None:
        return None
    require(isinstance(value, dict) and value.get('persistent') is True and
            value.get('attached') is attached and not value.get('error') and
            all(type(value.get(key)) is int and value[key] >= 0
                for key in ('attachments', 'releases')),
            'persistent Page lifecycle evidence differs: '+str(value))
    if not attached:
        require(state.get('state') == 'detached', 'detached session retained a live request')
    return value


def deferred_selectors(state):
    selectors = state['painter']['selectors']
    require(selectors and all(value.get('source_geometry_deferred') is True and
                              value.get('paint_state_deferred') is True
                              for value in selectors),
            'tool lifecycle expanded the full production CPU selector: '+str(selectors))


def released_runtime(app):
    deadline = time.monotonic()+15
    while True:
        app.op('page_hover', action='collect_block_retirement', observation='activity')
        value = hover_state(app)
        released = value.get('release', {})
        if all(released.get(key) is True for key in
               ('owned_buffers_deleted', 'owned_programs_deleted', 'owned_vao_deleted')):
            break
        require(time.monotonic() < deadline, 'released Page runtime retained GPU objects')
        time.sleep(.01)
    closed = released.get('cpu_session', {})
    require(closed.get('session_closed') is True and closed.get('session_valid') is True and
            all(type(closed.get(key)) is int and closed[key] == 0 for key in
                ('session_live_bytes', 'session_live_leases', 'cache_bytes')),
            'released Page runtime retained its session, leases or cached source')
    lifecycle(value, attached=False)
    return value


def ready(app, x, y, material):
    app.op('mouse', event='move', x=x, y=y, owned=True, observation='activity')
    value = original.wait_ready(app)
    lifecycle(value, attached=True)
    require(value.get('engine') == 'cpu_page' and value.get('source_current') is True and
            value.get('seed_state') == material and value.get('selected', 0) > 0 and
            value.get('processed') == value['selected'] and value.get('edges', 0) > 0 and
            value.get('drawn_edges') == value['edges'] and value.get('gpu_errors') == 0 and
            value.get('current_request') == value.get('request') and
            value.get('host_peak_bytes', 1 << 60) <= 128*1024*1024,
            'incomplete/stale CPU Page hover after lifecycle transition: '+str(value))
    deferred_selectors(app.state())
    return value


def exercise(app, shaders, output, report, *, release_only=False):
    app.op('select_all')
    loaded = app.settled(paint=False, timeout=180)
    require(len(loaded['volumes']) == 1 and loaded['volumes'][0]['source_facets'] == 8461756 and
            not loaded['volumes'][0]['annotation_empty'], 'original painted asset differs')
    # Arm before the very first entry: no initial frame may prewarm a legacy selector.
    armed = arm(app, shaders)
    report['armed_before_first_entry'] = armed
    # Arm owns a runtime before it owns a painter; release detaches that runtime.
    lifecycle(armed, attached=True, strict=not release_only)
    initial = enter_tool(app)
    deferred_selectors(initial)
    entered = hover_state(app)
    first_lifecycle = lifecycle(entered, attached=True, strict=not release_only)
    report['first_entry'] = entered
    click_item(app, 'tool.fill')
    click_item(app, 'fill.same_color')
    deferred_selectors(app.state())

    if release_only:
        # This mode also runs against the pre-fix binary: missing new metadata is
        # tolerated until the actual failing production exit destroys the opt-in.
        app.op('gizmo', target='none')
        app.settled(paint=False, logical_closed=True, timeout=180)
        detached = hover_state(app)
        report['after_first_exit'] = detached
        lifecycle(detached, attached=False, strict=False)
        report['release_regression_passed'] = True
        return

    app.op('mouse', event='move', x=0, y=0, owned=True, observation='activity')
    _, baseline, baseline_depth = capture(app, output/'before-hover')
    members = original.read_reference(original.REFERENCE/'members.jsonl')
    pixel = original.project_seed(app, members, baseline, baseline_depth, output)
    activity = app.op('state', observation='activity')['activity']
    x, y = original.to_client(pixel, activity, baseline)
    report['point'] = dict(x=x, y=y, source=pixel)
    first = ready(app, x, y, 4)
    report['first_hover'] = first
    _, highlighted, highlighted_depth = capture(app, output/'first-hover')
    report['first_visible_contour'] = visible_contour(
        baseline, highlighted, baseline_depth, highlighted_depth, 'orange')
    exported = app.op('page_hover', action='export', directory=str(output/'first-export'),
                      request=first['request'], observation='activity')['page_hover']
    reference = dict(complete=True, members_path=str(original.REFERENCE/'members.jsonl'),
                     boundary_path=str(original.REFERENCE/'boundary.jsonl'))
    report['first_complete_oracle'] = original.check_export(
        exported, first, output/'first-export', reference)

    report['tool_roundtrips'] = []
    for index in range(2):
        before = app.state()
        click_item(app, 'tool.sphere')
        hidden = hover_state(app)
        require(not hidden.get('ready'), 'old fill outline survived a brush tool switch')
        click_item(app, 'tool.fill')
        click_item(app, 'fill.same_color')
        value = ready(app, x, y, 4)
        after = app.state()
        unchanged_paint(before, after)
        require(value['source_commit_revision'] == first['source_commit_revision'],
                'read-only tool switching changed the Page version')
        report['tool_roundtrips'].append(dict(index=index, hidden=hidden, hover=value))

    stable_identity = identity(app.state())
    app.op('gizmo', target='none')
    closed = app.settled(paint=False, logical_closed=True, timeout=180)
    detached = hover_state(app)
    report['after_first_exit'] = detached
    released_lifecycle = lifecycle(detached, attached=False)
    require(released_lifecycle['releases'] > first_lifecycle['releases'],
            'normal tool exit did not release the attached runtime')
    report['released_runtime'] = released_runtime(app)
    enter_tool(app)  # Deliberately no arm/rearm command after exit.
    click_item(app, 'tool.fill')
    click_item(app, 'fill.same_color')
    reentered = ready(app, x, y, 4)
    report['reentered_hover'] = reentered
    require(reentered['lifecycle']['attachments'] > first_lifecycle['attachments'],
            'tool reentry reused a released runtime instead of attaching anew')
    require(identity(app.state()) == stable_identity, 'reentry changed the saved Page semantics')

    # A real GPU brush writes a new Page version; the old session must not serve
    # the old orange result at this same physical mouse position.
    live = LiveFillObservation('activity', verify_notifications=verify_notifications)
    click_item(app, 'palette.3')
    click_item(app, 'tool.sphere')
    live.op(app, 'mouse', event='move', x=x, y=y, owned=True)
    live.op(app, 'mouse', event='left_down', x=x, y=y, owned=True)
    live.op(app, 'render')
    for dx in (1, 2, 3):
        live.op(app, 'mouse', event='drag', x=x+dx, y=y, left=True, owned=True)
        live.op(app, 'render')
    live.op(app, 'mouse', event='left_up', x=x+3, y=y, owned=True)
    brushed = live.wait_settled(app, report, 'after_brush')
    require(identity(brushed) != stable_identity, 'real brush did not change Page semantics')
    click_item(app, 'palette.4')
    click_item(app, 'tool.fill')
    click_item(app, 'fill.same_color')
    brush_hover = ready(app, x, y, 3)
    report['hover_new_page_version'] = brush_hover
    require(brush_hover['source_commit_revision'] != reentered['source_commit_revision'],
            'brush hover retained the old source Page version')

    before_identity = identity(brushed)
    live.op(app, 'mouse', event='left_down', x=x, y=y, owned=True)
    live.op(app, 'render')
    live.op(app, 'mouse', event='left_up', x=x, y=y, owned=True)
    filled = live.wait_settled(app, report, 'after_fill')
    filled_identity = identity(filled)
    require(filled_identity != before_identity, 'actual fill did not change Page semantics')
    after_fill = ready(app, x, y, 4)
    report['hover_after_fill'] = after_fill
    resolved = after_fill['page_fill']
    require(resolved.get('completed') == 1 and resolved.get('selected') == brush_hover['selected'] and
            not resolved.get('live_query') and resolved.get('selector_materialized') is False and
            resolved['host_peak_bytes'] <= resolved['host_limit_bytes'],
            'real click bypassed the bounded CPU Page fill resolver')
    live.op(app, 'undo')
    undone = live.wait_settled(app, report, 'after_undo')
    require(identity(undone) == before_identity, 'Undo did not restore the complete pre-fill Page')
    report['hover_after_undo'] = ready(app, x, y, 3)
    live.op(app, 'redo')
    redone = live.wait_settled(app, report, 'after_redo')
    require(identity(redone) == filled_identity, 'Redo did not restore the complete post-fill Page')
    report['hover_after_redo'] = ready(app, x, y, 4)
    report['actual_commit_undo_redo_passed'] = True

    # Leave fill before disarming, so this control never requests legacy prewarm.
    click_item(app, 'tool.sphere')
    disarmed = app.op('page_hover', action='disarm', observation='activity')['page_hover']
    require(disarmed.get('armed') is False, 'explicit disarm retained the persistent route')
    ordinary = app.op('page_hover', action='arm', engine='cpu_page', predicates=True,
                      reuse=True, page_fill=True, directory=str(shaders),
                      observation='activity')['page_hover']
    require(ordinary['lifecycle']['persistent'] is False, 'ordinary arm inherited persistent settings')
    app.op('gizmo', target='none')
    app.settled(paint=False, logical_closed=True, timeout=180)
    ordinary_exit = hover_state(app)
    require(ordinary_exit.get('armed') is False, 'ordinary arm changed its default exit semantics')
    report['disarm_and_default_exit'] = dict(disarm=disarmed, ordinary_arm=ordinary,
                                           ordinary_exit=ordinary_exit)


def profile_evidence(path):
    found = dict(exact_selector_prepares=0, paused_queues=0, page_fill_ready=0)
    with path.open(encoding='utf-8', errors='replace') as stream:
        for line in stream:
            found['exact_selector_prepares'] += 'phase=gpu_paint_fill_exact_prepare' in line
            found['paused_queues'] += 'phase=gpu_paint_queue result=paused' in line
            found['page_fill_ready'] += 'phase=gpu_paint_test_page_fill result=ready' in line
    require(found['exact_selector_prepares'] == 0, 'lifecycle returned to full exact selector preparation')
    require(found['paused_queues'] == 0, 'actual production paint queue paused')
    return found


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--application', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--release-regression-only', action='store_true',
                        help='minimal pre-fix reproduction; does not qualify all lifecycle scenarios')
    parser.add_argument('--coexist-with-pid', type=int)
    args = parser.parse_args()
    output, executable = args.output.resolve(), args.application.resolve()
    require(output.is_relative_to(ROOT/'out') and not output.exists(), 'fresh owned output required')
    require(sha256(original.PROJECT) == original.ASSET_SHA, 'original asset differs')
    output.mkdir(parents=True)
    shaders = output/'shaders'; shaders.mkdir()
    shutil.copy2(HERE/'resident_contour.vs', shaders/'resident_contour.vs')
    report = dict(schema='gpu_fill_cpu_page_lifecycle_gui_v1', status='failed',
                  acceptance_complete=False, performance_qualified=False,
                  release_regression_only=args.release_regression_only,
                  started_utc=utc_now(), case={}, asset_sha256=original.ASSET_SHA,
                  executable_sha256=sha256(executable),
                  slicer_sha256=sha256(executable.with_name('CrealityPrint_Slicer.dll')))
    frozen = source_manifest(ROOT)
    write_json(output/'source_manifest.json', frozen)
    report['source_sha256'] = manifest_digest(frozen)
    shader_manifest = {str(path.relative_to(ROOT)): sha256(path)
                       for path in sorted((ROOT/'resources/shaders').rglob('*')) if path.is_file()}
    write_json(output/'shader_manifest.json', shader_manifest)
    report['shader_sha256'] = manifest_digest(shader_manifest)
    coexist = read_process_metadata(args.coexist_with_pid) if args.coexist_with_pid else None
    app = None
    with gpu_exclusive():
        report['external_before'] = verify_gui_policy(coexist)
        try:
            app = original.CpuPageApplication.__new__(original.CpuPageApplication)
            app.__init__(executable, output/'app', report['case'])
            loaded = app.request('trigger_load_project2',
                                 dict(file=str(original.PROJECT), discard_preset_changes=True), timeout=180)
            require(loaded['payload']['status'] == 'loaded', 'original import failed')
            exercise(app, shaders, output, report, release_only=args.release_regression_only)
            report['status'] = 'passed_targeted_gui'
        except Exception as error:
            report['error'] = str(error)
        finally:
            write_json(output/'report.json', report)
            if app is not None:
                try:
                    # Close through the still-enabled route before Application.close
                    # explicitly disarms it; otherwise cleanup itself prewarms fill.
                    if app.state().get('paint_on'):
                        app.op('gizmo', target='none')
                        app.settled(paint=False, logical_closed=True, timeout=180)
                    app.close()
                    report['profile_evidence'] = profile_evidence(output/'app/paint.profile.log')
                    if not args.release_regression_only and report.get('actual_commit_undo_redo_passed'):
                        require(report['profile_evidence']['page_fill_ready'] > 0,
                                'no actual Page resolver commit was observed')
                except Exception as error:
                    report['cleanup_error'] = str(error)
                    report['status'] = 'failed'
            try:
                report['external_after'] = verify_gui_policy(coexist)
                report['changed_inputs'] = changed_inputs(frozen, source_manifest(ROOT))
                require(not report['changed_inputs'] and sha256(executable) == report['executable_sha256'] and
                        sha256(executable.with_name('CrealityPrint_Slicer.dll')) == report['slicer_sha256'],
                        'source or executable changed during lifecycle regression')
            except Exception as error:
                report['source_identity_error'] = str(error)
                report['status'] = 'failed'
            report['finished_utc'] = utc_now()
            write_json(output/'report.json', report)
    print(json.dumps({key: report.get(key) for key in ('status', 'error', 'cleanup_error')}))
    return 0 if report['status'] == 'passed_targeted_gui' else 1


if __name__ == '__main__':
    raise SystemExit(main())
