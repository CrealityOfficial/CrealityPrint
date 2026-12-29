"""Multi-volume GPU painter exit through actual wx/GL handlers (bug 18897).

Use an imported project with more than 32 model parts in one object, e.g. the
59-part CMYK card. The source project is read-only; all saves and profiles are
isolated. Checks unchanged exit, two strokes, and physical +/- remapping.
"""
import argparse
import collections
import re
import shutil
import sys
import time
import traceback
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / 'tests/gpu_surface_paint/verification'))
from gui_gate import Application, close_after_case, identity, require, require_gpu_stroke
from gate_support import active_gui_processes, gpu_exclusive, sha256, write_json
from production_mixed_delete_gui import archive, paint_tree, capture_open_painter, require_kept_open
from production_support_gap_gui import snapshot


def close_painter(app, report, label):
    before = app.settled(paint=True)
    log_path = app.directory / 'paint.profile.log'
    offset = log_path.stat().st_size
    started = time.monotonic()
    app.op('gizmo', target='none')
    closed = app.settled(paint=False, painter=False, logical_closed=True, timeout=30)
    while closed['scene']['present_count'] <= before['scene']['present_count'] and time.monotonic()-started < 30:
        app.op('render')
        closed = app.state()
        time.sleep(.05)
    require(closed['scene']['present_count'] > before['scene']['present_count'],
            'Exit did not present a complete scene frame')
    # Logical Off can precede the CallAfter that closes the actual dialog and
    # releases its input barrier. Require that production completion as well.
    text = ''
    while time.monotonic()-started < 30:
        with log_path.open('rb') as stream:
            stream.seek(offset)
            text = stream.read().decode('utf-8', errors='replace')
        if re.search(r'phase=gpu_paint_conversion result=ready entering=0 [^\n]*scene_presented=1', text):
            break
        app.op('render')
        time.sleep(.05)
    require(re.search(r'phase=gpu_paint_conversion result=ready entering=0 [^\n]*scene_presented=1', text),
            'Scene was drawn but the exit dialog/input barrier did not complete')
    closed = app.state()
    jobs = collections.Counter(re.findall(
        r'phase=gpu_paint_scene_annotation_verify result=started volume_id=(\d+) '
        r'annotation_timestamp=(\d+) published_token=(\d+)', text))
    require(all(count == 1 for count in jobs.values()),
            'Unchanged per-volume annotation verification restarted during exit')
    display_builds = len(re.findall(r'phase=gpu_paint_scene_indexed_resource result=ready', text))
    require(display_builds <= report['parts'], 'GPU scene resources were rebuilt repeatedly during exit')
    require(not closed.get('painter', {}).get('conversion', {}).get('active', False),
            'Conversion dialog remained active after logical exit')
    report.setdefault('exits', []).append(dict(label=label, seconds=time.monotonic()-started,
        verification_jobs=sum(jobs.values()), unique_verifications=len(jobs),
        display_builds=display_builds, scene=closed['scene']))
    snapshot(app, label)
    return closed


def run(exe, directory, project, case):
    report = dict(id='many_volume_exit_' + case, status='running', requires_gpu_lifetime_evidence=True)
    app = Application.__new__(Application)
    try:
        app.__init__(exe, directory, report)
        app.op('acceleration', enabled=True)
        loaded = app.request('trigger_load_project2', dict(file=str(project), discard_preset_changes=True))
        require(loaded['payload']['status'] == 'loaded', 'Project import failed')
        state = app.enter()
        require(len(state['painter']['meshes']) > 32, 'Regression requires more than 32 painted model parts')
        report['parts'] = len(state['painter']['meshes'])
        app.op('view', direction='top', fit='selection')
        state = app.settled(paint=True)
        initial = identity(state)
        if case == 'strokes':
            app.click('palette.2')
            for lane in (0, 2):
                painted = app.stroke(lane=lane)
                require_gpu_stroke(painted)
                require(painted['painter']['last_stroke']['commit_route'] == 'page_native',
                        'Stroke must exercise Page publication')
            require(identity(painted) != initial, 'Two actual brush strokes did not change painting')
        elif case == 'remap':
            # Appending and then removing the new physical slot preserves all
            # pre-existing mixed components while exercising virtual-ID shifts.
            for _ in range(2):
                for button in ('filament.add', 'filament.remove'):
                    before, offset = capture_open_painter(app)
                    app.click(button)
                    require_kept_open(app, before, offset, gpu=True)
        expected = identity(app.settled(paint=True))
        require(case != 'remap' or expected == initial, 'Roundtrip physical +/- changed paint contents')
        close_painter(app, report, 'first-exit')
        saved = directory / 'saved.3mf'
        app.op('save', path=str(saved))
        codes = archive(saved)
        require(identity(app.enter()) == expected, 'Painter reentry lost the committed paint')
        close_painter(app, report, 'reentry-exit')
        loaded = app.request('trigger_load_project2', dict(file=str(saved), discard_preset_changes=True))
        require(loaded['payload']['status'] == 'loaded', 'Saved project did not reopen')
        require(identity(app.enter()) == expected, 'Saved 3MF changed committed paint contents')
        close_painter(app, report, 'reopened-exit')
        saved_again = directory / 'reopened.3mf'
        app.op('save', path=str(saved_again))
        require([paint_tree(c) for c in archive(saved_again)] == [paint_tree(c) for c in codes],
                '3MF save/reopen changed paint geometry or material states')
        report.update(status='passed', saved_project=str(saved))
    except Exception as error:
        report.update(status='failed', error=str(error), traceback=traceback.format_exc())
    finally:
        try:
            close_after_case(app, report)
        except Exception as error:
            report.update(status='failed', error=report.get('error', str(error)))
        write_json(directory / 'report.json', report)
    return report


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--exe', type=Path, required=True)
    parser.add_argument('--project', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--case', choices=('unchanged', 'strokes', 'remap', 'all'), default='all')
    args = parser.parse_args()
    exe, project, output = args.exe.resolve(), args.project.resolve(), args.output.resolve()
    require(not active_gui_processes(), 'Existing user GUI must exit before isolated regression')
    require(not output.exists(), 'Use a new evidence directory')
    output.mkdir(parents=True)
    copied = output / 'input.3mf'
    source_hash = sha256(project)
    shutil.copyfile(project, copied)
    files = [Path(__file__).resolve(), exe, exe.with_name('CrealityPrint_Slicer.dll'),
             ROOT / 'src/slic3r/GUI/GpuSurfacePaint/Rendering/SceneOverlayRenderer.cpp']
    hashes = {str(path): sha256(path) for path in files}
    with gpu_exclusive():
        cases = [run(exe, output / case, copied, case) for case in ('unchanged', 'strokes', 'remap')
                 if args.case in ('all', case)]
    report = dict(status='passed' if all(c['status'] == 'passed' for c in cases) else 'failed',
                  cases=cases, hashes=hashes, source_project_unchanged=sha256(project) == source_hash)
    require(report['source_project_unchanged'], 'Original project changed during regression')
    write_json(output / 'report.json', report)
    print(report['status'], [(c['id'], c.get('error', '')) for c in cases], output / 'report.json')
    return 0 if report['status'] == 'passed' else 1


if __name__ == '__main__':
    sys.exit(main())
