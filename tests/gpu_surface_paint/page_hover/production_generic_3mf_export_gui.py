"""Exercise real GPU paint, Prepare, and Generic 3MF export and reload."""
import argparse
import math
import re
from pathlib import Path
import sys
import time
import traceback
from zipfile import ZipFile

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / 'tests/gpu_surface_paint/verification'))
from gate_support import active_gui_processes, gpu_exclusive, sha256, write_json
from gui_gate import (Application, close_after_case, cpu_annotation, identity, render_to_client,
                      require, require_gpu_stroke)


def stroke(app, state, index):
    xs, ys = zip(*state['selection_projected_corners'])
    canvas = state['canvas']
    left, top = render_to_client(canvas, min(xs), min(ys))
    right, bottom = render_to_client(canvas, max(xs), max(ys))
    points = []
    for i in range(289):
        x = .50 + (.13 + .015 * index) * math.sin(i * math.pi / 48)
        y = .66 - .05 * index + .14 * math.cos(i * math.pi / 96)
        points.append(dict(x=round(left + (right - left) * x),
                           y=round(top + (bottom - top) * y)))

    def send(event, point, **buttons):
        app.op('mouse', event=event, owned=True, observation='activity', **point, **buttons)

    app.click(f'palette.{index + 2}')
    send('move', points[0])
    send('left_down', points[0])
    for point in points[1:]:
        send('drag', point, left=True)
    send('left_up', points[-1])
    result = app.settled(paint=True, timeout=240)
    require_gpu_stroke(result)
    require(result['painter']['last_stroke']['commit_route'] == 'page_native',
            'Sphere stroke did not produce native Page authority')
    return result


def colors(app):
    return app.op('mixed_filament', action='state', observation='activity')['mixed_filament']['colors']


def profile_evidence(path):
    if not path.is_file():
        return []
    return [line.strip() for line in path.read_text(encoding='utf-8', errors='replace').splitlines()
            if 'phase=gpu_paint_generic_3mf_export ' in line
            or 'phase=gpu_paint_page_final_provider_attempt ' in line
            or 'phase=gpu_paint_page_final_provider result=ready ' in line
            or 'phase=gpu_paint_page_final_provider result=failed ' in line]


def load(app, path):
    reply = app.request('trigger_load_project2',
                        dict(file=str(path), discard_preset_changes=True), timeout=180)
    require(reply['payload']['status'] == 'loaded', 'Production GUI did not load ' + str(path))


def run(exe, output, model, stroke_count):
    report = dict(status='failed', scope='production_generic_3mf_export',
                  full_gate_run=False, acceptance_complete=False, stroke_count=stroke_count,
                  executable_sha256=sha256(exe), dll_sha256=sha256(exe.with_name('CrealityPrint_Slicer.dll')),
                  model=str(model), model_sha256=sha256(model))
    archive = output / 'generic-export.3mf'
    try:
        require(not active_gui_processes(), 'An existing user application owns the desktop')
        export = Application.__new__(Application)
        report['export_gui'] = export_gui = {}
        try:
            export.__init__(exe, output / 'export-gui', export_gui)
            export.op('acceleration', enabled=True)
            load(export, model)
            initial_annotation = cpu_annotation(export.state())
            state = export.enter()
            report['page_hashes'] = [identity(state)]
            export.click('tool.sphere')
            for index in range(stroke_count):
                state = stroke(export, state, index)
                painted = identity(state)
                require(painted != report['page_hashes'][-1], 'Sphere stroke did not change the painting')
                report['page_hashes'].append(painted)
            report['palette_before_export'] = colors(export)

            # Request the real toolbar exit and immediately use the same
            # Plater action as File > Export Generic 3MF, while publication
            # may still be pending. The test command supplies the dialog path.
            closed = export.op('gizmo', target='none', observation='activity')['activity']
            require(not closed['painter_on'], 'Prepare transition left painting visibly active')
            export_started = time.monotonic()
            export.op('export_generic_3mf', path=str(archive), observation='activity')
            closed = export.settled(paint=False, logical_closed=True, timeout=180)
            deadline = time.monotonic() + 180
            while not archive.is_file() and time.monotonic() < deadline:
                evidence = profile_evidence(export.directory / 'paint.profile.log')
                rejected = [line for line in evidence if 'phase=gpu_paint_generic_3mf_export ' in line
                            and ('result=cancelled ' in line or 'result=failed ' in line)]
                require(not rejected, 'Generic 3MF export failed: ' + ' '.join(rejected))
                export.op('render', observation='activity')
                time.sleep(.05)
            require(archive.is_file(), 'Generic 3MF exporter did not produce an archive')
            report['export_action_to_archive_ms'] = (time.monotonic() - export_started) * 1000
            report['archive_bytes'] = archive.stat().st_size
            with ZipFile(archive) as saved:
                require(saved.testzip() is None, 'Generic 3MF archive failed CRC verification')
            report['archive_sha256'] = sha256(archive)
            report['published_annotation'] = cpu_annotation(closed)
            require(report['published_annotation'] != initial_annotation,
                    'Prepare did not publish the newly painted value')
        except Exception:
            export_gui['error'] = traceback.format_exc()
            raise
        finally:
            try:
                close_after_case(export, export_gui)
            finally:
                report['publication_evidence'] = profile_evidence(output / 'export-gui' / 'paint.profile.log')
                evidence = '\n'.join(report['publication_evidence'])
                roots = [int(n) for n in re.findall(r'\blargest_projected_root_nodes=(\d+)', evidence)]
                compact = [int(n) for n in re.findall(r'\bcompact_projected_roots=(\d+)', evidence)]
                report['largest_projected_root_nodes'] = max(roots, default=0)
                report['compact_projection_observed'] = max(compact, default=0) > 0
                report['large_root_exercised'] = report['largest_projected_root_nodes'] > 262144


        require(not active_gui_processes(), 'Another GUI owns the desktop before reopen')
        reopen = Application.__new__(Application)
        report['reopen_gui'] = reopen_gui = {}
        try:
            reopen.__init__(exe, output / 'reopen-gui', reopen_gui)
            reopen.op('acceleration', enabled=True)
            load(reopen, archive)
            report['reopened_annotation'] = cpu_annotation(reopen.state())
            require(report['reopened_annotation'] == report['published_annotation'],
                    'Cold reload changed exact persisted paint annotation')
            report['reopened_palette'] = colors(reopen)
            require(report['reopened_palette'] == report['palette_before_export'],
                    'Cold reload changed the filament palette')
            report['reopened_page_hashes'] = identity(reopen.enter())
            require(report['reopened_page_hashes'] == report['page_hashes'][-1],
                    'Cold reload changed the exact visible Page painting')
        except Exception:
            reopen_gui['error'] = traceback.format_exc()
            raise
        finally:
            close_after_case(reopen, reopen_gui)
        require(sha256(model) == report['model_sha256'], 'Original 3MF changed during the test')
        report['status'] = 'passed'
    except Exception:
        report['error'] = traceback.format_exc()
    finally:
        write_json(output / 'report.json', report)
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', type=Path, default=ROOT/'out/vscode-win-release/build/src/Release/CrealityPrint.exe')
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--model', type=Path, required=True, help='Read-only input 3MF with the cone and paint palette')
    parser.add_argument('--strokes', type=int, choices=(1, 2), default=2)
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    with gpu_exclusive():
        report = run(args.exe.resolve(), output, args.model.resolve(), args.strokes)
    print(report['status'])
    if report.get('error'):
        print(report['error'])
    return 0 if report['status'] == 'passed' else 1


if __name__ == '__main__':
    raise SystemExit(main())
