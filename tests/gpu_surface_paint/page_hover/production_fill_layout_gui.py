"""Real long Brush -> connected Fill -> Undo/Redo -> next Brush layout regression."""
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


def run(exe, directory, model, baseline):
    report = dict(status='failed', full_gate_run=False, acceptance_complete=False,
                  scope='production_fill_layout', fills=[],
                  dll_sha256=sha256(exe.with_name('CrealityPrint_Slicer.dll')))
    app = Application.__new__(Application)
    try:
        app.__init__(exe, directory, report,
                     filament_colors=['#00FF00', '#FF0000', '#FFFF00'])
        app.deadline = time.monotonic() + 1200
        app.op('acceleration', enabled=True)
        loaded = app.request('trigger_load_project2', dict(file=str(model), discard_preset_changes=True))
        require(loaded['payload']['status'] == 'loaded', 'Fixture load failed')
        state = app.enter()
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
            deadline = time.monotonic() + 180
            while time.monotonic() < deadline:
                p = op('render')['activity']['painter']
                require(not p['failed'], 'Paint paused: ' + label)
                if (p['can_begin'] and not p['busy'] and p['pending_count'] == 0
                        and not p['history_pending'] and not p['finalizing']
                        and all(not m['last_render_provisional'] for m in p['meshes'])):
                    return p['meshes'][0]['residency_semantic']['visible_hash']
                time.sleep(.03)
            raise AssertionError('Paint did not settle: ' + label)

        def brush(offset=0., short=False):
            app.click('tool.sphere')
            app.click('palette.2')
            points = [point(.5 + .12*math.sin(i*math.pi/24),
                            .66 + offset + .065*math.cos(i*math.pi/48))
                      for i in range(17 if short else 145)]
            x, y = points[0]
            op('mouse', event='move', x=x, y=y, owned=True)
            op('mouse', event='left_down', x=x, y=y, owned=True)
            for x, y in points[1:]:
                op('mouse', event='drag', x=x, y=y, left=True, owned=True)
            op('mouse', event='left_up', x=x, y=y, owned=True)
            return settle('brush'), points[0]

        for offset in (0., -.08):
            painted, seed = brush(offset)
            app.click('tool.fill')
            app.click('fill.same_color')
            app.click('palette.3')
            x, y = seed
            op('mouse', event='move', x=x, y=y, owned=True)
            for event in ('left_down', 'left_up'):
                op('mouse', event=event, x=x, y=y, owned=True)
            filled = settle('fill')
            require(filled != painted, 'Fill did not change Page semantics')
            op('undo'); require(settle('undo') == painted, 'Undo lost exact previous painting')
            op('redo'); require(settle('redo') == filled, 'Redo lost exact Fill result')
            report['fills'].append(dict(before=painted, after=filled))
        next_paint, _ = brush(short=True)
        require(next_paint != report['fills'][-1]['after'], 'Next Brush could not change painting')
        rows = [dict(re.findall(r'(\w+)=([^\s]+)', line)) for line in
                (directory/'paint.profile.log').read_text(errors='replace').splitlines()]
        layouts = [r for r in rows if r.get('phase') == 'gpu_paint_fill_layout']
        report['layouts'] = layouts
        if not baseline:
            require(len(layouts) >= 2 and any(r.get('result') == 'repaired' for r in layouts),
                    'GUI fixture must exercise actual Fill layout repair')
        require(not any(r.get('phase') == 'gpu_paint_queue' and r.get('result') == 'paused'
                        for r in rows), 'GUI stroke queue paused')
        report.update(status='passed', checks=['long_brush_fill', 'exact_undo_redo', 'next_brush'])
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
    parser.add_argument('--baseline', action='store_true')
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    model = output/'fixture.3mf'
    fixture(model)
    with gpu_exclusive():
        require(not active_gui_processes(), 'An existing user application owns the desktop')
        report = run(args.exe.resolve(), output/'gui', model, args.baseline)
    print(report['status'])
    if report.get('error'):
        print(report['error'])
    return 0 if report['status'] == 'passed' else 1


if __name__ == '__main__':
    raise SystemExit(main())
