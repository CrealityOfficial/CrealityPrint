"""Exercise deferred GPU painting preferences and persistent opt-in in owned GUIs.

No test acceleration setter and no installed profile are used. Restart profiles
come only from the preceding naturally exited test process. Unsupported hardware
is simulated at the GL capability input and reported separately from real hardware.
"""
import argparse
import re
from contextlib import contextmanager
from pathlib import Path
import time
import traceback
import zipfile

from production_project_save_gui import export_generic, load, save
from production_support_gap_gui import fixture
from gui_gate import Application, close_after_case, paint_annotations, require, require_gpu_stroke
from gate_support import active_gui_processes, gpu_exclusive, sha256, write_json

ROOT = Path(__file__).resolve().parents[3]


def annotations(state):
    return {target: [row[1:3] for row in rows] for target, rows in paint_annotations(state).items()}


def cpu_state(state):
    require(not state['acceleration_enabled'], 'CPU painting was not active')
    require(state['project_page_state'] == 0, 'CPU mode acquired GPU Page publication ownership')
    require(not state['painter']['meshes'], 'CPU mode created native painting resources')
    require(state['gpu_paint_native_owners'] == 0 and state['gpu_paint_inherited_baselines'] == 0,
            'CPU mode still retains GPU painting authority or inherited baselines')
    for selector in state['painter']['selectors']:
        require(not selector['source_geometry_deferred'] and not selector['paint_state_deferred'],
                'CPU selector depends on deferred GPU data')
    return state


def preferences(app, action='open', **arguments):
    result = app.op('preferences', action=action, **arguments)['preferences']
    if action in ('open', 'close'):
        # The close command acknowledges Close() before the modal loop has
        # destroyed the controls. Query a subsequent turn before reusing them.
        if action == 'close':
            result = app.op('preferences')['preferences']
        deadline = time.monotonic() + 15
        while result['open'] != (action == 'open'):
            require(time.monotonic() < deadline, 'Production preferences did not ' + action)
            time.sleep(.05)
            result = app.op('preferences')['preferences']
    return result


def change_in_painter(app, enabled, *, restore=True):
    setting = preferences(app)
    require(setting['enabled'] and setting['checked'] == enabled,
            'Supported painting mode must be editable during painting')
    changed = preferences(app, 'toggle')
    require(changed['pending_hint'] and changed['checked'] != enabled and changed['requested'] != enabled and
            changed['session_enabled'] == enabled, 'Click did not defer the mode change')
    preferences(app, 'close')
    reopened = preferences(app)
    require(reopened['pending_hint'] and reopened['checked'] != enabled and reopened['requested'] != enabled and
            reopened['session_enabled'] == enabled, 'Pending preference did not survive reopening')
    if restore:
        reverted = preferences(app, 'toggle')
        require(not reverted['pending_hint'] and
                reverted['checked'] == reverted['requested'] == reverted['session_enabled'] == enabled,
                'Reverting the pending preference changed an active editor')
    preferences(app, 'close')


def wait_for_mode(app, enabled):
    deadline = time.monotonic() + 20
    while True:
        state = preferences(app, 'state')
        if state['can_apply_now'] and state['requested'] == state['session_enabled'] == enabled:
            return app.settled(painter=False, logical_closed=True)
        require(time.monotonic() < deadline, 'Mode did not settle in Prepare: ' + str(state))
        time.sleep(.05)


def return_to_prepare(app):
    if preferences(app, 'state')['preview']:
        preferences(app, 'prepare')
        deadline = time.monotonic() + 15
        while preferences(app, 'state')['preview']:
            require(time.monotonic() < deadline, 'The Prepare tab did not activate')
            time.sleep(.05)


def close_painter(app):
    app.op('gizmo', target='none')
    return app.settled(painter=False, logical_closed=True)


@contextmanager
def session(exe, directory, report, previous=None, gpu=False):
    require(not active_gui_processes(), 'Existing GUI must exit before an owned regression')
    app = Application.__new__(Application)
    report.update(id=directory.name, requires_gpu_lifetime_evidence=gpu)
    try:
        app.__init__(exe, directory, report, previous_session=previous,
                     filament_colors=['#00FF00', '#FF0000'])
        yield app
        report['status'] = 'passed'
    except Exception:
        report['status'] = 'failed'
        report['error'] = traceback.format_exc()
        raise
    finally:
        try:
            if app.channel and app.process and app.process.poll() is None:
                if app.op('preferences')['preferences']['open']:
                    preferences(app, 'close')
                return_to_prepare(app)
                app.op('project_save', action='release')
        finally:
            close_after_case(app, report)
        if not gpu and app.process and app.process.returncode == 0:
            profile = (directory/'paint.profile.log').read_text(encoding='utf-8-sig')
            allocations = [line for line in profile.splitlines() if
                           'phase=gpu_paint_buffer_lifetime ' in line and 'result=allocation_requested ' in line]
            report['native_paint_allocation_count'] = len(allocations)
            require(not allocations, 'CPU process allocated GPU painting buffers')


def audit_live_switch_buffers(path, expected_cpu):
    live, cpu, switches, refusals = {}, True, [], []
    for line in path.read_text(encoding='utf-8-sig').splitlines():
        fields = dict(re.findall(r'(?:^|\s)([A-Za-z_][A-Za-z_0-9]*)=([^\s]+)', line))
        if fields.get('phase') == 'gpu_paint_buffer_lifetime':
            require(not (cpu and fields.get('result') == 'allocation_requested'),
                    'CPU interval allocated a native GPU painting buffer')
            live[(fields['pid'], fields['tid'])] = int(fields['tracked_live_bytes'])
        elif fields.get('phase') == 'gpu_paint_cpu_mode_admission' and fields.get('result') == 'rejected':
            require(not cpu and fields.get('reason') == 'host_headroom' and fields.get('mode_unchanged') == '1',
                    'Injected memory pressure was not rejected at the pre-commit CPU admission')
            require(int(fields['host_peak_bound']) > int(fields['host_headroom']) // 2,
                    'Memory refusal lacks the actual exceeded headroom evidence')
            refusals.append(fields)
        elif fields.get('phase') == 'gpu_paint_mode_switch' and fields.get('result') == 'applied':
            cpu = fields['enabled'] == '0'
            owned = sum(live.values())
            if cpu:
                require(owned == 0, 'GPU-to-CPU switch retained native painting buffers')
            switches.append(dict(cpu=cpu, owned_native_buffer_bytes=owned))
    require([x['cpu'] for x in switches] == expected_cpu,
            'Unexpected painting mode transitions: ' + str(switches))
    require(not refusals, 'An affordable mode switch was unexpectedly rejected')
    return dict(transitions=switches, memory_refusals=refusals)


def run(exe, output, report):
    model = output/'fixture.3mf'
    fixture(model)
    gpu_saved, cpu_saved, generic = (output/name for name in ('gpu-painted.3mf', 'cpu-painted.3mf', 'cpu-generic.3mf'))
    report['sessions'] = sessions = [{} for _ in range(4)]
    with session(exe, output/'gpu-opt-in', sessions[0], gpu=True) as first:
        unsupported = preferences(first, simulate_unsupported=True)
        require(not unsupported['enabled'] and not unsupported['checked'],
                'Unsupported device must show a disabled, unchecked preference')
        attempted = preferences(first, 'toggle')
        require(attempted['requested'] == unsupported['requested'] and not attempted['checked'],
                'Disabled checkbox changed the stored preference')
        sessions[0]['simulated_unsupported'] = attempted
        preferences(first, 'close')
        supported = preferences(first)
        require(supported['enabled'] and not supported['checked'] and not supported['requested'] and
                not supported['session_enabled'], 'Fresh startup did not default to CPU painting')
        enabled = preferences(first, 'toggle')
        require(enabled['checked'] and enabled['requested'] and enabled['session_enabled'],
                'Explicit GPU opt-in did not apply to the current session')
        preferences(first, 'close')
        require(preferences(first)['checked'], 'Reopening Preferences reset the current session')
        preferences(first, 'close')
        load(first, model)
        # Enable support before the painting history under test. This setting
        # creates its own Action snapshot, independent of a paint stroke.
        support = first.enter('support')
        if not support['ui']['rects']['support.enabled']['selected']:
            first.click('support.enabled', painter='support')
        close_painter(first)
        baseline = annotations(first.enter())
        change_in_painter(first, True)
        first.click('palette.2')
        painted = first.stroke()
        require_gpu_stroke(painted)
        gpu_history = [(baseline, annotations(close_painter(first)))]
        for target in ('support', 'seam', 'fuzzy'):
            before_session = annotations(first.state())
            entered = first.enter(target)
            change_in_painter(first, True)
            first.click('tool.circle', painter=target)
            # Existing support enforcers become blockers via the real right brush.
            # Keep one paint action per session for exact application Undo/Redo.
            require_gpu_stroke(first.stroke(painter=target, erase=target == 'support'))
            after_session = annotations(close_painter(first))
            require(before_session[target] != after_session[target], 'GPU fixture did not change '+target)
            gpu_history.append((before_session, after_session))
        first.enter()
        save(first, gpu_saved)
        first.op('project_save', action='release')
        gpu_annotation = annotations(close_painter(first))
        # Logical closure can precede the first complete Scene frame.
        # Exercise cancellation only once the actual conversion can start.
        wait_for_mode(first, True)
        history_before = first.state()['application_history']
        before_toggle = preferences(first)
        cancelled = first.op('preferences', action='toggle', cancel_conversion=True)
        require(cancelled.get('conversion_cancel_clicked') and cancelled['preferences']['checked'] and
                cancelled['preferences']['session_enabled'] and cancelled['preferences']['requested'],
                'Cancelling the real conversion dialog changed the mode or preference')
        require(annotations(first.state()) == gpu_annotation, 'Cancelling conversion changed painting')
        sessions[0]['conversion_cancelled'] = cancelled['preferences']
        # Memory-pressure display retention and selected-object CPU entry are
        # covered by production_cpu_scene_fallback_gui.py. This case verifies
        # complete native retirement when the normal conversion is affordable.
        off = preferences(first, 'toggle')
        require(before_toggle['checked'] and not off['checked'] and not off['requested'],
                'Actual checkbox event did not persist CPU mode')
        require(not off['session_enabled'], 'GPU to CPU preference did not take effect in Prepare')
        sessions[0]['preference_after_disable'] = off
        preferences(first, 'close')
        require(annotations(cpu_state(first.state())) == gpu_annotation, 'Changing preference lost painted content')
        require(first.state()['application_history'] == history_before, 'Mode switch changed application Undo/Redo snapshots')
        for before_session, _ in reversed(gpu_history):
            first.op('undo')
            require(annotations(cpu_state(first.settled())) == before_session,
                    'Live switch lost a prior GPU-session CPU Undo snapshot')
        for _, after_session in gpu_history:
            first.op('redo')
            require(annotations(cpu_state(first.settled())) == after_session,
                    'Live switch lost a GPU-painted Redo result')
        close_painter(first)
        first.enter()
        first.click('palette.1')
        warm_cpu = cpu_state(first.stroke())
        require(annotations(warm_cpu) != gpu_annotation, 'CPU entry after live switch did not paint')
        first.op('undo')
        require(annotations(cpu_state(first.settled())) == gpu_annotation, 'Warm CPU Undo lost the GPU baseline')
        first.op('redo')
        require(annotations(cpu_state(first.settled())) == annotations(warm_cpu), 'Warm CPU Redo lost its painting')
        change_in_painter(first, False, restore=False)
        close_painter(first)
        wait_for_mode(first, True)
        require(annotations(first.state()) == annotations(warm_cpu), 'Re-enabling GPU changed CPU painting')
        first.enter()
        change_in_painter(first, True, restore=False)
        first.click('palette.2')
        require_gpu_stroke(first.stroke(lane=2))
        saved = output/'pending.3mf'
        save(first, saved)
        # Dirty the saved project before Save. Otherwise the previous archive
        # and clean cursor could satisfy the save helper before the new write.
        first.click('palette.1')
        require_gpu_stroke(first.stroke(lane=2))
        require(first.op('project_save')['project_save']['project_dirty'], 'Second stroke did not dirty the project')
        save(first, saved, save_as=False)
        export_generic(first, output/'pending-generic.3mf')
        first.op('project_save', action='release')
        latest = annotations(first.state())
        require(first.state()['acceleration_enabled'], 'Saving applied the pending preference')
        close_painter(first)
        require(annotations(cpu_state(wait_for_mode(first, False))) == latest,
                'Deferred GPU-to-CPU switch lost the last saved stroke')

    sessions[0]['native_buffer_switch_evidence'] = audit_live_switch_buffers(
        first.directory/'paint.profile.log', [False, True, False, True])

    with session(exe, output/'cpu-paint', sessions[1], previous=first) as cpu:
        cpu_state(cpu.state())
        setting = preferences(cpu)
        require(setting['enabled'] and not setting['checked'],
                'Supported CPU user cannot re-enable GPU or explicit off was overwritten')
        preferences(cpu, 'close')
        load(cpu, gpu_saved)
        require(annotations(cpu_state(cpu.state())) == gpu_annotation,
                'CPU import lost painting saved by the GPU path')
        sessions[1]['painters'] = {}
        for target in ('paint', 'support', 'seam', 'fuzzy'):
            entered = cpu.enter(target)
            change_in_painter(cpu, False)
            if target == 'support' and not entered['ui']['rects']['support.enabled']['selected']:
                cpu.click('support.enabled', painter=target)
            cpu.click('tool.circle', painter=target)
            if target == 'support':
                cpu.click('erase_all', painter=target)  # Fixture has existing support enforcers.
            if target == 'paint':
                cpu.click('palette.1')  # Repaint the red GPU stroke with the first filament.
            before = annotations(cpu_state(cpu.settled(painter=target)))
            painted = cpu_state(cpu.stroke(painter=target))
            after = annotations(painted)
            require(after[target] != before[target], 'CPU brush did not change '+target)
            require(all(after[k] == before[k] for k in before if k != target),
                    'CPU painting changed another annotation channel')
            cpu.op('undo')
            require(annotations(cpu_state(cpu.settled(painter=target))) == before, 'CPU Undo lost '+target)
            cpu.op('redo')
            require(annotations(cpu_state(cpu.settled(painter=target))) == after, 'CPU Redo lost '+target)
            sessions[1]['painters'][target] = painted
            cpu_state(close_painter(cpu))
        expected = annotations(cpu.state())
        cpu.enter()
        save(cpu, cpu_saved)
        cpu.op('project_save', action='release')
        cpu_state(close_painter(cpu))
        cpu.op('export_generic_3mf', path=str(generic))
        deadline = time.monotonic()+90
        while not generic.is_file():
            require(time.monotonic() < deadline, 'CPU generic 3MF export did not finish')
            cpu.op('render')
            time.sleep(.05)
        for path in (gpu_saved, cpu_saved, generic):
            with zipfile.ZipFile(path) as archive:
                require(archive.testzip() is None, '3MF CRC failed: '+path.name)
        sessions[1]['saved_annotations'] = expected

    with session(exe, output/'cpu-reload-slice', sessions[2], previous=cpu, gpu=True) as reopened:
        load(reopened, cpu_saved)
        require(annotations(cpu_state(reopened.state())) == expected,
                'CPU cold reload changed paint channels')
        for target in ('paint', 'support', 'seam', 'fuzzy'):
            require(annotations(cpu_state(reopened.enter(target))) == expected,
                    'CPU cold painter entry changed '+target)
            cpu_state(close_painter(reopened))
        result = reopened.request('trigger_slice', {}, timeout=180)
        require(result['payload']['status'] == 'sliced', 'Actual CPU project slice did not complete')
        sessions[2]['actual_slice'] = result
        preview = preferences(reopened)
        require(preview['preview'] and preview['enabled'], 'Preview disabled painting preferences')
        pending = preferences(reopened, 'toggle')
        require(pending['pending_hint'] and pending['requested'] and not pending['session_enabled'],
                'Preview did not defer GPU opt-in')
        preferences(reopened, 'close')
        require(preferences(reopened, 'state')['preview'], 'Preference changed the active tab')
        return_to_prepare(reopened)
        require(annotations(wait_for_mode(reopened, True)) == expected, 'Returning from Preview lost painting')
        preferences(reopened)
        require(not preferences(reopened, 'toggle')['session_enabled'], 'Could not restore CPU mode')
        preferences(reopened, 'close')
        reopened.request('reset_project', dict(skip_confirm=True, silent=True))
        load(reopened, generic)
        require(annotations(cpu_state(reopened.state()))['paint'] == expected['paint'],
                'Generic 3MF reload lost CPU colors')
        reopened.request('reset_project', dict(skip_confirm=True, silent=True))
        wait_for_mode(reopened, False)
        preferences(reopened)
        on = preferences(reopened, 'toggle')
        require(on['enabled'] and on['checked'] and on['requested'], 'Could not restore GPU preference')
        require(on['session_enabled'], 'CPU to GPU preference did not apply in Prepare')
        preferences(reopened, 'close')

    sessions[2]['native_buffer_switch_evidence'] = audit_live_switch_buffers(
        reopened.directory/'paint.profile.log', [False, True, False])

    with session(exe, output/'gpu-reenabled', sessions[3], previous=reopened, gpu=True) as last:
        require(last.state()['acceleration_enabled'], 'GPU opt-in did not survive application restart')
        setting = preferences(last)
        require(setting['enabled'] and setting['checked'] and setting['requested'] and not setting['pending_hint'],
                'Restart lost the saved GPU preference')
        preferences(last, 'close')
        load(last, cpu_saved)
        require(annotations(last.state()) == expected, 'GPU import changed saved CPU painting')
        last.enter()
        last.click('palette.2')
        require_gpu_stroke(last.stroke(lane=2))
    report['projects'] = {str(p): sha256(p) for p in (gpu_saved, cpu_saved, generic)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    exe, output = args.exe.resolve(), args.output.resolve()
    require(not active_gui_processes(), 'Existing user GUI must exit before isolated regression')
    output.mkdir(parents=True, exist_ok=False)
    paths = [ROOT/p for p in ('src/libslic3r/AppConfig.cpp', 'src/slic3r/GUI/GUI_App.cpp',
             'src/slic3r/GUI/Preferences.cpp', 'src/slic3r/GUI/OpenGLManager.cpp',
             'src/slic3r/GUI/Plater.cpp', 'src/slic3r/GUI/Plater.hpp',
             'src/slic3r/GUI/GpuSurfacePaint/Rendering/SceneOverlayRenderer.cpp',
             'src/slic3r/GUI/GpuSurfacePaint/Rendering/SceneOverlayRenderer.hpp',
             'src/slic3r/GUI/GpuSurfacePaint/Policy/CpuModeAdmission.hpp',
             'src/slic3r/GUI/GpuSurfacePaint/Policy/Acceleration.cpp',
             'src/slic3r/GUI/GpuSurfacePaint/Policy/Acceleration.hpp',
             'src/slic3r/Utils/GpuPaintTestCommands.ipp', 'src/slic3r/Utils/TestHelper.cpp',
             'tests/gpu_surface_paint/verification/gui_gate.py')]
    paths += [Path(__file__).resolve(), exe, exe.with_name('CrealityPrint_Slicer.dll')]
    hashes = {str(p): sha256(p) for p in paths}
    report = dict(status='running', hashes=hashes, full_gate_run=False, acceptance_complete=False,
                  unsupported_hardware_evidence='simulated GL capability; actual unsupported hardware not tested')
    try:
        with gpu_exclusive():
            run(exe, output, report)
        require(hashes == {str(p): sha256(p) for p in paths}, 'Sources or binaries changed during verification')
        report['status'] = 'passed'
    except Exception:
        report['status'] = 'failed'
        report['error'] = traceback.format_exc()
    write_json(output/'report.json', report)
    print(report['status'], output/'report.json')
    if report.get('error'):
        print(report['error'])
    return 0 if report['status'] == 'passed' else 1


if __name__ == '__main__':
    raise SystemExit(main())
