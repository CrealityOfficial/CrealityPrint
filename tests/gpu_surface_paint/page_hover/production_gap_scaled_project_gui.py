"""Compare a supplied scaled/painted mesh with independently baked geometry.

Owns two single-instance core 3MF derivatives, preserving the source mesh and
paint_color values. The original project, its four-instance layout and profile
are never modified. Checks actual production Perform/export in CPU and GPU.
"""
import argparse
import copy
import hashlib
import re
from pathlib import Path
import sys
import time
import traceback
import xml.etree.ElementTree as ET
import zipfile

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT/'tests/gpu_surface_paint/verification'))
from gui_gate import Application, require, close_after_case
from gate_support import active_gui_processes, gpu_exclusive, sha256, write_json
from production_project_save_gui import load
from production_support_gap_gui import snapshot, fixture
from production_mixed_delete_gui import paint_tree
from cpu_page_fill_batch_gui import page_value

NS = 'http://schemas.microsoft.com/3dmanufacturing/core/2015/02'
PN = 'http://schemas.microsoft.com/3dmanufacturing/production/2015/06'
ET.register_namespace('', NS)


def fixtures(project, directory):
    with zipfile.ZipFile(project) as source:
        root = ET.fromstring(source.read('3D/3dmodel.model'))
        item = root.find('./{*}build/{*}item')
        obj = next(o for o in root.findall('./{*}resources/{*}object') if o.get('id') == item.get('objectid'))
        component = obj.find('./{*}components/{*}component')
        require(component is not None and component.get('transform') == '1 0 0 0 1 0 0 0 1 0 0 0',
                'This regression expects the supplied identity component transform')
        part = ET.fromstring(source.read(component.get('{'+PN+'}path').lstrip('/')))
        mesh = part.find('.//{*}mesh')
        require(mesh is not None, 'Missing supplied painted mesh')
        transform = [float(v) for v in item.get('transform').split()]
    base = directory/'packaging.3mf'
    fixture(base)
    facets = len(mesh.findall('./{*}triangles/{*}triangle'))
    outputs = []
    for baked in (False, True):
        owned = copy.deepcopy(mesh)
        if baked:
            for vertex in owned.findall('./{*}vertices/{*}vertex'):
                point = [float(vertex.get(k)) for k in ('x', 'y', 'z')]
                for axis, key in enumerate(('x', 'y', 'z')):
                    vertex.set(key, str(sum(transform[row*3+axis]*point[row] for row in range(3))))
        model = ET.Element('{'+NS+'}model', unit='millimeter')
        resources = ET.SubElement(model, '{'+NS+'}resources')
        ET.SubElement(resources, '{'+NS+'}object', id='1', type='model', name='Scaled project gap regression').append(owned)
        build = ET.SubElement(model, '{'+NS+'}build')
        matrix = '1 0 0 0 1 0 0 0 1' if baked else ' '.join(str(v) for v in transform[:9])
        ET.SubElement(build, '{'+NS+'}item', objectid='1', transform=matrix+' 120 120 30')
        path = directory/('baked.3mf' if baked else 'original-scale.3mf')
        with zipfile.ZipFile(base) as packaging, zipfile.ZipFile(path, 'x', zipfile.ZIP_DEFLATED) as output:
            for name in packaging.namelist():
                output.writestr(name, ET.tostring(model, encoding='utf-8', xml_declaration=True)
                                if name.endswith('.model') else packaging.read(name))
        outputs.append(path)
    return outputs, facets


def paint_digest(path):
    codes = []
    with zipfile.ZipFile(path) as archive:
        require(archive.testzip() is None, 'Saved project failed CRC')
        for name in archive.namelist():
            if name.endswith('.model'):
                root = ET.fromstring(archive.read(name))
                codes += [f.get('paint_color', '0') or '0' for f in root.findall('.//{*}triangle')]
    return dict(facets=len(codes), sha256=hashlib.sha256('\n'.join(codes).encode()).hexdigest(),
                semantic_sha256=hashlib.sha256('\n'.join(repr(paint_tree(code)) for code in codes).encode()).hexdigest())


def prepare_gap(app, gpu, facets):
    app.op('view', direction='left', fit='selection')
    # Import completion and the following ImGui enable-state render are
    # distinct events; wait for the actual production button before input.
    deadline = time.monotonic()+60
    while True:
        app.op('render')
        button = app.state()['ui']['rects'].get('tool.gap', {})
        if button.get('visible') and button.get('enabled'):
            break
        require(time.monotonic() < deadline, 'Gap tool did not become enabled after import')
        time.sleep(.02)
    app.click('tool.gap')
    for _ in range(round((5.-app.state()['painter']['gap_area'])/.2)):
        app.wheel_on_canvas('paint', control=True, rotation=120)
    require(abs(app.state()['painter']['gap_area']-5.) < 1e-6, 'Threshold input failed')
    if gpu:
        deadline = time.monotonic()+60
        while time.monotonic() < deadline:
            app.op('render')
            observed = app.op('page_gap')['page_gap']
            require(observed['state'] != 'rejected', 'Real asset Gap rejected: '+str(observed))
            if observed['state'] == 'ready':
                require(observed['scanned_roots'] == facets and observed['candidate_cells'] > 0,
                        'Incomplete or empty real-asset Gap analysis')
                return observed
            time.sleep(.05)
        else:
            raise RuntimeError('Real asset Gap did not become ready')
    return None


def run(exe, directory, project, gpu, facets):
    report = dict(id=directory.name, status='failed', requires_gpu_lifetime_evidence=gpu)
    app = Application.__new__(Application)
    try:
        app.__init__(exe, directory, report, filament_colors=['#00FF00', '#FFFFFF', '#000000', '#FF0000', '#FFFF00'])
        app.op('acceleration', enabled=gpu)
        load(app, project)
        app.enter()
        report['preview'] = prepare_gap(app, gpu, facets)
        snapshot(app, 'preview')
        before_gap = page_value(app.state()) if gpu else None
        app.click('gap.perform')
        if gpu:
            after_gap = page_value(app.state())
            require([v['visible_hash'] for v in before_gap] != [v['visible_hash'] for v in after_gap],
                    'Gap did not change the already converted Page painting')
            report['gap_semantics'] = dict(before=before_gap, after=after_gap)
        app.op('gizmo', target='none')
        app.settled(painter=False, logical_closed=True, timeout=120)
        saved = directory/'performed.3mf'
        app.op('save', path=str(saved))
        report['paint'] = paint_digest(saved)
        if gpu:
            # This receipt precedes Gap and documents any intentionally changed
            # starting value. Do not label comparisons against the unconverted
            # CPU source as semantic equality when the inputs are different.
            rows = [dict(re.findall(r'(\w+)=([^\s]+)', line)) for line in
                    (directory/'paint.profile.log').read_text(errors='replace').splitlines()]
            adopted = [r for r in rows if r.get('phase') == 'gpu_paint_legacy_conversion' and r.get('result') == 'adopted']
            committed = [r for r in rows if r.get('phase') == 'gpu_paint_page_gap_commit' and r.get('result') == 'ready']
            require(committed, 'Missing actual Gap commit receipt')
            require(all(int(r['seq']) < int(committed[0]['seq']) for r in adopted), 'Conversion occurred after Gap')
            report['entry_conversion'] = adopted
        require(report['paint']['facets'] == facets, 'Gap changed source facet count')
        require(report['paint'] != paint_digest(project), 'Perform left all real-asset paint unchanged')
        report['status'] = 'passed'
    except Exception:
        report['error'] = traceback.format_exc()
    finally:
        close_after_case(app, report)
        write_json(directory.parent/(directory.name+'-report.json'), report)
    print(directory.name, report['status'], report.get('error', ''), flush=True)
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', type=Path, required=True)
    parser.add_argument('--project', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    out = args.output.resolve()
    require(not out.exists(), 'Fresh owned output required')
    before = sha256(args.project)
    with gpu_exclusive():
        require(not active_gui_processes(), 'User application must not run concurrently')
        out.mkdir(parents=True)
        projects, facets = fixtures(args.project, out)
        cases = [run(args.exe.resolve(), out/(project.stem+('-gpu' if gpu else '-cpu')), project, gpu, facets)
                 for project in projects for gpu in (False, True)]
        passed = all(case['status'] == 'passed' for case in cases)
        # First pin scale invariance separately for each unchanged entry route.
        # GPU's legacy-conversion policy is a different operation from Gap.
        equal = passed and cases[0]['paint'] == cases[2]['paint'] and cases[1]['paint'] == cases[3]['paint']
        cross_equal = passed and cases[0]['paint']['semantic_sha256'] == cases[1]['paint']['semantic_sha256']
        changed_baseline = passed and any(int(r.get('approximate_roots', 0)) > 0 for r in cases[1].get('entry_conversion', []))
        # Scale invariance is checked independently of backend entry policy.
        # Keep the cross-route limitation explicit; never count it as passed.
        cross_status = 'not_comparable_changed_entry_baseline' if changed_baseline else 'passed' if cross_equal else 'failed'
        unchanged = sha256(args.project) == before
        write_json(out/'report.json', dict(status='passed' if equal and cross_status != 'failed' and unchanged else 'failed',
            cases=cases, original_sha256=before, original_unchanged=unchanged,
            same_backend_scale_invariance=equal, cross_backend_semantics_status=cross_status,
            cross_backend_semantics_equal=cross_equal,
            original_cpu_gpu_codes_equal=passed and cases[0]['paint'] == cases[1]['paint'],
            scope='physical-area scale invariance on each production route; cross-backend entry conversion is separate',
            exe_sha256=sha256(args.exe), dll_sha256=sha256(args.exe.with_name('CrealityPrint_Slicer.dll')),
            acceptance_complete=False, full_gate_run=False))
        return 0 if equal and cross_status != 'failed' and unchanged else 1


if __name__ == '__main__':
    sys.exit(main())
