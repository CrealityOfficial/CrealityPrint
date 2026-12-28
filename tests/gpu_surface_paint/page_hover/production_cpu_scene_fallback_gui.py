"""Exercise GPU-to-CPU switching under pressure through real preference events."""
import argparse
from contextlib import contextmanager
from pathlib import Path
import traceback
import copy
import zipfile
import xml.etree.ElementTree as ET

from production_acceleration_preference_gui import (
    annotations, close_painter, fixture, load, preferences, wait_for_mode,
)
from gui_gate import Application, close_after_case, require, require_gpu_stroke
from production_project_save_gui import save
from production_support_gap_gui import snapshot
from PIL import Image
from gate_support import active_gui_processes, gpu_exclusive, write_json


@contextmanager
def session(exe, directory, report):
    app = Application.__new__(Application)
    report.update(id=directory.name, requires_gpu_lifetime_evidence=True)
    try:
        app.__init__(exe, directory, report, filament_colors=['#00FF00', '#FF0000'])
        yield app
    except Exception:
        report['error'] = traceback.format_exc()
        raise
    finally:
        if getattr(app, 'channel', None) and app.process and app.process.poll() is None:
            if app.op('preferences')['preferences']['open']:
                preferences(app, 'close')
        close_after_case(app, report)


def two_objects(path):
    single = path.with_name('single.3mf')
    fixture(single)
    with zipfile.ZipFile(single) as src, zipfile.ZipFile(path, 'x', zipfile.ZIP_DEFLATED) as dst:
        for name in src.namelist():
            data = src.read(name)
            if name.endswith('.model'):
                root = ET.fromstring(data)
                ns = {'m': 'http://schemas.microsoft.com/3dmanufacturing/core/2015/02'}
                resources = root.find('m:resources', ns)
                duplicate = copy.deepcopy(resources.find('m:object', ns))
                duplicate.set('id', '2')
                duplicate.set('name', 'Independent CPU object')
                # A genuinely smaller mesh makes whole-project admission fail
                # under the same headroom that admits only this selection.
                tag = '{' + ns['m'] + '}'
                mesh = duplicate.find('m:mesh', ns)
                mesh.clear()
                verts = ET.SubElement(mesh, tag + 'vertices')
                for x, y, z in [(-10,-10,0),(10,-10,0),(10,10,0),(-10,10,0),
                                (-10,-10,5),(10,-10,5),(10,10,5),(-10,10,5)]:
                    ET.SubElement(verts, tag + 'vertex', x=str(x), y=str(y), z=str(z))
                faces = ET.SubElement(mesh, tag + 'triangles')
                for a, b, c in [(0,2,1),(0,3,2),(4,5,6),(4,6,7),(0,1,5),(0,5,4),
                                (1,2,6),(1,6,5),(2,3,7),(2,7,6),(3,0,4),(3,4,7)]:
                    ET.SubElement(faces, tag + 'triangle', v1=str(a), v2=str(b), v3=str(c))
                resources.append(duplicate)
                build = root.find('m:build', ns)
                item = copy.deepcopy(build.find('m:item', ns))
                item.set('objectid', '2')
                item.set('transform', '1 0 0 0 1 0 0 0 1 150 120 0')
                build.append(item)
                ET.register_namespace('', ns['m'])
                data = ET.tostring(root, encoding='utf-8', xml_declaration=True)
            dst.writestr(name, data)


def enter(app, index, target='paint', **admission):
    app.op('select_object', index=index)
    app.op('render')
    app.op('gizmo', target=target, **admission)
    app.op('view', direction='front', fit='selection')
    return app.settled(painter=target)


def cpu_editor(state):
    require(not state['acceleration_enabled'] and not state['painter']['meshes'],
            'CPU editor acquired GPU editing resources')
    require(all(not row['source_geometry_deferred'] and not row['paint_state_deferred']
                for row in state['painter']['selectors']), 'CPU editor still requires GPU expansion')
    return state


def painted_pixels(app, name):
    frame = snapshot(app, name)
    points = app.state()['selection_projected_corners']
    xs, ys = zip(*points)
    image = Image.open(app.directory / (name + '.png')).convert('RGB')
    box = (max(0, int(min(xs))), max(0, int(min(ys))),
           min(frame['width'], int(max(xs))), min(frame['height'], int(max(ys))))
    return sum(r > 120 and r > 2*g and r > 2*b for r, g, b in image.crop(box).getdata())


def run(exe, output, report):
    model = output / 'fixture.3mf'
    two_objects(model)
    report['session'] = evidence = {}
    with session(exe, output / 'fallback', evidence) as app:
        preferences(app)
        require(preferences(app, 'toggle')['session_enabled'], 'Could not enable GPU painting')
        preferences(app, 'close')
        load(app, model)
        require(app.state()['object_count'] == 2, 'Multi-object fixture did not import independently')
        enter(app, 0)
        app.click('palette.2')
        require_gpu_stroke(app.stroke())
        before = close_painter(app)
        require(before['gpu_paint_native_owners'] > 0, 'Fixture has no retained native painting')
        red_before = painted_pixels(app, 'before-fallback')
        require(red_before > 20, 'Painted surface has no visible red pixels')
        wait_for_mode(app, True)
        preferences(app)
        result = app.op('preferences', action='toggle', memory_pressure=True)
        setting = result['preferences']
        require(not setting['session_enabled'] and not setting['checked'] and not setting['requested'],
                'Memory pressure blocked CPU painting instead of retaining only compact display')
        require(result.get('conversion_memory_warnings', 0) == 0,
                'A successful CPU switch still showed a blocking failure dialog')
        preferences(app, 'close')
        after = app.settled(painter=False, logical_closed=True)
        require(after['scene_acceleration_enabled'], 'Fallback disabled the compact scene renderer')
        require(annotations(after) == annotations(before), 'Display fallback changed painting')
        require(after['application_history'] == before['application_history'],
                'Display fallback changed Undo/Redo history')
        require(after['gpu_paint_native_owners'] == before['gpu_paint_native_owners'],
                'Fallback retired an existing native display owner')
        red_after = painted_pixels(app, 'after-fallback')
        require(red_after >= red_before * .95, 'Compact display lost painted surface pixels after disabling GPU editing')
        evidence['visible_paint_pixels'] = [red_before, red_after]
        evidence['before_switch'] = before
        evidence['after_switch'] = after
        limited = app.op('legacy_scene_fallback', index=0, memory_pressure=True)
        require(limited['legacy_indices'] == 0,
                'Compact decline expanded ordinary colored triangles without memory admission')
        require(annotations(app.state()) == annotations(after), 'Source-only display changed exact painting')
        affordable = app.op('legacy_scene_fallback', index=0)
        require(affordable['legacy_indices'] > 0, 'Affordable ordinary display did not rebuild')
        evidence['legacy_fallback'] = [limited['legacy_indices'], affordable['legacy_indices']]
        app.op('render')

        # Refuse before selector allocation and EnteringGizmo snapshots, then
        # prove that selecting another object remains usable without GPU editing.
        # Both commands see exactly this ledger headroom. 12 source facets fit;
        # the previously painted object's subdivision encoding does not.
        headroom = (128 << 20) + (16 << 10)
        app.op('gizmo', target='paint', cpu_headroom_bytes=headroom)
        rejected = app.settled(painter=False, logical_closed=True)
        require(annotations(rejected) == annotations(after) and
                rejected['application_history'] == after['application_history'],
                'Rejected CPU entry changed painting or history')
        evidence['rejected_entry'] = rejected
        cpu_editor(enter(app, 1, cpu_headroom_bytes=headroom))
        app.click('palette.2')
        small = cpu_editor(app.stroke(1))
        small_values = annotations(small)
        require(small_values['paint'][0] == annotations(after)['paint'][0] and
                small_values['paint'][1] != annotations(after)['paint'][1],
                'Small-object CPU stroke changed unrelated GPU paint or did not apply')
        require(small['gpu_paint_native_owners'] == after['gpu_paint_native_owners'],
                "Small-object CPU entry retired another object's native owner")
        app.op('undo')
        require(annotations(cpu_editor(app.settled(painter='paint'))) == annotations(after),
                'CPU Undo did not restore the pre-stroke annotations')
        app.op('redo')
        require(annotations(cpu_editor(app.settled(painter='paint'))) == small_values,
                'CPU Redo did not restore the stroke')
        saved = output / 'retained-and-cpu.3mf'
        evidence['save_with_retained_display'] = save(app, saved)
        app.op('project_save', action='release')
        if app.state()['painter_on']:
            close_painter(app)
        app.settled(painter=False, logical_closed=True)

        # Editing the previously GPU-painted object must invalidate only its old
        # display proof. Closing/reopening cannot resurrect the pre-CPU colors.
        cpu_editor(enter(app, 0))
        old_red = painted_pixels(app, 'native-object-before-cpu-edit')
        app.click('palette.2')
        edited = cpu_editor(app.stroke(2))
        edited_values = annotations(edited)
        require(edited_values['paint'][0] != small_values['paint'][0] and
                edited_values['paint'][1] == small_values['paint'][1],
                'CPU edit of retained native paint lost or failed to update a channel')
        closed = close_painter(app)
        require(annotations(closed) == edited_values, 'Closing CPU editor resurrected old native paint')
        painted_red = painted_pixels(app, 'native-object-scene-cpu-edit')
        require(painted_red > old_red + 20, 'CPU edit has no observable additional painted surface')
        app.op('undo')
        # Main-stack Undo may restore the paint editor recorded in its snapshot.
        # Assert its real presentation instead of requiring the editor to stay closed.
        undone = app.settled()
        if undone['painter_on']:
            cpu_editor(undone)
        require(annotations(undone) == small_values, 'Scene Undo did not restore pre-CPU painting')
        undo_red = painted_pixels(app, 'native-object-scene-after-undo')
        require(abs(undo_red - old_red) < max(30, old_red * .08),
                'Scene after Undo shows stale native/CPU painted colors')
        app.op('redo')
        redone = app.settled()
        if redone['painter_on']:
            cpu_editor(redone)
        require(annotations(redone) == edited_values, 'Scene Redo did not restore CPU painting')
        redo_red = painted_pixels(app, 'native-object-scene-after-redo')
        require(redo_red > undo_red + 20, 'Scene after Redo retained the obsolete native colors')
        evidence['native_object_history_pixels'] = [old_red, painted_red, undo_red, redo_red]
        evidence['history_restored_painter'] = [undone['painter_on'], redone['painter_on']]
        if redone['painter_on']:
            close_painter(app)
        cpu_editor(enter(app, 0))
        require(annotations(app.state()) == edited_values, 'Reopening changed CPU-owned paint')
        close_painter(app)
        wait_for_mode(app, False)
        preferences(app)
        require(preferences(app, 'toggle')['session_enabled'], 'Re-enabling GPU painting failed')
        preferences(app, 'close')
        enter(app, 0)
        require(annotations(app.state()) == edited_values, 'GPU re-entry resurrected the pre-CPU baseline')
        close_painter(app)
        wait_for_mode(app, True)
        preferences(app)
        require(not preferences(app, 'toggle')['session_enabled'], 'Normal CPU switch failed')
        preferences(app, 'close')
        normal = app.settled(painter=False, logical_closed=True)
        require(not normal['scene_acceleration_enabled'] and normal['gpu_paint_native_owners'] == 0,
                'Admitted CPU switch retained compact scene permission or native owners')
        require(annotations(normal) == edited_values, 'Repeated mode switches changed painting')
        evidence['after_cpu_edit_and_normal_switch'] = normal

        # Project replacement must clear fallback even when Plater reuses its
        # Model ID. Imported legacy annotations also use the compact display.
        preferences(app)
        require(preferences(app, 'toggle')['session_enabled'], 'Could not enable GPU for replacement test')
        require(not preferences(app, 'toggle', memory_pressure=True)['session_enabled'],
                'Could not re-enter display-only fallback')
        preferences(app, 'close')
        require(app.settled()['scene_acceleration_enabled'], 'Replacement test has no retained permission')
        load(app, saved)
        reopened = app.settled(painter=False, logical_closed=True)
        require(not reopened['scene_acceleration_enabled'],
                'Compact display permission leaked into a replacement project')
        require(annotations(reopened) == small_values, 'Saved GPU and CPU annotations did not round-trip')
        cpu_editor(enter(app, 1))
        close_painter(app)
        evidence['reopened'] = reopened


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    require(not active_gui_processes(), 'Existing user GUI must exit before isolated regression')
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    report = {'status': 'running'}
    try:
        with gpu_exclusive():
            run(args.exe.resolve(), output, report)
        report['status'] = 'passed'
    except Exception:
        report['status'] = 'failed'
        report['error'] = traceback.format_exc()
    write_json(output / 'report.json', report)
    print(report['status'], output / 'report.json')
    if report.get('error'):
        print(report['error'])
    return 0 if report['status'] == 'passed' else 1


if __name__ == '__main__':
    raise SystemExit(main())
