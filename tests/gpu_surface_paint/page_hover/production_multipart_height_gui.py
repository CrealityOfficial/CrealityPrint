"""Real GUI regression for Page fill, multipart height and subsequent Triangle gestures."""
import argparse
from copy import deepcopy
from pathlib import Path
import time
import zipfile
import xml.etree.ElementTree as ET

from PIL import Image

from production_triangle_axis_gui import fixture
from production_support_gap_gui import snapshot
from production_project_save_gui import save, export_generic
from gate_support import active_gui_processes, gpu_exclusive, write_json
from gui_gate import Application, close_after_case, identity, render_to_client, require, require_gpu_stroke
from height_section_view import drag


def disconnected_part(mesh):
    # One part with two closed shells at Z = 0..15.2 and 39..40 mm. The
    # high stroke intersects its box but no triangles. It must neither
    # cancel the first part nor add a spurious Undo edge for this part.
    part = ET.fromstring(mesh)
    part.set('id', '4')
    vertices = part.find('mesh/vertices')
    triangles = part.find('mesh/triangles')
    count = len(vertices)
    for v in list(vertices):
        other = deepcopy(v)
        z = float(v.get('z'))
        v.set('z', str(z * .38))
        other.set('z', str(39. + z * .025))
        vertices.append(other)
    for face in list(triangles):
        other = deepcopy(face)
        for key in ('v1', 'v2', 'v3'):
            other.set(key, str(count + int(face.get(key))))
        triangles.append(other)
    return ET.tostring(part, encoding='unicode')


def project(out):
    # The second part is mirrored, rotated and nonuniformly scaled.
    source = out / 'single.3mf'
    fixture(source, step=2, tree='4')
    target = out / 'assembly.3mf'
    with zipfile.ZipFile(source) as original, zipfile.ZipFile(target, 'x', zipfile.ZIP_DEFLATED) as result:
        for name in original.namelist():
            data = original.read(name)
            if name == '3D/3dmodel.model':
                xml = data.decode()
                mesh = xml[xml.index('<object '):xml.index('</resources>')]
                other = mesh.replace('id="1"', 'id="2"', 1)
                other += disconnected_part(mesh)
                assembly = ('<object id="3" type="model" name="Height assembly"><components>'
                            '<component objectid="1" transform="1 0 0 0 1 0 0 0 1 0 0 0"/>'
                            '<component objectid="2" transform="-0.3446827 0 0.0607769 0 1 0 0.086824 0 0.492404 59.7873 0 0"/>'
                            '<component objectid="4" transform=".1 0 0 0 1 0 0 0 1 41 0 0"/>'
                            '</components></object>')
                data = xml.replace('</resources>', other + assembly + '</resources>').replace(
                    '<item objectid="1"', '<item objectid="3"').encode()
            result.writestr(name, data)
    return target


def painted_parts(path):
    with zipfile.ZipFile(path) as archive:
        require(archive.testzip() is None, 'Corrupt archive')
        return [tuple(t.get('paint_color', '') for t in mesh.findall('.//{*}triangle'))
                for name in archive.namelist() if name.endswith('.model')
                for mesh in ET.fromstring(archive.read(name)).findall('.//{*}mesh')]


def check(app, model, output):
    app.op('acceleration', enabled=True)
    loaded = app.request('trigger_load_project2', dict(file=str(model), discard_preset_changes=True), timeout=180)
    require(loaded['payload']['status'] == 'loaded', 'Project load failed')
    app.settled(paint=False)
    app.op('select_object', index=0)
    app.op('gizmo', target='paint')
    app.op('view', direction='front', fit='selection')
    initial = app.settled(paint=True, timeout=90)
    require(len(initial['painter']['meshes']) == 3, 'Expected three parts')
    xs, ys = zip(*initial['selection_projected_corners'])

    def point(t, x=.44):
        u, v = render_to_client(initial['canvas'], min(xs) + (max(xs)-min(xs))*x, max(ys) - (max(ys)-min(ys))*t)
        return dict(x=round(u), y=round(v))

    def stamp(state, label):
        val = identity(state)
        print(label, val, state['painter'].get('last_stroke'), flush=True)
        return val

    for _ in range(10):
        app.op('render')
        if app.state()['ui']['rects'].get('tool.fill', {}).get('enabled'):
            break
    origin = stamp(initial, 'initial')
    app.click('tool.fill')
    app.click('fill.same_color')
    app.click('palette.2')
    fill = drag(app, [point(.7)])
    before = stamp(fill, 'fill')
    require(before != origin, 'Prior fill missing')
    require(fill["painter"]["last_stroke"]["commit_route"] == "page_native", "Prior fill must have native Page history")
    app.click('tool.height')
    for event in ('move', 'left_down', 'left_up'):
        app.op('ui', id='height.range', event=event, x_fraction=.83, y_fraction=.5, owned=True)
        app.op('render')
    app.click('palette.3')
    high = drag(app, [point(.77)])
    high_id = stamp(high, 'only high part')
    require(before[0] != high_id[0] and before[1:] == high_id[1:],
            'Height after GPU fill must change only the tall, connected part')
    require_gpu_stroke(high)
    app.click('palette.4')
    path = [point(t) for t in (.74, .63, .52, .41, .32)]
    app.op('mouse', event='move', owned=True, **path[0])
    app.op('render')
    app.op('mouse', event='left_down', owned=True, **path[0])
    try:
        for pt in path[1:]:
            app.op('mouse', event='drag', left=True, owned=True, **pt)
        app.op('render')
        snapshot(app, 'drag')
        require(identity(app.state()) == high_id, 'Drag published a part before Up')
    finally:
        app.op('mouse', event='left_up', owned=True, **path[-1])
    painted = app.settled(paint=True, timeout=90)
    painted_ids = stamp(painted, 'crossed all parts')
    require(all(a != b for a, b in zip(high_id, painted_ids)), 'All parts must be painted in one drag')
    require_gpu_stroke(painted)
    snapshot(app, 'committed')
    for name in ('drag', 'committed'):
        with Image.open(app.directory / (name + '.png')) as image:
            for x, z in ((.5, .405), (.87, .405), (.68, .35)):
                # The snapshot covers only the GL viewport, while the native
                # client may also contain the right-hand controls.
                px = min(xs) + (max(xs) - min(xs)) * x
                py = max(ys) - (max(ys) - min(ys)) * z
                rgb = image.getpixel((round(px * image.width / initial['canvas']['render_width']),
                                      round(py * image.height / initial['canvas']['render_height'])))[:3]
                print(name, x, rgb, flush=True)
                require(rgb[0] > 80 and rgb[1] > 60 and rgb[2] < min(rgb[0], rgb[1]) / 2,
                        f'{name} missed the selected color on part at {x}')
    unchanged = drag(app, path)
    require(identity(unchanged) == painted_ids and unchanged['snapshot_time'] == painted['snapshot_time'],
            'Painting the same range again created an extra action')
    erased = drag(app, list(reversed(path)), erase=True)
    clear = stamp(erased, 'erase')
    require(all(a != b for a, b in zip(clear, painted_ids)), 'Erase missed a part')
    require_gpu_stroke(erased)
    for op, expected in [('undo', painted_ids), ('undo', high_id), ('undo', before),
                         ('redo', high_id), ('redo', painted_ids), ('redo', clear), ('undo', painted_ids)]:
        app.op(op)
        actual = stamp(app.settled(paint=True, timeout=90), op)
        require(actual == expected, f'{op} restored {actual} instead of {expected}')
        if op == 'undo' and expected == high_id:
            # The two shorter parts are back at their exact import origins.
            # Saving this mixed state must not invalidate their Redo branch.
            save(app, output / 'restored.3mf')
            restored = painted_parts(output / 'restored.3mf')
            require(len(restored) == 3 and sum(len(set(part)) == 1 for part in restored) == 2,
                    'Saving after Undo overwrote an untouched imported part')
    save(app, output / 'painted.3mf')
    export_generic(app, output / 'generic.3mf')
    require(identity(app.settled(paint=True)) == painted_ids, 'Saving changed the painted result')
    stored = painted_parts(output / 'painted.3mf')
    require(len(stored) == 3 and all(len(set(part)) > 1 for part in stored) and
            stored == painted_parts(output / 'generic.3mf'), 'Saved or exported annotation mismatch')
    for op, target in [('undo', high_id), ('redo', painted_ids)]:
        app.op(op)
        require(stamp(app.settled(paint=True), 'after save ' + op) == target, 'Saving broke ' + op)
    # Cross the screen gap and finish on the scaled part. Cancel one active
    # gesture, then save the next one immediately on release without settling.
    app.click('palette.3')
    for cancel in (True, False):
        start, end = point(.12, .52), point(.32, .87)
        app.op('mouse', event='move', owned=True, **start)
        app.op('render')
        app.op('mouse', event='left_down', owned=True, **start)
        try:
            app.op('mouse', event='drag', left=True, owned=True, **end)
            app.op('render')
            if cancel:
                app.op('undo')
        finally:
            app.op('mouse', event='left_up', owned=True, **end)
        if cancel:
            require(identity(app.settled(paint=True)) == painted_ids, 'Cancelled gesture changed a part')
            continue
        save(app, output / 'during.3mf')
    branch = app.settled(paint=True)
    require_gpu_stroke(branch)
    branch_ids = stamp(branch, 'crossing gap')
    require(all(a != b for a, b in zip(branch_ids, painted_ids)), 'Pointer transfer missed a part')
    require(not branch['can_redo'], 'New painting retained the abandoned Redo branch')
    branch_parts = painted_parts(output / 'during.3mf')
    require(all(a != b for a, b in zip(branch_parts, stored)),
            'Deferred save did not include the complete gesture')
    app.op('undo')
    require(identity(app.settled(paint=True)) == painted_ids, 'Undo after a new branch did not restore all parts')
    app.op('redo')
    require(identity(app.settled(paint=True)) == branch_ids, 'Redo after a new branch failed')

    # All three parts now own Page history. A legacy Triangle fallback would
    # reject the click before capture, leaving the previous height profile.
    app.click('tool.triangle')
    app.click('palette.2')
    previous = app.settled(paint=True)
    require(previous['ui']['rects']['tool.triangle']['selected'], 'Triangle tool unavailable')
    history = [branch_ids]
    for part, points in enumerate(([point(.44, .456)],
                                   [point(.236, x) for x in (.81, .84, .87, .90, .92)])):
        app.op('mouse', event='move', owned=True, **points[0])
        deadline = time.monotonic() + 5
        while True:
            app.op('render', observation='activity')
            hover = app.op('page_fill', observation='activity')['page_fill']
            if hover['state'] == 'ready' and hover['mesh'] == part:
                break
            require(time.monotonic() < deadline, f'No Triangle contour on part {part}: {hover}')
        require(hover['selection_mode'] == 'triangle' and hover['selected'] == 1 and hover['edges'] == 3,
                'Hover did not outline exactly one triangle')
        current = drag(app, points)
        ids = stamp(current, f'triangle on part {part}')
        changed = [i for i, (a, b) in enumerate(zip(history[-1], ids)) if a != b]
        require(len(ids) == 3 and changed == [part], f'Triangle on part {part} changed {changed}')
        stroke = current['painter']['last_stroke']
        require(stroke['stroke_id'] != previous['painter']['last_stroke']['stroke_id'] and
                stroke['commit_route'] == 'page_native', 'Triangle did not commit a new Page stroke')
        require_gpu_stroke(current)
        history.append(ids)
        previous = current
    for op, index in [('undo', 1), ('undo', 0), ('redo', 1), ('redo', 2)]:
        app.op(op)
        require(identity(app.settled(paint=True)) == history[index], f'Triangle {op} lost part history')
    save(app, output / 'triangles.3mf')
    final_parts = painted_parts(output / 'triangles.3mf')
    require(list(map(len, final_parts)) == list(map(len, branch_parts)), 'Triangle changed source geometry')
    changes = [sum(a != b for a, b in zip(old, new)) for old, new in zip(branch_parts, final_parts)]
    print('Saved Triangle changes per part', changes, flush=True)
    require(len(changes) == 3 and changes[0] == 1 and changes[1] > 1 and changes[2] == 0,
            f'Saved Triangle click, drag and untouched part have unexpected face counts: {changes}')
    app.op('gizmo', target='none')
    app.settled(painter=False, logical_closed=True, timeout=90)
    again = app.enter()
    require(identity(again) == history[-1], 'Leaving the painter lost a part')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--executable', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    with gpu_exclusive():
        require(not active_gui_processes(), 'Another CrealityPrint instance is active')
        output = args.output.resolve()
        output.mkdir(parents=True)
        report = {'id': 'multi-height'}
        app = Application.__new__(Application)
        try:
            app.__init__(args.executable.resolve(), output / 'gui', report,
                         filament_colors=['#00FF00', '#FF0000', '#0000FF', '#EEC100'])
            check(app, project(output), output)
            report['status'] = 'passed'
        except Exception as exc:
            report['status'] = 'failed'
            report['error'] = str(exc)
            raise
        finally:
            try:
                close_after_case(app, report)
            finally:
                write_json(output / 'report.json', report)
        require(report.get('status') != 'failed', report.get('error', 'Close failed'))
        print('PASS multipart height and Triangle history')


if __name__ == '__main__':
    main()
