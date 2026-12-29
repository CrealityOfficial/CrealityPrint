"""#19295: Save As with a dirty GPU Page on plate 2 of the original Z (2).3mf.

Use --quick for a single real Save As, optionally with --warning to cancel one
additional stroke before saving. The full run covers both cases, continued
painting, history across publication, and reload in a fresh process.
"""
import argparse
import hashlib
import io
from pathlib import Path
import time
import traceback
import xml.etree.ElementTree as ET
import zipfile

from PIL import Image

from production_scene_undo_gui import ATTRIBUTES, NS, annotation_content
from production_fault_recovery_gui import RETAINED
from gui_gate import (Application, close_after_case, identity, paint_annotations,
                      render_to_client, require, require_gpu_stroke)
from gate_support import active_gui_processes, gpu_exclusive, sha256, write_json


class LargeProject(Application):
    # Thumbnail generation, load and scene handoff can each outlast the small
    # fixtures' deadlines. Keep the production notification checks active.
    def request(self, command, value, *, timeout=210, allow_error=False):
        return super().request(command, value, timeout=timeout, allow_error=allow_error)

    def settled(self, *, timeout=180, **kwargs):
        return super().settled(timeout=timeout, **kwargs)


def project_data(path, *, saved=False):
    """Hash each target channel by face, without expanding plate 1's 448 MB XML."""
    with zipfile.ZipFile(path) as archive:
        if saved:
            require(archive.testzip() is None, '3MF CRC failure: ' + path.name)
            for plate in (1, 2):
                for kind in ('plate', 'plate_no_light', 'top', 'pick'):
                    name = f'Metadata/{kind}_{plate}.png'
                    with Image.open(io.BytesIO(archive.read(name))) as image:
                        rgba = image.convert('RGBA')
                        require(rgba.getbbox(), 'Empty thumbnail: ' + name)
                        if kind == 'plate_no_light':
                            require(len(rgba.getchannel('A').getcolors()) > 2,
                                    'Missing material IDs in ' + name)
        tree = ET.fromstring(archive.read('3D/Objects/object_2.model'))
        faces = tree.findall('.//{' + NS + '}triangle')
        require(len(faces) == 36, 'Expected the original S3-2 mesh with 36 triangles')
        return {k: hashlib.sha256(b'\0'.join(f.get(attr, '').encode('ascii') for f in faces)).hexdigest()
                for k, attr in ATTRIBUTES.items()}


def open_paint(app, path):
    reply = app.request('trigger_load_project2', dict(file=str(path), discard_preset_changes=True))
    require(reply['payload']['status'] == 'loaded', 'Project did not load')
    loaded = app.settled(painter=False, logical_closed=True)
    require([v['source_facets'] for v in loaded['volumes']] == [3320264, 36],
            'Expected the two objects of Z (2).3mf in their original order')
    app.op('select_object', index=1)
    app.op('view', direction='right', fit='selection')
    app.op('gizmo', target='paint')
    state = app.settled(painter='paint')
    mesh, = state['painter']['meshes']
    require(mesh['volume_id'] == loaded['volumes'][1]['volume_id'] and mesh['page_native']
            and mesh['last_render_used_gpu'] and mesh['residency_semantic']['nodes'] > 5_000_000,
            'The large prepainted Page was not selected and rendered on the GPU')
    require(annotation_content(state) == annotation_content(loaded), 'Entry changed Model annotations')
    return state


def configure_brush(app):
    app.click('tool.sphere')
    app.click('palette.4')
    app.op('view', direction='iso_rear_right', fit='selection')
    app.settled(paint=True)
    for event in ('move', 'left_down', 'left_up'):
        app.op('ui', id='cursor.radius', event=event, x_fraction=.738)
        app.op('render')
    state = app.settled(paint=True)
    require(5.5 < state['painter']['cursor_radius'] < 7.0, 'Unexpected sphere radius')
    return state


def history(state):
    return {key: state[key] for key in ('snapshot_time', 'can_undo', 'can_redo')}


def drag(app, before, *, cancel=False):
    # Relative to the selected object's projected bounds, not the desktop.
    xs, ys = zip(*before['selection_projected_corners'])
    points = ([(.55+.01*i, .593-.015*i) for i in range(4)] if cancel else
              [(.522+.012*i, .36+.01*i) for i in range(8)])
    if cancel:
        armed = app.op('queue_failure', point='before_commit', detail='runtime_memory_budget')
        require(armed['queue_failure_armed'], 'One-shot failure was not armed')
    for index, (u, v) in enumerate(points):
        x, y = render_to_client(before['canvas'], min(xs)+(max(xs)-min(xs))*u, min(ys)+(max(ys)-min(ys))*v)
        position = dict(x=round(x), y=round(y), owned=True)
        if index == 0:
            app.op('mouse', event='move', **position)
            app.op('render')
            app.op('mouse', event='left_down', **position)
        else:
            app.op('mouse', event='drag', left=True, **position)
        app.op('render')
    app.op('mouse', event='left_up', **position)
    state = app.settled(painter='paint')
    if cancel:
        expected = ['There is not enough memory available for painting to complete this stroke.',
                    RETAINED, 'Try painting in shorter strokes.']
        warnings = [n for n in state['notifications'] if n['type'] == 'gpu_paint_operation_status' and n['level'] == 'warning']
        require(len(warnings) == 1 and warnings[0]['text'].splitlines() == expected,
                'Expected one memory recovery warning: ' + str(warnings))
        require(identity(state) == identity(before) and history(state) == history(before)
                and paint_annotations(state) == paint_annotations(before),
                'Cancelling a stroke changed the successful predecessor or history')
        log = (app.directory/'paint.profile.log').read_text(encoding='utf-8', errors='replace')
        require(log.count('phase=gpu_paint_queue result=recovery_notification recovered=1 '
                          'reason=test_before_commit detail="runtime_memory_budget"') == 1,
                'The injected failure did not recover exactly once')
        app.report['recovery_warning'] = warnings[0]
    else:
        require_gpu_stroke(state)
        require(state['painter']['last_stroke']['commit_route'] == 'page_native'
                and identity(state) != identity(before) and state['snapshot_time'] != before['snapshot_time'],
                'Sphere stroke did not create a new GPU Page history entry')
        require(annotation_content(state) == annotation_content(before),
                'Save must start with an unpublished edit')
    return state


def save_as(app, state, path, previous, timeout):
    """Drive the menu preflight. A deferred initial return is not completion."""
    mesh, = state['painter']['meshes']
    profile = app.directory/'paint.profile.log'
    offset = profile.stat().st_size
    print('Saving', path.name, 'revision', mesh['committed_revision'], flush=True)
    start = time.monotonic()
    reply = app.op('project_save', action='start', path=str(path), save_as=True, cancel=False)
    while True:
        result = reply['project_save']
        require(reply['state']['paint_on'] and reply['state']['painter_kind'] == 'paint',
                'Save As closed painting')
        require(not result['unexpected_dialogs'], 'Unexpected dialog: ' + str(result))
        unexpected = [n for n in reply['state']['notifications'] if n['type'] in ('custom', 'gpu_paint_operation_status', 'project_export_status')
                      and n['level'] in ('warning', 'error') and n != app.report.get('recovery_warning')]
        require(not unexpected, 'Save As raised a warning or error: ' + str(unexpected))
        if path.is_file() and not result['project_dirty']:
            break
        require(time.monotonic()-start < timeout, 'Deferred Save As timed out: ' + str(result))
        time.sleep(.25)
        reply = app.op('project_save')
    elapsed = round(time.monotonic()-start, 2)
    require(result['file_dialogs'] == 1 and Path(result['project_filename']) == path,
            'Save As picked the wrong destination or repeated the dialog')
    tokens = app.op('slice_admission')['slice_tokens']
    require(dict(volume_id=mesh['volume_id'], commit_revision=mesh['committed_revision']) in tokens,
            'Slice did not see the same published paint as Save As')
    after = app.settled(painter='paint')
    require(history(after) == history(state) and identity(after) == identity(state),
            'Save As changed painting or history')
    for item, rect in state['ui']['rects'].items():
        if item.startswith(('tool.', 'palette.')) and rect['selected']:
            require(after['ui']['rects'][item]['selected'], 'Save As changed ' + item)
    with profile.open('rb') as stream:
        stream.seek(offset)
        log = stream.read().decode('utf-8', errors='replace')
    published = [line for line in log.splitlines() if 'phase=gpu_paint_page_close result=volume_published ' in line]
    require(len(published) == 1 and all(field in published[0].split() for field in (
        'volume_id=' + str(mesh['volume_id']), 'commit_revision=' + str(mesh['committed_revision']),
        'page_final=1', 'page_history_retained=1', 'annotation_target=0')),
        'Missing exact Page final publication for the edited volume: ' + str(published))
    require('phase=gpu_paint_page_close result=store_prepared ' not in log and
            'non_scene_close_uses_regular_projection' not in log, 'Save As rebuilt the full CPU Store')
    old, current = annotation_content(state), annotation_content(after)
    require([(k, i) for k in old for i in range(2) if old[k][i] != current[k][i]] == [('paint', 1)],
            'Expected only the paint annotation on the second object to change')
    data = project_data(path, saved=True)
    require([k for k in data if data[k] != previous[k]] == ['paint'],
            'Wrong or stale annotations in the saved S3-2 mesh')
    app.report.setdefault('saves', []).append(dict(path=str(path), elapsed_seconds=elapsed,
        publication=published[0], slice_tokens=tokens, visible=identity(after), history=history(after), annotations=current,
        archive_channels=data, sha256=sha256(path)))
    print('Saved', path.name, 'in', elapsed, 'seconds', flush=True)
    return after, data


def run(args, report):
    target = args.output/'first.3mf'
    data = project_data(args.project)
    gui = report['save_gui'] = dict(id='save', requires_gpu_lifetime_evidence=True)
    app = LargeProject.__new__(LargeProject)
    try:
        app.__init__(args.exe, args.output/'save', gui)
        app.op('acceleration', enabled=True)
        original = open_paint(app, args.project)
        first = drag(app, configure_brush(app))
        if args.warning:
            first = drag(app, first, cancel=True)
        saved, data = save_as(app, first, target, data, args.timeout)
        if not args.quick:
            second = drag(app, app.click('palette.2'))
            require(identity(second) not in (identity(original), identity(first)), 'Second stroke is not distinct')
            second = drag(app, second, cancel=True)
            target = args.output/'after-warning.3mf'
            saved, data = save_as(app, second, target, data, args.timeout)
            for action, expected in [('undo', first), ('undo', original), ('redo', first), ('redo', second)]:
                app.op(action)
                restored = app.settled(painter='paint')
                require(identity(restored) == identity(expected), 'Wrong visible painting after ' + action)
                gui.setdefault('history_steps', []).append(dict(action=action, visible=identity(restored)))
        app.op('project_save', action='release')
    except Exception:
        gui['error'] = traceback.format_exc()
        raise
    finally:
        close_after_case(app, gui)
    if args.quick:
        return
    require(not active_gui_processes(), 'Another GUI owns the desktop before cold reload')
    reopen = report['reopen_gui'] = dict(id='reopen', requires_gpu_lifetime_evidence=True)
    app = LargeProject.__new__(LargeProject)
    try:
        app.__init__(args.exe, args.output/'reopen', reopen)
        app.op('acceleration', enabled=True)
        restored = open_paint(app, target)
        require(annotation_content(restored) == annotation_content(saved),
                'Cold reload changed a saved annotation on either object')
        require(identity(restored) == identity(saved), 'Cold reload changed visible GPU painting')
        reopen.update(annotations=annotation_content(restored), visible=identity(restored))
    except Exception:
        reopen['error'] = traceback.format_exc()
        raise
    finally:
        close_after_case(app, reopen)
    require(all(sha256(Path(s['path'])) == s['sha256'] for s in gui['saves']),
            'Subsequent edits or reload overwrote a saved project')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for option in ('exe', 'project', 'output'):
        parser.add_argument('--' + option, type=lambda s: Path(s).resolve(), required=True)
    parser.add_argument('--quick', action='store_true')
    parser.add_argument('--warning', action='store_true', help='Inject a cancelled stroke in the quick case')
    parser.add_argument('--timeout', type=int, default=360, help='Seconds per deferred Save As')
    args = parser.parse_args()
    if args.warning and not args.quick:
        parser.error('--warning only applies to --quick. The full case already includes a warning.')
    args.output.mkdir(parents=True, exist_ok=False)
    report = dict(status='failed', quick=args.quick, warning=args.warning or not args.quick,
                  project=str(args.project), project_sha256=sha256(args.project),
                  dll_sha256=sha256(args.exe.with_name('CrealityPrint_Slicer.dll')))
    try:
        with gpu_exclusive():
            require(not active_gui_processes(), 'Existing GUI must exit before isolated regression')
            run(args, report)
        require(sha256(args.project) == report['project_sha256'], 'Input project changed')
        report['status'] = 'passed'
    except Exception:
        report['error'] = traceback.format_exc()
        print(report['error'], flush=True)
    finally:
        write_json(args.output/'report.json', report)
    print(report['status'], args.output/'report.json')
    return int(report['status'] != 'passed')


if __name__ == '__main__':
    raise SystemExit(main())
