"""Replay Brush -> Height with and without a section, on the real CPU and GPU painters."""
import argparse
from pathlib import Path

from gate_support import active_gui_processes, gpu_exclusive, write_json
from gui_gate import (Application, ROOT, close_after_case, cpu_annotation, identity,
                      render_to_client, require, require_gpu_stroke)


def drag(app, points, *, erase=False):
    app.op('mouse', event='move', owned=True, **points[0])
    app.op('render')
    try:
        app.op('mouse', event='left_down', owned=True, shift=erase, **points[0])
        for point in points[1:]:
            app.op('mouse', event='drag', left=True, owned=True, shift=erase, **point)
    finally:
        app.op('mouse', event='left_up', owned=True, shift=erase, **points[-1])
    return app.settled(paint=True)


def replay(app, gpu):
    app.op('acceleration', enabled=gpu)
    model = ROOT / 'resources/creality_models/3DBenchy.stl'
    loaded = app.request('trigger_load_project2', {'file': str(model), 'discard_preset_changes': True})
    require(loaded['payload']['status'] == 'loaded', '3DBenchy did not load')
    # Let the load callback finish updating the canvas before opening the painter.
    app.settled(paint=False)
    initial = app.enter()
    xs, ys = zip(*initial['selection_projected_corners'])
    # Front view, solid hull below the cabin. Use identical screen inputs in both runs.
    points = []
    for z in (5.12, 5.55, 6.1, 7.0, 6.3):
        x, y = render_to_client(initial['canvas'], min(xs) + .68 * (max(xs) - min(xs)),
                                max(ys) - z / 48. * (max(ys) - min(ys)))
        points.append(dict(x=round(x), y=round(y)))

    fingerprint = identity if gpu else cpu_annotation
    app.click('palette.2')
    app.click('tool.circle')
    brush = drag(app, points[:1])
    if gpu:
        require_gpu_stroke(brush)
    baseline = fingerprint(brush)
    require(baseline != fingerprint(initial), 'Missing prior brush history')

    results = []
    for ratio in (0., .08):
        if ratio:
            app.click('tool.circle')
            for _ in range(8):
                app.op('mouse', event='wheel', rotation=120, delta=120, alt=True, owned=True, **points[0])
                app.op('render')
        app.click('palette.4')
        app.click('tool.height')
        for event in ('move', 'left_down', 'left_up'):
            app.op('ui', id='height.range', event=event, x_fraction=.43, y_fraction=.5, owned=True)
            app.op('render')
        ready = app.settled(paint=True)
        require(ready['ui']['rects']['tool.height']['selected'] and fingerprint(ready) == baseline,
                'Switching to Height changed the brush history')
        require(abs(ready['painter']['clip_ratio'] - ratio) < 1e-6, 'Switching tools changed the section')
        require(abs(ready['painter']['cursor_height'] - 3.36) < .1, 'Unexpected height range')

        states = [baseline]
        for erase, path in ((False, points), (True, points[2:])):
            state = drag(app, path, erase=erase)
            require(abs(state['painter']['clip_ratio'] - ratio) < 1e-6, 'Section slider changed')
            if gpu:
                require_gpu_stroke(state)
                require(state['painter']['last_stroke']['gpu_samples'] == len(path),
                        'Height did not accept the complete drag')
            current = fingerprint(state)
            require(current != states[-1], f'Height did not change the model, {ratio=}, {erase=}')
            states.append(current)
        results.append(states)
        if not ratio:
            for expected in reversed(states[:-1]):
                app.op('undo')
                require(fingerprint(app.settled(paint=True)) == expected, 'Undo lost prior painting')
    require(results[0] == results[1], 'Section changed height paint or erase coverage')
    app.op('gizmo', target='none')
    app.settled(paint=False, logical_closed=True)
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--executable', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    with gpu_exclusive():
        require(not active_gui_processes(), 'Another CrealityPrint process is active')
        output = args.output.resolve()
        output.mkdir(parents=True)
        for backend in ('gpu', 'cpu'):
            report = {'id': backend}
            app = Application.__new__(Application)
            try:
                app.__init__(args.executable.resolve(), output / backend, report,
                             filament_colors=['#827FC5', '#888888', '#835943', '#FF5555'])
                report['fingerprints'] = replay(app, backend == 'gpu')
            except Exception as error:
                report['error'] = str(error)
                raise
            finally:
                close_after_case(app, report)
                write_json(output / (backend + '.json'), report)
            require(report.get('status') != 'failed', report.get('error', 'Painter failed'))
            print('PASS', backend, 'height paint and erase with section 0.00 and 0.08')


if __name__ == '__main__':
    main()
