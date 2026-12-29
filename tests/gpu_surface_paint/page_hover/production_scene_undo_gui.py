"""Bug 18737: leave a painter, Undo in Prepare, reenter, Redo and keep painting.

Uses the production event loop, application history and 3MF publication. Each
case owns an isolated profile/process; no injection or replacement of paint data.
"""
import argparse
import sys
import time
import traceback
import zipfile
import xml.etree.ElementTree as ET
from pathlib import Path

from production_support_gap_gui import fixture, snapshot, NS
from gui_gate import Application, require, close_after_case, paint_annotations, require_gpu_stroke
from gate_support import active_gui_processes, gpu_exclusive, sha256, write_json

ROOT = Path(__file__).resolve().parents[3]
ATTRIBUTES = {'paint': 'paint_color', 'support': 'paint_supports',
              'seam': 'paint_seam', 'fuzzy': 'paint_fuzzy_skin'}


def blank_target_fixture(path, target):
    fixture(path)
    with zipfile.ZipFile(path) as archive:
        files = {name: archive.read(name) for name in archive.namelist()}
    tree = ET.fromstring(files['3D/3dmodel.model'])
    triangles = tree.findall('.//{' + NS + '}triangle')
    for triangle in triangles:
        for attribute in ATTRIBUTES.values():
            triangle.attrib.pop(attribute, None)
    # Real persisted marks in unrelated channels must survive every navigation.
    for channel, attribute in ATTRIBUTES.items():
        if channel != target:
            triangles[0].set(attribute, '8' if channel == 'paint' else '4')
    ET.register_namespace('', NS)
    files['3D/3dmodel.model'] = ET.tostring(tree, encoding='utf-8', xml_declaration=True)
    with zipfile.ZipFile(path, 'w', zipfile.ZIP_DEFLATED) as archive:
        for name, value in files.items():
            archive.writestr(name, value)


def annotation_content(state):
    # Snapshot load may advance timestamps; compare exact serialized values.
    return {channel: [row[1:3] for row in rows]
            for channel, rows in paint_annotations(state).items()}


def close_painter(app):
    profile = app.directory / 'paint.profile.log'
    start = profile.stat().st_size if profile.exists() else 0
    app.op('gizmo', target='none')
    closed = app.settled(painter=False, paint=False, logical_closed=True)
    if closed['acceleration_enabled']:
        # The manager slot closes before the final conversion-dialog callback.
        # Undo during that callback is intentionally held by publication guards.
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            app.op('render')
            with profile.open('rb') as stream:
                stream.seek(start)
                records = stream.read().decode('utf-8').splitlines()
            if any('phase=gpu_paint_conversion result=ready entering=0 ' in line for line in records):
                return app.settled(painter=False, logical_closed=True)
            time.sleep(.05)
        raise RuntimeError('Painter close did not finish its publication/dialog callback')
    return closed


def enter_after_history(app, target):
    state = app.settled()
    if state.get('painter_on'):
        require(state.get('painter_kind') == target, 'Undo/Redo restored the wrong painter')
        return app.settled(painter=target)
    return app.enter(target)


def run(exe, directory, model, target, gpu):
    report = dict(id='scene_undo_' + target, status='running', target=target,
                  gpu=gpu, requires_gpu_lifetime_evidence=gpu, cycles=[])
    app = Application.__new__(Application)
    try:
        app.__init__(exe, directory, report, filament_colors=['#00FF00', '#FF0000'])
        app.op('acceleration', enabled=gpu)
        loaded = app.request('trigger_load_project2', dict(file=str(model), discard_preset_changes=True))
        require(loaded['payload']['status'] == 'loaded', 'Fixture import failed')
        before = app.enter(target)
        if target == 'support' and not before['ui']['rects']['support.enabled']['selected']:
            before = app.click('support.enabled', painter=target)
        original = annotation_content(before)
        require(all(row[1] for row in original[target]), 'Target fixture must start unpainted')
        require(all(all(not row[1] for row in original[c]) for c in ATTRIBUTES if c != target),
                'Unrelated-channel preservation requires real persisted marks')
        if target == 'paint':
            app.click('palette.2')
        for lane in (0, 2):
            # Second session has a nonempty predecessor, not just a blank reset.
            predecessor = annotation_content(app.settled(painter=target))
            first = app.stroke(painter=target, lane=lane)
            if gpu:
                require_gpu_stroke(first)
                require(first['painter']['last_stroke']['commit_route'] == 'page_native',
                        'Paint must use Page authority')
            else:
                require(not first['acceleration_enabled'], 'CPU control enabled GPU painting')
            published = close_painter(app)
            painted = annotation_content(published)
            require(painted[target] != predecessor[target], 'Stroke did not publish changed painting')
            require(all(painted[c] == original[c] for c in ATTRIBUTES if c != target),
                    'Stroke modified an unrelated paint channel')
            app.op('undo')  # Deliberately outside every painter.
            restored = enter_after_history(app, target)
            require(annotation_content(restored) == predecessor, 'Scene Undo lost the exact pre-session annotation')
            snapshot(app, 'undo-' + str(lane))
            app.op('redo')
            redone = enter_after_history(app, target)
            require(annotation_content(redone) == painted, 'Scene Undo discarded or changed the Redo result')
            snapshot(app, 'redo-' + str(lane))
            report['cycles'].append(dict(predecessor=predecessor, painted=painted,
                                         undone=restored, redone=redone))
        # An edit after restoration must keep normal history and publish cleanly.
        continued = app.stroke(painter=target, lane=0, shift=True)
        if gpu:
            require_gpu_stroke(continued)
        final = annotation_content(close_painter(app))
        require(final[target] != painted[target], 'Cannot continue painting after restored history')
        require(all(final[c] == original[c] for c in ATTRIBUTES if c != target),
                'Continued painting modified another channel')
        saved = directory / 'restored.3mf'
        app.op('save', path=str(saved))
        with zipfile.ZipFile(saved) as archive:
            require(archive.testzip() is None, 'Saved 3MF CRC failure')
        app.request('reset_project', dict(skip_confirm=True, silent=True))
        loaded = app.request('trigger_load_project2', dict(file=str(saved), discard_preset_changes=True))
        require(loaded['payload']['status'] == 'loaded', 'Saved project did not reload')
        reopened = app.enter(target)
        require(annotation_content(reopened) == final, 'Saved history result changed on reload')
        report.update(status='passed', saved_project=str(saved), saved_sha256=sha256(saved))
    except Exception as error:
        report.update(status='failed', error=str(error), traceback=traceback.format_exc())
    finally:
        close_after_case(app, report)
        write_json(directory.parent / (directory.name + '-report.json'), report)
    print(directory.name, report['status'], report.get('error', ''), flush=True)
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--targets', nargs='+', choices=tuple(ATTRIBUTES), default=['fuzzy', 'support', 'seam', 'paint'])
    parser.add_argument('--cpu', action='store_true')
    args = parser.parse_args()
    exe, out = args.exe.resolve(), args.output.resolve()
    require(not out.exists(), 'Use a fresh evidence directory')
    with gpu_exclusive():
        require(not active_gui_processes(), 'User GUI must not run concurrently')
        out.mkdir(parents=True)
        files = [exe, exe.with_name('CrealityPrint_Slicer.dll'), Path(__file__).resolve(),
                 ROOT / 'src/slic3r/GUI/GpuSurfacePaint/Integration/PainterIntegration.cpp']
        hashes = {str(p): sha256(p) for p in files}
        cases = []
        for target in args.targets:
            require(not active_gui_processes(), 'Another GUI prevents the next isolated test')
            model = out / (target + '.3mf')
            blank_target_fixture(model, target)
            cases.append(run(exe, out / target, model, target, not args.cpu))
        unchanged = all(sha256(Path(p)) == h for p, h in hashes.items())
        passed = unchanged and all(c['status'] == 'passed' for c in cases)
        write_json(out / 'report.json', dict(status='passed' if passed else 'failed',
            cases=cases, inputs=hashes, inputs_unchanged=unchanged, full_gate_run=False, acceptance_complete=False))
        return 0 if passed else 1


if __name__ == '__main__':
    sys.exit(main())
