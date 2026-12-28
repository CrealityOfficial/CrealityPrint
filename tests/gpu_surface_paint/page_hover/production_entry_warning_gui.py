"""Verify paint entry diagnostics and notification lifetime on a 12-face cube."""
import argparse
from pathlib import Path
import traceback

from production_cpu_brush_arc_gui import fixture
from production_acceleration_preference_gui import annotations, load, session
from gui_gate import require
from gate_support import active_gui_processes, gpu_exclusive, write_json


def entry_messages(state):
    return [n for n in state['notifications'] if n['type'] == 'gpu_paint_entry_status']


def run(exe, output, report):
    cube = output / 'cube.3mf'
    fixture(cube)
    directory = output / 'gui'
    with session(exe, directory, report) as app:
        app.op('acceleration', enabled=False)
        load(app, cube)

        def reject(target='paint'):
            app.op('select_all')
            app.op('render')
            before = app.state()
            require(before['volumes'][0]['source_facets'] == 12, 'Expected an ordinary cube')
            app.op('gizmo', target=target, memory_pressure=True)
            after = app.settled(painter=False, logical_closed=True)
            messages = entry_messages(after)
            require(len(messages) == 1 and messages[0]['level'] == 'warning' and messages[0]['action'] == 'Details',
                    'Expected one entry failure warning per attempt')
            require(annotations(before) == annotations(after) and
                    before['application_history'] == after['application_history'],
                    'Rejected entry changed painting or history')
            report.setdefault('warnings', []).append(dict(messages[0], target=target))

        reject()
        reject()
        require(app.request('trigger_slice', {}, timeout=120)['payload']['status'] == 'sliced',
                'Slice after rejected painting entry failed')
        preview = app.op('navigation', notifications=True)
        require(preview['page'] == 'preview', 'Expected G-code preview')
        require(not entry_messages(preview), 'Stale entry warning shown over sliced G-code')
        app.op('navigation', target='prepare')
        require(not entry_messages(app.settled(painter=False, logical_closed=True)),
                'Stale entry warning survived a trip through preview')
        reject()
        require(not entry_messages(app.enter()), 'Successful retry retained an old warning')
        app.click('palette.2')
        before = annotations(app.state())
        require(annotations(app.stroke()) != before, 'CPU stroke after recovery had no effect')
        app.op('gizmo', target='none')
        app.settled(painter=False, logical_closed=True)

        for target in ('support', 'fuzzy', 'seam'):
            reject(target)
            require(not entry_messages(app.enter(target)), f'{target} retry retained an old warning')
            app.op('gizmo', target='none')
            app.settled(painter=False, logical_closed=True)

    lines = [line for path in (directory / 'data').rglob('debug*.log.*')
             for line in path.read_text(encoding='utf-8', errors='replace').splitlines()
             if 'phase=paint_entry_failure ' in line]
    report['diagnostics'] = lines
    require(len(lines) == 6 and all(all(field in line for field in (
        'cause=resource_admission', 'backend=cpu', 'source_facets=12', 'renderer=', 'gl_version=',
        'host_available_bytes=')) for line in lines), 'Missing or duplicated release entry diagnostics')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    report = {}
    try:
        with gpu_exclusive():
            require(not active_gui_processes(), 'Run with no other GUI instances')
            run(args.exe.resolve(), output, report)
        report['status'] = 'passed'
    except Exception:
        report.update(status='failed', error=traceback.format_exc())
        raise
    finally:
        write_json(output / 'report.json', report)
