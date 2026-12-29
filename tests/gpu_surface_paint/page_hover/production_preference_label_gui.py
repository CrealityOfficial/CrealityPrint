"""Check the native GPU-paint preference label in Prepare and open painters.

Windows-only: observe real controls in the owned production process.
All dialog actions use the existing production GUI harness; no user profile or
unrelated window is read or changed. Unsupported GL capability is simulated.
"""
import argparse
import ctypes as C
from ctypes import wintypes as W
import hashlib
import json
from pathlib import Path
import time
import traceback
from unittest.mock import patch

from production_acceleration_preference_gui import close_painter, preferences, session, wait_for_mode
from production_project_save_gui import load
from production_support_gap_gui import fixture
import gui_gate
from gui_gate import require
from gate_support import active_gui_processes, gpu_exclusive, sha256, write_json

ROOT = Path(__file__).resolve().parents[3]


def native_label(pid, *, check_wrap=False):
    """Observe the label in the owned process, not a duplicate/policy widget."""
    user = C.WinDLL('user32', use_last_error=True)
    callback = C.WINFUNCTYPE(W.BOOL, W.HWND, W.LPARAM)
    user.EnumWindows.argtypes = [callback, W.LPARAM]
    user.EnumChildWindows.argtypes = [W.HWND, callback, W.LPARAM]
    user.GetWindowThreadProcessId.argtypes = [W.HWND, C.POINTER(W.DWORD)]
    user.GetWindowTextW.argtypes = [W.HWND, W.LPWSTR, C.c_int]
    user.IsWindowEnabled.argtypes = [W.HWND]
    user.GetClientRect.argtypes = [W.HWND, C.POINTER(W.RECT)]
    user.GetWindowRect.argtypes = [W.HWND, C.POINTER(W.RECT)]
    user.IsWindowVisible.argtypes = [W.HWND]

    def caption(hwnd):
        text = C.create_unicode_buffer(512)
        user.GetWindowTextW(hwnd, text, len(text))
        return text.value

    dialogs = []

    @callback
    def top(hwnd, _):
        owner = W.DWORD()
        user.GetWindowThreadProcessId(hwnd, C.byref(owner))
        if owner.value == pid and caption(hwnd) == 'Preferences':
            dialogs.append(hwnd)
        return True

    user.EnumWindows(top, 0)
    require(len(dialogs) == 1, 'Expected exactly one owned production Preferences dialog')
    labels = []
    rows = {}

    @callback
    def child(hwnd, _):
        text = caption(hwnd)
        if text == 'GPU-accelerated painting':
            labels.append(hwnd)
        if text in ('GPU-accelerated painting', 'Improve preparation rendering performance by lod',
                    'Applies in Prepare after painting') and user.IsWindowVisible(hwnd):
            bounds = W.RECT()
            if user.GetWindowRect(hwnd, C.byref(bounds)):
                rows[text] = [bounds.left, bounds.top, bounds.right, bounds.bottom]
        return True

    user.EnumChildWindows(dialogs[0], child, 0)
    require(len(labels) == 1, 'Expected exactly one native GPU painting label')
    label = labels[0]
    rect = W.RECT()
    require(user.GetClientRect(label, C.byref(rect)), 'Cannot inspect native label bounds')
    width, height = rect.right, rect.bottom
    require(width > 0 and height > 0, 'Label has no drawable area')
    title = rows['GPU-accelerated painting']
    following = rows['Improve preparation rendering performance by lod']
    if check_wrap and 'Applies in Prepare after painting' in rows:
        # Narrow only the owned page. The Windows dialog normally has a fixed width.
        user.GetParent.argtypes = [W.HWND]
        user.GetParent.restype = W.HWND
        user.SetWindowPos.argtypes = [W.HWND, W.HWND, C.c_int, C.c_int, C.c_int, C.c_int, W.UINT]
        page = user.GetParent(label)
        bounds = W.RECT()
        require(user.GetWindowRect(page, C.byref(bounds)), 'Missing preferences page')
        pending = rows['Applies in Prepare after painting']
        # Each part fits by itself but the pair cannot fit side by side.
        narrow = pending[2] - bounds.left - width // 2
        flags = 0x0002 | 0x0004 | 0x0010  # NOMOVE, NOZORDER, NOACTIVATE
        def resize(w):
            require(user.SetWindowPos(page, 0, 0, 0, w, bounds.bottom - bounds.top, flags), 'Page resize failed')
        try:
            resize(narrow)
            wrapped = native_label(pid)
            rect = wrapped['pending']
            require(rect and title[3] <= rect[1] < rect[3] <= wrapped['next_row'][1]
                    and rect[2] <= bounds.left + narrow, 'Wrapped hint is clipped or overlaps another row')
        finally:
            resize(bounds.right - bounds.left)
        require(native_label(pid)['next_row'] == following, 'Wrapped hint left an extra line after widening')
    return dict(enabled=bool(user.IsWindowEnabled(label)), size=[width, height], title=title,
                next_row=following, pending=rows.get('Applies in Prepare after painting'))


def themed_seed(original, dark, *, language=None):
    def seed(directory, **kwargs):
        manifest = original(directory, **kwargs)
        path = directory / 'Creality.conf'
        config = json.loads(path.read_text(encoding='utf-8').split('\n# MD5 checksum ')[0])
        config['app']['dark_color_mode'] = '1' if dark else '0'
        if language is not None:
            config['app']['language'] = language
        text = json.dumps(config, indent=4, ensure_ascii=False)
        path.write_bytes((text + '\n# MD5 checksum ' + hashlib.md5(text.encode()).hexdigest().upper() + '\n').encode())
        manifest['Creality.conf'] = sha256(path)
        return manifest
    return seed


def check(app, name, cases, *, enabled, checked, baseline=None, **kwargs):
    state = preferences(app, **kwargs)
    time.sleep(.1)  # Allow the real modal controls their first native paint.
    label = native_label(app.process.pid)
    errors = []
    cases[name] = dict(preference=state, label=label, appearance_errors=errors)
    require(state['enabled'] == enabled and state['checked'] == checked, 'Incorrect checkbox availability: ' + name)
    require(state.get('unavailable_hint', False) == (not enabled),
            'Only a disabled GPU checkbox should have an unavailable hint')
    if not label['enabled']:
        errors.append('Label entered Windows disabled/embossed drawing')
    if baseline:
        if label['size'] != baseline['size']:
            errors.append('Availability changed label layout/font metrics')
        require(state['tooltip'], 'Unavailable preference lost its explanation')
    if not enabled:
        # The existing native test control removes GL 4.3 support while the
        # user setting remains enabled. This must not look like a pending edit.
        require(not state['pending_hint'] and state['requested'] and state['session_enabled'],
                'Capability detection changed the preference or indicated a pending edit')
        require(state['unavailable_text'] == 'Requires OpenGL 4.3' and
                state['unavailable_detail'] == state['tooltip'] and
                'graphics driver' in state['tooltip'] and 'CPU' in state['tooltip'],
                'Missing the actual OpenGL requirement, driver guidance or CPU alternative')
        x, y, w, h = state['unavailable_rect']
        tx, ty, tw, th = state['label_rect']
        dx, _, dw, _ = state['dialog_rect']
        require(x > tx + tw and abs(2*y + h - 2*ty - th) <= 2 and
                0 < state['unavailable_text_width'] <= w and x + w <= dx + dw,
                'Unavailable reason must fit to the right of the GPU preference on the same line')
        require(label['next_row'] == baseline['next_row'], 'Unavailable hint displaced the next row')
        attempted = preferences(app, 'toggle')
        require(all(attempted[key] == state[key] for key in ('checked', 'requested', 'session_enabled')),
                'Disabled preference changed the painting mode')
    if name in ('painter_gpu', 'painter_cpu'):
        changed = preferences(app, 'toggle')
        visible = native_label(app.process.pid, check_wrap=True)
        cases[name]['pending'] = visible
        require(changed['pending_hint'] and visible['pending'] and not changed.get('unavailable_hint'),
                'Pending mode must use only the short painting hint')
        title, hint = visible['title'], visible['pending']
        require(hint[0] > title[2] and abs(hint[1] + hint[3] - title[1] - title[3]) <= 2,
                'Hint must be vertically centered to the right of the title')
        require(visible['next_row'] == label['next_row'] and title == label['title'],
                'Showing the pending hint moved a preference row')
        reverted = preferences(app, 'toggle')
        require(not reverted['pending_hint'] and native_label(app.process.pid) == label,
                'Reverting the preference left a pending hint or changed the layout')
    preferences(app, 'close')
    return label


def run(exe, output, report):
    model = output / 'fixture.3mf'
    fixture(model)
    report['themes'] = {}
    for dark in (True, False):
        name = 'dark' if dark else 'light'
        directory = output / name
        result = report['themes'][name] = dict(cases={})
        with patch.object(gui_gate, 'seed_profile', themed_seed(gui_gate.seed_profile, dark)):
            with session(exe, directory, result, gpu=True) as app:
                cases = result['cases']
                check(app, 'startup_cpu', cases, enabled=True, checked=False)
                preferences(app)
                require(preferences(app, 'toggle')['session_enabled'], 'Explicit GPU opt-in failed')
                preferences(app, 'close')
                normal = check(app, 'prepare_gpu', cases, enabled=True, checked=True)
                check(app, 'unsupported', cases, enabled=False, checked=False,
                      baseline=normal, simulate_unsupported=True)
                load(app, model)
                app.enter()
                check(app, 'painter_gpu', cases, enabled=True, checked=True, baseline=normal)
                close_painter(app)
                wait_for_mode(app, True)
                setting = preferences(app)
                require(setting['enabled'], 'Returning to Prepare did not restore switching')
                toggled = preferences(app, 'toggle')
                require(not toggled['checked'] and not toggled['session_enabled'], 'Prepare GPU-to-CPU switch failed')
                preferences(app, 'close')
                check(app, 'prepare_cpu', cases, enabled=True, checked=False)
                app.enter()
                check(app, 'painter_cpu', cases, enabled=True, checked=False, baseline=normal)
                close_painter(app)
                check(app, 'prepare_returned', cases, enabled=True, checked=False)
                font = cases['prepare_gpu']['preference']['label']['font']
                normal_color = cases['prepare_gpu']['preference']['label']['foreground']
                # UpdateDarkUI may adjust normal text for contrast with the
                # native background. Preserve that actual Prepare appearance.
                require((sum(normal_color) > 3 * 128) == dark, 'The requested theme was not exercised')
                for case in cases.values():
                    label = case['preference']['label']
                    expected_color = normal_color if case['preference']['enabled'] else (
                        [129, 129, 131] if dark else [107, 107, 107])
                    require(label['enabled'] == case['label']['enabled'], 'wx/native label availability disagree')
                    require(label['font'] == font, 'Unavailable label changed the actual font')
                    require(label['foreground'] == expected_color, 'Incorrect actual theme text color: ' + str(label))
    errors = [f'{theme}/{name}: {error}' for theme, result in report['themes'].items()
              for name, case in result['cases'].items() for error in case['appearance_errors']]
    require(not errors, '; '.join(errors))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', required=True, type=Path)
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    exe, output = args.exe.resolve(), args.output.resolve()
    require(not active_gui_processes(), 'Existing user GUI must exit before isolated regression')
    output.mkdir(parents=True, exist_ok=False)
    paths = [Path(__file__).resolve(), ROOT / 'src/slic3r/GUI/Preferences.cpp',
             ROOT / 'src/slic3r/GUI/Widgets/StateColor.cpp', ROOT / 'src/slic3r/Utils/GpuPaintTestCommands.ipp',
             ROOT / 'tests/gpu_surface_paint/verification/gui_gate.py',
             ROOT / 'tests/gpu_surface_paint/page_hover/production_acceleration_preference_gui.py',
             exe, exe.with_name('CrealityPrint_Slicer.dll')]
    hashes = {str(path): sha256(path) for path in paths}
    report = dict(status='running', hashes=hashes, full_gate_run=False, acceptance_complete=False,
                  unsupported_hardware_evidence='simulated GL capability; actual unsupported hardware not tested')
    try:
        with gpu_exclusive():
            run(exe, output, report)
        require(hashes == {str(path): sha256(path) for path in paths}, 'Sources or binaries changed during regression')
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
