"""Long Brush tails must use bounded cache lookahead and archive completion notification.

Real wx gestures, Page publication and history; no alternative painting code or
wall-clock performance threshold. Full-hash diagnostics witness actual work.
"""
import argparse
import json
import math
from pathlib import Path
import re
import sys
import time
import traceback

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / 'tests/gpu_surface_paint/verification'))
import gui_gate
from gui_gate import Application, require
from gate_support import active_gui_processes, gpu_exclusive, sha256, write_json
from production_brush_history_recovery_gui import fixture


def run(exe, directory, model, baseline=False, cache_pressure=False):
    report = dict(status='failed', scope='production_brush_tail',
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

        def stroke(label, erase=False, y_offset=0.):
            started = time.monotonic()
            points = [(round((min(xs)+(max(xs)-min(xs))*(.5+.12*math.sin(i*math.pi/24)))*sx),
                       round((min(ys)+(max(ys)-min(ys))*(.68+y_offset+.065*math.cos(i*math.pi/48)))*sy))
                      for i in range(145)]
            px, py = points[0]
            op('mouse', event='move', x=px, y=py, owned=True)
            op('mouse', event='left_down', x=px, y=py, shift=erase, owned=True)
            for px, py in points[1:]:
                op('mouse', event='drag', x=px, y=py, left=True, shift=erase, owned=True)
            op('mouse', event='left_up', x=px, y=py, shift=erase, owned=True)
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
        if cache_pressure:
            # New disjoint coverage grows the real archive past the device's
            # single-buffer limit, exercising partial cache admission as well.
            app.click('palette.3')
            for index, offset in enumerate((-.10, .10)):
                before = settle('before-cache-pressure')
                value = stroke('cache-pressure-'+str(index), y_offset=offset)
                require(value != before, 'Cache pressure stroke must change the Page')
                op('undo'); require(settle('pressure-undo') == before, 'Cache pressure Undo lost predecessor')
                op('redo'); require(settle('pressure-redo') == value, 'Cache pressure Redo changed result')

        rows = [dict(re.findall(r'(\w+)=([^\s]+)', line)) for line in
                (directory/'paint.profile.log').read_text(errors='replace').splitlines()]
        dispatches = [r for r in rows
                      if r.get('phase') == 'gpu_paint_persistent_hierarchy_working_dispatch'
                      and r.get('result') == 'success'
                      # Checkpoint/reuse status reports leave budget fields unset.
                      and int(r.get('scratch_budget_bytes', '0')) > 0]
        intents = {r['stroke_id'] for r in rows
                   if r.get('phase') == 'gpu_paint_stroke_intent'}
        require(len(intents) >= 3 and {r['stroke_id'] for r in dispatches} == intents,
                'Every Brush/Erase stroke needs actual GPU budget admission')
        require(all(int(r['scratch_budget_bytes']) == 1 << 30 for r in dispatches),
                'Brush/Erase must use 1 GiB scratch from the first live dispatch')
        require(all(int(r['scratch_bytes']) <= int(r['scratch_budget_bytes'])
                    and int(r['total_residency_bytes']) <= int(r['residency_budget_bytes'])
                    for r in dispatches), 'Brush exceeded scratch or total residency budget')
        report['scratch_budget'] = dict(limit_bytes=1 << 30,
                                       peak_bytes=max(int(r['scratch_bytes']) for r in dispatches),
                                       dispatch_count=len(dispatches))
        report['checks'].append('brush_erase_1GiB_scratch_and_total_residency_limits')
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

        growth = [r for r in rows if r.get('phase') == 'gpu_paint_working_cache_growth']
        workers = [r for r in rows if r.get('phase') == 'gpu_paint_archive_worker']
        completion = [r for r in rows if r.get('wake_backend') == 'worker_completion']
        report['tail_evidence'] = dict(growth=growth, workers=workers,
                                      completion_deliveries=len(completion))
        require(workers, 'Fixture must exercise real archive workers')
        if not baseline:
            require(any(int(r.get('lookahead_packets', '0')) > 1 for r in growth),
                    'Archive cache still looks ahead only one ordered packet')
            require(completion, 'Archive completion still waits for polling')
        partial = [r for r in growth if int(r.get('lookahead_packets', '0')) > 1
                   and int(r['selected_blocks']) < int(r['archive_blocks'])]
        report['tail_evidence']['partial_multi_packet_windows'] = len(partial)
        if cache_pressure:
            require(partial, 'Pressure fixture must exercise actual partial multi-packet cache admission')
            for r in partial:
                if r['expanded'] == '1':
                    budget = min(int(r['configured_budget_bytes']), int(r['device_budget_bytes']))
                    require(int(r['new_cache_bytes']) <= int(r['device_buffer_limit_bytes'])
                            and int(r['checkpoint_peak_bytes']) <= budget
                            and int(r['next_dispatch_peak_bytes']) <= budget,
                            'Expanded production cache exceeded an existing hard limit')
        report['checks'].append('archive_window_and_completion_notification')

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
    parser.add_argument('--baseline', action='store_true')
    parser.add_argument('--level-timing', action='store_true')
    parser.add_argument('--cache-pressure', action='store_true')
    parser.add_argument('--model', type=Path)
    args = parser.parse_args()
    if args.level_timing:
        original_environment = gui_gate.paint_environment
        def diagnostic_environment():
            env, removed = original_environment()
            env['CREALITY_GPU_PAINT_WORK_LEVEL_TIMING'] = '1'
            return env, removed
        gui_gate.paint_environment = diagnostic_environment
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    model = output/'fixture.3mf'
    if args.model:
        model = args.model.resolve()
    else:
        fixture(model)
    with gpu_exclusive():
        require(not active_gui_processes(), 'Existing user GUI prevents isolated test; none was terminated')
        report = run(args.exe.resolve(), output/'gui', model, args.baseline, args.cache_pressure)
    print(json.dumps({k:report[k] for k in ('status','error','validation') if k in report}))
    return 0 if report['status'] == 'passed' else 1


if __name__ == '__main__':
    sys.exit(main())
