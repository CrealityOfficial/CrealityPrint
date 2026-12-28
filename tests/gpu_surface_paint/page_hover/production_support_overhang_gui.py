"""Bugs 19104 and 18727: free support painting at zero and filtering at positive angles.

Uses native support controls and mouse gestures, then the saved support channel.
Runs on the real production GPU entry and on the explicit CPU control.
"""
import argparse
import sys
import time
import traceback
import zipfile
import xml.etree.ElementTree as ET
from pathlib import Path

from cpu_page_fill_batch_gui import page_value
from production_support_gap_gui import fixture, snapshot, NS

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / 'tests/gpu_surface_paint/verification'))
from gui_gate import (Application, require, close_after_case, paint_annotations,
                      require_unchanged_channels, require_gpu_stroke)
from gate_support import active_gui_processes, gpu_exclusive, sha256, write_json


def make_fixture(path, support_type):
    fixture(path)
    with zipfile.ZipFile(path) as archive:
        files = {name: archive.read(name) for name in archive.namelist()}
    # Invert the Gap fixture: preserve one 1 mm2 painted island for erase checks.
    tree = ET.fromstring(files['3D/3dmodel.model'])
    for tri in tree.findall('.//{' + NS + '}triangle'):
        if tri.attrib.pop('paint_supports', None):
            continue
        tri.set('paint_supports', '4')
    ET.register_namespace('', NS)
    files['3D/3dmodel.model'] = ET.tostring(tree, encoding='utf-8', xml_declaration=True)
    files['Metadata/creality.config'] = (
        b'<config><metadata key="Company" value="Creality"/><metadata key="Application" value="Creality_Print"/>'
        b'<metadata key="AppVersion" value="7.0.0.0"/></config>')
    files['Metadata/model_settings.config'] = (
        '<config><object id="1"><metadata key="enable_support" value="1"/>'
        f'<metadata key="support_type" value="{support_type}"/>'
        '<metadata key="support_threshold_angle" value="35"/>'
        '<part id="1" subtype="normal_part"/></object></config>').encode()
    with zipfile.ZipFile(path, 'w', zipfile.ZIP_DEFLATED) as archive:
        for name, value in files.items():
            archive.writestr(name, value)


def codes(path):
    result = []
    with zipfile.ZipFile(path) as archive:
        require(archive.testzip() is None, '3MF CRC failed')
        for name in archive.namelist():
            if name.endswith('.model'):
                tree = ET.fromstring(archive.read(name))
                result.extend(t.get('paint_supports', '0') or '0'
                              for t in tree.findall('.//{' + NS + '}triangle'))
    require(len(result) == 60, 'Original source geometry changed')
    return result


def content(state, gpu):
    if gpu:
        require(state.get('painter_annotation_target') == 'fdm_supports', 'Expected support Page content')
        return page_value(state)
    return [row[1] for row in paint_annotations(state)['support']]


def require_gpu_edit(state):
    if not state['ui']['rects']['tool.fill']['selected']:
        return require_gpu_stroke(state)
    # Smart fill commits a region, so it has no brush samples to count.
    profile = state['painter']['last_stroke']
    require(profile['gpu_supported_scope'] and profile['commit_route'] == 'page_native' and
            profile['fallback_count'] == 0 and profile['stroke_id'] > 0,
            'Smart fill did not commit on the native Page path')
    require(any(mesh['residency_semantic_valid'] and mesh['last_render_used_gpu'] and
                not mesh['last_render_provisional'] and not mesh['lookup_fault_latched'] and
                mesh['residency_semantic']['revision']['stroke'] == profile['stroke_id']
                for mesh in state['painter']['meshes']), 'Smart fill did not render its committed region')


def point(state, xf=.7, yf=.65):
    xs, ys = zip(*state['selection_projected_corners'])
    canvas = state['canvas']
    return (round((min(xs) + (max(xs)-min(xs))*xf)*canvas['client_width']/canvas['render_width']),
            round((min(ys) + (max(ys)-min(ys))*yf)*canvas['client_height']/canvas['render_height']))


def gesture(app, button='left', shift=False, xf=.7, yf=.65, drag=True, reenter=True):
    x, y = point(app.settled(painter='support'), xf, yf)
    # The test's direct view switch can leave the legacy CPU hit cached at
    # exactly (x, y). Enter the target with real motion after changing views.
    if reenter:
        app.op('mouse', event='move', x=x-3, y=y-2)
        app.op('render')
    app.op('mouse', event='move', x=x, y=y)
    app.op('render')
    app.op('mouse', event=button+'_down', x=x, y=y, shift=shift)
    app.op('render')
    if drag:
        app.op('mouse', event='drag', x=x+10, y=y+8, shift=shift, **{button: True})
        app.op('render')
    app.op('mouse', event=button+'_up', x=x+10 if drag else x, y=y+8 if drag else y, shift=shift)
    app.op('render')
    return app.settled(painter='support')


def compare_zero_gesture(app, gpu, **kwargs):
    before = app.settled(painter='support')
    require(before['painter']['overhang_only'] and before['painter']['overhang_angle'] == 0.,
            'Expected checked zero-degree control before drawing')
    checked = gesture(app, **kwargs)
    selected = content(checked, gpu)
    require(selected != content(before, gpu), 'Checked zero-degree gesture did not edit the top face')
    require(checked['camera']['view'] == before['camera']['view'], 'Surface gesture moved the camera')
    if gpu:
        require_gpu_edit(checked)
    app.op('undo')
    require(content(app.settled(painter='support'), gpu) == content(before, gpu),
            'Undo did not restore the starting surface for the unchecked control')
    unchecked = app.click('support.overhang_only', painter='support')
    require(not unchecked['painter']['overhang_only'], 'Failed to disable overhang-only')
    ordinary = gesture(app, **kwargs)
    require(content(ordinary, gpu) == selected, 'Checked and unchecked zero-degree gestures differ')
    require(not ordinary['painter']['stroke_active'] and ordinary['painter']['capturing_buttons'] == 0,
            'Released gesture retained a transaction')
    if gpu:
        require_gpu_edit(ordinary)
    app.click('support.overhang_only', painter='support')
    return selected


def set_section(app, rotation):
    x, y = point(app.state())
    for _ in range(14):
        app.op('mouse', event='wheel', rotation=rotation, delta=120, alt=True, x=x, y=y)
        app.op('render')
    return app.settled(painter='support')['painter']['clip_ratio']


def background_drag(app):
    before = app.state()
    canvas = before['canvas']
    x, y = canvas['client_width']-65, canvas['client_height']//2
    right = max(p[0] for p in before['selection_projected_corners'])
    require(x > right*canvas['client_width']/canvas['render_width'], 'Expected background to the right of object')
    for event, offset, held in [('move', 0, False), ('right_down', 0, True), ('drag', 12, True),
                                ('drag', 24, True), ('right_up', 24, False)]:
        app.op('mouse', event=event, x=x+offset, y=y+offset, right=held)
        app.op('render')
    after = app.settled(painter='support')
    require(after['camera']['view'] != before['camera']['view'], 'Background right drag did not move the camera')


def fill_preview(app):
    x, y = point(app.state())
    app.op('mouse', event='move', x=x, y=y)
    deadline = time.monotonic()+30
    while time.monotonic() < deadline:
        app.op('render')
        value = app.op('page_fill')['page_fill']
        if value.get('state') == 'ready' and value.get('draws', 0) > 0:
            return value
    raise RuntimeError('Checked zero-degree Fill did not display a selectable area')


def angle(app, fraction):
    for event in ('move', 'left_down', 'left_up'):
        app.op('ui', id='support.overhang_angle', event=event, x_fraction=fraction)
        app.op('render')
    return app.settled(painter='support')


def load(app, path):
    reply = app.request('trigger_load_project2', dict(file=str(path), discard_preset_changes=True))
    require(reply['payload']['status'] == 'loaded' and app.state()['object_count'] == 1,
            f'Expected a single loaded support object in {path.name}')


def save(app, path):
    app.op('gizmo', target='none')
    closed = app.settled(painter=False, logical_closed=True)
    app.op('save', path=str(path))
    return codes(path), closed


def run(exe, directory, model, gpu, tool, support_type, *, verify_lifetimes=True):
    report = dict(id='support_overhang_19104', status='running', gpu=gpu,
                  tool=tool, support_type=support_type, requires_gpu_lifetime_evidence=gpu and verify_lifetimes)
    app = Application.__new__(Application)
    try:
        app.__init__(exe, directory, report)
        app.op('acceleration', enabled=gpu)
        load(app, model)
        state = app.enter('support')
        if not state['ui']['rects']['support.enabled']['selected']:
            app.click('support.enabled', painter='support')
        app.click('support.overhang_only', painter='support')
        require(angle(app, .5)['painter']['overhang_angle'] > 0., 'Cannot adjust the highlight angle')
        app.op('gizmo', target='none')
        app.settled(painter=False, logical_closed=True)
        reopened = app.enter('support')
        expected = 35. if '(auto)' in support_type else 0.
        require(reopened['painter']['overhang_only'] and reopened['painter']['overhang_angle'] == expected,
                f'Reopening {support_type} should retain the checkbox and reset the angle to {expected}')
        app.click('tool.'+tool, painter='support')
        if expected:
            angle(app, 0.)
        app.op('view', direction='top', fit='selection')
        before = app.settled(painter='support')
        channels = paint_annotations(before)
        report['before'] = before
        snapshot(app, 'before')
        if gpu and tool == 'fill':
            report['zero_preview'] = fill_preview(app)
        report['zero_operations'] = []
        for button, shift in [('left', False), ('right', False), ('left', True)]:
            selected = compare_zero_gesture(app, gpu, button=button, shift=shift, drag=tool != 'fill')
            report['zero_operations'].append(selected)
        background_drag(app)
        app.op('view', direction='top', fit='selection')
        # Warm the same top-face Fill preview before changing only the overhang threshold.
        x, y = point(app.settled(painter='support'))
        app.op('mouse', event='move', x=x, y=y)
        app.op('render')
        positive = angle(app, .5)
        require(0. < positive['painter']['overhang_angle'] < 90., 'Positive overhang angle was not set by the UI')
        report['positive_angle'] = positive['painter']['overhang_angle']
        # Eligible surface edits must retain GPU authority with the filter enabled.
        top_before = content(app.state(), gpu)
        top_history = app.state()['snapshot_time']
        for button, shift in [('left', False), ('right', False), ('left', True)]:
            view_before = app.state()['camera']['view']
            top = gesture(app, button, shift, drag=tool != 'fill', reenter=False)
            require(top['camera']['view'] == view_before, 'Filtered surface gesture moved the camera')
            require(content(top, gpu) == top_before, 'Non-overhang top face was modified with a positive filter')
            require(not top['painter']['failed'], 'Filtered gesture paused painting')
            if gpu:
                require(top['snapshot_time'] == top_history, 'Filtered GPU gesture created history')
        require(abs(set_section(app, 120) - .14) < 1e-6, 'Section control did not reach 0.14')
        clipped = gesture(app, button='right', drag=tool != 'fill')
        require(content(clipped, gpu) == top_before, 'Section view admitted a filtered top face')
        require(abs(set_section(app, -120)) < 1e-6, 'Section control did not reset')
        app.op('view', direction='bottom', fit='selection')
        bottom_before = content(app.settled(painter='support'), gpu)
        bottom = gesture(app, drag=tool != 'fill')
        report['positive_bottom'] = bottom
        require(content(bottom, gpu) != bottom_before, 'Eligible underside did not paint at a positive angle')
        if gpu:
            require_gpu_edit(bottom)
        report['positive_operations'] = []
        previous = content(bottom, gpu)
        for button, shift in [('right', False), ('left', True), ('left', False)]:
            edited = gesture(app, button, shift, drag=tool != 'fill')
            identity = content(edited, gpu)
            require(identity != previous, 'Eligible block/erase/paint operation did not change the surface')
            if gpu:
                require_gpu_edit(edited)
                app.op('undo')
                require(content(app.settled(painter='support'), gpu) == previous,
                        'Overhang operation undo changed the preceding painting')
                app.op('redo')
                require(content(app.settled(painter='support'), gpu) == identity,
                        'Overhang operation redo lost the frozen result')
            report['positive_operations'].append(edited)
            previous = identity
        if gpu:
            # Exercise the queued-brush entry with an existing redo branch.
            app.op('undo')
            undone = app.settled(painter='support')
            require(content(undone, gpu) != previous, 'Undo did not establish the redo control')
            app.op('view', direction='top', fit='selection')
            ignored = gesture(app, button='right', drag=tool != 'fill')
            require(content(ignored, gpu) == content(undone, gpu), 'Filtered top gesture edited the redo baseline')
            app.op('redo')
            require(content(app.settled(painter='support'), gpu) == previous,
                    'Rejected gesture discarded the existing redo branch')
        unchecked = app.click('support.overhang_only', painter='support')['painter']
        require(not unchecked['overhang_only'] and unchecked['overhang_angle'] == report['positive_angle'],
                'Unchecking should retain the selected positive angle')
        app.op('view', direction='top', fit='selection')
        top_before = content(app.settled(painter='support'), gpu)
        ordinary = gesture(app, drag=tool != 'fill')
        report['ordinary'] = ordinary
        require(content(ordinary, gpu) != top_before, 'Unchecked positive angle blocked the top face')
        if gpu:
            require_gpu_edit(ordinary)
        app.op('undo')
        require(content(app.settled(painter='support'), gpu) == top_before, 'Undo failed to restore the top face')
        angle(app, 0.)
        checked = app.click('support.overhang_only', painter='support')['painter']
        require(checked['overhang_only'] and checked['overhang_angle'] == 0., 'Expected checked zero-degree brush')
        final = gesture(app, drag=tool != 'fill')
        require(content(final, gpu) == content(ordinary, gpu), 'Final checked stroke differs from free painting')
        if gpu:
            require_gpu_edit(final)
        snapshot(app, 'after')
        exported, closed = save(app, directory/'after.3mf')
        source = codes(model)
        # The fixture writes two top then two bottom faces for each of its nine grid cells.
        require(any(source[i] == '0' and exported[i] != '0' for i in range(36) if i % 4 < 2),
                'Saved project has no new support paint on the original top face')
        require_unchanged_channels(channels, paint_annotations(closed), 'support')
        load(app, directory/'after.3mf')
        app.enter('support')
        reopened, _ = save(app, directory/'reopened.3mf')
        require(reopened == exported, 'Reload/save changed support annotations')
        report.update(status='passed', saved_codes=exported, reopened_codes=reopened)
    except Exception as error:
        report.update(status='failed', error=str(error), traceback=traceback.format_exc())
    finally:
        close_after_case(app, report)
        report['gpu_lifetime_checked'] = 'gl_buffer_lifetimes' in report
        write_json(directory.parent/(directory.name+'-report.json'), report)
    print(directory.name, report['status'], report.get('error', ''), flush=True)
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--tools', nargs='+', choices=('circle', 'sphere', 'fill'), default=['circle', 'sphere', 'fill'])
    parser.add_argument('--cpu-control', action='store_true')
    parser.add_argument('--functional-only', action='store_true', help='Skip GPU lifetime checks for builds without profiling')
    args = parser.parse_args()
    out, exe = args.output.resolve(), args.exe.resolve()
    require(not out.exists(), 'Use a fresh output directory')
    with gpu_exclusive():
        require(not active_gui_processes(), 'User GUI must not run concurrently')
        out.mkdir(parents=True)
        models = {}
        for support_type in ('normal(manual)', 'normal(auto)', 'tree(manual)', 'tree(auto)'):
            models[support_type] = out/(support_type+'.3mf')
            make_fixture(models[support_type], support_type)
        inputs = [exe, exe.with_name('CrealityPrint_Slicer.dll'), Path(__file__).resolve()]
        inputs += [ROOT/p for p in (
            'src/slic3r/GUI/Gizmos/GLGizmoPainterBase.cpp',
            'src/slic3r/GUI/Gizmos/GLGizmoPainterBase.hpp',
            'src/slic3r/GUI/Gizmos/GLGizmoFdmSupports.cpp',
            'src/slic3r/GUI/GpuSurfacePaint/Integration/PainterRegion.cpp',
            'src/slic3r/GUI/GpuSurfacePaint/Integration/PainterPageFill.cpp',
            'src/slic3r/Utils/GpuPaintTestCommands.ipp')]
        inputs += list((ROOT/'src/slic3r/GUI/GpuSurfacePaint').rglob('*.hpp'))
        inputs += list((ROOT/'src/slic3r/GUI/GpuSurfacePaint').rglob('*.cpp'))
        inputs += [ROOT/'src/libslic3r/SurfacePaint/SurfacePaintReachability.cpp',
                   ROOT/'src/libslic3r/SurfacePaint/SurfacePaintReachability.hpp',
                   ROOT/'resources/shaders/140/surface_paint/gpu_paint_gouraud.fs']
        hashes = {str(p): sha256(p) for p in inputs}
        modes = {'circle': ('normal(manual)', 'tree(auto)'), 'sphere': ('tree(manual)', 'normal(auto)'),
                 'fill': ('normal(auto)', 'tree(manual)')}
        cases = []
        for tool in args.tools:
            for gpu in ([True, False] if args.cpu_control else [True]):
                support_type = modes[tool][0 if gpu else 1]
                cases.append(run(exe, out/(('gpu-' if gpu else 'cpu-')+tool),
                                 models[support_type], gpu, tool, support_type, verify_lifetimes=not args.functional_only))
        unchanged = all(sha256(Path(p)) == h for p, h in hashes.items())
        passed = unchanged and all(c['status'] == 'passed' for c in cases)
        write_json(out/'report.json', dict(status='passed' if passed else 'failed', inputs=hashes,
            inputs_unchanged=unchanged, cases=cases, functional_only=args.functional_only, acceptance_complete=False, full_gate_run=False))
        return 0 if passed else 1


if __name__ == '__main__':
    sys.exit(main())
