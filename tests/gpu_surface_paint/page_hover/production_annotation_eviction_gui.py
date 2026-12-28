"""Published annotation must survive GPU history eviction in real Fill Undo/Redo."""
import argparse
from pathlib import Path
import re
import sys
import time
import traceback

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / 'tests/gpu_surface_paint/verification'))
from gui_gate import Application, require
from gate_support import active_gui_processes, gpu_exclusive, sha256, write_json
from production_brush_history_recovery_gui import fixture
from production_scene_undo_gui import close_painter


def run(exe, directory, model):
    report = dict(status='failed', full_gate_run=False, acceptance_complete=False,
                  scope='production_annotation_eviction_fill_undo_redo', commits=[],
                  dll_sha256=sha256(exe.with_name('CrealityPrint_Slicer.dll')))
    app = Application.__new__(Application)
    try:
        app.__init__(exe, directory, report,
                     filament_colors=['#00FF00', '#FF0000', '#FFFF00'])
        app.deadline = time.monotonic() + 900
        app.op('acceleration', enabled=True)
        loaded = app.request('trigger_load_project2', dict(file=str(model), discard_preset_changes=True))
        require(loaded['payload']['status'] == 'loaded', 'Fixture load failed')
        state = app.enter()
        canvas = state['canvas']
        xs, ys = zip(*state['selection_projected_corners'])
        sx = canvas['client_width'] / canvas['render_width']
        sy = canvas['client_height'] / canvas['render_height']
        def point(x):
            return (round((min(xs)+(max(xs)-min(xs))*x)*sx),
                    round((min(ys)+(max(ys)-min(ys))*.70)*sy))
        seed = point(.50)

        def op(name, **kwargs):
            return app.op(name, observation='activity', **kwargs)

        def settle(label):
            deadline = time.monotonic() + 120
            while time.monotonic() < deadline:
                p = op('render')['activity']['painter']
                require(not p['failed'], 'Paint paused: ' + label)
                if (p['can_begin'] and not p['busy'] and p['pending_count'] == 0
                        and not p['history_pending'] and not p['finalizing']
                        and all(not m['last_render_provisional'] for m in p['meshes'])):
                    return p['meshes'][0]['residency_semantic']['visible_hash']
                time.sleep(.03)
            raise AssertionError('History/paint did not settle: ' + label)

        def brush():
            x, y = point(.46)
            op('mouse', event='move', x=x, y=y, owned=True)
            op('mouse', event='left_down', x=x, y=y, owned=True)
            for i in range(1, 17):
                x, y = point(.46 + i*.005)
                op('mouse', event='drag', x=x, y=y, left=True, owned=True)
            op('mouse', event='left_up', x=x, y=y, owned=True)
            return settle('brush')

        app.click('palette.2')
        app.click('tool.sphere')
        original = settle('original')
        painted = brush()
        require(painted != original, 'Initial brush did not paint')
        close_painter(app)  # Publish an actual Page baseline into Model and Registry.
        app.enter()
        require(settle('reentry') == painted, 'Published reentry changed painting')
        app.click('tool.fill')
        app.click('fill.same_color')
        for i in range(11):
            app.click(f'palette.{3 if i % 2 == 0 else 2}')
            x, y = seed
            op('mouse', event='move', x=x, y=y, owned=True)
            for event in ('left_down', 'left_up'):
                op('mouse', event=event, x=x, y=y, owned=True)
            value = settle('fill-' + str(i))
            require(value != (report['commits'][-1] if report['commits'] else painted),
                    'Fill did not change actual Page semantics')
            report['commits'].append(value)
        op('undo')
        require(settle('undo') == report['commits'][-2], 'Undo lost the exact previous Fill')
        op('redo')
        require(settle('redo') == report['commits'][-1], 'Redo lost the exact last Fill')
        app.click('tool.sphere')
        app.click('palette.1')
        next_value = brush()
        require(next_value != report['commits'][-1], 'Next brush could not change the Page')
        close_painter(app)
        app.enter()
        require(settle('final-reentry') == next_value, 'Later publication/reentry lost the edited Page')
        rows = [dict(re.findall(r'(\w+)=([^\s]+)', line)) for line in
                (directory/'paint.profile.log').read_text(errors='replace').splitlines()]
        publications = [r for r in rows if r.get('phase') == 'gpu_paint_hierarchy_compatibility_project_coordinator'
                        and r.get('result') == 'published']
        navigation = [r for r in rows if r.get('phase') == 'gpu_paint_page_history_fast_path'
                      and r.get('result') == 'page_owner_and_residency_switched']
        annotation = [r for r in rows if r.get('phase') == 'gpu_paint_page_history_annotation_baseline'
                      and r.get('result') == 'prepared']
        require(publications and len(navigation) == 2, 'Real publication and both application history transitions required')
        undo, redo = navigation
        require(undo['direction'] == 'undo' and redo['direction'] == 'redo'
                and int(undo['history_cursor']) == int(undo['history_size']) - 1
                and int(redo['history_cursor']) == int(redo['history_size'])
                and int(redo['commit_revision']) == int(undo['commit_revision']) + 1,
                'Application Undo/Redo must traverse exactly adjacent Page versions and cursors')
        require(any(r.get('predecessor_route') == 'published_annotation_receipt' for r in annotation),
                'GUI did not exercise annotation proof after old Page eviction')
        before_undo = [r for r in publications if int(r['seq']) < int(navigation[0]['seq'])]
        require(int(navigation[0]['commit_revision']) - int(before_undo[-1]['commit_revision']) > 8,
                'Published predecessor did not leave the retained Page window')
        # Working-kernel pauses are successful checkpoint continuations; only
        # the user-visible stroke queue pause denotes failed painting.
        require(not any((r.get('phase') == 'gpu_paint_page_history_fast_path'
                         and r.get('result') == 'annotation_baseline_rejected_owner_retained')
                        or (r.get('phase') == 'gpu_paint_queue' and r.get('result') == 'paused')
                        for r in rows), 'History rejected a valid transition or painting paused')
        report.update(status='passed', history=navigation, annotation_preparation=annotation,
                      checks=['actual_publication_reentry', 'eleven_unpublished_fill_commits',
                              'exact_application_undo_redo', 'next_brush', 'later_publication_reentry', 'annotation_receipt_route'])
    except Exception:
        report['error'] = traceback.format_exc()
    finally:
        try:
            app.close()
        except Exception:
            report.update(status='failed', cleanup_error=traceback.format_exc())
        write_json(directory/'report.json', report)
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', type=Path, default=ROOT/'out/vscode-win-release/build/src/Release/CrealityPrint.exe')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    model = output/'fixture.3mf'
    fixture(model)
    with gpu_exclusive():
        require(not active_gui_processes(), 'An existing user application owns the desktop')
        report = run(args.exe.resolve(), output/'gui', model)
    print(report['status'])
    if report.get('error'):
        print(report['error'])
    return 0 if report['status'] == 'passed' else 1


if __name__ == '__main__':
    raise SystemExit(main())
