"""Frozen Brush continuation must not repeatedly hash the complete accepted input.

Real wx gestures, Page publication and history; no alternative painting code or
wall-clock performance threshold. Full-hash diagnostics witness actual work.
"""
import argparse
import json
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


def run(exe, directory, model):
    report = dict(status='failed', scope='production_frozen_brush_input',
                  full_gate_run=False, strokes=[], checks=[],
                  dll_sha256=sha256(exe.with_name('CrealityPrint_Slicer.dll')))
    app = Application.__new__(Application)
    try:
        app.__init__(exe, directory, report,
                     filament_colors=['#00FF00', '#FF0000', '#FFFF00'])
        app.op('acceleration', enabled=True)
        loaded = app.request('trigger_load_project2', dict(file=str(model), discard_preset_changes=True))
        require(loaded['payload']['status'] == 'loaded', 'Fixture import failed')
        state = app.enter()
        xs, ys = zip(*state['selection_projected_corners'])
        canvas = state['canvas']
        sx = canvas['client_width'] / canvas['render_width']
        sy = canvas['client_height'] / canvas['render_height']
        x0 = round((min(xs)+(max(xs)-min(xs))*.43)*sx)
        x1 = round((min(xs)+(max(xs)-min(xs))*.57)*sx)
        y = round((min(ys)+(max(ys)-min(ys))*.7)*sy)

        def op(name, **kwargs):
            return app.op(name, observation='activity', **kwargs)

        def settle(label):
            deadline = time.monotonic()+120
            while time.monotonic() < deadline:
                p = op('render')['activity']['painter']
                require(not p['failed'], 'Paint queue paused: '+label)
                if (not any(p[k] for k in ('finalizing', 'stroke_active', 'history_pending',
                                          'conversion_pending', 'closing', 'busy'))
                        and p['can_begin'] and p['pending_count'] == 0
                        and all(not m['last_render_provisional'] for m in p['meshes'])):
                    return p['meshes'][0]['residency_semantic']['visible_hash']
                time.sleep(.03)
            raise AssertionError('Finalization did not finish: '+label)

        def stroke(label, erase=False, yy=y):
            started = time.monotonic()
            op('mouse', event='move', x=x0, y=yy, owned=True)
            op('mouse', event='left_down', x=x0, y=yy, shift=erase, owned=True)
            for step in range(1, 7):
                op('mouse', event='drag', x=round(x0+(x1-x0)*step/6), y=yy,
                   left=True, shift=erase, owned=True)
                op('render')
            op('mouse', event='left_up', x=x1, y=yy, shift=erase, owned=True)
            released = time.monotonic()
            op('mouse', event='move', x=canvas['client_width']-3,
               y=canvas['client_height']-3, owned=True)
            value = settle(label)
            report['strokes'].append(dict(label=label, input_s=released-started,
                                         penup_s=time.monotonic()-released, visible_hash=value))
            return value

        blank = settle('blank')
        app.click('palette.2')
        app.click('tool.sphere')
        painted = stroke('paint')
        require(painted != blank, 'Brush did not change the Page')
        op('undo'); require(settle('paint-undo') == blank, 'Paint Undo lost predecessor')
        op('redo'); require(settle('paint-redo') == painted, 'Paint Redo changed result')
        erased = stroke('erase', erase=True)
        require(erased != painted, 'Erase did not change the Page')
        op('undo'); require(settle('erase-undo') == painted, 'Erase Undo lost painting')
        op('redo'); require(settle('erase-redo') == erased, 'Erase Redo changed result')
        require(stroke('next-paint') != erased, 'Next Brush could not start')
        report['checks'].append('brush_paint_erase_undo_redo_next_stroke')

        rows = [dict(re.findall(r'(\w+)=([^\s]+)', line)) for line in
                (directory/'paint.profile.log').read_text(errors='replace').splitlines()]
        seals = [r for r in rows if r.get('phase') == 'gpu_paint_brush_input_seal'
                 and r.get('result') == 'page_native_wire_sealed']
        require(len(seals) >= 3, 'Fixture did not exercise all three Brush seals')
        observations = []
        for seal in seals:
            calls = [r for r in rows if r.get('phase') == 'gpu_paint_working_cpu_timing'
                     and r.get('stroke_id') == seal['stroke_id']
                     and int(r['ts_us']) > int(seal['ts_us'])]
            require(calls, 'Fixture needs actual post-seal continuation')
            initial = int(seal['brush_input_full_hash_count'])
            final = max(int(r['brush_input_full_hash_count']) for r in calls)
            observations.append(dict(stroke_id=seal['stroke_id'], initial=initial,
                                     final=final, continuation_calls=len(calls)))
        report['validation'] = observations
        require(all(r['initial'] == r['final'] for r in observations),
                'Frozen Brush repeatedly scanned the complete input: '+str(observations))
        report['checks'].append('no_repeated_full_hash_after_seal')

        app.click('tool.height')
        app.click('palette.3')
        for fraction in (.50, .60):
            before = settle('before-height')
            height = stroke('height', yy=round((min(ys)+(max(ys)-min(ys))*fraction)*sy))
            require(height != before, 'Height did not change the Page')
            op('undo'); require(settle('height-undo') == before, 'Height Undo changed predecessor')
            op('redo'); require(settle('height-redo') == height, 'Height Redo changed result')
        report['checks'].append('consecutive_height_undo_redo')

        report['status'] = 'passed'
    except Exception:
        report['error'] = traceback.format_exc()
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
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    model = output/'fixture.3mf'
    fixture(model)
    with gpu_exclusive():
        require(not active_gui_processes(), 'Existing user GUI prevents isolated test; none was terminated')
        report = run(args.exe.resolve(), output/'gui', model)
    print(json.dumps({k:report[k] for k in ('status','error','validation') if k in report}))
    return 0 if report['status'] == 'passed' else 1


if __name__ == '__main__':
    sys.exit(main())
