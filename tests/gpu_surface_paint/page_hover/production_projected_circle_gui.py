"""Bug 19260: orthographic fuzzy Circle on visible slopes and back-facing seeds.
"""
import argparse
from functools import partial
from pathlib import Path
import struct
import time
import traceback
from unittest.mock import patch
import xml.etree.ElementTree as ET
from zipfile import ZIP_DEFLATED, ZipFile

from production_cpu_brush_arc_gui import fixture as cube
from production_acceleration_preference_gui import session
from production_project_save_gui import load
from gate_support import active_gui_processes, gpu_exclusive, sha256, write_json
from gui_assertions import capture
import gui_gate
from gui_gate import non_mmu_page_identity, render_to_client, require, require_gpu_stroke


RADIUS = 172.5
HEIGHT = 256.85
SLOPE = .75 * RADIUS / HEIGHT


def fixture(source, flipped):
    """Use the same 12-triangle package for the frustum and the reversed face."""
    model = source.with_name('flipped.3mf' if flipped else 'frustum.3mf')
    with ZipFile(source) as original, ZipFile(model, 'x', ZIP_DEFLATED) as archive:
        for name in original.namelist():
            data = original.read(name)
            if name == '3D/3dmodel.model':
                tree = ET.fromstring(data)
                tree.find('.//{*}object').set('name', 'Projected Circle ' + model.stem)
                if flipped:
                    triangle = tree.findall('.//{*}triangle')[7]
                    require([triangle.get(k) for k in ('v1', 'v2', 'v3')] == ['1', '6', '5'],
                            'Expected the upper-left +X triangle of the box')
                    triangle.attrib.update(v2='5', v3='6')
                else:
                    tree.find('.//{*}item').set('transform', '1 0 0 0 1 0 0 0 1 175 175 0')
                    for vertex in tree.findall('.//{*}vertex'):
                        top = float(vertex.get('z')) > 0
                        radius = RADIUS / 4 if top else RADIUS
                        for axis in ('x', 'y'):
                            vertex.set(axis, str(radius if float(vertex.get(axis)) > 0 else -radius))
                        vertex.set('z', str(HEIGHT if top else 0))
                ET.register_namespace('', tree.tag[1:].split('}')[0])
                data = ET.tostring(tree, encoding='utf-8', xml_declaration=True)
            archive.writestr(name, data)
    return model


def bounds(state):
    xs, ys = zip(*state['selection_projected_corners'])
    return (min(xs) + max(xs)) / 2, (min(ys) + max(ys)) / 2, max(xs) - min(xs)


def gesture(app, state, button, points):
    def send(event, xy, **held):
        x, y = render_to_client(state['canvas'], *xy)
        reply = app.op('mouse', event=event, x=round(x), y=round(y), owned=True,
                       observation='activity', **held)
        app.op('render')
        return reply['mouse_dispatch']

    send('move', points[0])
    app.op('render')
    require(not app.state()['ui']['input']['want_capture_mouse'], 'Panel covers the gesture')
    down = send(button + '_down', points[0])
    try:
        for point in points[1:]:
            send('drag', point, **{button: True})
    finally:
        send(button + '_up', points[-1])
    return down['input_owner_after'], app.settled(painter='fuzzy')


def camera_drag(app, state, button, dx, dy):
    cx, cy, width = bounds(state)
    # Start outside the selection so right-drag rotates instead of erasing.
    points = [(cx + .63 * width + dx * i / 5, cy + dy * i / 5) for i in range(6)]
    return gesture(app, state, button, points)[1]


def prepare(app, model, *, flipped=False):
    app.op('acceleration', enabled=True)
    load(app, model)
    app.enter('fuzzy')
    app.click('tool.circle', painter='fuzzy')
    for event in ('move', 'left_down', 'left_up'):
        app.op('ui', id='cursor.radius', event=event, x_fraction=.15 if flipped else .38, owned=True)
        app.op('render')
    app.op('view', direction='right', fit='selection')
    state = app.settled(painter='fuzzy')
    radius = state['painter']['cursor_radius']
    require((.9 < radius < 1.5) if flipped else (2.9 < radius < 3.5), 'Unexpected Circle radius')
    limit = 450 if flipped else 420
    for _ in range(32):
        cx, cy, width = bounds(state)
        if width <= min(limit, .37 * state['canvas']['render_width']):
            break
        x, y = render_to_client(state['canvas'], cx, cy)
        app.op('mouse', event='wheel', rotation=-120, delta=120, x=round(x), y=round(y), owned=True)
        state = app.settled(painter='fuzzy')
    require(300 <= width <= limit, 'Need a large enough viewport for both camera positions')
    require(state['camera']['projection'][15] == 1 and abs(state['camera']['view'][1] - 1) < 1e-6,
            'Expected an orthographic right view')
    return state if flipped else camera_drag(app, state, 'right', 0, 27)


def samples(state):
    """Horizontal line through the +X/+Y edge at 40% of the height."""
    camera = state['camera']
    cx, cy, width = bounds(state)
    ppm = width / (2 * RADIUS)
    view = camera['view']
    cosine, sine = view[8], view[10]
    require(camera['projection'][15] == 1 and abs(view[1] - 1) < 1e-6 and .25 < sine < .38,
            'Expected an orthographic right view tilted down ~18 degrees')
    z = .4 * HEIGHT
    r = RADIUS - SLOPE * z
    y = cy + ppm * (r * sine + (HEIGHT / 2 - z) * cosine)
    # At this scanline the far edge lies at r * (1 + k)/(1 - k).
    k = SLOPE * sine / cosine
    span = 2 * r * k / (1 - k)
    return [(round(cx + ppm * (r + offset)), round(y))
            for offset in (-32, -14, .26 * span, .60 * span)]


def witness(state, shot, depth, point):
    """Unproject a *real* side pixel. The +Y face normal in eye space is
    (1, slope*cos, slope*sin). Test the two ray signs independently of commit.
    """
    x, y = point
    w, h = shot['width'], shot['height']
    p = state['camera']['projection']
    view = state['camera']['view']
    require(shot['row_origin'] == 'bottom_left' and 2 < x < w - 3 and 2 < y < h - 3,
            'Side sample outside the native framebuffer')

    def eye_z(u):
        d, = struct.unpack_from('<f', depth, 4 * ((h - 1 - y) * w + u))
        require(0 < d < 1, 'Side sample missed the model')
        return (2 * d - 1 - p[11]) / p[10]

    # Distinguish the grazing face from the broad front, which is flat in x.
    gradient = (eye_z(x + 2) - eye_z(x - 2)) * w * p[0] / 8
    require(abs(gradient * SLOPE * view[10] + 1) < .15, 'Probe did not land on the sloping side')
    ex = ((2 * x + 1) / w - 1 - p[3]) / p[0]
    ey = (1 - (2 * y + 1) / h - p[7]) / p[5]
    return dict(gradient=gradient, parallel_dot=-SLOPE * view[10],
                old_position_dot=ex + SLOPE * (view[8] * ey + view[10] * eye_z(x)))


def frame(app, name):
    canvas = app.state()['canvas']
    app.op('mouse', event='move', x=canvas['client_width'] - 2, y=canvas['client_height'] - 2, owned=True)
    app.op('render')
    return capture(app, app.directory / name)


def pixels(image, point):
    x, y = point
    rgb = image.convert('RGB') if image.mode != 'RGB' else image
    return [rgb.getpixel((i, j)) for j in range(y - 2, y + 3) for i in range(x - 2, x + 3)]


def paint(app, state, points, case, *, skipped=False):
    require(state['acceleration_enabled'] and state['ui']['rects']['tool.circle']['selected'],
            'GPU Circle required')
    baseline = non_mmu_page_identity(state, allow_initial_default=True)
    owner, after = gesture(app, state, 'left', points)
    last = case['stroke'] = after['painter']['last_stroke']
    require(owner['capturing_buttons'] and owner['active_stroke_id'] == last['stroke_id'],
            'Gesture did not own this stroke')
    if skipped:
        require(after['snapshot_time'] == state['snapshot_time'] and
                non_mmu_page_identity(after, allow_initial_default=True) == baseline,
                'Fully skipped brush changed paint or history')
    else:
        require_gpu_stroke(after)
        require(last['commit_route'] == 'page_native' and after['snapshot_time'] > state['snapshot_time'] and
                non_mmu_page_identity(after) != baseline, 'Gesture did not create a new native GPU edit')
    return after, baseline


def check(app, state, report, name, *, panned, side_only=False):
    points = samples(state)
    if side_only:
        points = points[2:]
    case = report['cases'][name] = dict(points=points, camera=state['camera'], snapshot=state['snapshot_time'])
    shot, before, depth = frame(app, name + '-before')
    case['side'] = witness(state, shot, depth, points[-1])
    require(case['side']['parallel_dot'] < 0 and (case['side']['old_position_dot'] > 0) == panned,
            'Camera pan did not exercise the original gate sign reversal')
    after, baseline = paint(app, state, points, case)
    _, painted, _ = frame(app, name + '-painted')
    case['changed_pixels'] = []
    for point in (points[0], points[-1]):
        changed = sum(g2 - r2 > 24 and g2 - r2 > g1 - r1 + 20
                      for (r1, g1, _), (r2, g2, _) in zip(pixels(before, point), pixels(painted, point)))
        case['changed_pixels'].append(changed)
        require(changed >= 3, f'Fuzzy paint missing at {point}, including a possible truncated drag')
    app.op('undo')
    undone = app.settled(painter='fuzzy')
    # A new edit after Undo branches history and re-stamps the predecessor
    # at the current time. Check that exact predecessor and its Page content.
    require(undone['can_redo'] and undone['snapshot_time'] + 1 == after['snapshot_time'] and
            non_mmu_page_identity(undone, allow_initial_default=True) == baseline,
            'One Undo did not restore the pre-gesture Page and snapshot')
    _, restored, _ = frame(app, name + '-undo')
    for point in (points[0], points[-1]):
        require(pixels(before, point) == pixels(restored, point), f'Undo left visible paint at {point}')
    case['undo_snapshot'] = undone['snapshot_time']
    return undone


def exercise(app, model, report):
    center = prepare(app, model)
    restored = check(app, center, report, 'center-cross', panned=False)
    shifted = camera_drag(app, restored, 'middle', .4 * bounds(restored)[2], 0)
    x0, y0, w0 = bounds(center)
    x1, y1, w1 = bounds(shifted)
    require(x1 - x0 > .2 * w0 and abs(y1 - y0) < 1 and abs(w1 - w0) < .01 and
            abs(center['camera']['view'][10] - shifted['camera']['view'][10]) < 1e-6,
            'Expected pure horizontal camera translation at fixed zoom and pitch')
    restored = check(app, shifted, report, 'panned-cross', panned=True)
    check(app, restored, report, 'panned-side', panned=True, side_only=True)


def check_location(app, state, point, image, case):
    # The bottom notification is the only green link in this part of the
    # controlled frame. Click the link instead of calling its callback.
    rgb = image.convert('RGB')
    action = []
    for y in range(rgb.height - 1, max(0, rgb.height - 150), -1):
        for x in range(rgb.width // 5):
            r, g, b = rgb.getpixel((x, y))
            if g > 135 and g - r > 60 and g - b > 30:
                action.append((x, y))
    require(len(action) > 12, 'Missing location link')
    u, v = render_to_client(state['canvas'], *action[len(action) // 2])
    for event in ('move', 'move', 'left_down', 'left_up'):
        app.op('mouse', event=event, x=round(u), y=round(v), owned=True)
        app.op('render')

    def amber(frame):
        x, y = point
        count = 0
        for j in range(y - 22, y + 23):
            for i in range(x - 22, x + 23):
                r, g, b = frame.getpixel((i, j))[:3]
                count += r > 220 and 151 < g < 225 and b < 100
        return count

    _, located, _ = frame(app, 'located')
    time.sleep(3.3)
    _, cleared, _ = frame(app, 'marker-cleared')
    case['marker_pixels'] = [amber(f) for f in (image, located, cleared)]
    before, marked, expired = case['marker_pixels']
    require(not before and marked > 20 and not expired, 'Misplaced or stale location marker')
    after = app.settled(painter='fuzzy')
    require(after['snapshot_time'] == state['snapshot_time'] and after['ui']['rects']['tool.circle']['selected']
            and after['camera']['view'] == state['camera']['view'], 'Locate changed tool, history or view')


def exercise_flipped(app, model, report):
    state = prepare(app, model, flipped=True)
    # In this right view, normalized x + y < 1 is the flipped triangle.
    frame(app, 'initial')
    for name, y, xs, message in (
            ('hidden', .26, (.33, .41, .49), 'could not reach the hidden surface'),
            ('mixed', .48, (.77, .68, .60, .44, .33), 'skipped hidden areas'),
            ('normal', .77, (.53, .62, .73), '')):
        cx, cy, width = bounds(state)
        points = [(round(cx + (x - .5) * width), round(cy + (y - .5) * width)) for x in xs]
        case = report['cases'][name] = dict(points=points, snapshot=state['snapshot_time'])
        state, _ = paint(app, state, points, case, skipped=name == 'hidden')
        _, image, _ = frame(app, name)
        state = app.settled(painter='fuzzy')
        case.update(after=state['snapshot_time'], notifications=state['notifications'])
        notes = [n['text'] for n in state['notifications'] if n['type'] == 'gpu_paint_visibility_issue']
        require((len(notes) == 1 and message in notes[0]) if message else not notes,
                f'Incorrect visibility notice after {name}: {notes}')
        if name == 'hidden':
            check_location(app, state, points[0], image, case)


def verify_profile(path, flipped):
    skipped, issues = [], []
    with path.open(encoding='utf-8-sig') as trace:
        for line in trace:
            require(not any(tag in line for tag in ('reachability_result=seed_rejected_by_gate',
                    'result=aborted_uncommitted_stroke', 'result=recovery_requested')), line.strip())
            if 'phase=gpu_paint_visibility_filter result=skipped' in line:
                skipped.append(line.strip())
            if 'phase=gpu_paint_visibility_issue ' in line:
                issues.append(line.strip())
    require(len(skipped) == len(issues) == (2 if flipped else 0) and
            all(f'partial={i} locate=1' in line for i, line in enumerate(issues)),
            f'Unexpected visibility decisions: {skipped}, {issues}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    exe, output = args.exe.resolve(), args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    report = dict(cases={}, live={}, flipped=dict(cases={}, live={}), full_gate_run=False, acceptance_complete=False)
    try:
        with gpu_exclusive():
            require(not active_gui_processes(), 'Close other GUI instances before running')
            source = output / 'box.3mf'
            cube(source)
            seed = partial(gui_gate.seed_profile, strict_orthographic=True)
            for flipped, scenario in ((False, exercise), (True, exercise_flipped)):
                case = report['flipped'] if flipped else report
                model = fixture(source, flipped)
                case['fixture_sha256'] = sha256(model)
                run = output / ('run-flipped' if flipped else 'run')
                with patch.object(gui_gate, 'seed_profile', seed), session(exe, run, case['live'], gpu=True) as app:
                    scenario(app, model, case)
                require(case['live']['status'] == 'passed', 'Owned GUI failed during cleanup')
                verify_profile(run / 'paint.profile.log', flipped)
        report['status'] = 'passed'
    except Exception:
        report.update(status='failed', error=traceback.format_exc())
        print(report['error'])
    write_json(output / 'report.json', report)
    print(report['status'], output / 'report.json')
    return 0 if report['status'] == 'passed' else 1


if __name__ == '__main__':
    raise SystemExit(main())
