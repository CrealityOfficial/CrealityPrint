"""Original painted large-model drag/hover/click/Undo regression (test opt-in)."""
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
from gui_gate import require, identity, verify_notifications
from gui_assertions import capture, hover_state
from gate_support import gpu_exclusive, sha256, utc_now, write_json, source_manifest, manifest_digest, changed_inputs
from run_native_component import read_process_metadata, verify_gui_policy
from page_fill_upload_metrics import parse_commit_window, require_reduced_upload_work
from page_fill_live_observation import LiveFillObservation
from page_fill_observation_metrics import parse_observation_window


def hover(app, x, y, material):
    app.op('mouse', event='move', x=x, y=y, owned=True, observation='activity')
    state = original.wait_ready(app)
    require(state['seed_state'] == material and state['processed'] == state['selected'] and
            state['drawn_edges'] == state['edges'] and state['source_current'],
            'complete current Page hover material differs')
    return state


def exercise(app, shaders, output, report, page_fill, parent_reuse=False,live_mode='activity',require_retirement_wait=False):
    live=LiveFillObservation(live_mode,verify_notifications=verify_notifications)
    app.op('select_all')
    loaded = app.settled(paint=False, timeout=180)
    require(len(loaded['volumes']) == 1 and loaded['volumes'][0]['source_facets'] == 8461756 and
            not loaded['volumes'][0]['annotation_empty'], 'original painted model differs')
    app.enter()
    armed = app.op('page_hover', action='arm', engine='cpu_page', predicates=True, reuse=True,
                   page_fill=page_fill, parent_page_reuse=parent_reuse,
                   directory=str(shaders), observation='activity')['page_hover']
    if page_fill:
        require(armed.get('page_fill_enabled') is True, 'test Page fill resolver was not armed')
    if parent_reuse:
        require(armed.get('parent_page_reuse_enabled') is True, 'test parent Page reuse was not armed')
    app.op('render')
    _, image, depth = capture(app, output / 'initial')
    members = original.read_reference(original.REFERENCE / 'members.jsonl')
    pixel = original.project_seed(app, members, image, depth, output)
    activity = app.op('state', observation='activity')['activity']
    x, y = original.to_client(pixel, activity, image)
    report['point'] = dict(x=x, y=y, source=pixel)

    app.click('palette.3')
    app.click('tool.sphere')
    live.op(app,'mouse', event='move', x=x, y=y, owned=True)
    live.op(app,'mouse', event='left_down', x=x, y=y, owned=True)
    live.op(app,'render')
    for dx in (1, 2, 3):
        live.op(app,'mouse', event='drag', x=x+dx, y=y, left=True, owned=True)
        live.op(app,'render')
    live.op(app,'mouse', event='left_up', x=x+3, y=y, owned=True)
    after_brush = live.wait_settled(app, report, 'after_brush')
    app.click('palette.4')
    app.click('tool.fill')
    app.click('fill.same_color')
    before = hover(app, x, y, 3)
    report['hover_before_click'] = before
    report['before_export'] = app.op('page_hover', action='export', directory=str(output/'before-cells'),
                                     request=before['request'], observation='activity')['page_hover']
    before_identity = identity(after_brush)
    began = time.monotonic()
    start_request_id=f'r{app.sequence+1:05d}'
    live.op(app,'mouse', event='left_down', x=x, y=y, owned=True)
    live.op(app,'render')
    live.op(app,'mouse', event='left_up', x=x, y=y, owned=True)
    filled = live.wait_settled(app, report, 'after_fill',began=began,start_request_id=start_request_id)
    report['live_timing']=report['live_ready_fences']['after_fill']
    report['click_to_settled_ms']=report['live_timing']['elapsed_ms']
    filled_identity = identity(filled)
    require(filled_identity != before_identity, 'fill click did not change actual Page semantic value')
    report['hover_after_fill'] = hover(app, x, y, 4)
    if page_fill:
        resolved = report['hover_after_fill']['page_fill']
        require(resolved['completed'] == 1 and resolved['selected'] == before['selected'] and
                not resolved['live_query'] and not resolved['selector_materialized'] and
                resolved['host_peak_bytes'] <= resolved['host_limit_bytes'],
                'Page fill resolver/result ownership differs after actual commit')

    live.op(app,'mouse', event='left_down', x=x, y=y, owned=True)
    live.op(app,'mouse', event='left_up', x=x, y=y, owned=True)
    noop = live.wait_settled(app, report, 'after_same_color_noop')
    require(identity(noop) == filled_identity, 'same-color no-op changed Page value')
    if page_fill:
        resolved = app.op('page_hover', action='state', observation='activity')['page_hover']['page_fill']
        require(resolved['completed'] == 2 and not resolved['live_query'], 'Page no-op query was not released')
        report['same_color_noop_resolver']=resolved
        if require_retirement_wait:
            require(type(resolved.get('retirement_waits')) is int and resolved['retirement_waits']>0,
                    'actual pending contour retirement was not exercised')
    report['same_color_noop_passed'] = True

    live.op(app,'undo')
    undone = live.wait_settled(app, report, 'after_undo')
    require(identity(undone) == before_identity, 'real Undo did not restore all pre-fill Page semantics')
    report['hover_after_undo'] = hover(app, x, y, 3)
    live.op(app,'redo')
    redone = live.wait_settled(app, report, 'after_redo')
    require(identity(redone) == filled_identity, 'real Redo did not restore all post-fill Page semantics')
    report['hover_after_redo'] = hover(app, x, y, 4)
    app.op('mouse', event='move', x=0, y=0, owned=True)
    app.op('render')
    shot, _, _ = capture(app, output/'terminal')
    report['terminal_snapshot'] = shot
    report['actual_commit_undo_redo_passed'] = True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--application', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--page-fill', action='store_true')
    parser.add_argument('--parent-reuse', action='store_true')
    parser.add_argument('--require-parent-reuse', action='store_true')
    parser.add_argument('--reference-report', type=Path)
    parser.add_argument('--live-observation',choices=('activity','full'),default='activity')
    parser.add_argument('--require-retirement-wait',action='store_true')
    parser.add_argument('--coexist-with-pid', type=int)
    args = parser.parse_args()
    output, executable = args.output.resolve(), args.application.resolve()
    require(output.is_relative_to(ROOT/'out') and not output.exists(), 'fresh owned output required')
    output.mkdir(parents=True)
    shaders = output/'shaders'; shaders.mkdir()
    shutil.copy2(HERE/'resident_contour.vs', shaders/'resident_contour.vs')
    require(sha256(original.PROJECT) == original.ASSET_SHA, 'original asset changed')
    report = dict(schema='cpu_page_fill_click_gui_v2', status='failed', acceptance_complete=False,
                  page_fill_requested=args.page_fill, parent_reuse_requested=args.parent_reuse,
                  live_observation_mode=args.live_observation,measurement_calibration_only=True,
                  retirement_wait_required=args.require_retirement_wait,
                  started_utc=utc_now(), case={},
                  executable_sha256=sha256(executable), slicer_sha256=sha256(executable.with_name('CrealityPrint_Slicer.dll')),
                  asset_sha256=original.ASSET_SHA)
    coexist = read_process_metadata(args.coexist_with_pid) if args.coexist_with_pid else None
    report.update(coexisting_gui=coexist, performance_qualified=False)
    frozen_source = source_manifest(ROOT)
    write_json(output/'source_manifest.json', frozen_source)
    frozen_shaders = {str(path.relative_to(ROOT)): sha256(path) for path in sorted((ROOT/'resources/shaders').rglob('*')) if path.is_file()}
    write_json(output/'shader_manifest.json', frozen_shaders)
    report.update(source_sha256=manifest_digest(frozen_source), shader_sha256=manifest_digest(frozen_shaders))
    write_json(output/'report.json', report)
    app = None
    with gpu_exclusive():
        report['external_before'] = verify_gui_policy(coexist)
        try:
            app = original.CpuPageApplication.__new__(original.CpuPageApplication)
            app.__init__(executable, output/'app', report['case'])
            loaded = app.request('trigger_load_project2', dict(file=str(original.PROJECT), discard_preset_changes=True), timeout=180)
            require(loaded['payload']['status'] == 'loaded', 'original import failed')
            exercise(app, shaders, output, report, args.page_fill, args.parent_reuse,args.live_observation,args.require_retirement_wait)
            report['status'] = 'passed_targeted_gui'
        except Exception as error:
            report['error'] = str(error)
        finally:
            write_json(output/'report.json', report)
            if app is not None:
                try:
                    if app.process is not None and app.process.poll() is None and app.channel is not None:
                        state = app.state()
                        if state.get('paint_on') and state['painter']['failed']:
                            app.op('undo')
                            app.settled(paint=True, timeout=90)
                    app.close()
                    if args.page_fill and report.get('actual_commit_undo_redo_passed'):
                        profile = (output/'app/paint.profile.log').read_text(encoding='utf-8')
                        require('phase=gpu_paint_test_page_fill result=ready' in profile and
                                'phase=gpu_paint_fill_exact_prepare' not in profile and
                                'phase=gpu_paint_queue result=paused' not in profile,
                                'click returned to exact selector or paused queue')
                        report['commit_upload_work'] = parse_commit_window(profile)
                        fence=report['live_timing']
                        report['live_protocol']=parse_observation_window(
                            (output/'app/protocol.jsonl').read_text(encoding='utf-8'),
                            start_request_id=fence['start_request_id'],end_request_id=fence['end_request_id'],
                            native_pid=report['case']['native_pid'])
                        if args.live_observation=='activity':
                            require(report['live_protocol']['full_requests']==0,
                                    'full observation entered the live activity timing window')
                            require(fence['native_observed_us']>=report['commit_upload_work']['committed_us'],
                                    'activity timing fence preceded the actual native commit')
                        if args.require_parent_reuse:
                            require(report['commit_upload_work']['frame_counts'].get('parent_origin_reuse_records', 0) > 0,
                                    'cached Page parent was fully reread instead of proven reused')
                        if args.reference_report:
                            reference = json.loads(args.reference_report.read_text(encoding='utf-8'))
                            require(reference['slicer_sha256'] == report['slicer_sha256'] and
                                    reference['executable_sha256'] == report['executable_sha256'] and
                                    reference['asset_sha256'] == report['asset_sha256'] and
                                    reference['shader_sha256'] == report['shader_sha256'] and
                                    reference.get('actual_commit_undo_redo_passed') and reference.get('same_color_noop_passed'),
                                    'reference is not a same-binary/shader/asset complete behavior run')
                            report['upload_reduction'] = require_reduced_upload_work(reference['commit_upload_work'], report['commit_upload_work'])
                except Exception as error:
                    report['cleanup_error'] = str(error)
                    report['status'] = 'failed'
            report['finished_utc'] = utc_now()
            try:
                report['external_after'] = verify_gui_policy(coexist)
                report['changed_inputs'] = changed_inputs(frozen_source, source_manifest(ROOT))
                require(not report['changed_inputs'] and sha256(executable) == report['executable_sha256'] and
                        sha256(executable.with_name('CrealityPrint_Slicer.dll')) == report['slicer_sha256'],
                        'source or executable changed during GUI regression')
            except Exception as error:
                report['external_identity_error'] = str(error)
                report['status'] = 'failed'
            write_json(output/'report.json', report)
    print(json.dumps({key:report.get(key) for key in ('status','error','cleanup_error','click_to_settled_ms')}))
    return 0 if report['status'] == 'passed_targeted_gui' else 1


if __name__ == '__main__':
    raise SystemExit(main())
