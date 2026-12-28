"""Bug 18702: append a mixed filament through the real sidebar and modal dialog.

The paint window stays open, with existing painting and Undo/Redo intact.
No synthetic palette/config writes and no installed application profile are used.
"""
import argparse
import sys
import time
import traceback
import zipfile
import xml.etree.ElementTree as ET
from pathlib import Path

from production_support_gap_gui import fixture, snapshot, NS
from gui_gate import (Application, require, close_after_case, identity,
                      paint_annotations, require_unchanged_channels, require_gpu_stroke)
from gate_support import active_gui_processes, gpu_exclusive, sha256, write_json

ROOT = Path(__file__).resolve().parents[3]


def palette(state):
    return sorted(int(key.split('.')[1]) for key in state['ui']['rects'] if key.startswith('palette.'))


def content(state, gpu):
    return identity(state) if gpu else [row[1:3] for row in paint_annotations(state)['paint']]


def mixed(app, action, *, dialog=None, count=None):
    app.op('mixed_filament', action=action)
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        result = app.op('mixed_filament')['mixed_filament']
        if (dialog is None or result['dialog_open'] == dialog) and (count is None or result['virtual'] == count):
            return result
        time.sleep(.05)
    raise RuntimeError('Actual mixed-filament dialog did not settle: ' + str(result))


def archive(path):
    with zipfile.ZipFile(path) as z:
        require(z.testzip() is None, 'Saved 3MF CRC failure')
        codes = [t.get('paint_color', '') for name in z.namelist() if name.endswith('.model')
                 for t in ET.fromstring(z.read(name)).findall('.//{' + NS + '}triangle')]
        definitions = [(name, z.read(name).decode('utf-8')) for name in z.namelist()
                       if name.endswith('.config') and b'mixed_filament_definitions' in z.read(name)]
    require(any(codes) and definitions, 'Saved project lost mixed painting or its material definitions')
    return codes


def run(exe, directory, model, *, gpu, physical):
    report = dict(id='mixed_palette_append', status='running', gpu=gpu, physical=physical, requires_gpu_lifetime_evidence=gpu)
    app = Application.__new__(Application)
    colors = ['#00FF00', '#FF0000'] + ['#%06X' % (0x224466 + i * 0x080503) for i in range(physical-2)]
    try:
        app.__init__(exe, directory, report, filament_colors=colors)
        app.op('acceleration', enabled=gpu)
        loaded = app.request('trigger_load_project2', dict(file=str(model), discard_preset_changes=True))
        require(loaded['payload']['status'] == 'loaded', 'Fixture import failed')
        before = app.enter()
        require(palette(before) == list(range(1, physical+1)), 'Initial physical palette is incorrect')
        channels = paint_annotations(before)
        app.click('palette.2')
        painted = app.stroke()
        if gpu:
            require_gpu_stroke(painted)
        painted_content = content(painted, gpu)
        report['before_append'] = painted
        # Cancelling the real dialog must not append a slot or reset paint/history.
        mixed(app, 'add', dialog=True)
        mixed(app, 'cancel', dialog=False, count=0)
        cancelled = app.settled(paint=True)
        require(content(cancelled, gpu) == painted_content and
                cancelled['snapshot_time'] == painted['snapshot_time'], 'Cancel changed painting/history')
        mixed(app, 'add', dialog=True)
        report['sidebar_after_append'] = mixed(app, 'confirm', dialog=False, count=1)
        refreshed = app.settled(paint=True)
        report['after_append'] = refreshed
        snapshot(app, 'after-mixed-append')
        require(refreshed['paint_on'] and palette(refreshed) == list(range(1, physical+2)),
                'BUG_18702: sidebar mixed filament was not appended to the still-open paint palette')
        require(content(refreshed, gpu) == painted_content and
                refreshed['snapshot_time'] == painted['snapshot_time'],
                'Appending a mixed filament reset existing painting or its history')
        require(refreshed['ui']['rects']['palette.2']['selected'], 'Append changed the selected material')
        if gpu:
            require(refreshed['painter']['meshes'] == painted['painter']['meshes'],
                    'Palette append rebuilt or revised the native paint mesh')
        # Old Undo/Redo is still valid after appending an ID, before painting with it.
        app.op('undo'); undone = app.settled(paint=True)
        require(content(undone, gpu) != painted_content, 'Append discarded preceding stroke Undo')
        app.op('redo'); redone = app.settled(paint=True)
        require(content(redone, gpu) == painted_content, 'Append discarded preceding stroke Redo')
        app.click('palette.' + str(physical+1))
        mixed_paint = app.stroke(lane=2)
        mixed_content = content(mixed_paint, gpu)
        report['mixed_stroke'] = mixed_paint
        require(mixed_content != painted_content, 'New mixed filament cannot paint')
        if gpu:
            require_gpu_stroke(mixed_paint)
            require(mixed_paint['painter']['last_stroke']['commit_route'] == 'page_native',
                    'Mixed paint bypassed native Page publication')
        require_unchanged_channels(channels, paint_annotations(mixed_paint), 'paint')
        app.op('undo'); require(content(app.settled(paint=True), gpu) == painted_content, 'Mixed stroke Undo lost paint')
        app.op('redo'); require(content(app.settled(paint=True), gpu) == mixed_content, 'Mixed stroke Redo lost paint')
        snapshot(app, 'mixed-stroke-redone')
        mixed(app, 'add', dialog=True)
        mixed(app, 'confirm', dialog=False, count=2)
        second = app.settled(paint=True)
        require(palette(second) == list(range(1, physical+3)) and content(second, gpu) == mixed_content,
                'Second mixed append lost a slot or changed existing virtual-material paint')
        require(second['ui']['rects']['palette.' + str(physical+1)]['selected'],
                'Second append changed the selected virtual material ID')
        report['second_append'] = second
        saved = directory / 'mixed-painted.3mf'
        app.op('gizmo', target='none')
        app.settled(paint=False, painter=False, logical_closed=True)
        app.op('save', path=str(saved))
        expected_codes = archive(saved)
        loaded = app.request('trigger_load_project2', dict(file=str(saved), discard_preset_changes=True))
        require(loaded['payload']['status'] == 'loaded', 'Saved mixed project failed to reopen')
        reopened = app.enter()
        require(palette(reopened) == list(range(1, physical+3)), 'Reopen lost mixed palette slot')
        require(content(reopened, gpu) == mixed_content, 'First export/reopen lost mixed-material painting')
        report['reopened_paint_matches'] = True
        # A second real export verifies the raw persisted paint without forcing
        # a lazy Page import merely to manufacture an observation.
        saved_again = directory / 'mixed-reopened.3mf'
        app.op('gizmo', target='none')
        app.settled(paint=False, painter=False, logical_closed=True)
        app.op('save', path=str(saved_again))
        require(archive(saved_again) == expected_codes, 'Mixed paint changed during 3MF roundtrip')
        report['status'] = 'passed'
    except Exception as error:
        report.update(status='failed', error=str(error), traceback=traceback.format_exc())
    finally:
        if app.channel is not None and app.process is not None and app.process.poll() is None:
            try:
                if app.op('mixed_filament')['mixed_filament']['dialog_open']:
                    mixed(app, 'cancel', dialog=False)
            except Exception as error:
                report['dialog_cleanup_error'] = str(error)
                report['status'] = 'failed'
        try:
            close_after_case(app, report)
        except Exception as error:
            report.update(status='failed', error=report.get('error', str(error)))
        write_json(directory / 'report.json', report)
    return report


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--exe', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--case', choices=('gpu2', 'gpu16', 'cpu2', 'all'), default='all')
    args = parser.parse_args()
    exe, output = args.exe.resolve(), args.output.resolve()
    require(not active_gui_processes(), 'Existing user GUI must exit before isolated regression')
    require(not output.exists(), 'Use a new output directory')
    output.mkdir(parents=True)
    model = output / 'fixture.3mf'; fixture(model)
    sources = ['src/slic3r/GUI/Plater.cpp', 'src/slic3r/GUI/MixedFilamentDialog.cpp',
               'src/slic3r/GUI/Gizmos/GLGizmoMmuSegmentation.cpp',
               'src/slic3r/GUI/Gizmos/GLGizmoMmuSegmentation.hpp',
               'src/slic3r/Utils/GpuPaintTestCommands.ipp',
               str(Path(__file__).resolve().relative_to(ROOT))]
    files = [ROOT / name for name in sources] + [exe, exe.with_name('CrealityPrint_Slicer.dll')]
    hashes = {str(path): sha256(path) for path in files}
    report = dict(status='running', full_gate_run=False, acceptance_complete=False, hashes=hashes, cases=[])
    with gpu_exclusive():
        for name, gpu, count in (('gpu2', True, 2), ('gpu16', True, 16), ('cpu2', False, 2)):
            if args.case in ('all', name):
                report['cases'].append(run(exe, output / name, model, gpu=gpu, physical=count))
    report['artifacts_unchanged'] = hashes == {str(path): sha256(path) for path in files}
    report['status'] = 'passed' if report['artifacts_unchanged'] and all(c['status'] == 'passed' for c in report['cases']) else 'failed'
    write_json(output / 'report.json', report)
    print(report['status'], output / 'report.json')
    return 0 if report['status'] == 'passed' else 1


if __name__ == '__main__':
    sys.exit(main())
