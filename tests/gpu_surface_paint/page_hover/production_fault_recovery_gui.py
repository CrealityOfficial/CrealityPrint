"""Exact Page recovery must release a committed no-change stroke's UI barrier.

Inject lookup feedback and a one-shot queue-owner allocation failure. Real wx
input, Page publication, recovery rendering, finalization and Undo/Redo run normally.
"""
import argparse
import json
import re
from pathlib import Path
import sys
import time
import traceback
import zipfile

from production_support_gap_gui import fixture
from gui_gate import Application, require
from gate_support import active_gui_processes, gpu_exclusive, sha256, write_json

ROOT = Path(__file__).resolve().parents[3]
PREVIEW_HINT = ('Painting preview is temporarily incomplete. Release the mouse button and wait. '
                'If it persists, reopen the painting tool and adjust the view.')
RETAINED = 'Unfinished painting was cancelled automatically. Previously completed painting has been retained.'


def preview_hint(activity):
    hints = [n for n in activity['notifications'] if n['type'] == 'gpu_paint_preview_incomplete']
    require(len(hints) <= 1, 'Duplicate preview warnings')
    if hints:
        require(hints[0]['level'] == 'warning' and hints[0]['text'] == PREVIEW_HINT,
                'Wrong preview recovery advice: ' + str(hints))
    return bool(hints)


def run(exe, directory, model, *, hold_preview=False):
    report = dict(status='failed', scope='production_lookup_fault_recovery', full_gate_run=False,
                  samples=[], dll_sha256=sha256(exe.with_name('CrealityPrint_Slicer.dll')))
    app = Application.__new__(Application)
    try:
        app.__init__(exe, directory, report, filament_colors=['#00FF00', '#FF0000', '#FFFF00'])
        app.op('acceleration', enabled=True)
        loaded = app.request('trigger_load_project2', dict(file=str(model), discard_preset_changes=True))
        require(loaded['payload']['status'] == 'loaded', 'Fixture import failed')
        state = app.enter()
        # A worker can finish between the last render and the readiness query.
        # Wait for the first *drawn* enabled toolbar before sending the first event.
        first_item = 'tool.triangle' if hold_preview else 'palette.2'
        deadline = time.monotonic() + 10
        while not state['ui']['rects'].get(first_item, {}).get('enabled'):
            require(time.monotonic() < deadline, 'Toolbar did not enable ' + first_item)
            state = app.settled(paint=True)
        points = state['selection_projected_corners']
        xs, ys = zip(*points)
        canvas = state['canvas']
        sx = canvas['client_width'] / canvas['render_width']
        sy = canvas['client_height'] / canvas['render_height']
        x0 = round((min(xs) + (max(xs)-min(xs))*.55)*sx)
        x1 = round((min(xs) + (max(xs)-min(xs))*.75)*sx)
        y = round((min(ys) + (max(ys)-min(ys))*.5)*sy)

        def op(name, **kwargs):
            # A lookup fault can legitimately show a retained-paint warning.
            # Observe activity explicitly; no blanket notification suppression.
            return app.op(name, observation='activity', **kwargs)

        def settle(label, allocation_failure=False, *, expect_latch=False):
            deadline = time.monotonic() + 20
            while time.monotonic() < deadline:
                activity = op('render')['activity']
                p = activity['painter']
                hint = preview_hint(activity)
                report['samples'].append(dict(label=label, painter=p, preview_hint=hint))
                if not allocation_failure:
                    require(not p['failed'], 'Unexpected paint queue failure state')
                finalization_idle = not any(p[k] for k in (
                    'finalizing', 'stroke_active', 'history_pending', 'conversion_pending', 'closing'))
                if (finalization_idle and not p['failed'] and p['can_begin'] and not p['busy']
                        and p['pending_count'] == 0
                        and all(not m['last_render_provisional'] for m in p['meshes'])):
                    mesh = p['meshes'][0]
                    require(mesh['residency_semantic_valid'], 'Missing committed Page: ' + label)
                    require(not hint, 'Preview warning survived an exact idle frame: ' + label)
                    if expect_latch:
                        require(mesh['lookup_fault_latched'] and mesh['last_render_used_gpu'],
                                'Recovery discarded the fault or lost GPU rendering: ' + label)
                    return mesh['residency_semantic']
                time.sleep(.03)
            raise AssertionError('Exact recovered Page did not release finalization: '+label)

        def click(item):
            for event in ('move', 'left_down', 'left_up'):
                op('ui', id=item, event=event)
                op('render')

        def palette(number):
            click('palette.' + str(number))

        def stroke(label, allocation_failure=False, *, hold=False):
            op('mouse', event='move', x=x0, y=y, owned=True)
            started = time.monotonic()
            op('mouse', event='left_down', x=x0, y=y, owned=True)
            try:
                for step in range(1, 7):
                    op('mouse', event='drag', x=round(x0+(x1-x0)*step/6), y=y, left=True, owned=True)
                    frame = op('render')['activity']
                    if hold and time.monotonic() - started < .750:
                        require(not preview_hint(frame), 'Warning appeared during the grace period')
                if hold:
                    # While input is held the exact predecessor cannot represent
                    # the pending stroke. Never acknowledge it as a complete frame.
                    while True:
                        activity = op('render')['activity']
                        elapsed = time.monotonic() - started
                        p = activity['painter']
                        require(p['capturing_buttons'] == 1 and not p['failed'], 'Lost the held stroke')
                        if preview_hint(activity):
                            require(elapsed >= .750, 'Warning appeared before the 750 ms grace period')
                            require(p['meshes'][0]['last_render_provisional'] and
                                    p['meshes'][0]['lookup_fault_latched'], 'Held fault was not provisional')
                            report['held_warning'] = dict(elapsed_ms=elapsed*1000, notifications=activity['notifications'])
                            break
                        require(elapsed < 5, 'Held stroke never showed the preview warning')
                        time.sleep(.03)
            finally:
                op('mouse', event='left_up', x=x1, y=y, owned=True)
            op('mouse', event='move', x=canvas['client_width']-3, y=canvas['client_height']-3, owned=True)
            return settle(label, allocation_failure, expect_latch=hold)

        if hold_preview:
            # The ordinary brush can still compose an exact overlay. Triangle
            # needs the failed lookup to display its pending selection.
            click('tool.triangle')
        palette(2)
        original = stroke('initial')
        report['injected_fault'] = op('lookup_fault')['lookup_fault']
        recovered = settle('fault-before-input', expect_latch=True)
        require(recovered == original, 'Display recovery changed committed Page authority')
        repeated = stroke('no-change-after-fault', hold=hold_preview)
        require(repeated == original, 'No-change stroke altered the committed Page')
        if hold_preview:
            log = (directory/'paint.profile.log').read_text(errors='replace')
            require('phase=gpu_paint_page_display_recovery result=warning_closed_complete_frame' in log,
                    'Exact recovery did not retire the held preview warning')
            click('tool.circle')
        batch = op('mouse_sequence', events=[
            dict(event=kind, x=x0, y=y)
            for _ in range(2) for kind in ('move', 'left_down', 'left_up')])
        report['busy_input_rejection'] = batch['activity']['painter']
        # Production input policy rejects new gestures while finalization is
        # busy. Do not bypass that policy to manufacture a queued successor.
        dispatches = batch['mouse_dispatches']
        require(report['busy_input_rejection']['pending_count'] == 1
                and dispatches[4]['input_owner_before'] == dispatches[4]['input_owner_after'],
                'Busy input changed the currently finalizing stroke owner')
        require(settle('busy-no-change') == original, 'Busy input altered the committed Page')
        palette(3)
        changed = stroke('next-stroke')
        require(changed['visible_hash'] != original['visible_hash'], 'Next stroke was not published')
        op('undo'); undone = settle('undo')
        require(undone['visible_hash'] == original['visible_hash'], 'Undo lost the preceding painting')
        op('redo'); redone = settle('redo')
        require(redone['visible_hash'] == changed['visible_hash'], 'Redo lost the new painting')
        report['allocation_lookup_fault'] = op('lookup_fault')['lookup_fault']
        require(settle('fault-before-allocation', expect_latch=True) == redone, 'Second recovery changed Page authority')
        require(op('queue_owner_allocation_fault')['queue_owner_allocation_fault_armed'],
                'Queue-owner allocation probe was not armed')
        require(stroke('no-change-without-queue-owner', allocation_failure=True) == redone,
                'Allocation failure lost the committed Page')
        op('undo'); allocation_undo = settle('allocation-undo')
        require(allocation_undo['visible_hash'] == original['visible_hash'],
                'Undo after allocation failure did not recover previous painting')
        op('redo'); allocation_redo = settle('allocation-redo')
        require(allocation_redo['visible_hash'] == changed['visible_hash'],
                'Redo after allocation failure lost the new painting')
        log = (directory/'paint.profile.log').read_text(errors='replace')
        require('reason=input_owner_allocation pending=0' in log,
                'Production queue allocation failure was not exercised')
        require('result=automatically_recovered reason=input_owner_allocation' in log,
                'Original uncommitted transaction did not recover automatically')
        report['allocation_failure_recovered'] = True
        # Fail real production finalization before publication; repeated failure
        # signals must neither create history nor undo the successful predecessor.
        failure_cases = (
                ('runtime_frontier_capacity', 'This stroke exceeds the current painting processing limit.', True),
                ('Page fill invalid neighbor index', "A problem with the model's local data prevented this stroke from completing.", False),
                ('GPU scratch budget exceeded',
                 'This stroke exceeds the graphics memory available for painting. Close other graphics applications and try again.', True),
                ('Page fill Host budget exceeded: used=1024 limit=512',
                 'This stroke exceeds the system memory available for painting.', True))
        for detail, expected_cause, shorter in failure_cases:
            palette(2)
            require(op('queue_failure', point='before_commit', detail=detail)['queue_failure_armed'],
                    'Prepublication recovery probe was not armed')
            require(stroke('auto-cancel-'+detail, allocation_failure=True) == allocation_redo,
                    'Automatic cancellation changed successfully published paint')
            notices = op('render')['activity'].get('notifications', [])
            expected = [expected_cause, RETAINED, 'Try painting in shorter strokes.' if shorter else
                        'Try painting a smaller area. If this continues, reopen the painting tool.']
            warnings = [n for n in notices if n['type'].startswith('gpu_paint_') and n['level'] == 'warning']
            require(len(warnings) == 1 and warnings[0]['type'] == 'gpu_paint_operation_status' and
                    warnings[0]['text'].splitlines() == expected and warnings[0]['action'] == 'Details'
                    and all(detail not in n['text'] for n in notices),
                    'Incorrect recovery advice for ' + detail + ': ' + str(notices))
            # Raw diagnostics belong in the profile, never in the notification.
            log = (directory/'paint.profile.log').read_text(errors='replace')
            require(log.count('phase=gpu_paint_queue result=recovery_notification recovered=1 '
                              'reason=test_before_commit detail="' + detail + '"') == 1,
                    'Missing or duplicate failure diagnostic: ' + detail)
            report.setdefault('recovery_notifications', []).append(notices)
        palette(2)
        require(op('queue_failure', point='after_publication', detail='preview_upload_failed')['queue_failure_armed'],
                'Published owner probe was not armed')
        published = stroke('published-owner-recovery', allocation_failure=True)
        require(published['visible_hash'] == original['visible_hash'],
                'Recovery cancelled a successful published paint')
        op('undo'); after_undo = settle('published-recovery-undo')
        require(after_undo['visible_hash'] == changed['visible_hash'],
                'Recovery lost the successful stroke history unit')
        require(not any(n['type'] == 'gpu_paint_operation_status'
                        for n in op('render')['activity'].get('notifications', [])),
                'Stale recovery notice after undo')
        op('redo'); after_redo = settle('published-recovery-redo')
        require(after_redo['visible_hash'] == published['visible_hash'],
                'Recovery damaged successful Redo')
        # Fill owns an asynchronous Page query/worker rather than brush scratch.
        # Exercise its real queue/finalization cancellation before saving too.
        for item in ('tool.fill', 'fill.same_color'):
            for event in ('move', 'left_down', 'left_up'):
                op('ui', id=item, event=event); op('render')
        palette(3)
        require(op('queue_failure', point='before_commit', detail='Page fill invalid neighbor index')['queue_failure_armed'],
                'Fill recovery probe was not armed')
        require(stroke('fill-auto-recovery', allocation_failure=True) == after_redo,
                'Failed fill changed successfully committed painting')
        report['fill_automatically_recovered'] = True
        # Use normal active-painter Save As, with only the file-dialog decision
        # supplied by the hook. No manual Undo/exit/materialization before Save.
        target = (directory/'after-recovery.3mf').resolve()
        reply = op('project_save', action='start', path=str(target), save_as=True)
        deadline = time.monotonic() + 90
        while True:
            saved = reply['project_save']
            require(not saved['unexpected_dialogs'], 'Save showed an unexpected error dialog')
            if target.is_file() and not saved['project_dirty']: break
            require(time.monotonic() < deadline, 'Save stayed blocked after automatic recovery')
            time.sleep(.05); reply = op('project_save')
        require(saved['file_dialogs'] == 1, 'Save continuation ran more than once')
        with zipfile.ZipFile(target) as archive:
            require(archive.testzip() is None and '3D/3dmodel.model' in archive.namelist(),
                    'Saved project is not a valid 3MF')
        report['automatic_recovery_save'] = saved

        # Trigger a genuine write error without consuming space or changing the source project.
        # Reopening the file chooser with a different destination must clear just the export error.
        invalid = target / 'invalid.3mf'
        generic = (directory/'after-recovery-generic.3mf').resolve()
        def export_feedback():
            return [n for n in op('render')['activity']['notifications'] if n['type'] == 'project_export_status']

        for path in (invalid, generic):
            reply = op('project_save', action='export_generic_3mf', path=str(path))
            deadline = time.monotonic() + 90
            while True:
                result = reply['project_save']
                require(not result['unexpected_dialogs'], 'Unexpected generic export dialog')
                notices = export_feedback()
                if result['file_dialogs'] and (notices if path == invalid else path.is_file() and not notices):
                    break
                require(time.monotonic() < deadline, 'Missing export result for ' + str(path) + ': ' + str(notices))
                time.sleep(.05)
                reply = op('project_save')
            require(result['file_dialogs'] == 1 and result['project_filename'] == saved['project_filename']
                    and not result['project_dirty'], 'Generic export changed the saved project')
            if path == invalid:
                require(not path.exists() and len(notices) == 1 and notices[0]['level'] == 'warning' and
                        notices[0]['action'] == 'Export again...' and 'generic 3MF' in notices[0]['text']
                        and 'write permissions' in notices[0]['text'], 'Misleading export warning: ' + str(notices))
                report['export_warning'] = notices[0]
        with zipfile.ZipFile(generic) as archive:
            require(archive.testzip() is None, 'Generic retry did not write a valid archive')
        require(settle('after-export-retry') == after_redo, 'Generic retry changed the committed painting')

        log = (directory/'paint.profile.log').read_text(errors='replace')
        require(log.count('result=automatically_recovered reason=test_before_commit') == len(failure_cases) + 1,
                'One failed operation must cause exactly one recovery')
        require('result=automatically_recovered reason=test_after_publication' in log,
                'Published owner did not finish automatic recovery')
        require('result=recovery_requested reason=test_duplicate_failure' not in log,
                'Repeated failure replaced the first diagnostic')
        require('result=recovery_blocked' not in log, 'Automatic recovery unexpectedly failed closed')

        require(re.search(r'phase=gpu_paint_page_fault_recovery .*result=exact ', log), 'Exact production recovery was not drawn')
        require('phase=gpu_paint_page_native_authority_commit result=no_change' in log, 'Missing production no-change commit')
        require('phase=gpu_paint_page_recovery_finalization result=ack' in log, 'No exact recovered-frame acknowledgement')
        require('result=forced_close_durability' not in log, 'Recovery required force-close durability')
        report['status'] = 'passed'
    except Exception:
        report['error'] = traceback.format_exc()
    finally:
        try:
            app.close()
        except Exception:
            report['cleanup_exception'] = traceback.format_exc()
            report['status'] = 'failed'
        if report.get('cleanup_error'):
            report['status'] = 'failed'
        write_json(directory/'report.json', report)
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', type=Path, default=ROOT/'out/vscode-win-release/build/src/Release/CrealityPrint.exe')
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--hold-preview', action='store_true',
                        help='Also hold the stroke over the failed lookup until the delayed warning appears')
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    model = output/'fixture.3mf'
    fixture(model)
    with gpu_exclusive():
        require(not active_gui_processes(), 'Close existing user GUI applications before this isolated test')
        report = run(args.exe.resolve(), output/'gui', model, hold_preview=args.hold_preview)
    print(json.dumps({k: report[k] for k in ('status', 'error') if k in report}))
    return 0 if report['status'] == 'passed' else 1


if __name__ == '__main__':
    sys.exit(main())
