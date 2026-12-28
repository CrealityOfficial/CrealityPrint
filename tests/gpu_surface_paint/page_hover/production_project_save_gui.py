"""Save, Save As and Export Generic 3MF must publish paint from an open painter.

Only file-dialog decisions are supplied by the test hook. The history_extended
case also tests Save As in Prepare after the user explicitly leaves painting.
"""
import argparse
import io
from pathlib import Path
import time
import traceback
import xml.etree.ElementTree as ET
import zipfile

from PIL import Image

from production_mixed_palette_gui import archive, content, mixed
from production_scene_undo_gui import ATTRIBUTES, annotation_content
from production_support_gap_gui import NS, fixture, snapshot
from production_triangle_axis_gui import fixture as grid_fixture
from gui_gate import (Application, close_after_case, cpu_annotation, non_mmu_page_identity,
                      require, require_gpu_stroke)
from gate_support import active_gui_processes, gpu_exclusive, sha256, write_json

ROOT = Path(__file__).resolve().parents[3]


def load(app, path):
    reply = app.request('trigger_load_project2', dict(file=str(path), discard_preset_changes=True))
    require(reply['payload']['status'] == 'loaded', 'Project did not load')


def painting(app):
    state = app.state()
    if state['acceleration_enabled']:
        require(state['paint_on'], 'Project save closed the active GPU painter')
    return app.settled(paint=True) if state['paint_on'] else app.enter()


def save(app, path, *, save_as=True, cancel=False, from_prepare=False):
    before = app.state()
    require(before['painter_on'] == (not from_prepare), 'Save regression started in the wrong workspace')
    started = time.monotonic()
    reply = app.op('project_save', action='start', path=str(path), save_as=save_as, cancel=cancel)
    initial_result = reply['initial_result']
    deadline = time.monotonic() + 90
    while True:
        result = reply['project_save']
        if from_prepare:
            require(not reply['state']['painter_on'] and reply['state']['gizmo_name'] == 'none',
                    'Save As reopened a gizmo in Prepare')
        elif before['acceleration_enabled']:
            require(reply['state']['painter_kind'] == before['painter_kind'] and reply['state']['painter_on'],
                    'Save closed the active ' + before['painter_kind'] + ' painter')
        require(not result['unexpected_dialogs'],
                'Menu Save displayed an error dialog: ' + str(result['unexpected_dialogs']))
        if cancel and result['file_dialogs']:
            require(not path.exists(), 'Cancelling Save As wrote an archive')
            require(result['project_dirty'], 'Cancelling Save As cleared unsaved painting')
            break
        if not cancel and path.is_file() and not result['project_dirty']:
            require(Path(result['project_filename']) == path, 'Save did not update the project filename')
            break
        require(time.monotonic() < deadline, 'Menu Save did not complete its deferred continuation')
        time.sleep(.05)
        reply = app.op('project_save')
    require(result['file_dialogs'] == int(save_as), 'Save opened the file dialog an incorrect number of times')
    return dict(initial_result=initial_result, elapsed_ms=(time.monotonic()-started)*1000, **result)


def export_generic(app, path, *, cancel=False):
    """Use the menu's dialog without closing the painter or marking the project saved."""
    before = app.op('project_save')
    state = before['state']
    require(state['painter_on'] and not path.exists(), 'Generic export needs an open painter and a new path')
    painter = state['painter_kind']
    reply = app.op('project_save', action='export_generic_3mf', path=str(path), cancel=cancel)
    deadline = time.monotonic() + 90
    while True:
        result = reply['project_save']
        require(reply['state']['painter_on'] and reply['state']['painter_kind'] == painter,
                'Export Generic 3MF closed the active ' + painter + ' painter')
        require(not result['unexpected_dialogs'], 'Unexpected dialog during generic export')
        if result['file_dialogs'] and (cancel or path.is_file()):
            break
        require(time.monotonic() < deadline, 'Generic export did not complete')
        time.sleep(.05)
        reply = app.op('project_save')
    require(result['file_dialogs'] == 1, 'Generic export did not ask for a path exactly once')
    require(not cancel or not path.exists(), 'Cancelling generic export wrote an archive')
    for key in ('project_filename', 'project_dirty'):
        require(result[key] == before['project_save'][key], 'Generic export changed ' + key)
    after = app.settled(painter=painter)
    for key in ('snapshot_time', 'can_undo', 'can_redo'):
        require(after[key] == state[key], 'Generic export changed ' + key)
    if painter == 'paint':
        gpu = state['acceleration_enabled']
        require(content(after, gpu) == content(state, gpu), 'Generic export changed visible paint')
    else:
        require(non_mmu_page_identity(after) == non_mmu_page_identity(state), 'Export changed the active Page')
    return result


def paint_codes(z):
    return [face.get('paint_color', '') for n in z.namelist() if n.endswith('.model')
            for face in ET.fromstring(z.read(n)).findall('.//{' + NS + '}triangle')]


def remap_saves(app, directory, original):
    """#19221. Submit directly after the palette button, without a readiness wait."""
    from production_mixed_delete_gui import paint_tree
    profile = app.directory / 'paint.profile.log'
    offset = profile.stat().st_size
    path = directory / 'remapped.3mf'
    generic = directory / 'remapped-generic.3mf'
    shifted = [paint_tree(c, {3: 4}) for c in original]
    restored = [paint_tree(c) for c in original]
    require(shifted != restored, 'Missing mixed paint to remap')
    for button, action, target, save_as, expected in (
            ('add', 'start', path, True, shifted),
            ('remove', 'start', path, False, restored),
            ('add', 'export_generic_3mf', generic, True, shifted)):
        before = sha256(path) if path.exists() else None
        for event in ('move', 'left_down', 'left_up'):
            app.op('ui', id='filament.' + button, event=event)
            app.op('render')
        reply = app.op('project_save', action=action, path=str(target), save_as=save_as)
        deadline = time.monotonic() + 90
        while True:
            result = reply['project_save']
            require(reply['state']['paint_on'] and not result['unexpected_dialogs'],
                    'Saving during a filament change closed painting or showed an error')
            if target.is_file() and (target == generic or (not result['project_dirty'] and sha256(target) != before)):
                break
            require(time.monotonic() < deadline, 'Save after filament change did not complete')
            time.sleep(.05)
            reply = app.op('project_save')
        require(result['file_dialogs'] == int(save_as) and Path(result['project_filename']) == path,
                'Filament change lost the chosen save destination or repeated a dialog')
        require([paint_tree(c) for c in archive(target)] == expected, 'Stale mixed paint after ' + button)
        if target == generic:
            require(sha256(path) == before, 'Generic export overwrote the project')
        app.settled(paint=True)
    with profile.open('rb') as stream:
        stream.seek(offset)
        queued = stream.read().count(b'phase=gpu_paint_project_save result=waiting_for_remap')
    require(queued > 0, 'No save request overlapped a remap, so the deferred save path was not tested')
    return dict(saves=3, queued=queued)


def recovery_choice(app, path, retry, expected, exported):
    """Reject before file I/O. Check both choices in the production recovery dialog."""
    before = app.op('project_save')['project_save']
    require(before['project_dirty'], 'Recovery requires unsaved paint')
    reply = app.op('project_save', action='test_prepare_failure', path=str(path), retry=retry)
    deadline = time.monotonic() + 30
    while True:
        result = reply['project_save']
        require(not result['unexpected_dialogs'], 'Unexpected recovery dialog: ' + str(result))
        if result['recovery_dialogs'] and (not retry or (path.is_file() and not result['project_dirty'])):
            break
        require(time.monotonic() < deadline, 'Save recovery did not finish: ' + str(result))
        time.sleep(.05)
        reply = app.op('project_save')
    require(result['recovery_dialogs'] == 1 and result['file_dialogs'] == int(retry),
            'Recovery showed an incorrect number of dialogs')
    if retry:
        require(not reply['state']['painter_on'] and Path(result['project_filename']) == path,
                'Recovery did not close the painter and save to the chosen path')
        with zipfile.ZipFile(path) as z:
            require(z.testzip() is None and paint_codes(z) == exported, 'Recovery lost unsaved paint')
    else:
        require(not path.exists() and result['project_dirty'] and
                result['project_filename'] == before['project_filename'] and content(painting(app), True) == expected,
                'Continue editing must keep the active painter, current paint and unsaved status')
    return result


def native_save(exe, directory, model):
    """#19213. The imported grid's split faces exceed the small CPU thumbnail budget."""
    directory.mkdir()
    report = dict(status='failed', gpu=True, cases={})
    app = Application.__new__(Application)
    gui = report['save_gui'] = {}
    try:
        app.__init__(exe, directory/'save-gui', gui, filament_colors=['#00FF00', '#FF0000'])
        app.op('acceleration', enabled=True)
        load(app, model)
        start = app.enter()
        initial = content(start, True)

        def checkpoint(name, expected):
            target = directory/(name+'.3mf')
            report['cases'][name] = save(app, target)
            current = painting(app)
            if name != 'idle':
                require(current['ui']['rects']['tool.triangle']['selected'], 'Saving changed the paint tool')
                require(current['ui']['rects']['palette.2']['selected'], 'Saving changed the paint color')
            require(content(current, True) == expected, 'Saving changed the visible paint at ' + name)
            with zipfile.ZipFile(target) as z:
                require(z.testzip() is None, 'Invalid project at ' + name)
                images = {}
                for key in ('plate_1', 'plate_no_light_1', 'top_1', 'pick_1'):
                    with Image.open(io.BytesIO(z.read('Metadata/'+key+'.png'))) as image:
                        images[key] = image.convert('RGBA')
                        require(images[key].getbbox(), 'Empty thumbnail: '+key)
                alpha = images['plate_no_light_1'].getchannel('A').histogram()
                require(alpha[254] and alpha[255],
                        'Material thumbnail lost one of the two extruder IDs')
                codes = paint_codes(z)
                require(any(codes), 'Archive lost all painted faces')
                return cpu_annotation(current), codes

        original = checkpoint('idle', initial)
        app.click('tool.triangle')
        app.click('palette.2')
        edited = app.stroke()
        require_gpu_stroke(edited)
        changed = content(edited, True)
        require(changed != initial, 'Triangle stroke did not change the grid')
        painted = checkpoint('edited', changed)
        require(painted[1] != original[1], 'Edited archive contains the pre-stroke paint')
        for action, expected, saved in [('undo', initial, original), ('redo', changed, painted)]:
            app.op(action)
            require(content(app.settled(paint=True), True) == expected, 'History changed after save')
            require(checkpoint(action, expected) == saved, 'Wrong paint persisted after ' + action)

        # Exercise a new unpublished Page and both history directions across export.
        latest = app.stroke(lane=1)
        require_gpu_stroke(latest)
        pending = content(latest, True)
        require(pending != changed, 'Second stroke did not change the native fixture')
        report['cases']['generic_cancel'] = export_generic(app, directory/'cancel-export.3mf', cancel=True)
        require(report['cases']['generic_cancel']['project_dirty'], 'Missing unsaved stroke before export')
        for action, expected in [('export', pending), ('undo', changed), ('redo', pending)]:
            if action != 'export':
                app.op(action)
            require(content(app.settled(paint=True), True) == expected, 'History changed after generic export')
            path = directory/('generic-' + action + '.3mf')
            report['cases']['generic_' + action] = export_generic(app, path)
            with zipfile.ZipFile(path) as z:
                require(z.testzip() is None, 'Generic archive CRC failed')
                require([n for n in z.namelist() if n.endswith('.model')] == ['3D/3dmodel.model'],
                        'Generic export used the split project format')
                codes = paint_codes(z)
                if action == 'export':
                    require(any(codes) and codes != painted[1], 'Export omitted the last stroke')
                    exported = codes
                else:
                    require(codes == (painted[1] if action == 'undo' else exported),
                            'Generic archive contains the wrong paint after ' + action)
        for action, retry in [('continue_editing', False), ('exit_and_save', True)]:
            report['cases'][action] = recovery_choice(app, directory/(action+'.3mf'), retry, pending, exported)
        report['status'] = 'passed'
    except Exception:
        report['error'] = gui['error'] = traceback.format_exc()
    finally:
        try:
            if app.channel and app.process and app.process.poll() is None:
                app.op('project_save', action='release')
            close_after_case(app, gui)
        except Exception:
            report['status'] = 'failed'
            report.setdefault('error', traceback.format_exc())
    write_json(directory/'report.json', report)
    return report


def run(exe, directory, model, gpu):
    directory.mkdir()
    report = dict(status='failed', gpu=gpu, cases={})
    app = Application.__new__(Application)
    report['save_gui'] = save_gui = {}
    try:
        app.__init__(exe, directory/'save-gui', save_gui, filament_colors=['#00FF00', '#FF0000'])
        app.op('acceleration', enabled=gpu)
        load(app, model)
        baseline = content(app.enter(), gpu)
        mixed(app, 'add', dialog=True)
        mixed(app, 'confirm', dialog=False, count=1)
        app.click('palette.3')
        painted = app.stroke()
        if gpu:
            require_gpu_stroke(painted)
            require(painted['painter']['last_stroke']['commit_route'] == 'page_native',
                    'Regression did not exercise deferred Page publication')
        require(content(painted, gpu) != baseline, 'Mixed-material stroke did not change painting')
        first_content = content(painted, gpu)
        snapshot(app, 'before-save-as')
        first = directory/'inside-painter.3mf'
        report['cases']['save_as'] = save(app, first)
        archive(first)  # ZIP CRC, actual paint codes and mixed-material definitions.
        require(content(painting(app), gpu) == first_content, 'Save As lost visible painting')

        # The ordinary Save menu shares the entry and must also publish a new stroke.
        app.click('palette.2')
        updated = app.stroke(lane=1)
        updated_content = content(updated, gpu)
        require(updated_content != first_content, 'Second stroke did not change painting')
        old_codes = archive(first)
        report['cases']['save'] = save(app, first, save_as=False)
        require(archive(first) != old_codes, 'Save left the previous paint in the archive')
        require(content(painting(app), gpu) == updated_content, 'Save lost visible painting')
        if gpu:
            app.op('undo')
            require(content(app.settled(paint=True), gpu) == first_content, 'Save discarded stroke Undo')
            app.op('redo')
            require(content(app.settled(paint=True), gpu) == updated_content, 'Save discarded stroke Redo')

        app.click('palette.3')
        final = app.stroke(lane=2)
        final_content = content(final, gpu)
        require(final_content != updated_content, 'Third stroke did not change painting')
        cancelled = directory/'cancelled.3mf'
        before_cancel_hash = sha256(first)
        report['cases']['cancel'] = save(app, cancelled, cancel=True)
        require(Path(report['cases']['cancel']['project_filename']) == first,
                'Cancel replaced the current project filename')
        require(sha256(first) == before_cancel_hash, 'Cancel changed the existing saved project')
        require(content(painting(app), gpu) == final_content, 'Cancel discarded the unsaved painting')
        generic = directory/'generic.3mf'
        report['cases']['generic'] = export_generic(app, generic)
        require(sha256(first) == before_cancel_hash, 'Generic export overwrote the saved project')
        final_path = directory/'after-cancel.3mf'
        report['cases']['save_after_cancel'] = save(app, final_path)
        expected_codes = archive(final_path)
        require(archive(generic) == expected_codes, 'Generic export and Save As disagree on mixed paint')
        report['saved_annotation'] = cpu_annotation(app.state())
        report['saved_palette'] = app.op('mixed_filament')['mixed_filament']
        app.op('project_save', action='release')
        snapshot(app, 'after-save')
        if gpu:
            report['cases']['filament_remap'] = remap_saves(app, directory, expected_codes)
    except Exception:
        report['error'] = save_gui['error'] = traceback.format_exc()
    finally:
        try:
            if app.channel and app.process and app.process.poll() is None:
                app.op('project_save', action='release')
            close_after_case(app, save_gui)
        except Exception:
            report.setdefault('error', traceback.format_exc())

    if 'error' not in report:
        reopen = Application.__new__(Application)
        report['reopen_gui'] = reopen_gui = {}
        try:
            require(not active_gui_processes(), 'Another application owns the desktop before cold reload')
            reopen.__init__(exe, directory/'reopen-gui', reopen_gui)
            reopen.op('acceleration', enabled=gpu)
            load(reopen, final_path)
            require(cpu_annotation(reopen.state()) == report['saved_annotation'],
                    'Cold reload changed the exact persisted paint annotation')
            reopened_palette = reopen.op('mixed_filament')['mixed_filament']
            for key in ('colors', 'physical', 'virtual'):
                require(reopened_palette[key] == report['saved_palette'][key], 'Cold reload changed mixed palette: '+key)
            require(content(reopen.enter(), gpu) == final_content, 'Cold reload changed visible painting')
            require(archive(final_path) == expected_codes, 'Reload modified the saved archive')
            report['cold_reload_matches'] = True
        except Exception:
            report['error'] = reopen_gui['error'] = traceback.format_exc()
        finally:
            try:
                close_after_case(reopen, reopen_gui)
            except Exception:
                report.setdefault('error', traceback.format_exc())
    report['status'] = 'failed' if 'error' in report else 'passed'
    write_json(directory/'report.json', report)
    return report


def archive_channels(z):
    faces = [f for name in z.namelist() if name.endswith('.model')
             for f in ET.fromstring(z.read(name)).findall('.//{' + NS + '}triangle')]
    return {key: [f.get(attr, '') for f in faces] for key, attr in ATTRIBUTES.items()}


def history_saves(exe, directory, grid, *, extended=False):
    """#18693: publish only the tip, then save the previously unpublished Undo target."""
    directory.mkdir()
    report = dict(status='failed', gpu=True, cases={})
    app = Application.__new__(Application)
    gui = report['save_gui'] = {}
    blank = directory/'blank.3mf'
    grid_fixture(blank)

    def visible(state):
        return content(state, True) if state['paint_on'] else non_mmu_page_identity(
            state, allow_initial_default=True)

    def leave():
        # A clean, already published Page can close without a conversion dialog.
        app.op('gizmo', target='none')
        return app.settled(painter=False, logical_closed=True)

    def reject_undo(target, profile):
        before = app.settled(painter=target)
        require(before['can_undo'], 'Expected a real Undo target for the rollback probe')
        offset = profile.stat().st_size
        require(app.op('history_delivery', reject_annotation_once=True)['reject_annotation_once'],
                'Annotation rejection was not armed for the current painter and snapshot')
        app.op('undo')
        after = app.settled(painter=target)
        with profile.open('rb') as stream:
            stream.seek(offset)
            events = [line.decode('utf-8', errors='replace').strip() for line in stream
                      if b'phase=gpu_paint_page_history_annotation_preflight result=' in line]
        outcomes = [event.split(' result=', 1)[1].split()[0] for event in events]
        require([o for o in outcomes if o in ('rejected', 'source_restored')] ==
                ['rejected', 'source_restored'], 'Missing one-shot preflight rollback: ' + str(events))
        keys = ('snapshot_time', 'can_undo', 'can_redo', 'painter_on', 'painter_kind', 'gizmo_name')
        require(all(before[k] == after[k] for k in keys), 'Rejected Undo changed history or the active tool')
        require(visible(before) == visible(after) and annotation_content(before) == annotation_content(after),
                'Rejected Undo changed the GPU view or a Model annotation')
        require(not app.op('history_delivery')['reject_annotation_once'], 'One-shot rejection remained armed')
        return events

    def exercise(target, count, source, *, exit_after_undo=False, reject_once=False):
        label = f'{target}-{count}' + ('-exit' if exit_after_undo else '')
        if reject_once:
            label += '-rollback'
        print('Unpublished history:', label, flush=True)
        case = report['cases'][label] = {}
        load(app, source)
        state = app.enter(target)
        if target == 'paint':
            state = app.click('palette.2')
        original = annotation_content(state)
        require(original['paint'][0][1] == (source == blank), 'Wrong initial paint on ' + label)
        views = [visible(state)]
        profile = app.directory/'paint.profile.log'
        offset = profile.stat().st_size
        for index in range(count):
            # Distribute the longer sequences across 20% to 80% of the grid.
            lane = index if count == 2 else 4 * index / (count - 1) - 1
            state = app.stroke(lane=lane, painter=target)
            require_gpu_stroke(state)
            require(state['painter']['last_stroke']['commit_route'] == 'page_native'
                    and annotation_content(state) == original, 'A stroke was published early: ' + label)
            view = visible(state)
            require(view not in views, 'Expected a distinct stroke on ' + label + ': ' + str(index+1))
            views.append(view)
        case['visible_history'] = views
        if count >= 8:
            with profile.open('rb') as stream:
                stream.seek(offset)
                commits = [line.split() for line in stream
                           if b'phase=gpu_paint_canonical_store_shadow ' in line and b'result=published ' in line]
            require(len(commits) == count and b'history_size=8' in commits[-1]
                    and b'history_horizon=8' in commits[-1], 'Did not reach the Page history boundary')
            evictions = sum(b'evicted_history_entries=1' in row for row in commits)
            require(evictions == count - 8, 'Unexpected Page history eviction count: ' + str(evictions))
            case['evictions'] = evictions

        def publish(step, expected):
            before = app.settled(painter=target)
            require(visible(before) == expected, 'Wrong GPU history position: ' + label + '/' + step)
            in_prepare = exit_after_undo and step == 'undo'
            if in_prepare:
                # No intervening in-painter save may publish this intermediate version.
                before = leave()
            path = directory/(label + '-' + step + '.3mf')
            case[step] = save(app, path, from_prepare=in_prepare)
            require(not case[step].get('recovery_dialogs'), 'Save required recovery on ' + label)
            if in_prepare:
                after = app.settled(painter=False, logical_closed=True)
                require(annotation_content(after) == annotation_content(before), 'Prepare Save changed painting')
            else:
                after = app.settled(painter=target)
                require(visible(after) == expected, 'Save changed visible painting')
            require(all(after[k] == before[k] for k in ('snapshot_time', 'can_undo', 'can_redo')),
                    'Save changed history')
            with zipfile.ZipFile(path) as archive:
                require(archive.testzip() is None, 'CRC failure: ' + path.name)
                encoded = archive_channels(archive)
            model = annotation_content(after)
            require(model[target] != original[target] and any(encoded[target]),
                    'The unpublished edit was omitted from ' + path.name)
            require(all(model[k] == original[k] for k in original if k != target),
                    'Changed a sibling paint channel in ' + path.name)
            case[step].update(annotations=model, sha256=sha256(path))
            return encoded

        tip = publish('tip', views[-1])
        if reject_once:
            case['rollback'] = reject_undo(target, profile)
        app.op('undo')
        middle = publish('undo', views[-2])
        require(middle[target] != tip[target] and all(middle[k] == tip[k] for k in tip if k != target),
                'Undo archive does not isolate the edited channel')
        if not exit_after_undo:
            app.op('redo')
            require(publish('redo', views[-1]) == tip, 'Redo did not reproduce every saved face')
        app.op('project_save', action='release')
        if not exit_after_undo:
            leave()
        # Reload the never-before-published state independently of the live
        # Page history, including every raw annotation and the actual GPU view.
        path = directory/(label + '-undo.3mf')
        load(app, path)
        require(annotation_content(app.state()) == case['undo']['annotations'],
                'Reload changed the serialized annotations: ' + label)
        require(visible(app.enter(target)) == views[-2], 'Reload displayed stale paint: ' + label)
        leave()
        for step in (('tip', 'undo') if exit_after_undo else ('tip', 'undo', 'redo')):
            require(sha256(directory/(label + '-' + step + '.3mf')) == case[step]['sha256'],
                    'A later action overwrote the ' + step + ' archive')

    try:
        app.__init__(exe, directory/'save-gui', gui, filament_colors=['#00FF00', '#FF0000'])
        app.op('acceleration', enabled=True)
        if extended:
            exercise('paint', 2, blank, exit_after_undo=True)
            exercise('paint', 2, blank, exit_after_undo=True, reject_once=True)
            exercise('paint', 8, grid)
            exercise('paint', 44, grid)
        else:
            exercise('paint', 2, blank)
            exercise('paint', 9, grid)
            for target in ('support', 'seam', 'fuzzy'):
                exercise(target, 2, grid)
        report['status'] = 'passed'
    except Exception:
        report['error'] = gui['error'] = traceback.format_exc()
    finally:
        try:
            close_after_case(app, gui)
        except Exception:
            report['status'] = 'failed'
            report.setdefault('error', traceback.format_exc())
    write_json(directory/'report.json', report)
    return report


def annotation_saves(exe, directory, model):
    """Keep each annotation painter open on a two-material model, including across Undo and Redo."""
    directory.mkdir()
    report = dict(status='failed', gpu=True, cases={})
    app = Application.__new__(Application)
    gui = report['save_gui'] = {}

    def read(path):
        with zipfile.ZipFile(path) as z:
            require(z.testzip() is None, 'Invalid 3MF: ' + path.name)
            if path != model:
                with Image.open(io.BytesIO(z.read('Metadata/plate_no_light_1.png'))) as image:
                    alpha = image.convert('RGBA').getchannel('A').histogram()
                    require(alpha[254] and alpha[255], 'Lost model colors in ' + path.name)
            return archive_channels(z)

    try:
        app.__init__(exe, directory/'save-gui', gui, filament_colors=['#00FF00', '#FF0000'])
        app.op('acceleration', enabled=True)
        load(app, model)
        previous = read(model)
        for target in ('fuzzy', 'support', 'seam'):
            app.enter(target)
            project = directory/(target + '.3mf')
            cases = report['cases'][target] = {}

            def check(label, state, *, generic=False):
                path = directory/(target + '-' + label + '.3mf') if generic else project
                cases[label] = (export_generic(app, path) if generic else
                                save(app, path, save_as=label == 'save_as'))
                after = app.settled(painter=target)
                require(non_mmu_page_identity(state) == non_mmu_page_identity(after),
                        'Saving changed visible ' + target + ' paint')
                require(all(after[k] == state[k] for k in ('snapshot_time', 'can_undo', 'can_redo')),
                        'Saving changed ' + target + ' history')
                current = read(path)
                require(all(current[k] == previous[k] for k in previous if k != target),
                        'Saving ' + target + ' modified another channel')
                return current

            first = app.stroke(painter=target)
            require_gpu_stroke(first)
            cases['cancel'] = save(app, directory/(target + '-cancel.3mf'), cancel=True)
            original = check('save_as', first)
            require(any(original[target]), 'Save As omitted ' + target)
            second = app.stroke(lane=1, painter=target)
            require_gpu_stroke(second)
            updated = check('save', second)
            require(updated != original, 'Save omitted the second ' + target + ' stroke')
            for action, expected in [('undo', original), ('redo', updated)]:
                app.op(action)
                require(check(action, app.settled(painter=target), generic=True) == expected,
                        'Wrong ' + target + ' data exported after ' + action)
            final = app.stroke(lane=2, painter=target)
            require_gpu_stroke(final)
            previous = check('generic', final, generic=True)
            require(previous != updated, 'Generic export omitted the last ' + target + ' stroke')
            app.op('gizmo', target='none')
            app.settled(painter=False, logical_closed=True)
        report['status'] = 'passed'
    except Exception:
        report['error'] = gui['error'] = traceback.format_exc()
    finally:
        try:
            if app.channel and app.process and app.process.poll() is None:
                app.op('project_save', action='release')
            close_after_case(app, gui)
        except Exception:
            report['status'] = 'failed'
            report.setdefault('error', traceback.format_exc())
    write_json(directory/'report.json', report)
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--case', choices=('gpu', 'native', 'annotations', 'history', 'history_extended',
                                           'cpu', 'all'), default='all')
    args = parser.parse_args()
    exe, output = args.exe.resolve(), args.output.resolve()
    require(not active_gui_processes(), 'Existing user GUI must exit before isolated regression')
    output.mkdir(parents=True, exist_ok=False)
    model = output/'fixture.3mf'
    fixture(model)
    grid = output/'painted-grid.3mf'
    grid_fixture(grid, tree='84843')
    sources = [ROOT/'src/slic3r/GUI/Plater.cpp', ROOT/'src/slic3r/Utils/TestHelper.cpp',
               ROOT/'src/slic3r/GUI/GLCanvas3D.cpp',
               ROOT/'src/slic3r/GUI/GpuSurfacePaint/Rendering/SceneOverlayRenderer.cpp',
               ROOT/'src/slic3r/GUI/GpuSurfacePaint/Integration/PainterProjectSave.cpp',
               ROOT/'src/slic3r/GUI/GpuSurfacePaint/Rendering/LegacyCompactDisplay.cpp',
               ROOT/'src/slic3r/Utils/GpuPaintTestCommands.ipp', Path(__file__).resolve(),
               exe, exe.with_name('CrealityPrint_Slicer.dll'), model, grid]
    hashes = {str(path): sha256(path) for path in sources}
    report = dict(status='running', full_gate_run=False, acceptance_complete=False, hashes=hashes, cases=[])
    with gpu_exclusive():
        if args.case in ('all', 'native'):
            report['cases'].append(native_save(exe, output/'native', grid))
        if args.case in ('all', 'annotations'):
            report['cases'].append(annotation_saves(exe, output/'annotations', grid))
        if args.case in ('all', 'history'):
            report['cases'].append(history_saves(exe, output/'history', grid))
        if args.case in ('all', 'history_extended'):
            report['cases'].append(history_saves(exe, output/'history_extended', grid, extended=True))
        for name, gpu in (('gpu', True), ('cpu', False)):
            if args.case in ('all', name):
                report['cases'].append(run(exe, output/name, model, gpu))
    report['artifacts_unchanged'] = hashes == {str(path): sha256(path) for path in sources}
    report['status'] = 'passed' if report['artifacts_unchanged'] and all(c['status']=='passed' for c in report['cases']) else 'failed'
    write_json(output/'report.json', report)
    print(report['status'], output/'report.json')
    for case in report['cases']:
        if case.get('error'):
            print(case['error'])
    return 0 if report['status']=='passed' else 1


if __name__ == '__main__':
    raise SystemExit(main())
