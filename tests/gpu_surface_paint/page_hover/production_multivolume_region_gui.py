"""Fuzzy Triangle/Smart Fill and support Smart Fill after multipart GPU brushes.

Uses real wx input and the shared two-part fixture. Close other app instances,
then run with --exe <CrealityPrint.exe> --output <new artifact directory>.
"""
import argparse
import math
from pathlib import Path
import time
import traceback

from production_multivolume_fill_gui import fixture, snapshot
from cpu_page_fill_batch_gui import page_value
from gui_assertions import capture
from gui_gate import (Application, require, close_after_case,
                      paint_annotations, require_unchanged_channels)
from gate_support import active_gui_processes, gpu_exclusive, sha256, write_json


def content(state):
    require(all(m.get('mesh_owner_matches_model') and m.get('mesh_hash_valid') and
                m.get('annotation_target') == state['painter_annotation_target']
                for m in state['painter']['meshes']), 'Page source does not match the edited part/channel')
    return [(v['version'], v['visible_hash']) for v in page_value(state)]


def exercise(app, output, report, painter, tool):
    state = app.enter(painter)
    require(len(state['painter']['meshes']) == 2, 'Fixture must be one object with two parts')
    if painter == 'support' and not state['ui']['rects']['support.enabled']['selected']:
        state = app.click('support.enabled', painter=painter)
    channels = paint_annotations(state)
    xs, ys = zip(*state['selection_projected_corners'])
    cx, cy = (min(xs)+max(xs))/2, (min(ys)+max(ys))/2
    ppm = (max(xs)-min(xs))/66
    scale = state['canvas']['scale']
    centers = [(cx+offset*ppm, cy) for offset in (-20, 20)]
    strokes = [[(round((x+3*ppm*math.sin(i*2*math.pi/40))/scale),
                 round((y+(-6+12*i/40)*ppm)/scale)) for i in range(41)] for x,y in centers]
    report['checks'] = []
    for part in (1, 0):
        # First exercise a painted part beside an untouched sibling, then
        # repeat with independent GPU history on both parts.
        app.click('tool.circle', painter=painter)
        unpainted = content(app.settled(painter=painter))
        points = strokes[part]
        x,y = points[0]
        app.op('mouse', event='move', x=x, y=y, owned=True)
        app.op('render')
        app.op('mouse', event='left_down', x=x, y=y, owned=True)
        for x,y in points[1:]:
            app.op('mouse', event='drag', x=x, y=y, left=True, owned=True, observation='activity')
        app.op('mouse', event='left_up', x=x, y=y, owned=True)
        state = app.settled(painter=painter)
        stroke = state['painter']['last_stroke']
        require(stroke['commit_route'] == 'page_native' and stroke['gpu_samples'] > 0 and
                stroke['fallback_count'] == 0, 'Precondition requires actual GPU brush history')
        painted = content(state)
        require(painted[part] != unpainted[part] and painted[1-part] == unpainted[1-part],
                'Brush must edit only its own part')
        app.click('tool.'+tool, painter=painter)
        before_state = app.settled(painter=painter)
        before_value = content(before_state)
        _,before,_ = snapshot(app, output/f'part-{part}-before')
        x,y = strokes[part][20]
        app.op('mouse', event='move', x=x, y=y, owned=True)
        deadline = time.monotonic()+10
        while time.monotonic() < deadline:
            app.op('render')
            hover = app.op('page_fill')['page_fill']
            if hover.get('state') == 'ready' or not hover.get('attached'):
                break
            require(hover.get('state') != 'rejected', 'Page hover rejected: '+str(hover))
            time.sleep(.02)
        _,highlight,_ = capture(app, output/f'part-{part}-hover')
        # Erase inside the previous brush so both Triangle and Smart Fill must
        # change the authoritative Page, even if CPU fallback draws a contour.
        app.op('mouse', event='left_down', x=x, y=y, shift=True, owned=True)
        app.op('render')
        app.op('mouse', event='left_up', x=x, y=y, shift=True, owned=True)
        after_state = app.settled(painter=painter)
        after_value = content(after_state)
        require(after_value[part] != before_value[part], 'Region operation did not edit the hit part')
        require(after_value[1-part] == before_value[1-part], 'Region operation modified another part')
        require(hover.get('production') is True and hover.get('state') == 'ready' and
                hover.get('mesh') == part and hover.get('draws', 0) > 0,
                'Hover and click must use the same hit-part Page source: '+str(hover))
        if tool == 'pointer':
            require(hover['selection_mode'] == 'triangle' and hover['selected'] == 1 and hover['edges'] == 3,
                    'Triangle must highlight one leaf')
        stroke = after_state['painter']['last_stroke']
        require(stroke['commit_route'] == 'page_native' and stroke['fallback_count'] == 0,
                'Region operation must preserve GPU authority')
        _,after,_ = snapshot(app, output/f'part-{part}-after')
        px,py = centers[part]
        # Smart Fill outlines the whole 26 mm face, including its boundary.
        box = tuple(round(v) for v in (px-14*ppm, py-14*ppm, px+14*ppm, py+14*ppm))
        white = sum(min(highlight.getpixel((xx,yy))[:3]) >= 220 and
                    min(before.getpixel((xx,yy))[:3]) < 200
                    for yy in range(box[1],box[3]) for xx in range(box[0],box[2]))
        require(white > 4, 'No visible white contour on the hit part')
        require(before.crop(box).tobytes() != after.crop(box).tobytes(), 'Committed paint was not displayed')
        require_unchanged_channels(channels, paint_annotations(after_state), painter)
        app.op('undo')
        require(content(app.settled(painter=painter)) == before_value, 'Undo did not restore both parts')
        app.op('redo')
        require(content(app.settled(painter=painter)) == after_value, 'Redo did not restore both parts')
        report['checks'].append(dict(part=part, hover=hover, white_contour_pixels=white,
                                     native_commit=True, other_part_unchanged=True, undo_redo=True))
    final = content(app.settled(painter=painter))
    app.op('gizmo', target='none')
    closed = app.settled(painter=False, logical_closed=True)
    require_unchanged_channels(channels, paint_annotations(closed), painter)
    saved = output/'multipart-painted.3mf'
    app.op('save', path=str(saved))
    loaded = app.request('trigger_load_project2', dict(file=str(saved), discard_preset_changes=True))
    require(loaded['payload']['status'] == 'loaded', 'Saved multipart import failed')
    require(content(app.enter(painter)) == final, 'Save/reload changed the committed paint')
    report['save_reload'] = True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    exe,output = args.exe.resolve(),args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    model = output/'multipart.3mf'
    fixture(model)
    reports = []
    with gpu_exclusive():
        require(not active_gui_processes(), 'Close user GUI before isolated regression')
        for painter,tool in [('fuzzy', 'pointer'), ('fuzzy', 'fill'), ('support', 'fill')]:
            directory = output/(painter+'-'+tool)
            report = dict(status='failed', painter=painter, tool=tool,
                          dll_sha256=sha256(exe.with_name('CrealityPrint_Slicer.dll')))
            app = Application.__new__(Application)
            try:
                app.__init__(exe, directory, report)
                app.op('acceleration', enabled=True)
                loaded = app.request('trigger_load_project2', dict(file=str(model), discard_preset_changes=True))
                require(loaded['payload']['status'] == 'loaded', 'Multipart fixture import failed')
                exercise(app, directory, report, painter, tool)
                report['status'] = 'passed'
            except Exception:
                report['error'] = traceback.format_exc()
                print(report['error'], flush=True)
            finally:
                close_after_case(app, report)
                write_json(output/(directory.name+'-report.json'), report)
            reports.append(report)
            print(directory.name, report['status'], flush=True)
    write_json(output/'report.json', dict(cases=reports, full_gate_run=False))
    return 0 if all(r['status'] == 'passed' for r in reports) else 1


if __name__ == '__main__':
    raise SystemExit(main())
