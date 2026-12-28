"""#19346: paint immediately after adding a physical filament from either UI.

Run with --exe <CrealityPrint.exe> --output <new directory> [--cpu] [--panel].
An old selector palette shows the wrong color on the first frame. With a mixed
filament, the next stroke can also overwrite its renumbered ID in the 3MF.
"""
import argparse
import time
from pathlib import Path

from production_cpu_brush_arc_gui import fixture, snapshot
from production_mixed_delete_gui import archive, leaf_states, paint_tree
from production_mixed_palette_gui import mixed, palette
from production_project_save_gui import load, save
from gui_gate import Application, close_after_case, require, require_gpu_stroke
from gate_support import active_gui_processes, gpu_exclusive, write_json


def samples(app, label):
    # Centers of GUI driver stroke lanes 0 and 2, away from the brush cursor.
    state = app.settled(paint=True)
    xs, ys = zip(*state['selection_projected_corners'])
    image = snapshot(app, app.directory / label)
    x = round(min(xs) + .65 * (max(xs) - min(xs)))
    return [image.getpixel((x, round(min(ys) + y * (max(ys) - min(ys)))))
            for y in (.35, .65)]


def run(exe, directory, model, *, gpu, panel, with_mix):
    report = dict(id=directory.name, gpu=gpu, panel=panel, with_mix=with_mix)
    app = Application.__new__(Application)
    try:
        colors = ['#00FF00', '#FF0000'] * (1 if with_mix else 5)
        app.__init__(exe, directory, report, filament_colors=colors)
        app.op('acceleration', enabled=gpu)
        load(app, model)
        entered = app.enter()
        require(entered['acceleration_enabled'] == gpu and len(palette(entered)) == len(colors),
                'Unexpected painting mode or initial filament count')
        if with_mix:
            mixed(app, 'add', dialog=True)
            row = mixed(app, 'confirm', dialog=False, count=1)['rows'][0]
            require(row['virtual_id'] == 3, 'Expected original mixed slot 3')
            app.settled(paint=True)
        app.click('palette.3' if with_mix else 'palette.10')
        app.stroke(lane=0)
        before = report['before'] = samples(app, 'before')
        require(before[0] != before[1], 'Original stroke not visible')

        if panel:
            app.click('filament.add')
        else:
            app.op('mixed_filament', action='add_physical')
        deadline = time.monotonic() + 15
        while palette(app.settled(paint=True)) != list(range(1, 5 if with_mix else 12)):
            require(time.monotonic() < deadline, 'Physical append did not reach the open painter')
            time.sleep(.05)
        config = app.op('mixed_filament')['mixed_filament']
        require(config['physical'] == len(colors) + 1, 'Append must add exactly one physical slot')
        if with_mix:
            shifted = config['rows'][0]
            require(shifted['stable_id'] == row['stable_id'] and shifted['virtual_id'] == 4,
                    'Original mix must move from 3 to 4')
        new_id = len(colors) + 1
        selected = app.click(f'palette.{new_id}')
        require(selected['ui']['rects'][f'palette.{new_id}']['selected'], 'New filament is not selectable')
        painted = app.stroke(lane=2)
        if gpu:
            require_gpu_stroke(painted)
        else:
            require(painted['painter']['last_stroke']['gpu_samples'] == 0, 'Expected a CPU brush stroke')
        # Do not re-enter or use Undo before sampling: both can mask a stale palette.
        after = report['painted'] = samples(app, 'painted')
        path = directory / 'painted.3mf'
        save(app, path)
        ids = set().union(*(leaf_states(paint_tree(c)) for c in archive(path))) - {0}
        report['saved_ids'] = sorted(ids)
        require(ids == ({3, 4} if with_mix else {10, 11}), f'Incorrect saved filament IDs: {ids}')
        require(after[0] == before[0], 'Adding a filament recolored an older stroke')
        require(after[1] != before[1] and after[1] != after[0], 'New stroke has no distinct color')
        require(after[1][3] == 255, f'New stroke is not opaque: {after[1]}')
        # This front-facing cube has uniform lighting. Compare the lit stroke
        # against the actual sidebar swatch with the unpainted green as reference.
        swatch = bytes.fromhex(config['colors'][new_id - 1].lstrip('#'))
        expected = [round(c * before[1][1] / 255) for c in swatch[:3]]
        require(all(abs(c - e) <= 3 for c, e in zip(after[1], expected)),
                f'Live stroke {after[1]} does not match the new swatch {expected}')
        if app.state()['paint_on']:
            app.op('gizmo', target='none')
        app.settled(paint=False, painter=False, logical_closed=True)
        load(app, path)
        app.enter()
        recovered = report['reopened'] = samples(app, 'reopened')
        require(after == recovered, f'Live colors {after} differ from reopened colors {recovered}')
        log = (directory / 'paint.profile.log').read_bytes()
        require(b'phase=cpu_paint_palette_fallback' not in log, 'Selector needed a fallback color')
        report['status'] = 'passed'
    except Exception as error:
        report.update(status='failed', error=str(error))
        raise
    finally:
        try:
            close_after_case(app, report)
        finally:
            write_json(directory / 'result.json', report)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', required=True, type=Path)
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--cpu', action='store_true')
    parser.add_argument('--panel', action='store_true', help='Use the in-painter + as a control')
    parser.add_argument('--case', choices=('physical', 'mixed', 'both'), default='both')
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True)
    cube = output / 'cube.3mf'
    fixture(cube)
    with gpu_exclusive():
        require(not active_gui_processes(), 'Close other application instances before this GUI regression')
        for case in ('physical', 'mixed'):
            if args.case in ('both', case):
                run(args.exe.resolve(), output / case, cube, gpu=not args.cpu, panel=args.panel,
                    with_mix=case == 'mixed')
                print(case, 'passed')
