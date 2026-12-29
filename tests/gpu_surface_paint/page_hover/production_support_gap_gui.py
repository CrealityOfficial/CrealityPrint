"""Bug 18730: actual support Gap preview/Perform, history and saved 3MF.

A closed unscaled box has an exactly 1 mm2 unpainted island. A native right
brush first creates Page-owned paint away from that island. The regression
catches a missing support Page admission, a legacy Perform button, or lost
history/publication by checking the actual exported center faces.
"""
from pathlib import Path
import argparse
import sys
import json
import zipfile
import math
import traceback
import time
import re
import xml.etree.ElementTree as ET
from PIL import Image

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / 'tests/gpu_surface_paint/verification'))
from gui_gate import (Application, require, require_gpu_stroke, close_after_case,
    non_mmu_page_identity, paint_annotations, require_unchanged_channels)
from gate_support import active_gui_processes, gpu_exclusive, sha256, write_json
from production_gap_gui import validate_ready

NS = 'http://schemas.microsoft.com/3dmanufacturing/core/2015/02'

def fixture(path):
    grid=(-10.,-.5,.5,10.);vertices=[];ids={};faces=[]
    def vertex(p):
        if p not in ids:ids[p]=len(vertices);vertices.append(p)
        return ids[p]
    def quad(points,state):
        q=[vertex(p) for p in points]
        faces.extend(((q[0],q[1],q[2],state),(q[0],q[2],q[3],state)))
    for i in range(3):
        for j in range(3):
            a,b=grid[i:i+2];c,d=grid[j:j+2]
            quad(((a,c,5.),(b,c,5.),(b,d,5.),(a,d,5.)),0 if i==j==1 else 1)
            quad(((a,c,0.),(a,d,0.),(b,d,0.),(b,c,0.)),1)
    for i in range(3):
        a,b=grid[i:i+2]
        quad(((a,-10.,0.),(b,-10.,0.),(b,-10.,5.),(a,-10.,5.)),1)
        quad(((a,10.,0.),(a,10.,5.),(b,10.,5.),(b,10.,0.)),1)
        quad(((-10.,a,0.),(-10.,a,5.),(-10.,b,5.),(-10.,b,0.)),1)
        quad(((10.,a,0.),(10.,b,0.),(10.,b,5.),(10.,a,5.)),1)
    edges={}
    for a,b,c,state in faces:
        for edge in ((a,b),(b,c),(c,a)):edges[edge]=edges.get(edge,0)+1
    require(all(n==1 and edges.get((b,a))==1 for (a,b),n in edges.items()),'Fixture must be closed/reciprocal')
    v=''.join(f'<vertex x="{x}" y="{y}" z="{z}"/>' for x,y,z in vertices)
    t=''.join(f'<triangle v1="{a}" v2="{b}" v3="{c}"'+(' paint_supports="4"' if s else '')+'/>' for a,b,c,s in faces)
    model=f'<model unit="millimeter" xmlns="{NS}"><resources><object id="1" type="model" name="Support gap 1 square mm"><mesh><vertices>{v}</vertices><triangles>{t}</triangles></mesh></object></resources><build><item objectid="1" transform="1 0 0 0 1 0 0 0 1 120 120 0"/></build></model>'
    with zipfile.ZipFile(path,'x',zipfile.ZIP_DEFLATED) as z:
        z.writestr('3D/3dmodel.model',model)
        z.writestr('[Content_Types].xml','<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types"><Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/><Default Extension="model" ContentType="application/vnd.ms-package.3dmanufacturing-3dmodel+xml"/></Types>')
        z.writestr('_rels/.rels','<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Target="/3D/3dmodel.model" Id="rel0" Type="http://schemas.microsoft.com/3dmanufacturing/2013/01/3dmodel"/></Relationships>')

def hole(path):
    meshes=[]
    with zipfile.ZipFile(path) as z:
        require(z.testzip() is None,'3MF ZIP CRC failed')
        for name in z.namelist():
            if name.endswith('.model'):meshes.extend(ET.fromstring(z.read(name)).findall('.//{'+NS+'}mesh'))
    require(len(meshes)==1,'Fixture must have one exported mesh')
    m=meshes[0];v=[tuple(float(a.attrib[k]) for k in ('x','y','z')) for a in m.findall('./{'+NS+'}vertices/{'+NS+'}vertex')]
    center=[(min(p[k] for p in v)+max(p[k] for p in v))/2 for k in range(3)]
    zmax=max(p[2] for p in v);codes=[];area=0.
    for t in m.findall('./{'+NS+'}triangles/{'+NS+'}triangle'):
        p=[v[int(t.attrib[k])] for k in ('v1','v2','v3')]
        if all(abs(q[2]-zmax)<1e-6 and abs(q[0]-center[0])<=.500001 and abs(q[1]-center[1])<=.500001 for q in p):
            codes.append(t.get('paint_supports','0') or '0')
            u=[p[1][i]-p[0][i] for i in range(3)];w=[p[2][i]-p[0][i] for i in range(3)]
            cross=(u[1]*w[2]-u[2]*w[1],u[2]*w[0]-u[0]*w[2],u[0]*w[1]-u[1]*w[0])
            area+=math.sqrt(sum(x*x for x in cross))*.5
    require(len(codes)==2 and abs(area-1.)<1e-6,'Original one-square-mm gap geometry changed')
    return {'codes':codes,'area_mm2':area,'filled':codes==['4','4']}

def snapshot(app,name):
    s=app.op('snapshot',prefix=str(app.directory/name))['snapshot']
    Image.frombytes('RGBA',(s['width'],s['height']),Path(s['rgba_path']).read_bytes()).transpose(Image.Transpose.FLIP_TOP_BOTTOM).save(app.directory/(name+'.png'))
    return s


def ready(app, threshold):
    deadline = time.monotonic() + 30
    while time.monotonic() < deadline:
        app.op('render')
        value = app.op('page_gap')['page_gap']
        require(value.get('attached'), 'Support Gap has no production Page session')
        require(value.get('state') != 'rejected', 'Support Gap rejected: ' + str(value))
        if value.get('state') == 'ready':
            validate_ready(value, threshold, 60)
            return value
        time.sleep(.02)
    raise RuntimeError('Support Gap preview did not become ready')


def threshold(app, value):
    current = app.state()['painter']['gap_area']
    count = round(abs(value - current) / .2)
    for _ in range(count):
        app.wheel_on_canvas('support', control=True, rotation=120 if value > current else -120)
    state = app.settled(painter='support')
    require(abs(state['painter']['gap_area'] - value) < 1e-6, 'Wrong actual Gap threshold')
    return state


def save(app, name):
    app.op('gizmo', target='none')
    closed = app.settled(painter=False, logical_closed=True)
    path = app.directory / name
    app.op('save', path=str(path))
    return path, hole(path), closed


def run(exe, directory, model, gpu, overhang_only=False):
    report = dict(id='support_gap_18730', status='running', gpu=gpu,
                  overhang_only=overhang_only, requires_gpu_lifetime_evidence=gpu)
    app = Application.__new__(Application)
    try:
        app.__init__(exe, directory, report)
        app.op('acceleration', enabled=gpu)
        loaded = app.request('trigger_load_project2', dict(file=str(model), discard_preset_changes=True))
        require(loaded['payload']['status'] == 'loaded', 'Fixture import failed')
        state = app.enter('support')
        channels = paint_annotations(state)
        if not state['ui']['rects']['support.enabled']['selected']:
            app.click('support.enabled', painter='support')
        app.op('view', direction='top', fit='selection')
        state = app.settled(painter='support')
        xs, ys = zip(*state['selection_projected_corners'])
        c = state['canvas']
        x = round((min(xs) + (max(xs)-min(xs))*.75)*c['client_width']/c['render_width'])
        y = round((min(ys) + (max(ys)-min(ys))*.75)*c['client_height']/c['render_height'])
        for event in ('move', 'right_down', 'right_up'):
            app.op('mouse', event=event, x=x, y=y)
            app.op('render')
        brush = app.settled(painter='support')
        report['brush'] = brush
        if gpu:
            require_gpu_stroke(brush)
            identity = non_mmu_page_identity(brush)
        snapshot(app, 'brush')
        app.click('tool.gap', painter='support')
        if overhang_only:
            toggled = app.click('support.overhang_only', painter='support')
            require(toggled['ui']['rects']['support.overhang_only']['selected'], 'Overhang-only was not enabled')
        threshold(app, .8)
        if gpu:
            report['small_threshold'] = ready(app, .8)
            require(report['small_threshold']['candidate_cells'] == 0,
                    'A 1 mm2 island must not be filled at 0.8 mm2')
            require(non_mmu_page_identity(app.state()) == identity, 'Preview modified Page paint')
        threshold(app, 5.)
        if gpu:
            report['preview'] = ready(app, 5.)
            require(report['preview']['candidate_cells'] >= 2, 'Gap preview omitted the known island')
            require(non_mmu_page_identity(app.state()) == identity, 'Threshold modified Page paint')
        snapshot(app, 'preview')
        after = app.click('gap.perform', painter='support')
        report['after'] = after
        if gpu:
            require_gpu_stroke(after)
            filled_identity = non_mmu_page_identity(after)
            require(filled_identity != identity, 'Perform did not change actual Page paint')
            # Undo the Gap transaction alone; the previous right brush must survive.
            app.op('undo')
            undone = app.settled(painter='support')
            require(non_mmu_page_identity(undone) == identity, 'Gap Undo lost the preceding brush')
            app.op('redo')
            redone = app.settled(painter='support')
            require(non_mmu_page_identity(redone) == filled_identity, 'Gap Redo differs from Perform')
            report['history'] = dict(before=identity, filled=filled_identity,
                                     undo=non_mmu_page_identity(undone), redo=non_mmu_page_identity(redone))
        app.click('tool.circle', painter='support')
        snapshot(app, 'after')
        path, exported, closed = save(app, 'after.3mf')
        report['saved_hole'] = exported
        require(exported['filled'], 'Actual saved support island was not filled')
        require_unchanged_channels(channels, paint_annotations(closed), 'support')
        imported = app.request('trigger_load_project2', dict(file=str(path), discard_preset_changes=True))
        require(imported['payload']['status'] == 'loaded', 'Saved Gap project did not reload')
        reentered = app.enter('support')
        report['reentry_settled'] = not reentered['painter']['busy']
        _, reopened, _ = save(app, 'reopened.3mf')
        require(reopened == exported, 'Reload/save lost the filled support island')
        report['reopened_hole'] = reopened
        if gpu:
            text = (directory/'paint.profile.log').read_text(encoding='utf-8', errors='replace')
            rows = [dict(re.findall(r'\b(\w+)=([^\s]+)', line)) for line in text.splitlines()]
            rows = [row for row in rows if row.get('pid') == str(app.process.pid)]
            receipts = [r for r in rows if r.get('phase') == 'gpu_paint_page_gap_commit' and r.get('result') == 'ready']
            require(len(receipts) == 1 and receipts[0].get('preview_plan_reused') == '1' and
                    receipts[0].get('selector_materialized') == '0', 'Gap did not consume its exact Page preview')
            require(not any(r.get('phase') == 'gpu_paint_queue' and r.get('result') == 'paused' for r in rows),
                    'Gap paused the queue')
            report['commit_receipt'] = receipts[0]
        report['status'] = 'passed'
    except Exception as error:
        report.update(status='failed', error=str(error), traceback=traceback.format_exc())
    finally:
        try:
            close_after_case(app, report)
        except Exception as error:
            report.update(status='failed', cleanup_error=str(error))
        write_json(directory.parent/(directory.name+'-report.json'), report)
    print(directory.name, report['status'], report.get('error', ''), flush=True)
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--cpu-control', action='store_true')
    parser.add_argument('--overhang-only', action='store_true')
    args = parser.parse_args()
    out, exe = args.output.resolve(), args.exe.resolve()
    require(not out.exists(), 'Use a fresh output directory')
    with gpu_exclusive():
        require(not active_gui_processes(), 'User GUI must not run concurrently')
        out.mkdir(parents=True)
        model = out/'known-gap.3mf'
        fixture(model)
        require(hole(model)['codes'] == ['0', '0'], 'Input island must be unpainted')
        inputs = [exe, exe.with_name('CrealityPrint_Slicer.dll'), Path(__file__).resolve()]
        inputs += [ROOT/p for p in (
            'src/slic3r/GUI/Gizmos/GLGizmoFdmSupports.cpp',
            'src/slic3r/GUI/Gizmos/GLGizmoPainterBase.hpp',
            'src/slic3r/GUI/GpuSurfacePaint/Integration/PainterPageFill.cpp',
            'src/slic3r/GUI/GpuSurfacePaint/Integration/PainterRegion.cpp',
            'src/slic3r/GUI/GpuSurfacePaint/Integration/PainterQueue.cpp',
            'src/slic3r/GUI/GpuSurfacePaint/Integration/PainterIntegration.cpp')]
        hashes = {str(p): sha256(p) for p in inputs}
        results = [run(exe, out/'gpu', model, True, args.overhang_only)]
        if args.cpu_control:
            results.append(run(exe, out/'cpu', model, False, args.overhang_only))
        unchanged = all(sha256(Path(p)) == h for p, h in hashes.items())
        passed = unchanged and all(r['status'] == 'passed' for r in results)
        write_json(out/'report.json', dict(status='passed' if passed else 'failed', inputs=hashes,
            inputs_unchanged=unchanged, fixture_sha256=sha256(model), cases=results,
            acceptance_complete=False, full_gate_run=False))
        return 0 if passed else 1


if __name__ == '__main__':
    sys.exit(main())

