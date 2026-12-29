"""Exact native import above two million nodes through the real GUI.

The owned closed-box 3MF contains six depth-9 color trees and one oblique
native bisection boundary. It must cancel preparation without changing painting
or history, reenter GPU painting, preserve brush Undo/Redo, and release its owned
process. It does not change installed user settings.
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
sys.path.insert(0, str(ROOT / 'tests/gpu_surface_paint/page_hover'))
from gui_gate import Application, require, require_gpu_stroke, identity, close_after_case
from gate_support import active_gui_processes, gpu_exclusive, sha256, write_json
from production_support_gap_gui import fixture, snapshot
from production_project_save_gui import load
from production_entry_gui import annotation_content, profile_rows

NS = 'http://schemas.microsoft.com/3dmanufacturing/core/2015/02'
ET.register_namespace('', NS)


def large_fixture(path):
    base = path.with_suffix('.base.3mf')
    fixture(base)
    tree = '88443'
    for _ in range(8):
        tree = tree * 4 + '3'
    require(len(tree) == 349525, 'Fixture red tree must have 349525 nodes')
    with zipfile.ZipFile(base) as source, zipfile.ZipFile(path, 'x', zipfile.ZIP_DEFLATED) as output:
        for name in source.namelist():
            data = source.read(name)
            if name.endswith('.model'):
                model = ET.fromstring(data)
                for index, face in enumerate(model.findall('.//{' + NS + '}triangle')):
                    face.attrib.pop('paint_supports', None)
                    face.set('paint_color', tree if index < 6 else '841' if index == 6 else '4')
                data = ET.tostring(model, encoding='utf-8', xml_declaration=True)
            output.writestr(name, data)


def verify_native_entry(entered, original, rows):
    require(annotation_content(entered) == annotation_content(original),
            'Exact native entry changed original annotations')
    require(not any(r.get('phase') == 'gpu_paint_legacy_conversion' for r in rows),
            'Valid native adaptive entry invoked approximate conversion')
    require(not any(r.get('result') == 'cpu_fallback' for r in rows), 'Entry fell back to CPU')
    volumes = {(str(v['object_id']), str(v['volume_id'])) for v in original['volumes']}
    starts = [r for r in rows if r.get('phase') == 'gpu_paint_entry_import'
              and r.get('result') == 'cpu_started' and r.get('project_id') == str(original['project_id'])
              and (r.get('object_id'), r.get('volume_id')) in volumes]
    require(len(starts) == 1, 'Reentry lacks its current project/volume native worker start')
    start = starts[0]
    ready = [r for r in rows if r.get('phase') == 'gpu_paint_entry_import'
             and r.get('result') == 'cpu_finished' and r.get('status') == 'imported_complete'
             and int(r.get('seq', 0)) > int(start['seq'])
             and (r.get('volume_id'), r.get('target')) == (start['volume_id'], start['target'])]
    require(len(ready) == 1 and int(ready[0]['source_nodes']) > 2000000
            and int(ready[0]['completed_roots']) == 60,
            'Entry lacks its complete native import receipt above two million source nodes')
    meshes = entered['painter']['meshes']
    require(entered['acceleration_enabled'] and meshes
            and all(m['page_native'] and m['residency_semantic_valid']
                    and m['last_render_used_gpu'] for m in meshes)
            and sum(m['residency_semantic']['nodes'] for m in meshes) > 2000000,
            'Entry did not reach the complete actual GPU authority and rendering')
    return ready[0]


def cancel_preparation(app, original):
    app.op('select_all')
    app.op('view', direction='front', fit='selection')
    app.op('render')
    before = app.state()
    app.op('gizmo', target='paint')
    deadline = time.monotonic() + 90
    while True:
        preparation = app.op('preparation')['preparation']
        if preparation['open']:
            app.op('preparation', action='cancel')
            break
        state = app.state()
        require(not (state.get('paint_on') and state.get('painter', {}).get('can_begin')),
                'Entry completed before native preparation cancellation was observed')
        require(time.monotonic() < deadline, 'Native preparation barrier did not open')
        app.op('render')
    while True:
        app.op('render')
        closed = app.state()
        if not closed['paint_on'] and not app.op('preparation')['preparation']['open']:
            break
        require(time.monotonic() < deadline, 'Cancelled native preparation did not release its barrier')
        time.sleep(.05)
    require(annotation_content(closed) == annotation_content(original),
            'Cancelling native preparation changed original painting')
    require(closed['gpu_paint_native_owners'] == 0, 'Cancelled preparation retained native owners')
    require(closed['application_history'] == before['application_history']
            and closed['can_redo'] == before['can_redo'],
            'Cancelling native preparation changed Undo/Redo history')
    return dict(observed_preparation=preparation, before=before, closed=closed)


def run(exe, directory, model):
    report = dict(id=directory.name, status='failed', requires_gpu_lifetime_evidence=True)
    app = Application.__new__(Application)
    try:
        app.__init__(exe, directory, report, filament_colors=['#00FF00', '#FF0000', '#0000FF'])
        app.op('acceleration', enabled=True)
        load(app, model)
        deadline = time.monotonic() + 90
        while True:
            loaded = app.settled(paint=False)
            if loaded.get('object_count') == 1 and loaded.get('volumes'):
                break
            require(time.monotonic() < deadline, 'Asynchronous project load did not install the model')
            time.sleep(.05)
        require(sum(v['source_facets'] for v in loaded['volumes']) == 60, 'Loaded fixture geometry is incomplete')
        report['cancellation'] = cancel_preparation(app, loaded)
        start_seq = max((int(r.get('seq', 0)) for r in profile_rows(app)), default=0)
        entered = app.enter()
        rows = [r for r in profile_rows(app) if int(r.get('seq', 0)) > start_seq]
        receipt = verify_native_entry(entered, loaded, rows)
        baseline = identity(entered)
        report['native_import'] = receipt
        report['entered'] = entered
        snapshot(app, 'native-entry')
        app.click('palette.3')
        painted = app.stroke()
        require_gpu_stroke(painted)
        changed = identity(painted)
        require(changed != baseline, 'GPU brush did not change imported painting')
        app.op('undo')
        undone = app.settled(paint=True)
        require(identity(undone) == baseline, 'Brush Undo lost imported painting')
        require(annotation_content(undone) == annotation_content(loaded),
                'Brush Undo did not restore the complete original annotation')
        app.op('redo')
        require(identity(app.settled(paint=True)) == changed, 'Brush Redo changed GPU painting')
        require(not any(r.get('phase') == 'gpu_paint_legacy_conversion' for r in profile_rows(app)),
                'Native entry or history invoked approximate conversion')
        app.op('gizmo', target='none')
        app.settled(paint=False, logical_closed=True)
        require(identity(app.enter()) == changed, 'Painter reentry changed committed GPU painting')
        report.update(status='passed', original_restored_by_undo=True, gpu_brush_and_redo=True,
                      native_preparation_cancelled=True, cancellation_scope='single_volume')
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
    require(not output.exists() and output.is_relative_to(ROOT / 'out'), 'Use fresh repository out directory')
    with gpu_exclusive():
        require(not active_gui_processes(), 'User GUI must not run concurrently')
        output.mkdir(parents=True)
        model = output / 'large-legacy.3mf'
        large_fixture(model)
        original_hash = sha256(model)
        report = run(args.exe.resolve(), output / 'app', model)
        require(sha256(model) == original_hash, 'Input archive changed')
        write_json(output / 'report.json', dict(status=report['status'], case=report,
                   exe_sha256=sha256(args.exe), dll_sha256=sha256(args.exe.with_name('CrealityPrint_Slicer.dll')),
                   original_sha256=original_hash, acceptance_complete=False, full_gate_run=False))
        return 0 if report['status'] == 'passed' else 1


if __name__ == '__main__':
    sys.exit(main())
