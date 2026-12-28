"""Production connected Fill without a completed hover, exact Undo/Redo and next paint."""
import argparse
import math
from pathlib import Path
import re
import sys
import time
import traceback

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / 'tests/gpu_surface_paint/verification'))
from gui_gate import Application, require
from gate_support import active_gui_processes, gpu_exclusive, sha256, write_json
from production_brush_history_recovery_gui import fixture


def run(exe, directory, model, case):
    report = dict(status='failed', full_gate_run=False, acceptance_complete=False,
                  scope='production_fill_click_query', case=case,
                  dll_sha256=sha256(exe.with_name('CrealityPrint_Slicer.dll')),
                  model=str(model), model_sha256=sha256(model))
    app = Application.__new__(Application)
    try:
        app.__init__(exe, directory, report,
                     filament_colors=['#00FF00', '#FF0000', '#FFFF00'])
        app.deadline = time.monotonic() + 1200
        app.op('acceleration', enabled=True)
        loaded = app.request('trigger_load_project2', dict(file=str(model), discard_preset_changes=True))
        require(loaded['payload']['status'] == 'loaded', 'Fixture load failed')
        state = app.enter()
        if case == 'cold':
            app.op('idle_cold_history', raw_trigger_bytes=8*1024*1024, hold_adoption=True)
        xs, ys = zip(*state['selection_projected_corners'])
        canvas = state['canvas']
        sx = canvas['client_width'] / canvas['render_width']
        sy = canvas['client_height'] / canvas['render_height']

        def point(x, y):
            return (round((min(xs)+(max(xs)-min(xs))*x)*sx),
                    round((min(ys)+(max(ys)-min(ys))*y)*sy))

        def op(name, **kwargs):
            return app.op(name, observation='activity', **kwargs)

        def settle(label):
            deadline = time.monotonic() + 240
            while time.monotonic() < deadline:
                p = op('render')['activity']['painter']
                require(not p['failed'], 'Paint paused: ' + label)
                if (p['can_begin'] and not p['busy'] and p['pending_count'] == 0
                        and not p['history_pending'] and not p['finalizing']
                        and all(not m['last_render_provisional'] for m in p['meshes'])):
                    return p['meshes'][0]['residency_semantic']['visible_hash']
                time.sleep(.03)
            raise AssertionError('Paint did not settle: ' + label)

        app.click('tool.sphere')
        app.click('palette.2')
        points = [point(.5 + .13*math.sin(i*math.pi/48),
                        .66 + .14*math.cos(i*math.pi/96)) for i in range(289)]
        x, y = points[0]
        op('mouse', event='move', x=x, y=y, owned=True)
        op('mouse', event='left_down', x=x, y=y, owned=True)
        for x, y in points[1:]:
            op('mouse', event='drag', x=x, y=y, left=True, owned=True)
        op('mouse', event='left_up', x=x, y=y, owned=True)
        painted = settle('long brush')
        app.click('tool.fill')
        app.click('fill.same_color')
        app.click('palette.3')
        x, y = points[0]
        if case == 'cold':
            op('mouse', event='move', x=x, y=y, owned=True)
            deadline = time.monotonic() + 25
            hover = None
            profile = directory/'paint.profile.log'
            while time.monotonic() < deadline:
                op('render')
                value = op('page_fill')['page_fill']
                require(value['state'] != 'rejected', 'Warm hover rejected before cold migration')
                text = profile.read_text(errors='replace')
                if (value['state'] == 'ready' and value.get('first_draw_ms', 0) > 0
                        and 'phase=gpu_paint_cold_history result=ready' in text):
                    hover = value
                    break
                time.sleep(.02)
            require(hover, 'Fixture did not prepare a real cold archive and completed hover')
            report['warm_hover'] = hover
            op('idle_cold_history', hold_adoption=False)
            deadline = time.monotonic() + 10
            while time.monotonic() < deadline:
                if 'phase=gpu_paint_idle_cold_history result=adopted' in profile.read_text(errors='replace'):
                    break
                time.sleep(.01)
            else:
                raise AssertionError('Production cold adoption did not complete')
            # Keep the exact cursor/parameters; adoption and click use the production lifecycle.
            clicked_at = time.monotonic()
            op('mouse_sequence', events=[dict(event=e, x=x, y=y) for e in ('left_down', 'left_up')])
        else:
            # One GUI turn: no hover render can finish between motion and click.
            clicked_at = time.monotonic()
            op('mouse_sequence', events=[dict(event=e, x=x, y=y)
                                        for e in ('move', 'left_down', 'left_up')])
        filled = settle(case + ' Fill')
        report['click_to_idle_ms'] = (time.monotonic()-clicked_at)*1000
        require(filled != painted, 'Fill did not change Page semantics')
        op('mouse_sequence', events=[dict(event=e, x=x, y=y)
                                    for e in ('move', 'left_down', 'left_up')])
        require(settle('same-color no-op') == filled, 'Same-color click paused or changed painting')
        op('undo')
        require(settle('undo') == painted, 'Undo lost exact previous painting')
        op('redo')
        require(settle('redo') == filled, 'Redo lost exact Fill result')
        app.click('tool.sphere')
        app.click('palette.2')
        x, y = point(.5, .45)
        op('mouse_sequence', events=[dict(event=e, x=x, y=y)
                                    for e in ('move', 'left_down', 'left_up')])
        require(settle('next brush') != filled, 'Next Brush did not publish')
        rows = [dict(re.findall(r'(\w+)=([^\s]+)', line)) for line in
                (directory/'paint.profile.log').read_text(errors='replace').splitlines()]
        fills = [r for r in rows if r.get('phase') == 'gpu_paint_page_fill' and r.get('result') == 'ready']
        require(fills and sum(int(r['selected']) > 0 for r in fills) == 1,
                'Expected exactly one nonempty Fill')
        if case == 'cold':
            rebinds = [r for r in rows if r.get('phase') == 'gpu_paint_fill_handoff'
                       and r.get('result') == 'cold_rebound']
            retained = [r for r in rows if r.get('phase') == 'gpu_paint_fill_handoff'
                        and r.get('result') == 'retained' and r.get('cold_rebound') == '1'
                        and r.get('queue_id') == fills[0]['queue_id']]
            require(rebinds and retained and fills[0].get('reused_hover') == '1',
                    'Completed cold-rebound members were not reused by Fill')
            report['cold_retained'] = retained
            report['cold_rebinds'] = rebinds
            report['cold_trigger_bytes'] = 8*1024*1024
        else:
            require(fills[0].get('reused_hover') == '0',
                    'Regression must exercise actual click recomputation')
            require(fills[0].get('direct_used') == '1', 'Immediate click did not use the fast exact query')
        require(int(fills[0]['selected']) > 100000, 'Fixture lacks a large connected paint region')
        report.update(status='passed', fills=fills, before=painted, after=filled,
                      checks=[case+'_fill', 'same_color_noop', 'exact_undo_redo', 'next_brush'])
    except Exception:
        report['error'] = traceback.format_exc()
    finally:
        try:
            app.close()
        except Exception:
            report.update(status='failed', cleanup_error=traceback.format_exc())
        write_json(directory/'report.json', report)
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', type=Path, default=ROOT/'out/vscode-win-release/build/src/Release/CrealityPrint.exe')
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--model', type=Path, help='Read-only input; generated cone by default')
    parser.add_argument('--case', choices=('immediate', 'cold'), default='immediate')
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    model = args.model.resolve() if args.model else output/'fixture.3mf'
    if not args.model:
        fixture(model)
    with gpu_exclusive():
        require(not active_gui_processes(), 'An existing user application owns the desktop')
        report = run(args.exe.resolve(), output/'gui', model, args.case)
    print(report['status'])
    if report.get('error'):
        print(report['error'])
    return 0 if report['status'] == 'passed' else 1


if __name__ == '__main__':
    raise SystemExit(main())
