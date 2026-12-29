"""#19291. Check real GPU painting progress windows in both application themes.

The slow case cancels an actual native 3MF import. The quick case measures a
warm entry and exit so first-use driver setup is outside the no-flash check.
Use --language zh_CN --targets paint seam support fuzzy to check all four localized titles.
"""
import argparse
import ctypes
from ctypes import wintypes
from pathlib import Path
import sys
import time
from unittest.mock import patch
import xml.etree.ElementTree as ET
import zipfile

from PIL import ImageColor, ImageGrab

import gui_gate
from gate_support import gpu_exclusive, write_json
from gui_gate import require, verify_notifications
from large_height_gate import native_records

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE.parent / name) for name in ('page_hover', 'legacy_approx')]
from production_acceleration_preference_gui import session
from production_node_budget_gui import large_fixture, NS
from production_preference_label_gui import themed_seed
from production_project_save_gui import load
from production_scene_undo_gui import ATTRIBUTES, annotation_content, close_painter

TITLES = {
    'en_US': {'paint': 'Preparing painting', 'support': 'Preparing support painting',
              'seam': 'Preparing seam painting', 'fuzzy': 'Preparing fuzzy skin painting'},
    'zh_CN': {'paint': '正在准备涂色', 'support': '正在准备支撑绘制',
              'seam': '正在准备 Z 缝绘制', 'fuzzy': '正在准备绒毛表面绘制'},
    'zh_TW': {'paint': '正在準備塗色', 'support': '正在準備支撐繪製',
              'seam': '正在準備 Z 縫繪製', 'fuzzy': '正在準備絨毛表面繪製'},
}
DELAY_MS = 300


def fixtures(output, targets, roots):
    # Reuse the production native import fixture's depth-nine triangle tree.
    # Vary only the number of dense roots and which annotation owns them.
    source = output / 'native.3mf'
    large_fixture(source)
    with zipfile.ZipFile(source) as archive:
        files = {name: archive.read(name) for name in archive.namelist()}
    name = '3D/3dmodel.model'
    model = ET.fromstring(files[name])
    faces = model.findall('.//{' + NS + '}triangle')
    dense = faces[0].get('paint_color')
    require(len(dense) == 349525 and 1 <= roots <= len(faces), 'Invalid dense fixture size')
    ET.register_namespace('', NS)
    for target in targets:
        # The fuzzy tool only needs default and enforcer states.
        tree = dense.translate(str.maketrans('84', '40')) if target == 'fuzzy' else dense
        for slow in (False, True):
            for i, face in enumerate(faces):
                for key in ATTRIBUTES.values():
                    face.attrib.pop(key, None)
                if slow and i < roots:
                    face.set(ATTRIBUTES[target], tree)
                elif i == 0:
                    face.set(ATTRIBUTES[target], '4')
            path = output / (target + ('-slow.3mf' if slow else '-fast.3mf'))
            files[name] = ET.tostring(model, encoding='utf-8', xml_declaration=True)
            with zipfile.ZipFile(path, 'x', zipfile.ZIP_DEFLATED) as archive:
                for entry, data in files.items():
                    archive.writestr(entry, data)


def capture(app, dialog):
    """Capture only the HWND reported by this test process, never the desktop."""
    if sys.platform != 'win32' or not dialog.get('window_handle'):
        return 'No native Windows handle'
    hwnd = wintypes.HWND(dialog['window_handle'])
    owner = wintypes.DWORD()
    user = ctypes.WinDLL('user32')
    user.GetWindowThreadProcessId(hwnd, ctypes.byref(owner))
    require(owner.value == app.process.pid and user.IsWindowVisible(hwnd),
            'Preparation dialog is no longer a visible window owned by this test')
    try:
        return ImageGrab.grab(window=hwnd.value)
    except (OSError, TypeError) as error:
        return str(error)  # Older Pillow builds lack window-only capture.


def conversions(app):
    return [row for row in native_records(app.directory / 'paint.profile.log', app.process.pid)
            if row.get('phase') == 'gpu_paint_conversion']


def open_model(app, path, target):
    app.request('reset_project', dict(skip_confirm=True, silent=True))
    load(app, path)
    app.settled(painter=False, logical_closed=True)
    app.op('select_object', index=0)
    app.op('view', direction='front', fit='selection')
    state = app.settled(painter=False, logical_closed=True)
    require(state['acceleration_enabled'] and state['object_count'] == 1 and
            not annotation_content(state)[target][0][1], 'Missing native fixture annotation')
    return state


def slow_case(app, target, dark, title, report):
    before = open_model(app, app.directory.parent / (target + '-slow.3mf'), target)
    offset = len(conversions(app))
    app.op('gizmo', target=target, observation='activity')
    deadline = time.monotonic() + 90
    while True:
        reply = app.op('preparation', observation='activity')
        dialog, activity = reply['preparation'], reply['activity']
        verify_notifications(activity)
        if dialog['visible']:
            break
        require(not (activity['painter_on'] and activity['painter'].get('can_begin')),
                'Slow entry completed too quickly to cancel. Increase --roots.')
        require(time.monotonic() < deadline, 'Timed out waiting for visible preparation')
        app.op('render', observation='activity')
        time.sleep(.015)
    report['dialog'] = dialog
    require(dialog['open'] and dialog['cancel_enabled'] and dialog['title'] == title,
            f'Expected {title!r} with an enabled Cancel button, got {dialog}')
    require(dialog['dark'] is dark and dialog['width_dip'] > 0 and dialog['height_dip'] > 0,
            'Preparation window has the wrong theme or no client area')
    picture = capture(app, dialog)
    app.op('preparation', action='cancel', observation='activity')
    if isinstance(picture, str):
        report['capture_unavailable'] = picture
    else:
        picture.save(app.directory / (target + '-progress.png'))
    closed = app.settled(painter=False, logical_closed=True, timeout=90)
    # wxWidgets hides a top-level window before Destroy retires it on idle.
    # Check both the immediate UI result and eventual release of its controls.
    deadline = time.monotonic() + 5
    while True:
        dialog = app.op('preparation', observation='activity')['preparation']
        require(not dialog['visible'], 'Cancelled dialog still visible after painter exit')
        if not dialog['open']:
            break
        require(time.monotonic() < deadline, 'Cancelled dialog was never destroyed')
        time.sleep(.05)
    require(annotation_content(closed) == annotation_content(before) and
            all(closed[k] == before[k] for k in ('project_id', 'application_history', 'can_redo',
                                                 'gpu_paint_native_owners')),
            'Cancelling preparation changed painting, history or native ownership')
    events = report['slow'] = conversions(app)[offset:]
    shown = [e for e in events if e['result'] == 'shown']
    require(len(shown) == 1 and shown[0]['entering'] == '1' and
            float(shown[0]['elapsed_ms']) >= DELAY_MS and
            any(e['result'] == 'cancelled' and e['entering'] == '1' for e in events),
            'Expected one delayed preparation window and a real cancellation')


def fast_case(app, target, report):
    before = open_model(app, app.directory.parent / (target + '-fast.3mf'), target)
    app.op('gizmo', target=target)
    app.settled(painter=target, timeout=90)
    close_painter(app)
    offset = len(conversions(app))
    app.op('gizmo', target=target)
    require(not app.op('preparation')['preparation']['visible'], 'Quick entry flashed a dialog')
    state = app.settled(painter=target)
    require(any(m['page_native'] and m['last_render_used_gpu'] for m in state['painter']['meshes']),
            'The small fixture never reached native GPU painting')
    require(annotation_content(close_painter(app)) == annotation_content(before),
            'Unedited quick entry changed existing annotations')
    events = report['fast'] = conversions(app)[offset:]
    # Sampling the dialog alone would miss windows that flashed between polls.
    require(not any(e['result'] in ('shown', 'cancelled') for e in events),
            'A progress window appeared or conversion was cancelled during fast entry/exit')
    for entering in ('1', '0'):
        edges = [e for e in events if e.get('entering') == entering and e['result'] in ('started', 'ready')]
        require([e['result'] for e in edges] == ['started', 'ready'], 'Missing conversion lifecycle')
        elapsed = int(edges[-1]['ts_us']) - int(edges[0]['ts_us'])
        require(0 <= elapsed < DELAY_MS * 1000, 'Quick conversion did not finish within the grace period')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--language', choices=TITLES, default='en_US')
    parser.add_argument('--targets', nargs='+', choices=gui_gate.PAINTER_TARGETS, default=['paint'])
    parser.add_argument('--roots', type=int, default=12, help='Dense source triangles in the slow fixture (1–60)')
    args = parser.parse_args()
    exe, out = args.exe.resolve(strict=True), args.output.resolve()
    with gpu_exclusive():
        out.mkdir(parents=True, exist_ok=False)
        fixtures(out, args.targets, args.roots)
        report = dict(status='failed', themes={}, language=args.language, dense_roots=args.roots)
        try:
            for dark in (True, False):
                name = 'dark' if dark else 'light'
                case = report['themes'][name] = dict(cases={})
                seed = themed_seed(gui_gate.seed_profile, dark, language=args.language)
                with patch.object(gui_gate, 'seed_profile', seed):
                    with session(exe, out / name, case, gpu=True) as app:
                        app.op('acceleration', enabled=True)
                        for target in args.targets:
                            result = case['cases'][target] = {}
                            slow_case(app, target, dark, TITLES[args.language][target], result)
                            fast_case(app, target, result)
                            print(name, target, 'passed', flush=True)
                    require(case.get('status') == 'passed', case.get('error', 'Unexpected GUI shutdown'))
            for target in args.targets:
                colors = [report['themes'][name]['cases'][target]['dialog']['background']
                          for name in ('dark', 'light')]
                require(sum(ImageColor.getrgb(colors[0])) < sum(ImageColor.getrgb(colors[1])),
                        'Preparation background did not follow the application theme')
            report['status'] = 'passed'
        finally:
            write_json(out / 'report.json', report)


if __name__ == '__main__':
    main()
