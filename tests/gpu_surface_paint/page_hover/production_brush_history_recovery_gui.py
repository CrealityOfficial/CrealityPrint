"""Real Page brush commits must recover a raw predecessor exceeding history budget.

Only the isolated test owner's budget is reduced. Geometry, worker preparation,
atomic publication, input and Undo/Redo all use the production path.
"""
import argparse
import json
from pathlib import Path
import re
import sys
import time
import traceback
import math
import zipfile

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / 'tests/gpu_surface_paint/verification'))
from gui_gate import Application, render_to_client, require
from gate_support import active_gui_processes, gpu_exclusive, sha256, write_json

def fixture(path):
    # Same slender source-face shape as the reported 722-face cone. A small
    # box cannot demonstrate successful cold recovery: its raw history is
    # smaller than the cold reader's fixed metadata/window charge.
    count = 361
    vertices = [(20.715*math.cos(i*2*math.pi/count),
                 20.715*math.sin(i*2*math.pi/count), 0) for i in range(count)]
    vertices += [(0, 0, 0), (0, 0, 291.59)]
    faces = [(i, (i+1) % count, count+1) for i in range(count)]
    faces += [(count, (i+1) % count, i) for i in range(count)]
    v = ''.join(f'<vertex x="{x}" y="{y}" z="{z}"/>' for x,y,z in vertices)
    t = ''.join(f'<triangle v1="{a}" v2="{b}" v3="{c}"/>' for a,b,c in faces)
    model = ('<model unit="millimeter" xmlns="http://schemas.microsoft.com/3dmanufacturing/core/2015/02">'
             '<resources><object id="1" type="model" name="History recovery cone"><mesh><vertices>'
             +v+'</vertices><triangles>'+t+'</triangles></mesh></object></resources><build>'
             '<item objectid="1" transform="1 0 0 0 1 0 0 0 1 120 120 0"/></build></model>')
    with zipfile.ZipFile(path, 'x', zipfile.ZIP_DEFLATED) as archive:
        archive.writestr('3D/3dmodel.model', model)
        archive.writestr('[Content_Types].xml', '<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types"><Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/><Default Extension="model" ContentType="application/vnd.ms-package.3dmanufacturing-3dmodel+xml"/></Types>')
        archive.writestr('_rels/.rels', '<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Target="/3D/3dmodel.model" Id="rel0" Type="http://schemas.microsoft.com/3dmanufacturing/2013/01/3dmodel"/></Relationships>')


def run(exe, directory, model, review_case=None):
    report = dict(status='failed', scope='production_brush_history_recovery',
                  full_gate_run=False, samples=[],
                  dll_sha256=sha256(exe.with_name('CrealityPrint_Slicer.dll')))
    app = Application.__new__(Application)
    try:
        app.__init__(exe, directory, report, filament_colors=['#00FF00', '#FF0000', '#FFFF00'])
        app.op('acceleration', enabled=True)
        loaded = app.request('trigger_load_project2', dict(file=str(model), discard_preset_changes=True))
        require(loaded['payload']['status'] == 'loaded', 'Fixture import failed')
        state = app.enter()
        xs, ys = zip(*state['selection_projected_corners'])
        canvas = state['canvas']
        left, top = render_to_client(canvas, min(xs), min(ys))
        right, bottom = render_to_client(canvas, max(xs), max(ys))
        # Span enough source faces to trigger cold history preparation at 8 MiB.
        x0 = round(left + (right-left)*.38)
        x1 = round(left + (right-left)*.62)
        y = round(top + (bottom-top)*.7)

        def op(name, **kwargs):
            return app.op(name, observation='activity', **kwargs)

        def settle(label):
            deadline = time.monotonic() + 120
            while time.monotonic() < deadline:
                p = op('render')['activity']['painter']
                report['samples'].append(dict(label=label, painter=p))
                require(not p['failed'], 'History budget left the paint queue paused: '+label)
                if (not any(p[k] for k in ('finalizing', 'stroke_active', 'history_pending',
                                          'conversion_pending', 'closing', 'busy'))
                        and p['can_begin'] and p['pending_count'] == 0
                        and all(not m['last_render_provisional'] for m in p['meshes'])):
                    return p['meshes'][0]['residency_semantic']
                time.sleep(.03)
            raise AssertionError('History recovery did not release finalization: '+label)

        def palette(number):
            for event in ('move', 'left_down', 'left_up'):
                op('ui', id='palette.'+str(number), event=event)
                op('render')

        def stroke(label, wait=True):
            op('mouse', event='move', x=x0, y=y, owned=True)
            op('mouse', event='left_down', x=x0, y=y, owned=True)
            for step in range(1, 7):
                op('mouse', event='drag', x=round(x0+(x1-x0)*step/6), y=y, left=True, owned=True)
                op('render')
            op('mouse', event='left_up', x=x1, y=y, owned=True)
            op('mouse', event='move', x=canvas['client_width']-3, y=canvas['client_height']-3, owned=True)
            return settle(label) if wait else None

        def wait_for_history():
            deadline = time.monotonic() + 120
            while time.monotonic() < deadline:
                p = op('render')['activity']['painter']
                require(not p['failed'], 'Fixture failed before history preparation')
                if p['brush_history_preparing']:
                    return
                time.sleep(.03)
            raise AssertionError('Did not reach real history preparation')

        report['default_budget'] = op('history_budget')['history_budget']
        require(report['default_budget']['limit'] == 3*1024*1024*1024,
                'Production owner must start with a 3 GiB history retention cap')
        blank = settle('blank')
        palette(2)
        original = stroke('initial')
        require(original['visible_hash'] != blank['visible_hash'], 'Initial stroke did not publish')
        op('undo')
        require(settle('default-budget-undo')['visible_hash'] == blank['visible_hash'],
                'Default budget lost the blank Undo predecessor')
        op('redo')
        require(settle('default-budget-redo')['visible_hash'] == original['visible_hash'],
                'Default budget lost the first stroke Redo value')
        report['before_budget'] = op('history_budget')['history_budget']
        require(report['before_budget']['limit'] == report['default_budget']['limit'],
                'Undo/Redo changed the default history limit')
        budget = 8*1024*1024
        require(report['before_budget']['raw_bytes'] > budget,
                'Fixture must exceed the reduced raw history budget')
        if review_case in ('home', 'home-pending', 'home-refusal'):
            # #19308: a vetoed Home request must give the GUI loop a chance to
            # finish painting, even if another click arrives before completion.
            report['review_case'] = review_case
            pending = review_case != 'home'
            refused = review_case == 'home-refusal'
            if pending:
                op('history_budget', bytes=1 if refused else budget, hold_delivery=True)
            palette(3)
            changed = stroke(review_case, wait=not pending)
            if pending:
                wait_for_history()
                for _ in range(2):
                    require(op('navigation', target='home')['page'] == 'prepare',
                            'Home bypassed the pending stroke')
                require(op('render')['activity']['painter']['closing'], 'Home did not request a deferred exit')
                op('history_delivery', hold=False)
            else:
                require(changed['visible_hash'] != original['visible_hash'], 'Second stroke did not publish')
                op('navigation', target='home')
            # Returning to Prepare can restart presentation and hide a stuck
            # close dialog. Check even the refused-commit path while on Home.
            from production_painter_navigation_gui import wait_on_page
            report['home_exit'] = wait_on_page(app, 'home')
            require(op('navigation', target='prepare')['page'] == 'prepare', 'Could not leave Home')
            app.settled(painter=False, logical_closed=True)
            app.enter()
            restored = settle('reenter-after-home')
            if refused:
                require(restored['visible_hash'] == original['visible_hash'], 'Home kept a refused stroke')
            elif pending:
                require(restored['visible_hash'] not in (blank['visible_hash'], original['visible_hash']),
                        'Home lost the pending stroke')
            else:
                require(restored['visible_hash'] == changed['visible_hash'], 'Home changed the painted surface')
            report['status'] = 'passed'
            return report
        if review_case:
            report['review_case'] = review_case
            require(op('history_budget', bytes=1, hold_delivery=True)['history_budget']['limit'] == 1,
                    'Refusal budget was not installed')
            palette(3)
            stroke('review-refusal', wait=False)
            wait_for_history()
            if review_case == 'close':
                op('gizmo', target='none')
                require(op('render')['activity']['painter']['closing'], 'Close was not deferred')
                op('history_delivery', hold=False)
                app.settled(paint=False, cut=False, painter=False, logical_closed=True)
                app.enter()
                restored = settle('reenter-after-refusal')
                require(restored['visible_hash'] == original['visible_hash'], 'Refused close lost prior painting')
            else:
                op('history_delivery', hold=False, fail_input_retention=True)
                require(settle('retention-allocation-refusal') == original,
                        'Rollback allocation failure changed the published Page')
                log = (directory/'paint.profile.log').read_text(errors='replace')
                require('input_retained_for_redo=0' in log, 'Rollback allocation failure was not exercised')
            op('history_budget', bytes=budget)
            palette(3)
            require(stroke('after-review-refusal')['visible_hash'] != original['visible_hash'],
                    'Refusal blocked subsequent paint input')
            report['status'] = 'passed'
            return report
        report['budget'] = op('history_budget', bytes=budget)['history_budget']
        palette(3)
        changed = stroke('recover-budget')
        require(changed['visible_hash'] != original['visible_hash'], 'Recovered brush did not publish')
        op('undo')
        undone = settle('undo')
        require(undone['visible_hash'] == original['visible_hash'], 'Recovery lost the Undo predecessor')
        op('redo')
        redone = settle('redo')
        require(redone['visible_hash'] == changed['visible_hash'], 'Recovery lost Redo')
        palette(2)
        again = stroke('next-stroke')
        require(again['visible_hash'] != changed['visible_hash'], 'Following stroke did not publish')
        report['after_recovery'] = op('history_budget')['history_budget']
        require(report['after_recovery']['limit'] == budget, 'Recovery changed the hard history limit')
        # Even a valid cold predecessor cannot fit a one-byte budget. The
        # real refusal must roll back only this stroke and release input.
        require(op('history_budget', bytes=1)['history_budget']['limit'] == 1,
                'Refusal budget was not installed')
        palette(3)
        rejected = stroke('cold-budget-refusal')
        require(rejected == again, 'History refusal changed the published Page')
        op('history_budget', bytes=budget)
        op('redo')
        retried = settle('retry-refused-input')
        require(retried['visible_hash'] != again['visible_hash'], 'Refused input could not be retried with Redo')
        op('undo')
        require(settle('undo-retried-input')['visible_hash'] == again['visible_hash'],
                'Refusal or retry corrupted the prior Undo predecessor')
        require(op('history_budget', bytes=1, hold_delivery=True)['history_budget']['limit'] == 1,
                'Cancellation budget was not installed')
        stroke('cancel-recovery', wait=False)
        wait_for_history()
        # Mandatory preparation must survive the pointer activity that cancels
        # optional idle compaction. Only the explicit Undo below may retire it.
        for step in range(12):
            op('mouse', event='move', x=canvas['client_width']-4-step,
               y=canvas['client_height']-4, owned=True)
            p = op('render')['activity']['painter']
            require(p['brush_history_preparing'] and not p['failed'],
                    'Pointer activity cancelled mandatory history recovery')
            time.sleep(.03)
        op('undo')
        require(settle('cancelled-recovery') == again, 'Cancelled candidate changed the published Page')
        op('history_budget', bytes=budget, hold_delivery=False)
        op('redo')
        require(settle('redo-cancelled-input')['visible_hash'] != again['visible_hash'],
                'Cancellation blocked subsequent input/recovery')
        log = (directory/'paint.profile.log').read_text(errors='replace')
        require(re.search(r'phase=gpu_paint_brush_history result=preparing .*', log),
                'Production history recovery was not exercised')
        require(re.search(r'phase=gpu_paint_brush_history result=admitted .*cold_predecessor', log),
                'Prepared cold predecessor was not admitted')
        require('reason=exact_commit_failed' not in log, 'Budget recovery still used fatal commit rejection')
        require('result=rejected reason=cold_predecessor_exceeds_budget' in log and
                'phase=gpu_paint_brush_history result=rolled_back' in log,
                'Hard-budget refusal/rollback was not exercised')
        report['status'] = 'passed'
    except Exception:
        report['error'] = traceback.format_exc()
    finally:
        try:
            if report['status'] != 'passed' and getattr(app, 'channel', None) is not None:
                try:
                    app.op('history_delivery', hold=False)
                    app.op('undo')
                except Exception:
                    report['recovery_cleanup_exception'] = traceback.format_exc()
        finally:
            try:
                app.close()
            except Exception:
                report['cleanup_exception'] = traceback.format_exc()
                report['status'] = 'failed'
        write_json(directory/'report.json', report)
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', type=Path, default=ROOT/'out/vscode-win-release/build/src/Release/CrealityPrint.exe')
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--review-case', choices=('close', 'allocation', 'home', 'home-pending', 'home-refusal'))
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    model = output/'fixture.3mf'
    fixture(model)
    with gpu_exclusive():
        require(not active_gui_processes(), 'Close user GUI applications before the isolated test')
        report = run(args.exe.resolve(), output/'gui', model, args.review_case)
    print(json.dumps({k: report[k] for k in ('status', 'error') if k in report}))
    return 0 if report['status'] == 'passed' else 1


if __name__ == '__main__':
    sys.exit(main())
