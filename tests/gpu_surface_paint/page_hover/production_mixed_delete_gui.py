"""Real sidebar mixed deletion after native Page paint and physical '-' remap.

Owns its profile/process; all mutations go through actual wx/ImGui handlers.
No full gate, installed profile changes, or injected paint state.
"""
import argparse
import sys
import time
import traceback
import zipfile
import xml.etree.ElementTree as ET
from pathlib import Path

from production_mixed_palette_gui import mixed, palette, content
from production_support_gap_gui import fixture, snapshot, NS
from gui_gate import (Application, require, close_after_case, identity, render_to_client,
                      paint_annotations, require_unchanged_channels, require_gpu_stroke)
from gate_support import active_gui_processes, gpu_exclusive, sha256, write_json

ROOT = Path(__file__).resolve().parents[3]


def wait_mixed(app, *, count=None, dialog=None, repaired=None):
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline:
        row = app.op('mixed_filament')['mixed_filament']
        repaired_ready = repaired is None or any(r['stable_id'] == repaired and not r['missing'] for r in row['rows'])
        if repaired_ready and (count is None or row['virtual'] == count) and (dialog is None or row['dialog_open'] == dialog):
            return row
        time.sleep(.05)
    raise RuntimeError('Mixed filament UI did not settle: ' + str(row))


def make_mix_56(app):
    mixed(app, 'add', dialog=True)
    # Two-component mixes allow repeated physical filaments, so both combo
    # rows contain [1,2,3,4,5,6]. Use the normal COMBOBOX handlers.
    app.op('mixed_filament', action='component', row=0, selection=4)
    app.op('mixed_filament', action='component', row=1, selection=5)
    result = mixed(app, 'confirm', dialog=False, count=1)
    row = result['rows'][0]
    require(row['component_a'] == 5 and row['component_b'] == 6 and row['virtual_id'] == 7,
            'Fixture must use actual physical 5+6, virtual 7')
    return row['stable_id']


def archive(path):
    with zipfile.ZipFile(path) as z:
        require(z.testzip() is None, '3MF CRC failure')
        return [t.get('paint_color', '') for name in sorted(z.namelist()) if name.endswith('.model')
                for t in ET.fromstring(z.read(name)).findall('.//{' + NS + '}triangle')]


def paint_tree(code, remap=None):
    """Independent 3MF state-tree reader, normalizing uniform child subtrees."""
    if not code:
        return 0
    stream = iter(int(c, 16) for c in reversed(code))
    def read():
        nibble = next(stream)
        splits = nibble & 3
        if splits:
            children = tuple(read() for _ in range(splits + 1))
            if isinstance(children[0], int) and all(c == children[0] for c in children):
                return children[0]
            return (nibble, children)
        state = nibble >> 2
        if state == 3:
            while True:
                extra = next(stream)
                state += extra
                if extra != 15:
                    break
        return remap.get(state, state) if remap else state
    tree = read()
    require(next(stream, None) is None, 'Unexpected trailing paint tree data')
    return tree


def export_and_resume(app, path, *, gpu):
    before = content(app.settled(paint=True), gpu)
    app.op('gizmo', target='none')
    app.settled(paint=False, painter=False, logical_closed=True)
    app.op('save', path=str(path))
    require(content(app.enter(), gpu) == before, 'Normal export/reentry changed paint')
    return archive(path)


def leaf_states(tree):
    if isinstance(tree, int):
        return {tree}
    return set().union(*(leaf_states(child) for child in tree[1]))


def capture_open_painter(app):
    state = app.settled(paint=True)
    return state, (app.directory / 'paint.profile.log').stat().st_size


def require_kept_open(app, before, offset, *, gpu, verify_display=False):
    state = app.settled(paint=True)
    with (app.directory / 'paint.profile.log').open('rb') as stream:
        stream.seek(offset)
        log = stream.read().decode('utf-8', errors='replace')
    require('phase=gpu_paint_painter_close_release' not in log,
            'Filament deletion closed the paint session instead of updating it in place')
    if gpu and verify_display:
        # Settled state alone misses a blank swap or the provisional, unpainted body.
        # A quick remap can finish entirely inside the presentation delay.
        shown = [line for line in log.splitlines() if 'phase=gpu_paint_conversion result=shown' in line]
        require(log.count('phase=gpu_paint_conversion result=started') == 1 and len(shown) <= 1 and
                all(int(line.split('elapsed_ms=')[1].split()[0]) >= 300 for line in shown) and
                'phase=gpu_paint_conversion result=cancelled' not in log,
                'One in-place remap must use a single conversion and at most one delayed dialog')
        held = log.find('phase=gpu_paint_filament_display result=held')
        ready = log.find('phase=gpu_paint_filament_display result=ready')
        require(0 <= held < ready and 'phase=gpu_paint_conversion result=ready entering=1' in log,
                'Remap did not retain the painted frame until the new display was ready')
    if not gpu:
        require('phase=gpu_paint_conversion result=started' not in log,
                'CPU filament remapping unnecessarily opened a GPU conversion dialog')
    require(state['camera'] == before['camera'], 'Filament deletion moved the camera')
    settings = ('mode', 'cursor_type', 'cursor_radius', 'cursor_height', 'angle_degrees', 'clip_ratio')
    require(all(state['painter'][key] == before['painter'][key] for key in settings),
            'Filament deletion changed the active tool/brush/fill/clipping settings')
    return state


def start_accepted_stroke(app, material=3):
    """Leave a real native stroke held when the sidebar delete arrives."""
    app.click('palette.' + str(material))
    state = app.settled(paint=True)
    xs, ys = zip(*state['selection_projected_corners'])
    canvas = state['canvas']
    sx = canvas['client_width'] / canvas['render_width']
    sy = canvas['client_height'] / canvas['render_height']
    x = round((min(xs) + (max(xs)-min(xs))*.65)*sx)
    y = round((min(ys) + (max(ys)-min(ys))*.82)*sy)
    app.op('mouse', event='move', x=x, y=y)
    app.op('render')
    app.op('mouse', event='left_down', x=x, y=y)
    app.op('render')
    held = app.state()
    require(held['painter']['capturing_buttons'] == 1 and
            (held['painter']['stroke_active'] or held['painter']['queue_pending']),
            'Pending-delete case must own an actual accepted stroke')
    return x, y, held


def run(exe, directory, model, case, gpu=True):
    report = dict(id='mixed_delete_' + case, status='running', requires_gpu_lifetime_evidence=gpu, gpu=gpu)
    app = Application.__new__(Application)
    try:
        app.__init__(exe, directory, report, filament_colors=['#00FF00', '#FF0000', '#0000FF', '#00FFFF', '#FF00FF', '#006400'])
        app.op('acceleration', enabled=gpu)
        loaded = app.request('trigger_load_project2', dict(file=str(model), discard_preset_changes=True))
        require(loaded['payload']['status'] == 'loaded', 'Fixture load failed')
        before = app.enter()
        require(palette(before) == list(range(1, 7)), 'Expected six physical filaments')
        channels = paint_annotations(before)
        if case == 'append' and gpu:
            # A newly appended idle physical tail cannot change a paint ID.
            app.click('filament.add')
            before_remove, offset = capture_open_painter(app)
            require(palette(before_remove) == list(range(1, 8)), 'Physical append failed')
            app.click('filament.remove')
            removed = require_kept_open(app, before_remove, offset, gpu=True)
            with (app.directory / 'paint.profile.log').open('rb') as stream:
                stream.seek(offset)
                tail_log = stream.read()
            require(palette(removed) == palette(before) and paint_annotations(removed) == channels and
                    b'result=unused_tail_kept_session' in tail_log and
                    b'phase=gpu_paint_conversion result=shown' not in tail_log,
                    'Removing an unused physical tail must preserve the editor and avoid re-import')
        app.click('palette.2')
        physical = app.stroke(lane=0)
        if gpu:
            require_gpu_stroke(physical)
        stable_id = make_mix_56(app)
        app.settled(paint=True)
        app.click('palette.7')
        painted = app.stroke(lane=2)
        if gpu:
            require_gpu_stroke(painted)
            require(painted['painter']['last_stroke']['commit_route'] == 'page_native', 'Mixed paint must use Page publication')
        else:
            require(painted['painter']['last_stroke']['gpu_samples'] == 0 and
                    content(painted, False) != content(physical, False), 'Expected an actual CPU brush change')
        # Nondefault radius must survive the remap as well as the camera/tool.
        xs, ys = zip(*painted['selection_projected_corners'])
        x, y = render_to_client(painted['canvas'], min(xs) + (max(xs) - min(xs)) * .75,
                               min(ys) + (max(ys) - min(ys)) * .65)
        app.op('mouse', event='wheel', x=round(x), y=round(y), rotation=120, delta=120,
               control=True, alt=False, shift=False, owned=True)
        require(app.settled(paint=True)['painter']['cursor_radius'] != painted['painter']['cursor_radius'],
                'Ctrl+wheel did not set a nondefault brush radius')
        report['painted'] = painted
        if case == 'append':
            # Physical '+' with mixed slots also renumbers paint states and
            # shares the in-place orchestration. Plain palette append does not.
            old_codes = export_and_resume(app, directory / 'before-append.3mf', gpu=gpu)
            before_add, log_offset = capture_open_painter(app)
            app.click('filament.add')
            added = require_kept_open(app, before_add, log_offset, gpu=gpu, verify_display=True)
            mixed_row = wait_mixed(app, count=1)['rows'][0]
            require(palette(added) == list(range(1, 9)) and
                    mixed_row['stable_id'] == stable_id and mixed_row['virtual_id'] == 8 and
                    added['ui']['rects']['palette.8']['selected'],
                    'Physical append did not retain the selected mixed identity')
            new_codes = export_and_resume(app, directory / 'after-append.3mf', gpu=gpu)
            require([paint_tree(c, {7: 8}) for c in old_codes] == [paint_tree(c) for c in new_codes],
                    'Physical append changed mixed paint geometry or failed to shift its state')
            report['physical_append_remap_verified'] = True
            # Remove the newly added physical slot while keeping both mixed
            # components. Its virtual ID must shift back without losing paint.
            before_remove, log_offset = capture_open_painter(app)
            app.click('filament.remove')
            removed = require_kept_open(app, before_remove, log_offset, gpu=gpu, verify_display=True)
            mixed_row = wait_mixed(app, count=1)['rows'][0]
            require(palette(removed) == list(range(1, 8)) and
                    mixed_row['stable_id'] == stable_id and mixed_row['virtual_id'] == 7,
                    'Physical removal did not restore the mixed slot')
            restored_codes = export_and_resume(app, directory / 'after-physical-remove.3mf', gpu=gpu)
            require([paint_tree(c) for c in old_codes] == [paint_tree(c) for c in restored_codes],
                    'Physical append/remove changed retained paint geometry or assignments')
            report['physical_remove_remap_verified'] = True
        # Extra scenarios verify surviving mixed paint with an independent
        # persisted state-tree oracle. The 'missing' case remains the exact
        # reported path without an intervening save or extra mixed material.
        expected_codes = None
        if case in ('repair', 'normal'):
            mixed(app, 'add', dialog=True)
            mixed(app, 'confirm', dialog=False, count=2)
            app.settled(paint=True)
            app.click('palette.8')
            require_gpu_stroke(app.stroke(lane=1))
            app.click('palette.7')
            expected_codes = export_and_resume(app, directory / 'before-remap.3mf', gpu=gpu)
        # The real '-' button must publish/remap without leaving painting.
        if case not in ('normal', 'pending', 'redo', 'append'):
            before_delete, log_offset = capture_open_painter(app)
            remapped = app.click('filament.remove')
            require_kept_open(app, before_delete, log_offset, gpu=gpu)
            missing = wait_mixed(app, count=2 if case == 'repair' else 1)
            row = missing['rows'][0]
            require(missing['physical'] == 5 and row['stable_id'] == stable_id and
                    row['virtual_id'] == 6 and row['component_a'] == 5 and row['component_b'] == 0 and row['missing'],
                    'Physical deletion must preserve the incomplete mixed slot and stable identity')
            require(palette(remapped) == list(range(1, 8 if case == 'repair' else 7)), 'Incomplete mixed slot vanished')
            report['missing_component'] = missing
            snapshot(app, 'missing-component-retained')
        if case == 'repair':
            repair_identity = identity(app.settled(paint=True))
            app.op('mixed_filament', action='edit', stable_id=stable_id)
            wait_mixed(app, dialog=True)
            # Missing row 1 choices are [--,1,2,3,4] (5 is used by row 0).
            app.op('mixed_filament', action='component', row=1, selection=4)
            mixed(app, 'confirm', dialog=False, count=2)
            fixed = wait_mixed(app, count=2, dialog=False, repaired=stable_id)['rows'][0]
            require(not fixed['missing'] and fixed['stable_id'] == stable_id and
                    fixed['virtual_id'] == 6 and fixed['component_a'] == 5 and fixed['component_b'] == 4,
                    'Repair must keep the mixed identity/slot while replacing the missing component')
            require(identity(app.settled(paint=True)) == repair_identity, 'Repair changed painted assignments')
            report['repaired_component'] = fixed
        if case == 'redo':
            app.click('tool.triangle')
            x, y, held = start_accepted_stroke(app, material=7)
            require(held['painter']['queue_pending'], 'Queued-redo case needs queued input')
            app.op('undo')
            app.op('mouse', event='left_up', x=x, y=y)
            undone = app.settled(paint=True)
            require(undone['can_redo'], 'Expected retained redo before material remap')
            report['queued_undo'] = undone
        before_delete, log_offset = capture_open_painter(app)
        if case == 'pending':
            x, y, held = start_accepted_stroke(app)
            report['accepted_before_delete'] = held
        app.op('mixed_filament', action='delete', stable_id=stable_id)
        if case == 'pending':
            app.op('mouse', event='left_up', x=x, y=y)
        wait_mixed(app, count=1 if case in ('repair', 'normal') else 0)
        state = require_kept_open(app, before_delete, log_offset, gpu=gpu)
        if case == 'pending':
            require_gpu_stroke(state)
            require(state['painter']['last_stroke']['stroke_id'] > painted['painter']['last_stroke']['stroke_id'],
                    'Deletion discarded the accepted stroke')
        report['after_delete'] = state
        if case == 'redo':
            # Plater::can_redo includes the queued painter history. The actual
            # command is unavailable once both old histories are retired.
            require(not state['can_redo'], 'Remap retained redo using obsolete material IDs')
            log = (app.directory / 'paint.profile.log').read_text(encoding='utf-8', errors='replace')
            require('phase=gpu_paint_queue result=undo' in log, 'Scenario did not exercise queued input Undo')
            app.click('tool.circle')
        total = 7 if case == 'normal' else (6 if case in ('repair', 'pending', 'redo', 'append') else 5)
        require(palette(state) == list(range(1, total + 1)), 'Deleted mixed material still occupies a slot')
        selected = 'palette.3' if case == 'pending' else 'palette.1'
        require(state['ui']['rects'][selected]['selected'], 'Deletion must preserve a surviving selection or choose a valid fallback')
        if case == 'pending':
            codes = export_and_resume(app, directory / 'pending-remapped.3mf', gpu=gpu)
            states = set().union(*(leaf_states(paint_tree(code)) for code in codes))
            require({2, 3}.issubset(states) and 7 not in states,
                    'Remap lost accepted pending paint or retained the deleted mixed assignment')
            report['accepted_paint_persisted'] = True
            state = app.settled(paint=True)
        if expected_codes is not None:
            actual_codes = export_and_resume(app, directory / 'remapped.3mf', gpu=gpu)
            expected_remap = {7: 0, 8: 7} if case == 'normal' else {6: 0, 7: 0, 8: 6}
            require([paint_tree(c, expected_remap) for c in expected_codes] ==
                    [paint_tree(c) for c in actual_codes],
                    'Deletion changed surviving physical/mixed paint geometry or failed to clear the deleted state')
            report['exact_surviving_paint_verified'] = True
            state = app.settled(paint=True)
        require_unchanged_channels(channels, paint_annotations(state), 'paint')
        snapshot(app, 'after-mixed-delete')
        app.click('palette.3')
        continued = app.stroke(lane=1)
        if gpu:
            require_gpu_stroke(continued)
        final_identity = content(continued, gpu)
        require(final_identity != content(state, gpu), 'Post-remap painting did not change the annotation')
        app.op('undo')
        require(content(app.settled(paint=True), gpu) == content(state, gpu), 'Post-remap Undo failed')
        app.op('redo')
        require(content(app.settled(paint=True), gpu) == final_identity, 'Post-remap Redo failed')
        saved = directory / 'after-delete.3mf'
        app.op('gizmo', target='none')
        app.settled(paint=False, painter=False, logical_closed=True)
        app.op('save', path=str(saved))
        codes = archive(saved)
        loaded = app.request('trigger_load_project2', dict(file=str(saved), discard_preset_changes=True))
        require(loaded['payload']['status'] == 'loaded', 'Saved project did not reopen')
        reopened = app.enter()
        require(content(reopened, gpu) == final_identity, '3MF reopen changed painting')
        # Reimport allocates new ObjectIDs/epochs; compare persisted contents,
        # while the in-project checks above still require exact IDs and epochs.
        reloaded_channels = paint_annotations(reopened)
        require(all([r[1:3] for r in channels[k]] == [r[1:3] for r in reloaded_channels[k]]
                    for k in ('support', 'seam', 'fuzzy')), '3MF changed an unrelated annotation payload')
        if case == 'single':
            # Retain actual state-1 paint through deletion and single-material
            # persistence; deleted states alone would leave an empty witness.
            app.click('palette.1')
            single_seed_before = content(app.settled(paint=True), gpu)
            single_seed = app.stroke(lane=2)
            if gpu:
                require_gpu_stroke(single_seed)
            require(content(single_seed, gpu) != single_seed_before,
                    'Single-material fixture must contain an actual state-1 stroke')
            for expected in (4, 3, 2):
                before_delete, log_offset = capture_open_painter(app)
                app.click('filament.remove')
                remaining = require_kept_open(app, before_delete, log_offset, gpu=gpu)
                require(palette(remaining) == list(range(1, expected+1)), 'Repeated physical delete skipped a slot')
            before_delete, log_offset = capture_open_painter(app)
            app.op('ui', id='filament.remove', event='move'); app.op('render')
            app.op('ui', id='filament.remove', event='left_down'); app.op('render')
            app.op('ui', id='filament.remove', event='left_up'); app.op('render')
            remaining = app.settled()
            require(remaining['paint_on'], 'SINGLE_FILAMENT: deleting 2 -> 1 closed the painter')
            remaining = require_kept_open(app, before_delete, log_offset, gpu=gpu)
            require(wait_mixed(app)['physical'] == 1 and palette(remaining) == [1],
                    'Last allowed deletion did not retain exactly one physical material')
            require(remaining['ui']['rects']['palette.1']['selected'] and
                    not remaining['ui']['rects']['filament.remove']['enabled'] and
                    remaining['ui']['rects']['filament.add']['enabled'],
                    'Single material must remain selected with minus disabled and plus available')
            report['single_physical_open'] = remaining
            snapshot(app, 'single-filament-open')
            single_content = content(remaining, gpu)
            single_saved = directory / 'single-filament.3mf'
            app.op('gizmo', target='none')
            app.settled(paint=False, painter=False, logical_closed=True)
            app.op('save', path=str(single_saved))
            single_codes = archive(single_saved)
            require(all(leaf_states(paint_tree(c)).issubset({0, 1}) for c in single_codes),
                    'Single-filament project retained an invalid deleted paint state')
            require(1 in set().union(*(leaf_states(paint_tree(c)) for c in single_codes)),
                    'Single-filament save lost the surviving state-1 painting')
            loaded = app.request('trigger_load_project2', dict(file=str(single_saved), discard_preset_changes=True))
            require(loaded['payload']['status'] == 'loaded', 'Single-filament project did not reopen')
            single_entered = app.enter()
            require(palette(single_entered) == [1] and content(single_entered, gpu) == single_content,
                    'Single-filament entry failed or changed saved painting')
            single_channels = paint_annotations(single_entered)
            # State 1 and default state 0 can look identical. Check actual paint
            # contents, then continue with a newly appended state 2.
            for material in (1, 2):
                if material == 2:
                    before_add, log_offset = capture_open_painter(app)
                    app.click('filament.add')
                    added = require_kept_open(app, before_add, log_offset, gpu=gpu)
                    require(palette(added) == [1, 2] and content(added, gpu) == content(before_add, gpu),
                            'Adding the second material changed retained single-material paint')
                app.click('palette.' + str(material))
                before_stroke = content(app.settled(paint=True), gpu)
                painted_again = app.stroke(lane=material-1)
                if gpu:
                    require_gpu_stroke(painted_again)
                else:
                    require(painted_again['painter']['last_stroke']['gpu_samples'] == 0,
                            'Disabled-acceleration case unexpectedly used the GPU brush')
                after_stroke = content(painted_again, gpu)
                require(after_stroke != before_stroke, 'Single/second-material painting did not commit')
                app.op('undo')
                require(content(app.settled(paint=True), gpu) == before_stroke, 'Single/second-material Undo failed')
                app.op('redo')
                redone = app.settled(paint=True)
                require(content(redone, gpu) == after_stroke, 'Single/second-material Redo failed')
                require_unchanged_channels(single_channels, paint_annotations(redone), 'paint')
            saved = directory / 'single-added-again.3mf'
            app.op('gizmo', target='none')
            app.settled(paint=False, painter=False, logical_closed=True)
            app.op('save', path=str(saved))
            codes = archive(saved)
            require({1, 2}.issubset(set().union(*(leaf_states(paint_tree(c)) for c in codes))),
                    'Saved project lost single/second-material paint')
            loaded = app.request('trigger_load_project2', dict(file=str(saved), discard_preset_changes=True))
            require(loaded['payload']['status'] == 'loaded', 'Project after 2 -> 1 -> 2 did not reopen')
            require(content(app.enter(), gpu) == after_stroke, '2 -> 1 -> 2 roundtrip changed painting')
            app.op('gizmo', target='none')
            app.settled(paint=False, painter=False, logical_closed=True)
            report['single_filament_cycle_verified'] = True
        else:
            app.op('gizmo', target='none')
            app.settled(paint=False, painter=False, logical_closed=True)
        saved_again = directory / 'reopened.3mf'
        app.op('save', path=str(saved_again))
        require(archive(saved_again) == codes, '3MF roundtrip changed paint encoding')
        sliced = app.request('trigger_slice', {}, timeout=180)
        require(sliced['payload']['status'] == 'sliced', 'Actual slice/Preview did not complete')
        # Return from Preview before the test-only View3D transport closes its
        # owned process. This resets only the isolated, already saved fixture.
        app.request('reset_project', dict(skip_confirm=True, silent=True))
        require(app.state()['object_count'] == 0, 'Owned project reset did not complete')
        report.update(status='passed', slice=sliced, saved_project=str(saved))
    except Exception as error:
        report.update(status='failed', error=str(error), traceback=traceback.format_exc())
    finally:
        if app.channel is not None and app.process is not None and app.process.poll() is None:
            try:
                if app.op('mixed_filament')['mixed_filament']['dialog_open']:
                    mixed(app, 'cancel', dialog=False)
            except Exception as error:
                report['dialog_cleanup_error'] = str(error)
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
    parser.add_argument('--case', choices=('missing', 'repair', 'normal', 'pending', 'redo', 'single', 'append', 'all'), default='all')
    parser.add_argument('--cpu', action='store_true', help='Run missing/single/append case with acceleration disabled')
    args = parser.parse_args()
    require(not args.cpu or args.case in ('missing', 'single', 'append'), '--cpu covers missing/single/append scenarios')
    exe, output = args.exe.resolve(), args.output.resolve()
    require(not active_gui_processes(), 'Existing user GUI must exit before isolated regression')
    require(not output.exists(), 'Use a new evidence directory')
    output.mkdir(parents=True)
    model = output / 'fixture.3mf'; fixture(model)
    files = [ROOT / f for f in ('src/slic3r/GUI/Plater.cpp', 'src/slic3r/GUI/MixedFilamentDialog.cpp',
        'src/slic3r/GUI/Gizmos/GLGizmoMmuSegmentation.cpp',
        'src/slic3r/GUI/Gizmos/GLGizmoMmuSegmentation.hpp', 'src/slic3r/Utils/GpuPaintTestCommands.ipp',
        'src/slic3r/GUI/GpuSurfacePaint/Integration/FilamentRemapBoundary.hpp',
        'src/libslic3r/SurfacePaint/SurfacePaintAuthorityObligationRegistry.cpp',
        'src/libslic3r/SurfacePaint/SurfacePaintAuthorityObligationRegistry.hpp',
        'src/slic3r/GUI/GpuSurfacePaint/Authority/AuthorityProjectRegistry.cpp')]
    files += [Path(__file__).resolve(), exe, exe.with_name('CrealityPrint_Slicer.dll')]
    hashes = {str(f): sha256(f) for f in files}
    with gpu_exclusive():
        cases = [run(exe, output / name, model, name, gpu=not args.cpu) for name in ('missing', 'repair', 'normal', 'pending', 'redo', 'single', 'append')
                 if args.case in ('all', name)]
    report = dict(status='passed' if all(c['status'] == 'passed' for c in cases) else 'failed',
                  cases=cases, full_gate_run=False, acceptance_complete=False, hashes=hashes)
    report['artifacts_unchanged'] = hashes == {str(f): sha256(f) for f in files}
    if not report['artifacts_unchanged']:
        report['status'] = 'failed'
    write_json(output / 'report.json', report)
    print(report['status'], [(c['id'], c.get('error', '')) for c in cases], output / 'report.json')
    return 0 if report['status'] == 'passed' else 1


if __name__ == '__main__':
    sys.exit(main())
