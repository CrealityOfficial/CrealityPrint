"""Physical Gap area through production CPU/GPU preview, Perform and 3MF.

Equivalent boxes encode a 1 mm2 island at different mesh-local scales. The
only changes are in owned 3MF inputs; the test does not inject classifications.
"""
import argparse
from pathlib import Path
import sys
import time
import traceback
import xml.etree.ElementTree as ET
import zipfile

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / 'tests/gpu_surface_paint/verification'))
from gui_gate import (Application, require, close_after_case, identity, non_mmu_page_identity,
                      paint_annotations, render_to_client)
from gate_support import active_gui_processes, gpu_exclusive, sha256, write_json
from production_support_gap_gui import fixture, snapshot
from production_project_save_gui import load
from production_gap_gui import profile_text, validate_ready, wheel
from PIL import Image, ImageChops, ImageStat

NS = 'http://schemas.microsoft.com/3dmanufacturing/core/2015/02'
ET.register_namespace('', NS)


def scaled_fixture(path, scale, target):
    base = path.with_suffix('.base.3mf')
    fixture(base)
    attribute, painted = ('paint_color', '8') if target == 'paint' else ('paint_supports', '4')
    with zipfile.ZipFile(base) as source, zipfile.ZipFile(path, 'x', zipfile.ZIP_DEFLATED) as output:
        for name in source.namelist():
            data = source.read(name)
            if name.endswith('.model'):
                root = ET.fromstring(data)
                for v in root.findall('.//{' + NS + '}vertex'):
                    for k, s in zip(('x', 'y', 'z'), scale):
                        v.set(k, str(float(v.get(k)) / s))
                for face in root.findall('.//{' + NS + '}triangle'):
                    state = face.attrib.pop('paint_supports', None)
                    if state:
                        face.set(attribute, painted)
                root.find('.//{' + NS + '}item').set('transform',
                    f'{scale[0]} 0 0 0 {scale[1]} 0 0 0 {scale[2]} 120 120 0')
                data = ET.tostring(root, encoding='utf-8', xml_declaration=True)
            output.writestr(name, data)


def hole(path, target):
    meshes = []
    with zipfile.ZipFile(path) as archive:
        require(archive.testzip() is None, 'Saved archive failed CRC')
        for name in archive.namelist():
            if name.endswith('.model'):
                meshes += ET.fromstring(archive.read(name)).findall('.//{' + NS + '}mesh')
    require(len(meshes) == 1, 'Expected one persisted mesh')
    mesh = meshes[0]
    vertices = [tuple(float(v.get(k)) for k in ('x', 'y', 'z'))
                for v in mesh.findall('./{' + NS + '}vertices/{' + NS + '}vertex')]
    lo = [min(v[k] for v in vertices) for k in range(3)]
    hi = [max(v[k] for v in vertices) for k in range(3)]
    center = [(a+b)/2 for a, b in zip(lo, hi)]
    attr = 'paint_color' if target == 'paint' else 'paint_supports'
    codes = []
    faces = mesh.findall('./{' + NS + '}triangles/{' + NS + '}triangle')
    require(len(faces) == 60, 'Gap unexpectedly changed fixture topology')
    for face in faces:
        vs = [vertices[int(face.get(k))] for k in ('v1', 'v2', 'v3')]
        if all(abs(v[2]-hi[2]) < (hi[2]-lo[2])*1e-5 and
               all(abs(v[k]-center[k]) <= (hi[k]-lo[k])*.025001 for k in (0, 1)) for v in vs):
            codes.append(face.get(attr, '0') or '0')
    require(len(codes) == 2, 'Missing actual persisted center faces')
    return codes


def threshold(app, target, value, gpu):
    state = app.state()
    current = state['painter']['gap_area']
    # Move off the tool panel, keeping the pointer away from the center sample.
    xs, ys = zip(*state['selection_projected_corners'])
    point = tuple(map(round, render_to_client(state['canvas'],
                      min(xs) + .7 * (max(xs) - min(xs)), (min(ys) + max(ys)) / 2)))
    app.op('mouse', event='move', x=point[0], y=point[1], owned=True, observation='activity')
    app.op('render')
    for _ in range(round(abs(value-current)/.2)):
        wheel(app, point, 120 if value > current else -120, control=True)
    app.settled(painter=target)
    require(abs(app.state()['painter']['gap_area']-value) < 1e-5, 'Threshold input failed')
    if not gpu:
        return None
    deadline = time.monotonic()+45
    while time.monotonic() < deadline:
        app.op('render')
        observation = app.op('page_gap')['page_gap']
        require(observation['state'] != 'rejected', 'Gap rejected: '+str(observation))
        if observation['state'] == 'ready':
            return validate_ready(observation, value, 60)
        time.sleep(.02)
    raise RuntimeError('Gap preview timeout')


def center_image(app, name):
    snapshot(app, name)
    image = Image.open(app.directory/(name+'.png')).convert('RGB')
    xs, ys = zip(*app.state()['selection_projected_corners'])
    x, y = round((min(xs)+max(xs))/2), round((min(ys)+max(ys))/2)
    return image.crop((x-4, y-4, x+4, y+4))


def save(app, name, target):
    app.op('gizmo', target='none')
    app.settled(painter=False, logical_closed=True)
    path = app.directory/name
    app.op('save', path=str(path))
    return path, hole(path, target)


def content(app, gpu, target):
    state = app.state()
    if gpu:
        return identity(state) if target == 'paint' else non_mmu_page_identity(state)
    return [row[1:3] for row in paint_annotations(state)[target]]


def legacy_buffers(text, pid):
    uploaded = retired = uploaded_bytes = 0
    for line in text.splitlines():
        if 'phase=gpu_paint_legacy_' not in line:
            continue
        row = dict(token.split('=', 1) for token in line.split() if '=' in token)
        if row.get('pid') != str(pid):
            continue
        if row.get('phase') == 'gpu_paint_legacy_geometry_upload':
            # The 60-face fixture fits in a single resident batch.
            require(row.get('policy') == 'resident' and int(row['buffer_count']) == int(row['batches']) == 1
                    and 0 < int(row['buffer_bytes']) == int(row['geometry_bytes']),
                    'Invalid CPU geometry upload: ' + line)
            uploaded += int(row['buffer_count'])
            uploaded_bytes += int(row['buffer_bytes'])
        elif row.get('phase') == 'gpu_paint_legacy_buffers_retired':
            require(int(row['count']) > 0 and int(row['live_after_delete']) == 0,
                    'Invalid CPU buffer deletion: ' + line)
            retired += int(row['count'])
            require(retired <= uploaded, 'CPU buffer deleted without matching upload: ' + line)
    require(uploaded > 0 and retired == uploaded,
            f'Missing or unbalanced CPU buffer lifetime: uploaded={uploaded}, retired={retired}')
    return dict(uploaded=uploaded, retired=retired, uploaded_bytes=uploaded_bytes, live_after_delete=0)


def run(exe, directory, model, gpu, target):
    report = dict(id=directory.name, status='failed', gpu=gpu, target=target,
                  requires_gpu_lifetime_evidence=gpu)
    app = Application.__new__(Application)
    try:
        app.__init__(exe, directory, report, filament_colors=['#00FF00', '#FF0000'])
        app.op('acceleration', enabled=gpu)
        load(app, model)
        app.enter(target)
        if target == 'support' and not app.state()['ui']['rects']['support.enabled']['selected']:
            app.click('support.enabled', painter=target)
        baseline = content(app, gpu, target)
        app.op('view', direction='top', fit='selection')
        app.click('tool.gap', painter=target)
        report['below'] = threshold(app, target, .8, gpu)
        before = center_image(app, 'below')
        report['above'] = threshold(app, target, 1.2, gpu)
        after = center_image(app, 'above')
        if gpu:
            require(report['below']['candidate_cells'] == 0, '1 mm2 gap admitted below threshold')
            require(report['above']['candidate_cells'] == 2,
                    '1 mm2 gap missing above threshold: mesh-local area used')
        difference = sum(ImageStat.Stat(ImageChops.difference(before, after)).mean)
        report['preview_center_difference'] = difference
        require(difference > 20, 'Physical Gap preview did not change actual center pixels')
        threshold(app, target, .8, gpu)
        restored = center_image(app, 'below-restored')
        require(sum(ImageStat.Stat(ImageChops.difference(before, restored)).mean) < 2,
                'Threshold preview mutated paint or reused stale classification')
        threshold(app, target, 1.2, gpu)
        require(content(app, gpu, target) == baseline, 'Preview changed actual painting')
        app.click('gap.perform', painter=target)
        changed = content(app, gpu, target)
        require(changed != baseline, 'Perform left painting unchanged')
        app.op('undo')
        app.settled(painter=target)
        undone = content(app, gpu, target)
        require(undone == baseline, 'Undo did not restore actual hole')
        app.op('redo')
        app.settled(painter=target)
        redone = content(app, gpu, target)
        require(redone == changed, 'Redo lost physical Gap fill')
        filled, codes = save(app, 'performed.3mf', target)
        expected = ['8', '8'] if target == 'paint' else ['4', '4']
        require(codes == expected, 'Actual saved Gap faces were not filled: '+str(codes))
        load(app, filled)
        app.enter(target)
        _, reopened = save(app, 'reopened.3mf', target)
        require(reopened == expected, 'Reimport lost physical Gap fill')
        report.update(status='passed', saved=codes, undone=undone, redone=redone, reopened=reopened)
    except Exception:
        report['error'] = traceback.format_exc()
    finally:
        close_after_case(app, report)
        if not gpu and report['status'] == 'passed':
            try:
                report['legacy_buffers'] = legacy_buffers(profile_text(app), app.process.pid)
            except Exception:
                report.update(status='failed', error=traceback.format_exc())
        write_json(directory.parent/(directory.name+'-report.json'), report)
    print(directory.name, report['status'], report.get('error', ''), flush=True)
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--backend', choices=['cpu', 'gpu', 'both'], default='both')
    parser.add_argument('--scales', nargs='+', choices=['small', 'unit', 'large', 'nonuniform'], default=['small'])
    parser.add_argument('--target', choices=['paint', 'support'], default='paint')
    args = parser.parse_args()
    out = args.output.resolve()
    require(not out.exists(), 'Use a fresh output directory')
    scales = dict(small=(.011,)*3, unit=(1.,)*3, large=(10.,)*3, nonuniform=(.011, 2., .5))
    with gpu_exclusive():
        require(not active_gui_processes(), 'User GUI must not run concurrently')
        out.mkdir(parents=True)
        cases = []
        for name in args.scales:
            model = out/(name+'.3mf')
            scaled_fixture(model, scales[name], args.target)
            for gpu in ([False, True] if args.backend == 'both' else [args.backend == 'gpu']):
                cases.append(run(args.exe.resolve(), out/(name+('-gpu' if gpu else '-cpu')), model, gpu, args.target))
        passed = all(case['status'] == 'passed' for case in cases)
        write_json(out/'report.json', dict(status='passed' if passed else 'failed', cases=cases,
            exe_sha256=sha256(args.exe), dll_sha256=sha256(args.exe.with_name('CrealityPrint_Slicer.dll')),
            acceptance_complete=False, full_gate_run=False))
        return 0 if passed else 1


if __name__ == '__main__':
    sys.exit(main())
