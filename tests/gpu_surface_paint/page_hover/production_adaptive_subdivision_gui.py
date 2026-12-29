"""Verify adaptive painting and 3MF reload in an isolated production GUI."""
import argparse
from collections import Counter
from contextlib import contextmanager
import math
from pathlib import Path
import re
import sys
import time
import traceback
import zipfile

import numpy as np
from PIL import Image

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / 'tests/gpu_surface_paint/verification'))

from gate_support import active_gui_processes, gpu_exclusive, manifest_digest, sha256, source_manifest, write_json
from gui_gate import Application, close_after_case, identity, require, require_gpu_stroke, render_to_client
from page_fill_upload_metrics import parse_commit_window
from production_acceleration_preference_gui import annotations, close_painter, cpu_state, preferences
from production_mixed_delete_gui import archive, paint_tree
from production_project_save_gui import load, save
from production_support_gap_gui import NS

SEGMENTS = 361
HEIGHT_MM = 180.0
DIAMETER_MM = 25.575
FACETS = 722
FILAMENT_COLORS = ['#00FF00', '#FF0000', '#FFFF00', '#0000FF', '#FF00FF']
GREEN, RED, YELLOW, BLUE, MAGENTA = range(1, 6)


def fixture(path):
    radius = DIAMETER_MM / 2
    vertices = [(radius * math.cos(angle), radius * math.sin(angle), 0.0)
                for angle in (2 * math.pi * i / SEGMENTS for i in range(SEGMENTS))]
    apex, bottom = SEGMENTS, SEGMENTS + 1
    vertices.extend([(0, 0, HEIGHT_MM), (0, 0, 0)])
    triangles = []
    for i in range(SEGMENTS):
        j = (i + 1) % SEGMENTS
        triangles.extend([(i, j, apex), (j, i, bottom)])
    edges = Counter((a, b) for t in triangles for a, b in zip(t, t[1:] + t[:1]))
    require(len(triangles) == FACETS and all(a != b and count == edges[b, a] == 1
                                           for (a, b), count in edges.items()), 'Cone must be reciprocally closed')
    points = ''.join(f'<vertex x="{x:.9f}" y="{y:.9f}" z="{z:.9f}"/>' for x, y, z in vertices)
    faces = ''.join(f'<triangle v1="{a}" v2="{b}" v3="{c}"/>' for a, b, c in triangles)
    model = (f'<model unit="millimeter" xmlns="{NS}"><resources><object id="1" type="model" name="Thin cone">'
             f'<mesh><vertices>{points}</vertices><triangles>{faces}</triangles></mesh></object></resources>'
             '<build><item objectid="1" transform="1 0 0 0 1 0 0 0 1 120 120 0"/></build></model>')
    with zipfile.ZipFile(path, 'x', zipfile.ZIP_DEFLATED) as output:
        output.writestr('3D/3dmodel.model', model)
        output.writestr('[Content_Types].xml',
                        '<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types">'
                        '<Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/>'
                        '<Default Extension="model" ContentType="application/vnd.ms-package.3dmanufacturing-3dmodel+xml"/></Types>')
        output.writestr('_rels/.rels',
                        '<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships">'
                        '<Relationship Target="/3D/3dmodel.model" Id="rel0" '
                        'Type="http://schemas.microsoft.com/3dmanufacturing/2013/01/3dmodel"/></Relationships>')


@contextmanager
def owned_gui(exe, directory, report):
    require(not active_gui_processes(), 'Desktop already has a running Creality Print GUI')
    app = Application.__new__(Application)
    report.update(id=directory.name, requires_gpu_lifetime_evidence=True)
    try:
        app.__init__(exe, directory, report, filament_colors=FILAMENT_COLORS)
        yield app
    except Exception:
        report['error'] = traceback.format_exc()
        raise
    finally:
        close_after_case(app, report)
    require(not report.get('error') and report.get('status') != 'failed',
            report.get('error') or 'Owned GUI reported a cleanup failure')


def capture(app, name):
    result = app.op('snapshot', prefix=str(app.directory / name), observation='activity')
    frame = result['snapshot']
    require(frame['schema'] == 'actual_gui_preswap_rgba8_depth_f32_v1' and frame['row_origin'] == 'bottom_left',
            'Expected real pre-swap color and depth')
    size = frame['width'], frame['height']
    pixels = np.fromfile(frame['rgba_path'], dtype=np.uint8).reshape(size[1], size[0], 4)[::-1]
    depth = np.fromfile(frame['depth_path'], dtype='<f4').reshape(size[1], size[0])[::-1]
    Image.fromarray(pixels).save(app.directory / (name + '.png'))
    app.report.setdefault('captures', {})[name] = dict(frame, activity=result['activity']['painter'])
    return pixels[:, :, :3], depth, result['activity']['painter']


def material(frame, slot):
    rgb, depth, _ = frame
    channels = rgb.astype(np.int16)
    active = [i for i in range(3) if FILAMENT_COLORS[slot - 1][1 + 2*i:3 + 2*i] == 'FF']
    inactive = [i for i in range(3) if i not in active]
    return ((depth > 0) & (depth < 1) &
            (channels[:, :, active].min(axis=2) > channels[:, :, inactive].max(axis=2) + 35))


def activity(app, op, **kwargs):
    return app.op(op, observation='activity', **kwargs)


def mouse(app, event, point, **kwargs):
    return activity(app, 'mouse', event=event, x=point[0], y=point[1], owned=True, **kwargs)


def client_pixel(canvas, x, y):
    return tuple(round(value) for value in render_to_client(canvas, x, y))


def center_on_row(mask, row):
    xs = np.flatnonzero(mask[row])
    require(len(xs) >= 5, f'No interior model pixels on row {row}')
    x = int(xs[len(xs) // 2])
    require(mask[row-2:row+3, x-2:x+3].all(), f'Point {(x, row)} is outside the visible model interior')
    return x, row


def slider(app, item, fraction):
    for event in ('move', 'left_down', 'left_up'):
        activity(app, 'ui', id=item, event=event, x_fraction=fraction, owned=True)
        activity(app, 'render')
    return app.settled(paint=True)


def click_at(app, point):
    for event in ('move', 'left_down', 'left_up'):
        mouse(app, event, point)
        activity(app, 'render')


def connected_fill_receipt(app, hover, down, settled):
    stroke = settled['painter']['last_stroke']
    dispatch = down['mouse_dispatch']
    previous = dispatch['input_owner_before']['stroke_id']
    queue = dispatch['input_owner_after']['capturing_id']
    require(stroke['stroke_id'] > previous and stroke['commit_route'] == 'page_native' and
            stroke['fallback_count'] == 0, 'Connected Fill did not produce a fresh native Page commit')
    require(any(m['last_render_used_gpu'] for m in settled['painter']['meshes']),
            'Connected Fill did not settle on the GPU renderer')

    profile = (app.directory / 'paint.profile.log').read_text(encoding='utf-8', errors='replace')
    window = parse_commit_window(profile, queue_id=queue, mesh_idx=hover['mesh'], native_pid=app.process.pid)
    require(window['stroke_id'] == stroke['stroke_id'], 'Connected Fill published a different queue stroke')
    rows = [dict(re.findall(r'\b(\w+)=([^\s]+)', line)) for line in profile.splitlines()
            if 'phase=gpu_paint_page_fill ' in line]
    receipts = [row for row in rows if row.get('pid') == str(app.process.pid) and
                row.get('queue_id') == str(queue) and row.get('result') == 'ready']
    require(len(receipts) == 1, 'Connected Fill has no unique production resolver receipt')
    receipt = receipts[0]
    require(receipt.get('clock') == 'steady_us' and
            window['sealed_seq'] < int(receipt['seq']) < window['committed_seq'] and
            receipt.get('mode') == 'connected' and int(receipt['selected']) == hover['selected'] and
            receipt.get('reused_hover') == '1' and receipt.get('route') == 'hover_members' and
            receipt.get('selector_materialized') == '0', 'Connected Fill did not reuse the drawn Page members')
    return dict(commit=stroke, queue_window=window, resolver=receipt)


def drag(app, name, state, baseline, model, points, outside, previous, target, *, erase=False):
    canvas = state['canvas']
    client = [client_pixel(canvas, *point) for point in points]
    mouse(app, 'move', client[0], shift=erase)
    mouse(app, 'left_down', client[0], shift=erase)
    for point in client[1:]:
        mouse(app, 'drag', point, left=True, shift=erase)
        activity(app, 'render')

    # Exclude a generous screen-space bound around the sphere. The front view
    # fits a 180 mm cone and the asserted world radius is at most 4 mm.
    _, end_y = points[-1]
    margin = math.ceil(canvas['render_height'] * .055)
    comparison = model & (np.abs(np.arange(model.shape[0])[:, None] - end_y) > margin)
    expected_before = material(baseline, previous) & comparison
    positive = None
    deadline = time.monotonic() + 12
    index = 0
    while time.monotonic() < deadline:
        live = capture(app, f'{name}-held-{index:02}')
        painter = live[2]
        require(not painter['failed'] and painter['capturing_buttons'] == 1 and painter['stroke_active'],
                f'{name} did not retain the real GPU brush while held')
        require(painter['last_stroke']['fallback_count'] == 0 and
                any(m['last_render_used_gpu'] for m in painter['meshes']),
                f'{name} did not use the GPU renderer before release')
        changed = expected_before & material(live, target)
        if np.count_nonzero(changed) >= 40:
            positive = changed
            break
        index += 1
        time.sleep(.1)
    require(positive is not None, f'{name} did not change at least 40 model pixels away from the held cursor')
    mouse(app, 'left_up', client[-1], shift=erase)
    mouse(app, 'move', outside)
    settled = app.settled(paint=True)
    require_gpu_stroke(settled)
    require(settled['painter']['last_stroke']['commit_route'] == 'page_native', f'{name} did not commit a Page')
    frame = capture(app, name + '-settled')
    live_count = int(np.count_nonzero(positive))
    retained = int(np.count_nonzero(positive & material(frame, target)))
    require(retained >= .95 * live_count, f'{name} provisional model pixels changed at settlement')
    app.report[name] = dict(points=points, client_points=client, excluded_rows=margin,
                            held_pixels=live_count, settled_same_pixels=retained,
                            stroke=settled['painter']['last_stroke'])
    return settled, frame


def adaptive_archive(path, colors):
    splits, by_color, leaves = Counter(), Counter(), Counter()

    def visit(tree):
        if isinstance(tree, int):
            leaves[tree] += 1
            return {tree}
        nibble, children = tree
        states = set().union(*(visit(child) for child in children))
        sides = nibble & 3
        if sides in (1, 2):
            splits[sides] += 1
            by_color.update(states)
        return states

    codes = archive(path)
    require(len(codes) == FACETS, 'Save As changed generated cone topology')
    for code in codes:
        visit(paint_tree(code))
    require(all(by_color[color] for color in colors), 'Saved native one/two-edge trees are missing a required paint result')
    return dict(sha256=sha256(path), facets=len(codes), adaptive_splits=dict(splits),
                adaptive_nodes_by_material=dict(by_color), canonical_leaves_by_material=dict(leaves))


def switch(app, enabled):
    closed = close_painter(app)
    previous = preferences(app)
    require(previous['enabled'] and previous['checked'] is not enabled, 'Unexpected real Preferences starting mode')
    toggled = preferences(app, 'toggle')
    require(all(toggled[k] is enabled for k in ('session_enabled', 'requested', 'checked')),
            'Real Preferences did not apply the new painting mode')
    preferences(app, 'close')
    ready = app.state()
    require(annotations(ready) == annotations(closed) and ready['application_history'] == closed['application_history'],
            'Preferences switch changed annotation or application history')
    app.report.setdefault('preferences', []).append(toggled)
    return ready


def run(exe, directory, model, report):
    gpu_project = directory / 'painted-by-gpu.3mf'
    saved = directory / 'painted-by-both.3mf'
    with owned_gui(exe, directory / 'editing', report.setdefault('editing', {})) as app:
        app.op('acceleration', enabled=True)  # Empty-project bootstrap only.
        load(app, model)
        entered = app.enter()
        require(entered['volumes'][0]['source_facets'] == FACETS, 'Production import altered cone facets')
        app.click('tool.sphere')
        app.click('palette.2')
        state = slider(app, 'cursor.radius', .38)
        require(1.5 <= state['painter']['cursor_radius'] <= 4, 'Unexpected physical brush radius')
        canvas = state['canvas']
        outside = canvas['client_width'] - 20, canvas['client_height'] // 2
        mouse(app, 'move', outside)
        initial = capture(app, 'unpainted')
        xs, ys = zip(*state['selection_projected_corners'])
        height, width = initial[1].shape
        yy, xx = np.ogrid[:height, :width]
        model_pixels = ((xx > min(xs)) & (xx < max(xs)) & (yy > min(ys) + 3) & (yy < max(ys) - 3)
                        & material(initial, GREEN))
        rows = np.flatnonzero(model_pixels.sum(axis=1) >= 10)
        require(len(rows) > height * .4, 'Thin cone is missing from the actual selected front view')
        rows = np.arange(rows[0], rows[-1]+1)

        def point(fraction, mask=model_pixels):
            return center_on_row(mask, int(rows[round(fraction * (len(rows)-1))]))

        brush_points = [point(f) for f in np.linspace(.34, .68, 9)]
        painted_state, painted = drag(app, 'paint', state, initial, model_pixels, brush_points,
                                      outside, GREEN, RED)
        erased_state, erased = drag(app, 'erase', painted_state, painted, model_pixels, brush_points[:5],
                                   outside, RED, GREEN, erase=True)
        require(int(np.count_nonzero(model_pixels & material(erased, RED))) >= 100,
                'Partial erase left no connected Brush region')

        height_tool = app.click('tool.height')
        if height_tool['ui']['rects']['height.bottom_editor']['selected']:
            height_tool = app.click('height.bottom_editor')
        require(not height_tool['ui']['rects']['height.bottom_editor']['selected'],
                'The Height numeric input window still covers the cone')
        app.click('palette.3')
        height_tool = slider(app, 'height.range', .75)
        _, height_y = render_point = point(.86)
        height_point = client_pixel(canvas, *render_point)
        mouse(app, 'move', height_point)
        activity(app, 'render')
        held = mouse(app, 'left_down', height_point)['activity']['painter']
        accepted = held.get('accepted_height_input')
        mouse(app, 'left_up', height_point)
        mouse(app, 'move', outside)
        height_state = app.settled(paint=True)
        require(accepted and accepted['active'] and accepted['metric_valid'] and accepted['replay_hash_valid'] and
                accepted['sample_count'] == 1 and accepted['samples'][0]['target_state'] == YELLOW and
                math.isclose(accepted['samples'][0]['height_mm'], height_tool['painter']['cursor_height']),
                'Height did not accept the actual configured band at the cone hit')
        require_gpu_stroke(height_state)
        stroke = height_state['painter']['last_stroke']
        require(stroke['commit_route'] == 'page_native' and stroke['stroke_id'] == accepted['stroke_id'] and
                stroke['stroke_id'] != erased_state['painter']['last_stroke']['stroke_id'],
                'The accepted Height stroke did not commit a new Page')
        report['accepted_height'] = dict(input=accepted, commit=stroke)
        before_fill = identity(height_state)
        require(before_fill != identity(erased_state), 'Height did not change Page painting')
        height_frame = capture(app, 'height-settled')
        yellow = (model_pixels & material(erased, GREEN) & material(height_frame, YELLOW) &
                  (yy >= height_y - .065 * height) & (yy <= height_y + 2))
        y_band, x_band = np.nonzero(yellow)
        require(len(x_band) >= 100 and np.ptp(x_band) >= 20 and np.ptp(y_band) >= 3,
                'Height band did not visibly recolor a two-dimensional region of the cone')

        app.click('tool.fill')
        app.click('fill.same_color')
        app.click('palette.4')
        fill_point = client_pixel(canvas, *point(.63, model_pixels & material(height_frame, RED)))
        mouse(app, 'move', fill_point)
        deadline = time.monotonic() + 25
        while True:
            activity(app, 'render')
            hover = activity(app, 'page_fill')['page_fill']
            require(hover['state'] != 'rejected', 'Connected Fill rejected: ' + str(hover))
            if hover['state'] == 'ready' and hover['draws'] > 0:
                break
            require(time.monotonic() < deadline, 'Connected Fill did not draw a completed hover')
            time.sleep(.05)
        require(hover['selection_mode'] == 'connected' and hover['selected'] > 1 and hover['edges'] > 0,
                'Connected Fill did not cover a region of adaptive leaves')
        report['fill_hover'] = hover
        capture(app, 'fill-hover')
        down = mouse(app, 'left_down', fill_point)
        mouse(app, 'left_up', fill_point)
        # Each call is a real GUI draw/event turn. Observe the short private
        # residency handoff before settled() resumes its 50 ms polling cadence.
        # The ordinary warning, pixel, publication and history checks still apply.
        for _ in range(12):
            activity(app, 'render')
        mouse(app, 'move', outside)
        fill_state = app.settled(paint=True)
        report['fill_commit'] = connected_fill_receipt(app, hover, down, fill_state)
        filled = identity(fill_state)
        require(filled != before_fill, 'Connected Fill did not change Page painting')
        fill_frame = capture(app, 'fill-settled')
        blue = model_pixels & material(height_frame, RED) & material(fill_frame, BLUE)
        require(int(np.count_nonzero(blue)) >= 100 and (yellow & material(fill_frame, YELLOW)).sum() >= .98 * yellow.sum(),
                'Connected Fill changed the wrong material or lost the Height band')
        report['gpu_pixels'] = dict(height=int(yellow.sum()), fill=int(blue.sum()))
        app.op('undo')
        require(identity(app.settled(paint=True)) == before_fill, 'GPU Undo did not recover the Height/Brush result')
        app.op('redo')
        require(identity(app.settled(paint=True)) == filled, 'GPU Redo did not recover Connected Fill')
        report['gpu_save'] = save(app, gpu_project)
        app.op('project_save', action='release')
        report['gpu_archive'] = adaptive_archive(gpu_project, (YELLOW, BLUE))

        cpu_state(switch(app, False))
        cpu_entry = cpu_state(app.enter())
        cpu_baseline = annotations(cpu_entry)
        require(all(not row[1] for row in cpu_baseline['paint']), 'GPU paint disappeared from the CPU selector')
        app.click('tool.sphere')
        app.click('palette.5')
        slider(app, 'cursor.radius', .38)
        click_at(app, client_pixel(canvas, *point(.22)))
        mouse(app, 'move', outside)
        cpu_edited = annotations(cpu_state(app.settled(paint=True)))
        require(cpu_edited['paint'] != cpu_baseline['paint'] and
                all(cpu_edited[k] == cpu_baseline[k] for k in cpu_baseline if k != 'paint'),
                'Real CPU brush did not change just the expected annotation')
        cpu_frame = capture(app, 'cpu-settled')
        require(int(np.count_nonzero(model_pixels & material(cpu_frame, MAGENTA))) >= 40,
                'CPU edit did not visibly paint the cone')
        app.op('undo')
        require(annotations(cpu_state(app.settled(paint=True))) == cpu_baseline, 'CPU Undo lost the GPU result')
        app.op('redo')
        require(annotations(cpu_state(app.settled(paint=True))) == cpu_edited, 'CPU Redo lost its edit')

        switch(app, True)
        reentered = app.enter()
        require(annotations(reentered) == cpu_edited, 'GPU re-entry changed adaptive CPU annotation')
        gpu_reentry_hash = identity(reentered)
        mouse(app, 'move', outside)
        reentered_frame = capture(app, 'gpu-reentered')
        for color in (YELLOW, BLUE, MAGENTA):
            before = material(cpu_frame, color) & model_pixels
            require(before.sum() >= 40 and (before & material(reentered_frame, color)).sum() >= .95 * before.sum(),
                    f'GPU re-entry lost actual material {color} pixels')
        app.click('tool.sphere')
        app.click('palette.2')
        slider(app, 'cursor.radius', .38)
        click_at(app, client_pixel(canvas, *point(.75)))
        mouse(app, 'move', outside)
        last = app.settled(paint=True)
        require_gpu_stroke(last)
        expected = identity(last)
        require(expected != gpu_reentry_hash, 'GPU brush after CPU editing did not publish')
        final = capture(app, 'final-gpu')
        report['final_save'] = save(app, saved)
        app.op('project_save', action='release')
        report['final_archive'] = adaptive_archive(saved, (RED, YELLOW, BLUE, MAGENTA))
        persisted = annotations(app.state())

    with owned_gui(exe, directory / 'cold-reopen', report.setdefault('cold_reopen', {})) as app:
        app.op('acceleration', enabled=True)
        load(app, saved)
        require(annotations(app.state()) == persisted, 'Cold open changed exact native 3MF annotations')
        require(identity(app.enter()) == expected, 'Cold GPU entry changed Page semantics')
        mouse(app, 'move', outside)
        reopened = capture(app, 'reopened-gpu')
        comparison = {}
        for color in (RED, YELLOW, BLUE, MAGENTA):
            before = model_pixels & material(final, color)
            after = model_pixels & material(reopened, color)
            count = int(np.count_nonzero(before & after))
            require(before.sum() >= 40 and count >= .95 * max(before.sum(), after.sum()),
                    f'Cold GPU entry changed actual material {color} model pixels')
            comparison[color] = dict(before=int(before.sum()), reopened=int(after.sum()), matching=count)
        report['cold_reopen_pixels'] = comparison
        require(sha256(saved) == report['final_archive']['sha256'], 'Cold open modified the saved project')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', required=True, type=Path)
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    exe, directory = args.exe.resolve(), args.output.resolve()
    directory.mkdir(parents=True, exist_ok=False)
    model = directory / 'generated-thin-cone.3mf'
    fixture(model)
    shaders = exe.parent / 'resources/shaders/140/surface_paint'
    shader_paths = sorted(p for p in shaders.glob('*') if p.is_file())
    require((shaders / 'gpu_surface_paint_persistent_hierarchy_work.cs') in shader_paths,
            'Application GPU painting shader resources are unavailable')
    paths = [exe, exe.with_name('CrealityPrint_Slicer.dll'), model, *shader_paths]
    hashes = {str(p): sha256(p) for p in paths}
    sources = source_manifest(ROOT)
    write_json(directory / 'source-manifest.json', sources)
    report = dict(scope='production_adaptive_cone_gui_persistence', status='failed',
                  acceptance_complete=False, full_gate_run=False, gui_fps_measured=False,
                  fixture=dict(facets=FACETS, height_mm=HEIGHT_MM, diameter_mm=DIAMETER_MM),
                  hashes=hashes, source_manifest_sha256=manifest_digest(sources))
    try:
        with gpu_exclusive():
            run(exe, directory, model, report)
        report['status'] = 'passed'
    except Exception:
        report['error'] = traceback.format_exc()
    finally:
        report['artifacts_unchanged'] = hashes == {str(p): sha256(p) for p in paths} and sources == source_manifest(ROOT)
        if not report['artifacts_unchanged']:
            report.update(status='failed')
            report.setdefault('error', 'Source, binaries or shader/fixture inputs changed during verification')
        write_json(directory / 'report.json', report)
    print(report['status'], directory / 'report.json')
    if report.get('error'):
        print(report['error'])
    return 0 if report['status'] == 'passed' else 1


if __name__ == '__main__':
    raise SystemExit(main())
