"""Leave a GPU painter for another tab without reviving Prepare to finish the exit.

The release and tab command share a GUI event. The settled Fuzzy case instead
waits one second after the commit, matching the reported Home hang.
"""
import argparse
from pathlib import Path
import sys
import time
import traceback

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / 'tests/gpu_surface_paint/verification'))
from gui_gate import Application, close_after_case, require, require_gpu_stroke
from gate_support import active_gui_processes, gpu_exclusive, write_json

TARGETS = ('fuzzy', 'support', 'seam', 'paint')
PAGES = ('home', 'preview', 'device')


def wait_on_page(app, page, *, allow_veto=False, timeout=45):
    # Never call state(), render() or settled() here. They operate on Prepare,
    # which is hidden on Home and Device and no longer current in Preview.
    deadline = time.monotonic() + timeout
    first = unlocked = None
    while True:
        state = app.op('navigation')
        now = time.monotonic()
        require(state['page'] in ('prepare', page), 'Unexpected navigation: ' + str(state))
        ready = (state['logical_closed'] and not state['pending'] and
                 state['frame_enabled'] and not state['dialog_open'])
        if state['page'] == page:
            require(state['logical_closed'] and not state['pending'] and state['frame_enabled'],
                    'Prepare was hidden before the exit barrier cleared: ' + str(state))
            # wxDestroy may release the already hidden native dialog on idle.
            if first is None and ready:
                first = now
            if first is not None:
                require(ready, 'Paint UI reappeared on the target page: ' + str(state))
                if now - first >= .6:
                    return state
        else:
            require(first is None, 'The target tab jumped back to Prepare')
            if ready and allow_veto and page in ('preview', 'device'):
                if unlocked is None:
                    unlocked = now
                elif now - unlocked >= 2:
                    return state
            else:
                unlocked = None
        require(now < deadline, 'Navigation did not settle on ' + page + ': ' + str(state))
        time.sleep(.05)


def verify_exit(profile, offset, object_id):
    with profile.open('rb') as stream:
        stream.seek(offset)
        rows = [dict(word.split('=', 1) for word in line.split() if '=' in word)
                for line in stream.read().decode('utf-8', errors='replace').splitlines()]

    def one(phase, result):
        matches = [r for r in rows if r.get('phase') == phase and r.get('result') == result]
        require(len(matches) == 1, f'Expected one {phase} {result}, got {len(matches)}')
        return matches[0]

    commit = one('gpu_paint_page_native_authority_commit', 'ready')
    wait = one('gpu_paint_conversion', 'waiting_scene')
    ready = one('gpu_paint_conversion', 'ready')
    resumed = one('gpu_paint_gizmo_action', 'resumed')
    require(ready['entering'] == '0' and ready['object_id'] == wait['object_id'] == str(object_id)
            and ready['scene_presented'] == '1'
            and int(ready['scene_present_count']) > int(wait['after_present_count']),
            'No new complete scene for this object before leaving Prepare')
    require(int(commit['seq']) < int(wait['seq']) < int(ready['seq']) < int(resumed['seq'])
            and resumed['logical_gizmo_closed'] == '1',
            'Tab action resumed before the GPU commit, scene presentation and logical exit')
    return dict(commit=commit, waiting=wait, ready=ready, resumed=resumed)


def exercise(app, case, allow_veto):
    from production_scene_undo_gui import annotation_content
    from production_triangle_axis_gui import bounds
    target, page = case['target'], case['page']
    state = app.enter(target)
    if target == 'paint':
        state = app.click('palette.2')
    if target == 'support' and not state['ui']['rects']['support.enabled']['selected']:
        state = app.click('support.enabled', painter=target)
    before = annotation_content(state)
    profile = app.directory / 'paint.profile.log'
    offset = profile.stat().st_size
    if case['settled']:
        require_gpu_stroke(app.stroke(lane=-1, painter=target))
        time.sleep(1)
        request = {}
    else:
        # Use a different horizontal band for every destination on the same
        # model, so no case is satisfied by a previous stroke or a no-op.
        left, top, right, bottom = bounds(state)
        y = round(top + (bottom-top)*(.35 + .15*PAGES.index(page)))
        x = round(left + (right-left)*.55)
        app.op('mouse', event='move', x=x, y=y)
        app.op('render')
        app.op('mouse', event='left_down', x=x, y=y)
        app.op('render')
        for step in range(1, 7):
            x = round(left + (right-left)*(.55 + .20*step/6))
            app.op('mouse', event='drag', x=x, y=y, left=True)
            app.op('render')
        request = dict(release=True, x=x, y=y)

    case['requested'] = app.op('navigation', target=page, **request)
    require(case['requested']['page'] == 'prepare', 'Tab did not wait for paint exit')
    case['observed'] = wait_on_page(app, page, allow_veto=allow_veto)
    case['exit'] = verify_exit(profile, offset, state['volumes'][0]['object_id'])
    # Only now can returning to Prepare no longer mask a stranded exit dialog.
    require(app.op('navigation', target='prepare')['page'] == 'prepare', 'Could not return to Prepare')
    after = annotation_content(app.settled(painter=False, logical_closed=True))
    require(after[target] != before[target] and any(not empty for _, empty in after[target]),
            'The tab switch lost the new paint')
    require(all(after[t] == before[t] for t in TARGETS if t != target),
            'Tab navigation changed another paint channel')
    case.update(annotations=after, status='passed' if case['observed']['page'] == page else 'vetoed')


def main():
    from production_triangle_axis_gui import fixture
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--targets', nargs='+', choices=TARGETS, default=TARGETS)
    parser.add_argument('--pages', nargs='+', choices=PAGES, default=PAGES)
    parser.add_argument('--allow-veto', nargs='+', choices=('preview', 'device'), default=[],
                        help='Report a blocked tab separately, still require successful exit and painting')
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    source = output / 'navigation.3mf'
    fixture(source)
    cases = [(t, p, False) for p in args.pages for t in args.targets]
    if ('fuzzy', 'home', False) in cases:
        cases.insert(0, ('fuzzy', 'home', True))
    report = dict(status='failed', full_gate_run=False, cases=[])
    app = Application.__new__(Application)
    with gpu_exclusive():
        require(not active_gui_processes(), 'Another application is running')
        try:
            app.__init__(args.exe.resolve(), output / 'gui', report, filament_colors=['#00FF00', '#FF0000'])
            app.op('acceleration', enabled=True)
            reply = app.request('trigger_load_project2', dict(file=str(source), discard_preset_changes=True))
            require(reply['payload']['status'] == 'loaded', 'Grid failed to load')
            for target, page, settled in cases:
                print(target, page, 'settled' if settled else 'immediate', flush=True)
                case = dict(target=target, page=page, settled=settled, status='failed')
                report['cases'].append(case)
                exercise(app, case, page in args.allow_veto)
                write_json(output / 'report.json', report)
            report['status'] = 'passed'
        except Exception:
            report['error'] = traceback.format_exc()
            if getattr(app, 'channel', None) is not None:
                try:
                    app.op('navigation', target='prepare')
                except Exception:
                    report['return_error'] = traceback.format_exc()
        finally:
            try:
                close_after_case(app, report)
            except Exception:
                report.setdefault('error', traceback.format_exc())
            write_json(output / 'report.json', report)
    print(report.get('error', report['status']), output / 'report.json')
    return 0 if report['status'] == 'passed' else 1


if __name__ == '__main__':
    sys.exit(main())
