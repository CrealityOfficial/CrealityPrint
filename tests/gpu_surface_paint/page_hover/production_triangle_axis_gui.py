"""Triangle drag axis locks through actual CPU/GPU GUI input and saved faces.

The closed 40 mm box has one-square-mm grid cells. The same diagonal input
must paint a column, a row, or a diagonal according to the real checkboxes.
Only the existing test UI rectangle observer is used; no constraint flags or
paint results are injected. Profiles and child processes are test-owned.
"""
import argparse
from pathlib import Path
import re
import sys
import time
import traceback
import xml.etree.ElementTree as ET
import zipfile

from PIL import Image, ImageChops

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / 'tests/gpu_surface_paint/verification'))
from gui_gate import Application, close_after_case, identity, paint_annotations, render_to_client, require
from gate_support import active_gui_processes, gpu_exclusive, sha256, write_json
from production_support_gap_gui import snapshot, NS


def fixture(path, *, step=1, tree=""):
    vertices, indices, faces = [], {}, []

    def vertex(p):
        if p not in indices:
            indices[p] = len(vertices)
            vertices.append(p)
        return indices[p]

    def quad(points):
        a, b, c, d = map(vertex, points)
        faces.extend(((a, b, c), (a, c, d)))

    for x in range(0, 40, step):
        for z in range(0, 40, step):
            quad(((x, 0, z), (x+step, 0, z), (x+step, 0, z+step), (x, 0, z+step)))
            quad(((x, 4, z), (x, 4, z+step), (x+step, 4, z+step), (x+step, 4, z)))
    for p in range(0, 40, step):
        quad(((p, 0, 0), (p, 4, 0), (p+step, 4, 0), (p+step, 0, 0)))
        quad(((p, 0, 40), (p+step, 0, 40), (p+step, 4, 40), (p, 4, 40)))
        quad(((0, 0, p), (0, 0, p+step), (0, 4, p+step), (0, 4, p)))
        quad(((40, 0, p), (40, 4, p), (40, 4, p+step), (40, 0, p+step)))
    edges = {}
    for a, b, c in faces:
        for edge in ((a, b), (b, c), (c, a)):
            edges[edge] = edges.get(edge, 0) + 1
    require(all(n == 1 and edges.get((b, a)) == 1 for (a, b), n in edges.items()),
            'Fixture must be a closed, consistently oriented mesh')
    v = ''.join(f'<vertex x="{x}" y="{y}" z="{z}"/>' for x, y, z in vertices)
    t = ''.join(f'<triangle v1="{a}" v2="{b}" v3="{c}" paint_color="{tree}"/>' for a, b, c in faces)
    model = (f'<model unit="millimeter" xmlns="{NS}"><resources>'
             f'<object id="1" type="model" name="Triangle axis grid"><mesh><vertices>{v}</vertices>'
             f'<triangles>{t}</triangles></mesh></object></resources><build>'
             '<item objectid="1" transform="1 0 0 0 1 0 0 0 1 100 100 0"/></build></model>')
    with zipfile.ZipFile(path, 'x', zipfile.ZIP_DEFLATED) as archive:
        archive.writestr('3D/3dmodel.model', model)
        archive.writestr('[Content_Types].xml', '<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types"><Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/><Default Extension="model" ContentType="application/vnd.ms-package.3dmanufacturing-3dmodel+xml"/></Types>')
        archive.writestr('_rels/.rels', '<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Target="/3D/3dmodel.model" Id="rel0" Type="http://schemas.microsoft.com/3dmanufacturing/2013/01/3dmodel"/></Relationships>')
    return len(faces)


def content(state, gpu):
    return identity(state) if gpu else [row[1:3] for row in paint_annotations(state)['paint']]


def bounds(state):
    xs, ys = zip(*state['selection_projected_corners'])
    canvas = state['canvas']
    return (*render_to_client(canvas, min(xs), min(ys)), *render_to_client(canvas, max(xs), max(ys)))


def enter_triangle(app):
    state = app.enter()
    deadline = time.monotonic() + 5
    while not state['ui']['rects'].get('tool.triangle', {}).get('enabled'):
        require(time.monotonic() < deadline, 'Triangle did not become available after import')
        app.op('render')
        state = app.state()
    app.click('tool.triangle')
    app.click('palette.2')


def gesture(app, box, *, shift=False, release='canvas', held=None):
    left, top, right, bottom = box
    # Slanted input stays clear of the painter panel. Neither endpoint is on
    # an integer grid edge.
    points = [(round(left+(right-left)*(.557+.29*i/8)),
               round(top+(bottom-top)*(.273+.43*i/8))) for i in range(9)]
    x, y = points[0]
    app.op('mouse', event='move', x=x, y=y, shift=shift)
    app.op('render')
    app.op('mouse', event='left_down', x=x, y=y, shift=shift)
    for index, (x, y) in enumerate(points[1:], 1):
        app.op('mouse', event='drag', x=x, y=y, left=True, shift=shift)
        app.op('render')
        if held and index in (4, 8):
            held(index)
    if release == 'undo':
        app.op('undo')
        app.op('mouse', event='left_up', x=x, y=y, shift=shift)
    elif release == 'lost':
        app.op('mouse', event='move', x=x, y=y, shift=shift)
    elif release == 'panel':
        # Triangle's button is disabled while its GPU transaction is captured;
        # use the same enabled panel release target as Application.stroke().
        app.op('ui', id='tool.circle', event='left_up', shift=shift)
    else:
        app.op('mouse', event='left_up', x=x, y=y, shift=shift)
    return app.settled(paint=True)


def image_shape(app, name, box):
    snapshot(app, name)
    image = Image.open(app.directory / (name + '.png')).convert('RGB')
    canvas = app.state()['canvas']
    # The snapshot excludes the sidebar. Convert client points back to its viewport.
    sx = image.width * canvas['scale'] / canvas['render_width']
    sy = image.height * canvas['scale'] / canvas['render_height']
    left, top, right, bottom = box
    # The painter panel overlaps the face's left half and includes a red
    # palette button. Inspect the right half used by all gestures, not UI red.
    crop = image.crop((round((left+(right-left)*.45)*sx), round(top*sy)+3,
                       round(right*sx)-3, round(bottom*sy)-3))
    mask = Image.new('L', crop.size)
    # This fixture uses pure RGB primaries. The committed hierarchy averages
    # five AA taps, so a 3-red/2-green boundary pixel is still majority red.
    # Compare its red contribution with the combined green and blue weights.
    pixels = crop.get_flattened_data() if hasattr(crop, 'get_flattened_data') else crop.getdata()
    mask.putdata([255 if r > 100 and r > g + b else 0 for r, g, b in pixels])
    mask.save(app.directory / (name + '.mask.png'))
    result = mask.getbbox()
    return None if result is None else dict(width=(result[2]-result[0])/sx,
        height=(result[3]-result[1])/sy, pixels=sum(mask.histogram()[1:]), box=list(result))


def held_preview(app, box, axis, gpu, baseline, evidence, *, erase_pixels=None):
    def check(index):
        began = time.monotonic()
        name = f'{axis}-held-{"erase" if erase_pixels else "paint"}-{index}'
        attempt = 0
        while True:
            attempt += 1
            app.op('render')
            state = app.state()
            if gpu:
                require(state['painter']['capturing_buttons'] == 1, 'Held drag lost its input owner')
                require(content(state, True) == baseline, 'Preview published before mouse-up')
            shape = image_shape(app, name + f'-{attempt}', box)
            pixels = shape['pixels'] if shape else 0
            if erase_pixels is None:
                dimension = (shape or {}).get('height' if axis == 'vertical' else 'width', 0)
                ready = dimension >= (box[2]-box[0]) * (.08 if index == 4 else .20)
            else:
                ready = pixels < erase_pixels * (.8 if index == 4 else .10)
            if ready or time.monotonic() - began > 2:
                break
            time.sleep(.025)
        evidence.append(dict(index=index, image=name + f'-{attempt}', shape=shape, observed_ms=1000*(time.monotonic()-began)))
        require(ready, f'{name}: preview did not update while the mouse remained down: {shape}')
        if index == 8 and erase_pixels is None:
            require(pixels > evidence[0]['shape']['pixels'] * 1.4,
                    'Held preview did not grow along the drag')
    return check


def assert_shape(shape, axis, *, extent, thickness):
    require(shape is not None, 'Triangle gesture did not produce visible/saved red faces')
    if axis == 'vertical':
        require(shape['width'] <= thickness and shape['height'] >= extent,
                'Vertical triangle drag escaped its column: ' + str(shape))
    elif axis == 'horizontal':
        require(shape['height'] <= thickness and shape['width'] >= extent,
                'Horizontal triangle drag escaped its row: ' + str(shape))
    else:
        require(shape['width'] >= extent and shape['height'] >= extent,
                'Unchecked triangle drag retained a previous axis lock: ' + str(shape))


def saved_shape(path, facets):
    with zipfile.ZipFile(path) as archive:
        require(archive.testzip() is None, 'Saved 3MF CRC failure')
        meshes = [mesh for name in archive.namelist() if name.endswith('.model')
                  for mesh in ET.fromstring(archive.read(name)).findall('.//{' + NS + '}mesh')]
    require(len(meshes) == 1, 'Saved fixture must contain one mesh')
    mesh = meshes[0]
    vertices = [tuple(float(v.get(k)) for k in ('x', 'y', 'z'))
                for v in mesh.findall('./{' + NS + '}vertices/{' + NS + '}vertex')]
    triangles = mesh.findall('./{' + NS + '}triangles/{' + NS + '}triangle')
    require(len(triangles) == facets, 'Triangle mode changed source geometry')
    colored = []
    for face in triangles:
        code = face.get('paint_color', '')
        require(code in ('', '0', '4', '8'), 'Triangle mode unexpectedly split a source face: ' + code)
        if code == '8':
            colored.extend(vertices[int(face.get(k))] for k in ('v1', 'v2', 'v3'))
    require(colored, 'Export lost triangle paint')
    require(max(v[1] for v in colored)-min(v[1] for v in colored) < 1e-5,
            'Triangle drag painted through the visible face')
    return dict(width=max(v[0] for v in colored)-min(v[0] for v in colored),
                height=max(v[2] for v in colored)-min(v[2] for v in colored))


def run(exe, directory, model, facets, refined, gpu):
    report = dict(id=directory.name, status='failed', gpu=gpu, cases=[], requires_gpu_lifetime_evidence=gpu)
    app = Application.__new__(Application)
    try:
        app.__init__(exe, directory, report, filament_colors=['#00FF00', '#FF0000', '#0000FF'])
        app.op('acceleration', enabled=gpu)
        previous_object = None
        for axis, release in (('vertical', 'canvas'), ('horizontal', 'panel'), ('free', 'lost')):
            # Lost-Up recovery belongs to the GPU queue; CPU uses its normal
            # matching release in all three direction scenarios.
            if not gpu:
                release = 'canvas'
            case = dict(axis=axis, release=release)
            report['cases'].append(case)
            if previous_object is not None:
                app.request('reset_project', dict(skip_confirm=True, silent=True))
            reply = app.request('trigger_load_project2', dict(file=str(model), discard_preset_changes=True))
            require(reply['payload']['status'] == 'loaded', 'Grid import failed')
            deadline = time.monotonic() + 60
            while True:
                state = app.settled(paint=False)
                volumes = state.get('volumes', [])
                if len(volumes) == 1 and volumes[0]['object_id'] != previous_object:
                    break
                require(time.monotonic() < deadline, 'Grid was not installed after import')
                time.sleep(.05)
            previous_object = volumes[0]['object_id']
            require(volumes[0]['source_facets'] == facets, 'Incomplete grid geometry')
            enter_triangle(app)
            for option in ('vertical', 'horizontal'):
                state = app.state()
                if state['ui']['rects']['brush.'+option]['selected'] != (axis == option):
                    app.click('brush.'+option)
            before = app.settled(paint=True)
            require(before['acceleration_enabled'] is gpu, 'Wrong actual acceleration preference')
            require(before['ui']['rects']['tool.triangle']['selected'] and all(
                before['ui']['rects']['brush.'+option]['selected'] == (axis == option)
                for option in ('vertical', 'horizontal')), 'Actual tool/axis checkboxes did not change')
            baseline, box = content(before, gpu), bounds(before)
            case['live_paint'] = []
            painted = gesture(app, box, release=release, held=held_preview(
                app, box, axis, gpu, baseline, case['live_paint']))
            painted_content = content(painted, gpu)
            require(painted_content != baseline, 'Triangle input did not commit')
            case['rendered'] = image_shape(app, axis+'-paint', box)
            assert_shape(case['rendered'], axis, extent=(box[2]-box[0])*.20,
                         thickness=(box[2]-box[0])*.04)
            app.op('undo')
            require(content(app.settled(paint=True), gpu) == baseline, 'Undo did not restore baseline')
            app.op('redo')
            require(content(app.settled(paint=True), gpu) == painted_content, 'Redo changed triangle paint')
            case['live_erase'] = []
            gesture(app, box, shift=True, held=held_preview(app, box, axis, gpu, painted_content,
                case['live_erase'], erase_pixels=case['rendered']['pixels']))
            require(image_shape(app, axis+'-erase', box) is None, 'Constrained Shift erase left red faces')
            app.op('undo')
            require(content(app.settled(paint=True), gpu) == painted_content, 'Erase Undo lost triangle paint')
            app.op('gizmo', target='none')
            app.settled(paint=False, logical_closed=True)
            path = directory / (axis+'.3mf')
            app.op('save', path=str(path))
            case['saved'] = saved_shape(path, facets)
            assert_shape(case['saved'], axis, extent=8., thickness=1.01)
            case['status'] = 'passed'
        # Mixed pre-existing depth-3 leaves inside much larger source facets.
        # A whole-root analytic preview can pass the plain grid but fails here.
        app.request('reset_project', dict(skip_confirm=True, silent=True))
        app.request('trigger_load_project2', dict(file=str(refined), discard_preset_changes=True))
        deadline = time.monotonic() + 60
        while True:
            state = app.settled(paint=False)
            if len(state.get('volumes', [])) == 1 and state['volumes'][0]['object_id'] != previous_object:
                break
            require(time.monotonic() < deadline, 'Refined fixture import did not complete')
            time.sleep(.05)
        enter_triangle(app)
        for option in ('vertical', 'horizontal'):
            if app.state()['ui']['rects']['brush.'+option]['selected']:
                app.click('brush.'+option)
        before = app.settled(paint=True)
        baseline, box = content(before, gpu), bounds(before)
        case = dict(axis='refined-free', live_paint=[], live_erase=[])
        report['cases'].append(case)
        painted = gesture(app, box, held=held_preview(app, box, 'refined-free', gpu, baseline, case['live_paint']))
        painted_content = content(painted, gpu)
        # Mouse-up re-enables the white Triangle hover outline. Move off the
        # model before comparing paint coverage; the outline is not paint.
        app.op('mouse', event='move', x=round(box[2]+15), y=round(box[1]-15))
        app.settled(paint=True)
        case['rendered'] = image_shape(app, 'refined-committed', box)
        held_pixels = case['live_paint'][-1]['shape']['pixels']
        committed_pixels = case['rendered']['pixels']
        require(abs(held_pixels-committed_pixels) <= .05*committed_pixels,
                'Refined preview did not match actual physical leaf commit; possibly painted whole source roots')
        live_mask = Image.open(directory / (case['live_paint'][-1]['image']+'.mask.png'))
        final_mask = Image.open(directory / 'refined-committed.mask.png')
        changed_pixels = sum(ImageChops.difference(live_mask, final_mask).histogram()[1:])
        case['preview_commit_pixel_difference'] = changed_pixels
        require(changed_pixels <= .05*committed_pixels,
                'Live Triangle preview selected different physical leaves than the final commit')
        require(committed_pixels < .10*(box[2]-box[0])**2, 'Triangle stroke unexpectedly flooded coarse facets')
        app.op('undo')
        require(content(app.settled(paint=True), gpu) == baseline, 'Refined paint Undo lost imported colors')
        app.op('redo')
        require(content(app.settled(paint=True), gpu) == painted_content, 'Refined paint Redo changed leaves')
        gesture(app, box, shift=True, held=held_preview(app, box, 'refined-free', gpu, painted_content,
            case['live_erase'], erase_pixels=committed_pixels))
        require(image_shape(app, 'refined-erased', box) is None, 'Refined live erase left red leaves')
        app.op('undo')
        require(content(app.settled(paint=True), gpu) == painted_content, 'Refined erase Undo lost paint')
        if gpu:
            app.op('undo')
            require(content(app.settled(paint=True), gpu) == baseline, 'Refined baseline before cancellation changed')
            cancelled = gesture(app, box, release='undo')
            require(content(cancelled, gpu) == baseline and cancelled['painter']['queue_pending'] == 0,
                    'Undo during capture retained or published the cancelled input')
            for _ in range(6):
                app.op('render')
                time.sleep(.03)
            require(image_shape(app, 'refined-cancelled', box) is None,
                    'Cancelled Triangle preview remained or reappeared after worker completion')
            case['capture_undo'] = 'passed'
        case['status'] = 'passed'
        text = (directory / 'paint.profile.log').read_text(encoding='utf-8-sig', errors='replace')
        rows = [dict(re.findall(r'\b(\w+)=([^\s]+)', line)) for line in text.splitlines()]
        triangles = [r for r in rows if r.get('phase') == 'gpu_paint_region_queue'
                     and r.get('result') == 'accepted' and r.get('operation') == '4']
        require(len(triangles) == (9 if gpu else 0), 'Triangle input used the wrong CPU/GPU route')
        if gpu:
            receipts = [r for r in rows if r.get('phase') == 'gpu_paint_page_fill'
                        and r.get('result') == 'ready' and r.get('mode') == 'triangle']
            require(len(receipts) == 8 and all(r.get('selector_materialized') == '0' for r in receipts),
                    'GPU triangle did not use the production Page resolver')
            report['triangle_receipts'] = receipts
        report['status'] = 'passed'
    except Exception as error:
        report.update(error=str(error), traceback=traceback.format_exc())
    finally:
        close_after_case(app, report)
        write_json(directory / 'report.json', report)
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    output = args.output.resolve()
    require(not output.exists() and output.is_relative_to(ROOT / 'out'), 'Use a fresh repository out directory')
    with gpu_exclusive():
        require(not active_gui_processes(), 'User GUI must not run concurrently')
        output.mkdir(parents=True)
        model = output / 'triangle-grid.3mf'
        facets = fixture(model)
        source_hash = sha256(model)
        refined = output / 'refined-triangles.3mf'
        # State 3 uses the C extension marker plus a zero nibble, in reverse text order.
        tree = '0C0C443'
        for _ in range(2):
            tree = tree*4 + '3'
        fixture(refined, step=10, tree=tree)
        reports = [run(args.exe.resolve(), output / name, model, facets, refined, gpu)
                   for name, gpu in (('cpu', False), ('gpu', True))]
        require(sha256(model) == source_hash, 'Input fixture changed')
        passed = all(r['status'] == 'passed' for r in reports)
        write_json(output / 'report.json', dict(status='passed' if passed else 'failed', cases=reports,
            fixture_sha256=source_hash, refined_sha256=sha256(refined), exe_sha256=sha256(args.exe),
            dll_sha256=sha256(args.exe.with_name('CrealityPrint_Slicer.dll')),
            source_sha256={str(path.relative_to(ROOT)): sha256(path) for path in (
                Path(__file__).resolve(),
                ROOT / 'src/slic3r/GUI/Gizmos/GLGizmoPainterBase.cpp',
                ROOT / 'src/slic3r/GUI/Gizmos/GLGizmoMmuSegmentation.cpp',
                ROOT / 'src/slic3r/GUI/GpuSurfacePaint/Integration/PainterRegion.cpp',
                ROOT / 'src/slic3r/GUI/GpuSurfacePaint/Integration/PainterQueue.cpp',
                ROOT / 'src/slic3r/GUI/GpuSurfacePaint/Fill/PageFillSession.cpp',
                ROOT / 'src/slic3r/GUI/GpuSurfacePaint/Fill/PageFillSession.hpp',
                ROOT / 'src/slic3r/GUI/GpuSurfacePaint/Fill/PageTrianglePreview.hpp',
                ROOT / 'src/slic3r/GUI/GpuSurfacePaint/Rendering/PendingTrianglePreview.hpp',
                ROOT / 'resources/shaders/140/surface_paint/gpu_paint_gouraud.fs')},
            full_gate_run=False, acceptance_complete=False))
        return 0 if passed else 1


if __name__ == '__main__':
    sys.exit(main())
