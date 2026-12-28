"""Real saved large model: untouched paint survives height/tool/erase handoffs.

Run serially with --model <test-840M-model-large-area-paint-new-save-8.3mf>
--output <isolated directory>. Samples framebuffer pixels, not GUI FPS.
"""
import argparse
import json
import subprocess
import sys
import time
import traceback
from pathlib import Path

import numpy as np
from PIL import Image

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / 'tests/gpu_surface_paint/verification'))
from gui_gate import Application
from gate_support import gpu_exclusive, sha256, write_json


def require_cleanup_sample(samples):
    # Publication has finished, but the new display is still provisional.
    # Without such a frame a fast run could miss the reported transition.
    observed = []
    for sample in samples:
        painter = sample['activity'].get('painter', {})
        if (sample['name'].startswith('erase-up-') and painter.get('finalizing')
                and painter.get('busy') and not painter.get('stroke_active')
                and painter.get('authority_pending_count') == 0
                and any(m.get('last_render_provisional') for m in painter.get('meshes', []))):
            observed.append(sample['name'])
    assert observed, 'No committed-display preparation frame sampled; transition coverage is incomplete'
    return observed


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--model', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--exe', type=Path, default=ROOT / 'out/vscode-win-release/build/src/Release/CrealityPrint.exe')
    args = parser.parse_args()
    directory = args.output.resolve()
    directory.parent.mkdir(parents=True, exist_ok=True)
    if directory.exists():
        raise FileExistsError(directory)
    report = dict(scope='production_large_display_continuity', full_gate_run=False,
                  model_sha256=sha256(args.model), dll_sha256=sha256(args.exe.with_name('CrealityPrint_Slicer.dll')),
                  samples=[], status='failed')
    bound_paths = ['src/slic3r/GUI/GpuSurfacePaint/Rendering/MeshResources.cpp',
                   'src/slic3r/GUI/GpuSurfacePaint/Rendering/MeshResources.hpp',
                   'src/slic3r/GUI/GpuSurfacePaint/Integration/PainterIntegration.cpp',
                   'resources/shaders/140/surface_paint/gpu_paint_source_body.fs']
    report['source_sha256'] = {p: sha256(ROOT / p) for p in bound_paths}
    app = None
    reference = mask = None
    captures = []

    def snap(name):
        nonlocal reference, mask
        result = app.op('snapshot', prefix=str(directory / name), observation='activity')
        s = result['snapshot']
        captures.append((name, s))
        image = Image.frombytes('RGBA', (s['width'], s['height']), Path(s['rgba_path']).read_bytes()).transpose(Image.Transpose.FLIP_TOP_BOTTOM)
        # Encode PNGs after sampling; compression can otherwise hide the entire
        # committed-display handoff between two observations on fast machines.
        pixels = np.asarray(image)[100:530, 850:1180, :3].astype(np.int16)
        if reference is None:
            reference = pixels.copy()
            mask = (pixels[:, :, 0] > pixels[:, :, 1] + 50) & (pixels[:, :, 2] > pixels[:, :, 1] + 30)
            assert np.count_nonzero(mask) > 10000, 'Wrong view / model: missing untouched blade ROI'
        changed = np.max(np.abs(pixels - reference), axis=2) > 8
        report['samples'].append(dict(name=name, changed=int(np.count_nonzero(changed & mask)),
                                      reference_pixels=int(np.count_nonzero(mask)), activity=result['activity'],
                                      frame_serial=s['frame_serial'], sampled_at=time.monotonic()))
        return result['activity']['painter']

    def ui(item, fraction=None):
        kw = {} if fraction is None else dict(x_fraction=fraction)
        for event in ('move', 'left_down', 'left_up'):
            app.op('ui', id=item, event=event, observation='activity', **kw)
            app.op('render', observation='activity')

    def settle(name):
        deadline = time.monotonic() + 150
        index = 0
        while time.monotonic() < deadline:
            p = snap(f'{name}-{index:03d}')
            assert not p.get('failed'), 'Painting failed'
            if p.get('can_begin') and not p.get('busy'):
                return
            index += 1
            time.sleep(.01)
        raise AssertionError('Painting did not settle')

    def stroke(points, name, shift=False):
        for i, (x, y) in enumerate(points):
            if i == 0:
                app.op('mouse', event='move', x=x, y=y, owned=True, observation='activity')
                app.op('mouse', event='left_down', x=x, y=y, shift=shift, owned=True, observation='activity')
            else:
                app.op('mouse', event='drag', x=x, y=y, left=True, shift=shift, owned=True, observation='activity')
            snap(f'{name}-drag-{i:02d}')
        app.op('mouse', event='left_up', x=x, y=y, shift=shift, owned=True, observation='activity')
        app.op('mouse', event='move', x=1450, y=600, owned=True, observation='activity')
        settle(name + '-up')

    with gpu_exclusive():
        running = subprocess.check_output(['powershell.exe', '-NoProfile', '-Command',
            "Get-Process | Where-Object { $_.Name -match 'CrealityPrint|bambu|orca' } | Select-Object -ExpandProperty Id"], text=True).strip()
        if running:
            raise RuntimeError('Existing user GUI: ' + running)
        try:
            app = Application.__new__(Application)
            app.__init__(args.exe, directory, report, filament_colors=['#00FF00', '#FFFF00', '#FF0000'])
            app.op('acceleration', enabled=True)
            loaded = app.request('trigger_load_project2', dict(file=str(args.model.resolve()), discard_preset_changes=True), timeout=180)
            assert loaded['payload']['status'] == 'loaded'
            app.op('select_all')
            app.op('render', observation='activity')
            app.op('gizmo', target='paint', observation='activity')
            app.op('view', direction='front', fit='selection', observation='activity')
            app.settled(paint=True, timeout=150)
            snap('initial')
            ui('tool.height')
            ui('palette.2')
            ui('height.range', .5)
            stroke([(900, 610)], 'height')
            ui('tool.sphere')
            ui('cursor.radius', .98)
            snap('sphere-before-erase')
            # Let tool-change work finish so erase checks the separate commit handoff.
            settle('sphere-idle')
            stroke([(x, 612) for x in range(850, 1001, 10)], 'erase', shift=True)
            snap('restored')
            log = (directory / 'paint.profile.log').read_text(errors='replace')
            commits = [s for s in log.splitlines() if 'phase=gpu_paint_page_native_authority_commit result=ready' in s]
            report['page_native_commits'] = commits
            assert len(commits) >= 2, 'Height and erase must both publish real Page commits'
            report['cleanup_samples'] = require_cleanup_sample(report['samples'])
            assert 'phase=gpu_paint_commit_display_hold result=retained' in log, 'Commit display hold was not exercised'
            assert 'committed=1 display_only=1' in log, 'Provisional commit display was not restored'
            failures = [s['name'] for s in report['samples'] if s['changed'] > 100]
            assert not failures, 'Untouched paint disappeared: ' + ', '.join(failures)
            report['status'] = 'passed'
        except Exception:
            report['error'] = traceback.format_exc()
        finally:
            if app is not None:
                app.close()
            for name, s in captures:
                image = Image.frombytes('RGBA', (s['width'], s['height']),
                    Path(s['rgba_path']).read_bytes()).transpose(Image.Transpose.FLIP_TOP_BOTTOM)
                image.save(directory / (name + '.png'))
            report['model_sha256_after'] = sha256(args.model)
            if report['model_sha256_after'] != report['model_sha256'] or report.get('cleanup_error'):
                report['status'] = 'failed'
            write_json(directory / 'report.json', report)
    print(json.dumps({k: report[k] for k in ('status', 'error') if k in report}), flush=True)
    return 0 if report['status'] == 'passed' else 1


if __name__ == '__main__':
    sys.exit(main())
