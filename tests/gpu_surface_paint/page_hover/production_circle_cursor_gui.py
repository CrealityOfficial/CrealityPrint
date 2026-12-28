"""#18037: measure the actual Circle outline against a flat 26 mm face.

Run with --exe <instrumented CrealityPrint.exe> --output <new directory>.
Top-view pans change the depth of the face. Use --scaled to stretch the
instance along Y while keeping the painted face 26 mm wide. No user profiles
or input models are required.
"""
import argparse
from functools import partial
from pathlib import Path
import traceback
from unittest.mock import patch

import numpy as np

from production_cpu_brush_arc_gui import fixture
from production_acceleration_preference_gui import close_painter, session
from production_project_save_gui import load
import gui_gate
from gui_gate import PAINTER_TARGETS, render_to_client, require
from gate_support import active_gui_processes, gpu_exclusive, sha256, write_json
from gui_assertions import capture


def mouse(app, state, event, xy, **extra):
    x, y = render_to_client(state['canvas'], *xy)
    app.op('mouse', event=event, x=round(x), y=round(y), owned=True, **extra)
    return app.op('render')['state']


def pixels_per_mm(state, depth):
    # Invert window depth using the projection rows, without assuming a
    # particular eye distance, clip range, camera type or screen DPI.
    p = state['camera']['projection']
    ndc = 2 * depth - 1
    eye_z = (p[11] - ndc * p[15]) / (ndc * p[14] - p[10])
    return abs(p[5]) * state['camera']['viewport'][3] / (2 * (p[14] * eye_z + p[15]))


def position(app, target, offset, depth_scale):
    # In top view the same world Y translation becomes depth in front view.
    # The production middle-drag handler unprojects both endpoints at depth 0.
    app.op('view', direction='top', fit='selection')
    s = app.settled(painter=target)
    w, h = (s['canvas'][key] for key in ('render_width', 'render_height'))
    xs, ys = zip(*s['selection_projected_corners'])
    require(abs((max(ys) - min(ys)) / (max(xs) - min(xs)) - depth_scale) < .01,
            'Unexpected instance proportions in top view')
    center = (w / 2, h / 2)
    goal = s['camera']['view'][7] - offset
    for _ in range(65):
        delta = (s['camera']['view'][7] - goal) * pixels_per_mm(s, 0.)
        if abs(delta) < 1.5 * s['canvas']['scale']:
            break
        if abs(delta) > 1.8 * h:
            previous = pixels_per_mm(s, 0.)
            s = mouse(app, s, 'wheel', center, rotation=-120, delta=120)
            if pixels_per_mm(s, 0.) < previous * .99:
                continue
        delta = max(-.48 * h, min(.48 * h, delta))
        start = (.66 * w, .5 * (h - delta))
        end = (start[0], start[1] + delta)
        mouse(app, s, 'move', start)
        mouse(app, s, 'middle_down', start)
        try:
            mouse(app, s, 'drag', (start[0], .5 * h), middle=True)
            mouse(app, s, 'drag', end, middle=True)
        finally:
            s = mouse(app, s, 'middle_up', end)
    require(abs(s['camera']['view'][7] - goal) < 5, 'Could not set the requested camera depth')
    app.op('view', direction='front', fit='none')
    s = app.settled(painter=target)
    for _ in range(65):
        # Corners 0 and 1 are the ends of the front bottom edge of the fixture.
        a, b = s['selection_projected_corners'][:2]
        if (b[0] - a[0]) * s['painter']['cursor_radius'] / 26 >= min(w, h) * .048:
            break
        s = mouse(app, s, 'wheel', center, rotation=120, delta=120)
    return app.settled(painter=target)


def measure(app, target, state, name, result):
    canvas = state['canvas']
    w, h = canvas['render_width'], canvas['render_height']
    x, y = round(.56 * w), round(.5 * h)
    mouse(app, state, 'move', (w - 3, h - 3))
    app.op('render')
    shot, plain, raw = capture(app, app.directory / (name + '-plain'))
    if name.endswith('-near'):
        # The top view misses the cube. Return to the front without moving the
        # mouse: a cache keyed by mouse position alone would retain the miss.
        app.op('view', direction='top', fit='none')
        top = app.settled(painter=target)
        ys = [point[1] for point in top['selection_projected_corners']]
        require(y < min(ys) or y > max(ys), 'Expected a clear miss in the top view')
        mouse(app, top, 'move', (x, y))
        app.op('view', direction='front', fit='none')
    else:
        mouse(app, state, 'move', (x, y))
    current = app.settled(painter=target)
    require(not current['ui']['input']['want_capture_mouse'], 'Panel obscures the sample')
    for key in ('view', 'projection', 'viewport'):
        require(np.allclose(current['camera'][key], state['camera'][key]), 'Camera moved during the hover')
    _, hover, _ = capture(app, app.directory / (name + '-cursor'))
    require(shot['row_origin'] == 'bottom_left' and hover.size == plain.size, 'Unexpected framebuffer')
    depth = float(np.frombuffer(raw, dtype='<f4').reshape(plain.height, plain.width)[::-1][y, x])
    require(0 < depth < 1, 'Cursor missed the cube')
    ppm = pixels_per_mm(state, depth)
    a, b = state['selection_projected_corners'][:2]
    require(abs((b[0] - a[0]) / 26 - ppm) < .01 * ppm, 'Depth differs from the projected front face')
    radius = state['painter']['cursor_radius']
    expected = radius * ppm
    # Difference the native frames, measuring the ring without choosing pixels
    # near the expected radius. Reject small isolated changes and partial arcs.
    span = round(.16 * min(w, h))
    area = (x - span, y - span, x + span, y + span)
    before, after = (np.asarray(im.crop(area).convert('RGB'), dtype=np.int16) for im in (plain, hover))
    yy, xx = np.where(np.max(np.abs(after - before), axis=2) > 10)
    dx, dy = xx + .5 - span, yy + .5 - span
    distance = np.hypot(dx, dy)
    keep = distance > 5
    require(10 < expected < span - 3 and keep.sum() > expected, 'Outline absent or insufficient resolution')
    actual = float(np.median(distance[keep]))
    ring = np.abs(distance - actual) < 2.5
    sectors = np.histogram(np.arctan2(dy[ring], dx[ring]), bins=16, range=(-np.pi, np.pi))[0]
    result.update(point=[x, y], window_depth=depth, pixels_per_mm=ppm, radius_mm=radius,
                  expected_px=expected, measured_px=actual, covered_sectors=int(np.count_nonzero(sectors)))
    print(name, result, flush=True)
    require(result['covered_sectors'] >= 14, 'Incomplete or displaced Circle outline')
    require(abs(actual - expected) < max(2., expected * .025), f'{name}: cursor differs from projected brush')


def exercise(app, model, gpu, ortho, targets, report):
    app.op('acceleration', enabled=gpu)
    load(app, model)
    for target in targets:
        state = app.enter(target)
        if target == 'support':
            if not state['ui']['rects']['support.enabled']['selected']:
                state = app.click('support.enabled', painter=target)
            if state['painter']['overhang_only']:
                app.click('support.overhang_only', painter=target)
        state = app.click('tool.circle', painter=target)
        if target == 'paint':
            state = app.click('palette.2')
        require(state['ui']['rects']['tool.circle']['selected'], 'Circle tool not selected')
        require(state['acceleration_enabled'] == gpu and bool(state['painter']['meshes']) == gpu,
                'Incorrect painting backend')
        reference = state['camera']['view'][11]
        for tag, offset in (('near', 410), ('far', -300)):
            state = position(app, target, offset, report['depth_scale'])
            require(bool(state['camera']['projection'][15]) == ortho, 'Wrong camera projection')
            shift = state['camera']['view'][11] - reference
            require(abs(shift - offset) < 5, 'Front view lost the requested depth shift')
            name = target + '-' + tag
            result = report['cases'][name] = dict(shift_mm=shift)
            measure(app, target, state, name, result)
        close_painter(app)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--backend', choices=('gpu', 'cpu', 'both'), default='both')
    parser.add_argument('--projection', choices=('perspective', 'ortho', 'both'), default='both')
    parser.add_argument('--target', choices=(*PAINTER_TARGETS, 'all'), default='all')
    parser.add_argument('--scaled', action='store_true', help='Test a 1 × 4 × 1 instance transform')
    args = parser.parse_args()
    exe, output = args.exe.resolve(), args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    model = output / 'cube.3mf'
    depth_scale = 4 if args.scaled else 1
    fixture(model, depth_scale=depth_scale)
    report = dict(runs={}, fixture_sha256=sha256(model), dll_sha256=sha256(exe.with_name('CrealityPrint_Slicer.dll')))
    targets = PAINTER_TARGETS if args.target == 'all' else [args.target]
    try:
        with gpu_exclusive():
            require(not active_gui_processes(), 'Close other GUI instances before running')
            for backend in ('gpu', 'cpu') if args.backend == 'both' else (args.backend,):
                for view in ('perspective', 'ortho') if args.projection == 'both' else (args.projection,):
                    name = backend + '-' + view
                    run = report['runs'][name] = dict(live={}, cases={}, depth_scale=depth_scale)
                    gpu, ortho = backend == 'gpu', view == 'ortho'
                    seed = partial(gui_gate.seed_profile, strict_orthographic=ortho)
                    with patch.object(gui_gate, 'seed_profile', seed), session(exe, output / name, run['live'], gpu=gpu) as app:
                        exercise(app, model, gpu, ortho, targets, run)
                    require(run['live']['status'] == 'passed', 'GUI cleanup failed')
        report['status'] = 'passed'
    except Exception:
        report.update(status='failed', error=traceback.format_exc())
        print(report['error'])
    write_json(output / 'report.json', report)
    return int(report['status'] != 'passed')


if __name__ == '__main__':
    raise SystemExit(main())
