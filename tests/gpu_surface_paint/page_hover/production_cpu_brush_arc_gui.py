"""Dense CPU Circle/Sphere drags must paint an arc without filling its interior.

Run with --exe <CrealityPrint.exe> --output <new artifact directory> after
closing other app instances. Uses a generated 12-triangle 26 mm cube, an
isolated profile and real wx mouse events; no user projects are required.
"""
import argparse
import math
from pathlib import Path
import sys
import traceback
import zipfile

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / 'tests/gpu_surface_paint/verification'))
from gui_gate import Application, cpu_annotation, require
from gate_support import active_gui_processes, gpu_exclusive, sha256, write_json
from gui_assertions import capture


def fixture(path, *, depth_scale=1):
    vertices = [(-13,-13,0), (13,-13,0), (13,13,0), (-13,13,0),
                (-13,-13,26), (13,-13,26), (13,13,26), (-13,13,26)]
    faces = [(0,2,1), (0,3,2), (4,5,6), (4,6,7), (0,1,5), (0,5,4),
             (1,2,6), (1,6,5), (2,3,7), (2,7,6), (3,0,4), (3,4,7)]
    v = ''.join(f'<vertex x="{x}" y="{y}" z="{z}"/>' for x,y,z in vertices)
    t = ''.join(f'<triangle v1="{a}" v2="{b}" v3="{c}"/>' for a,b,c in faces)
    model = ('<model unit="millimeter" xmlns="http://schemas.microsoft.com/3dmanufacturing/core/2015/02">'
             '<resources><object id="1" type="model" name="CPU arc cube"><mesh><vertices>'+v+
             '</vertices><triangles>'+t+'</triangles></mesh></object></resources><build>'
             f'<item objectid="1" transform="1 0 0 0 {depth_scale} 0 0 0 1 120 120 0"/></build></model>')
    with zipfile.ZipFile(path, 'x', zipfile.ZIP_DEFLATED) as archive:
        archive.writestr('3D/3dmodel.model', model)
        archive.writestr('[Content_Types].xml', '<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types"><Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/><Default Extension="model" ContentType="application/vnd.ms-package.3dmanufacturing-3dmodel+xml"/></Types>')
        archive.writestr('_rels/.rels', '<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Target="/3D/3dmodel.model" Id="rel0" Type="http://schemas.microsoft.com/3dmanufacturing/2013/01/3dmodel"/></Relationships>')


def snapshot(app, output):
    canvas = app.state()['canvas']
    app.op('mouse', event='move', x=canvas['client_width']-2,
           y=canvas['client_height']-2, owned=True)
    app.op('render')
    return capture(app, output)[1]


def check_shape(before, after, cx, cy, radius):
    # Inspect patches safely inside the stroke/empty region, not antialiased edges.
    def patch(image, x, y):
        x, y = round(x), round(y)
        return [image.getpixel((x+dx, y+dy)) for dy in (-1,0,1) for dx in (-1,0,1)]

    interior = [(cx+dx*radius, cy+dy*radius)
                for dx,dy in [(0,0), (0,-.3), (-.3,-.3), (.3,-.3)]]
    arc = [(cx-radius*math.cos(i*math.pi/4), cy-radius*math.sin(i*math.pi/4))
           for i in range(5)]
    for x,y in interior+arc:
        require(all(p[0] > p[1]*1.5 and p[1] > p[2]*1.5
                    for p in patch(before, x, y)), 'Probe is not on the unpainted orange face')
    for x,y in arc:
        require(all(p[2] > 30 and p[2] > p[0]*1.5 and p[2] > p[1]*1.2
                    for p in patch(after, x, y)), 'Arc stroke has a missing blue sample')
    for x,y in interior:
        require(patch(before, x, y) == patch(after, x, y),
                'Arc interior was incorrectly painted (stale deferred drag endpoint)')
    return dict(painted_arc_patches=len(arc), unchanged_interior_patches=len(interior))


def exercise(app, output, report):
    app.enter()
    for event in ('move', 'left_down', 'left_up'):
        app.op('ui', id='cursor.radius', event=event, x_fraction=.23)
        app.op('render')
    state = app.settled(paint=True)
    # A small screen projection makes adjacent drag events fall inside the
    # adaptive sampling interval. Fit-to-selection alone misses the regression.
    for _ in range(35):
        xs, ys = zip(*state['selection_projected_corners'])
        if max(xs)-min(xs) <= 200:
            break
        scale = state['canvas']['scale']
        app.op('mouse', event='wheel', rotation=-120, delta=120,
               x=round((min(xs)+max(xs))/(2*scale)),
               y=round((min(ys)+max(ys))/(2*scale)), owned=True)
        state = app.settled(paint=True)
    require(150 <= max(xs)-min(xs) <= 200, 'Cube must have a small on-screen projection')
    require(1.3 <= state['painter']['cursor_radius'] <= 1.8, 'Unexpected brush radius')
    require(not state['acceleration_enabled'] and not state['painter']['meshes'], 'CPU brush required')
    cx, cy = (min(xs)+max(xs))/2, (min(ys)+max(ys))/2
    radius = min(max(xs)-min(xs), max(ys)-min(ys))*.27
    # Projection coordinates are framebuffer pixels. The main view can be
    # narrower than the client because of the sidebar; that is not DPI scaling.
    scale = state['canvas']['scale']
    report.update(center=[cx,cy], arc_radius_pixels=radius,
                  cursor_radius=state['painter']['cursor_radius'], cases=[])
    for tool, steps, reverse in [('circle',40,False), ('circle',240,False),
                                 ('circle',240,True), ('sphere',240,False)]:
        name = f'{tool}-{steps}-'+('reverse' if reverse else 'forward')
        app.click('erase_all'); app.click('tool.'+tool); app.click('palette.2')
        blank = app.settled(paint=True)
        before = snapshot(app, output/(name+'-before'))
        points = [(round((cx-radius*math.cos(i*math.pi/steps))/scale),
                   round((cy-radius*math.sin(i*math.pi/steps))/scale)) for i in range(steps+1)]
        if reverse:
            points.reverse()
        x,y = points[0]
        app.op('mouse', event='move', x=x, y=y, owned=True)
        app.op('render')
        app.op('mouse', event='left_down', x=x, y=y, owned=True)
        for x,y in points[1:]:
            app.op('mouse', event='drag', x=x, y=y, left=True, owned=True, observation='activity')
        app.op('mouse', event='left_up', x=x, y=y, owned=True)
        painted = app.settled(paint=True)
        after = snapshot(app, output/(name+'-after'))
        require(cpu_annotation(painted) != cpu_annotation(blank), 'Real CPU annotations did not change')
        row = dict(name=name, input_points=len(points),
                   shape=check_shape(before, after, cx, cy, radius))
        if steps == 240 and tool == 'circle' and not reverse:
            app.op('undo')
            require(cpu_annotation(app.settled(paint=True)) == cpu_annotation(blank),
                    'Undo did not restore the entire CPU stroke')
            app.op('redo')
            require(cpu_annotation(app.settled(paint=True)) == cpu_annotation(painted),
                    'Redo did not restore the CPU stroke')
            check_shape(before, snapshot(app, output/(name+'-redo')), cx, cy, radius)
            row['undo_redo'] = 'passed'
        report['cases'].append(row)
        print(name, 'passed', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    output, exe = args.output.resolve(), args.exe.resolve()
    output.mkdir(parents=True, exist_ok=False)
    model = output/'cube.3mf'
    fixture(model)
    report = dict(status='failed', full_gate_run=False,
                  dll_sha256=sha256(exe.with_name('CrealityPrint_Slicer.dll')))
    with gpu_exclusive():
        require(not active_gui_processes(), 'Close user GUI before this isolated regression')
        app = Application.__new__(Application)
        try:
            app.__init__(exe, output/'gui', report, filament_colors=['#FF6600','#0000FF'])
            app.op('acceleration', enabled=False)
            loaded = app.request('trigger_load_project2', dict(file=str(model), discard_preset_changes=True))
            require(loaded['payload']['status'] == 'loaded', 'Cube import failed')
            exercise(app, output, report)
            report['status'] = 'passed'
        except Exception:
            report['error'] = traceback.format_exc()
            print(report['error'], flush=True)
        finally:
            try:
                app.close()
            except Exception:
                report['cleanup_exception'] = traceback.format_exc()
                report['status'] = 'failed'
            write_json(output/'report.json', report)
    print(report['status'], flush=True)
    return 0 if report['status'] == 'passed' else 1


if __name__ == '__main__':
    sys.exit(main())
