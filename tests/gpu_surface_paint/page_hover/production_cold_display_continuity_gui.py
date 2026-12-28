"""Small-source, deeply painted cold Page: old colors survive brush publication.

Create cold backing through real history preparation and Undo, then paint a
disjoint stroke. Sample the production framebuffer through commit preparation;
a final correct image alone would miss the transient all-green regression.
"""
import argparse
import json
from pathlib import Path
import sys
import time
import traceback

import numpy as np
from PIL import Image, ImageFilter

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / 'tests/gpu_surface_paint/verification'))
from gui_gate import Application, require
from gate_support import active_gui_processes, gpu_exclusive, sha256, write_json
from production_brush_history_recovery_gui import fixture


def run(exe, directory, model):
    report = dict(status='failed', scope='production_cold_display_continuity',
                  full_gate_run=False, samples=[],
                  model_sha256=sha256(model),
                  dll_sha256=sha256(exe.with_name('CrealityPrint_Slicer.dll')))
    report['source_sha256'] = {p: sha256(ROOT / p) for p in (
        'src/slic3r/GUI/GpuSurfacePaint/Integration/PainterIntegration.cpp',
        'src/slic3r/GUI/GpuSurfacePaint/Rendering/MeshResources.cpp')}
    app = Application.__new__(Application)
    reference = mask = None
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
        x0 = round((min(xs) + (max(xs)-min(xs))*.43)*sx)
        x1 = round((min(xs) + (max(xs)-min(xs))*.57)*sx)

        def op(name, **kwargs):
            return app.op(name, observation='activity', **kwargs)

        def ui(item, fraction=None):
            kw = {} if fraction is None else dict(x_fraction=fraction)
            for event in ('move', 'left_down', 'left_up'):
                op('ui', id=item, event=event, **kw)
                op('render')

        def snap(label):
            result = op('snapshot', prefix=str(directory / label))
            s = result['snapshot']
            image = Image.frombytes('RGBA', (s['width'], s['height']),
                                   Path(s['rgba_path']).read_bytes()).transpose(Image.Transpose.FLIP_TOP_BOTTOM)
            image.save(directory / (label+'.png'))
            pixels = np.asarray(image)[:, :, :3].astype(np.int16)
            p = result['activity']['painter']
            changed = int(np.count_nonzero((np.max(np.abs(pixels-reference), axis=2) > 16) & mask)) if mask is not None else 0
            report['samples'].append(dict(label=label, changed=changed, painter=p))
            return p, pixels

        def settle(label, capture=False):
            deadline = time.monotonic() + 120
            index = 0
            while time.monotonic() < deadline:
                p = snap(f'{label}-{index:03d}')[0] if capture else op('render')['activity']['painter']
                require(not p['failed'], 'Paint queue paused: '+label)
                if (not any(p[k] for k in ('finalizing', 'stroke_active', 'history_pending',
                                          'conversion_pending', 'closing', 'busy'))
                        and p['can_begin'] and p['pending_count'] == 0
                        and all(not m['last_render_provisional'] for m in p['meshes'])):
                    return p['meshes'][0]['residency_semantic']
                index += 1
                time.sleep(.01)
            raise AssertionError('Display preparation did not finish: '+label)

        def stroke(label, height, capture=False):
            y = round((min(ys) + (max(ys)-min(ys))*height)*sy)
            op('mouse', event='move', x=x0, y=y, owned=True)
            op('mouse', event='left_down', x=x0, y=y, owned=True)
            for step in range(1, 7):
                op('mouse', event='drag', x=round(x0+(x1-x0)*step/6), y=y, left=True, owned=True)
                if capture:
                    snap(f'{label}-drag-{step}')
                else:
                    op('render')
            op('mouse', event='left_up', x=x1, y=y, owned=True)
            op('mouse', event='move', x=canvas['client_width']-3, y=canvas['client_height']-3, owned=True)
            return settle(label+'-up', capture)

        ui('cursor.radius', .25)
        ui('palette.2')
        original = stroke('original', .75)
        budget = op('history_budget')['history_budget']
        require(budget['raw_bytes'] > 8*1024*1024, 'Fixture lacks deep paint hierarchy')
        op('history_budget', bytes=8*1024*1024)
        ui('palette.3')
        stroke('cold-history', .75)
        op('undo')
        restored = settle('cold-undo')
        require(restored['visible_hash'] == original['visible_hash'], 'Undo changed original paint')
        log = (directory / 'paint.profile.log').read_text(errors='replace')
        require('phase=gpu_paint_brush_history result=admitted reason=cold_predecessor' in log,
                'Production cold history was not exercised')
        # Release the reduced test budget; continuity must not depend on changing
        # history protection or triggering another exceptional transaction.
        op('history_budget', bytes=1024*1024*1024)
        ui('palette.3')
        _, reference = snap('reference')
        red = ((reference[:, :, 0] > reference[:, :, 1]+60) &
               (reference[:, :, 0] > reference[:, :, 2]+60))
        # Exclude palette/UI and antialiased stroke edges, leaving only old paint.
        red[:, :int(min(xs))] = False
        red[:, int(max(xs))+1:] = False
        mask = np.asarray(Image.fromarray(red.astype(np.uint8)*255).filter(ImageFilter.MinFilter(3))) > 0
        report['reference_pixels'] = int(np.count_nonzero(mask))
        require(report['reference_pixels'] > 40, 'Missing original red stroke pixels')
        report['before'] = restored
        report['after'] = stroke('cold-brush', .55, True)
        require(report['after']['visible_hash'] != restored['visible_hash'], 'New stroke did not publish')
        log = (directory / 'paint.profile.log').read_text(errors='replace')
        losses = [s for s in report['samples'] if s['changed'] > max(8, report['reference_pixels']//100)]
        require(not losses, 'Old paint disappeared during commit: '+', '.join(
            f"{s['label']} ({s['changed']}/{report['reference_pixels']} pixels)" for s in losses))
        preparation = [s['label'] for s in report['samples']
                       if s['label'].startswith('cold-brush-up-') and s['painter']['finalizing']
                       and not s['painter']['stroke_active']
                       and s['painter']['authority_pending_count'] == 0
                       and any(m['last_render_provisional'] for m in s['painter']['meshes'])]
        require(preparation, 'No preparation frame sampled; coverage incomplete')
        report['preparation_samples'] = preparation
        require('phase=gpu_paint_commit_display_hold result=retained' in log and
                'committed=1 display_only=1' in log, 'Checked provisional hold not exercised')
        op('undo')
        require(settle('undo-verified')['visible_hash'] == restored['visible_hash'], 'Display hold corrupted Undo')
        op('redo')
        require(settle('redo-verified')['visible_hash'] == report['after']['visible_hash'], 'Display hold corrupted Redo')
        report['status'] = 'passed'
    except Exception:
        report['error'] = traceback.format_exc()
    finally:
        try:
            app.close()
        except Exception:
            report['cleanup_exception'] = traceback.format_exc()
            report['status'] = 'failed'
        report['model_sha256_after'] = sha256(model)
        write_json(directory / 'report.json', report)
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
        require(not active_gui_processes(), 'Close user GUI applications before the isolated test')
        report = run(args.exe.resolve(), output/'gui', model)
    print(json.dumps({k: report[k] for k in ('status', 'error') if k in report}))
    return 0 if report['status'] == 'passed' else 1


if __name__ == '__main__':
    sys.exit(main())
