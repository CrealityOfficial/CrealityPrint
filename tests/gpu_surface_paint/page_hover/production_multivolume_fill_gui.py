"""A GPU brush followed by connected Fill must work on each part of one object.

The generated two-part cube needs no external fixture. Run after closing other
app instances: --exe <CrealityPrint.exe> --output <new artifact directory>.
"""
import argparse
import copy
import math
from pathlib import Path
import sys
import time
import traceback
import xml.etree.ElementTree as ET
import zipfile

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT/'tests/gpu_surface_paint/verification'))
from gate_support import active_gui_processes, gpu_exclusive, sha256, write_json
from gui_gate import Application, require
from gui_assertions import capture
from production_cpu_brush_arc_gui import fixture as cube_fixture
from cpu_page_fill_batch_gui import page_value


def fixture(path):
    single = path.with_name('single-cube.3mf')
    cube_fixture(single)
    ns = 'http://schemas.microsoft.com/3dmanufacturing/core/2015/02'
    tag = lambda name: '{'+ns+'}'+name
    ET.register_namespace('', ns)
    with zipfile.ZipFile(single) as source, zipfile.ZipFile(path, 'x', zipfile.ZIP_DEFLATED) as output:
        root = ET.fromstring(source.read('3D/3dmodel.model'))
        resources = root.find(tag('resources'))
        second = copy.deepcopy(resources.find(tag('object')))
        second.set('id', '2'); resources.append(second)
        parent = ET.SubElement(resources, tag('object'), id='3', type='model', name='Multipart Fill cubes')
        components = ET.SubElement(parent, tag('components'))
        for object_id,x in [('1',-20), ('2',20)]:
            ET.SubElement(components, tag('component'), objectid=object_id,
                          transform=f'1 0 0 0 1 0 0 0 1 {x} 0 0')
        root.find(tag('build')).find(tag('item')).set('objectid', '3')
        for name in source.namelist():
            output.writestr(name, ET.tostring(root, encoding='utf-8', xml_declaration=True)
                           if name == '3D/3dmodel.model' else source.read(name))


def snapshot(app, output):
    canvas = app.state()['canvas']
    app.op('mouse', event='move', x=canvas['client_width']-2,
           y=canvas['client_height']-2, owned=True)
    app.op('render')
    return capture(app, output)


def stroke(app, points):
    x,y = points[0]
    app.op('mouse', event='move', x=x, y=y, owned=True); app.op('render')
    app.op('mouse', event='left_down', x=x, y=y, owned=True)
    for x,y in points[1:]:
        app.op('mouse', event='drag', x=x, y=y, left=True, owned=True, observation='activity')
    app.op('mouse', event='left_up', x=x, y=y, owned=True)
    return app.settled(paint=True)


def exercise(app, output, report):
    state = app.enter()
    require(len(state['painter']['meshes']) == 2, 'One object with two real parts is required')
    xs,ys = zip(*state['selection_projected_corners'])
    cx,cy = (min(xs)+max(xs))/2, (min(ys)+max(ys))/2
    pixels_per_mm = (max(xs)-min(xs))/66
    scale = state['canvas']['scale']
    centers = [(cx+offset*pixels_per_mm, cy) for offset in (-20,20)]
    points = [[(round((x+3*pixels_per_mm*math.sin(i*2*math.pi/80))/scale),
                round((y+(-6+12*i/80)*pixels_per_mm)/scale)) for i in range(81)] for x,y in centers]
    app.click('tool.circle'); app.click('palette.2')
    initial = page_value(app.settled(paint=True))
    for part in (0,1):
        state = stroke(app, points[part])
        require(state['painter']['last_stroke']['gpu_samples'] > 0, 'Brush did not use GPU')
    painted = page_value(state)
    require(all(a != b for a,b in zip(initial,painted)), 'Both parts must have independent GPU paint')
    report['checks'] = []
    for part in (1,0):
        app.click('tool.fill'); app.click('fill.same_color'); app.click('palette.4')
        before_state = app.settled(paint=True)
        before_value = page_value(before_state)
        _,before,_ = snapshot(app, output/f'part-{part}-before')
        x,y = points[part][40]
        app.op('mouse', event='move', x=x, y=y, owned=True)
        deadline = time.monotonic()+10
        white = 0
        while time.monotonic() < deadline:
            app.op('render')
            hover = app.op('page_fill')['page_fill']
            if hover.get('state') == 'ready' or not hover.get('attached'):
                # The old implementation draws a CPU contour. Keep that path
                # observable so RED fails at the unapplied fill, not at the hover.
                if not hover.get('attached'):
                    time.sleep(.1); app.op('render')
                _,highlight,_ = capture(app, output/f'part-{part}-hover')
                px,py = centers[part]
                extent = 10*pixels_per_mm
                white = sum(min(highlight.getpixel((xx,yy))[:3]) >= 220 and
                            min(before.getpixel((xx,yy))[:3]) < 200
                            for yy in range(round(py-extent),round(py+extent))
                            for xx in range(round(px-extent),round(px+extent)))
                break
            require(hover.get('state') != 'rejected', 'Fill hover was rejected: '+str(hover))
            time.sleep(.02)
        require(white > 20, 'Expected a visible white contour before clicking')
        app.op('mouse', event='left_down', x=x, y=y, owned=True); app.op('render')
        app.op('mouse', event='left_up', x=x, y=y, owned=True)
        after_state = app.settled(paint=True)
        after_value = page_value(after_state)
        _,after,_ = snapshot(app, output/f'part-{part}-filled')
        require(after_value[part] != before_value[part], 'Connected Fill changed no GPU paint on the hit part')
        require(after_value[1-part] == before_value[1-part], 'Fill changed another part')
        require(hover.get('production') is True and hover.get('state') == 'ready' and hover.get('mesh') == part,
                'Hover and click must use the GPU Page source of the hit part')
        for px,py in points[part][10:71:10]:
            color = after.getpixel((round(px*scale), round(py*scale)))
            require(min(color[:3]) > 150 and max(color[:3])-min(color[:3]) < 10,
                    'The connected blue stroke did not become white')
        app.op('undo')
        require(page_value(app.settled(paint=True)) == before_value, 'Undo did not restore both parts exactly')
        app.op('redo')
        require(page_value(app.settled(paint=True)) == after_value, 'Redo did not restore both parts exactly')
        report['checks'].append(dict(part=part, white_contour_pixels=white, fill=True,
                                     other_part_unchanged=True, undo_redo=True, hover=hover))
        print('part', part, 'fill/Undo/Redo passed', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    output,exe = args.output.resolve(),args.exe.resolve()
    output.mkdir(parents=True, exist_ok=False)
    model = output/'multipart.3mf'; fixture(model)
    report = dict(status='failed', full_gate_run=False,
                  dll_sha256=sha256(exe.with_name('CrealityPrint_Slicer.dll')))
    with gpu_exclusive():
        require(not active_gui_processes(), 'Close user GUI before isolated regression')
        app = Application.__new__(Application)
        try:
            app.__init__(exe, output/'gui', report, filament_colors=['#FF6600','#0000FF','#808080','#FFFFFF'])
            app.op('acceleration', enabled=True)
            loaded = app.request('trigger_load_project2', dict(file=str(model), discard_preset_changes=True))
            require(loaded['payload']['status'] == 'loaded', 'Multipart fixture import failed')
            exercise(app, output, report)
            report['status'] = 'passed'
        except Exception:
            report['error'] = traceback.format_exc(); print(report['error'], flush=True)
        finally:
            try:
                app.close()
            except Exception:
                report['cleanup_exception'] = traceback.format_exc(); report['status'] = 'failed'
            write_json(output/'report.json', report)
    print(report['status'], flush=True)
    return 0 if report['status'] == 'passed' else 1


if __name__ == '__main__':
    sys.exit(main())
