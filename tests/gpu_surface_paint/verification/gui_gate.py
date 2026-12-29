"""Replay paint workflows through the production wx event loop in isolated data dirs.

The existing explicit application test mode supplies a thin command transport.
No global mouse, existing GUI, user's profile, or alternate paint implementation
is used. Protocol transcripts, observed states, projects and failures are retained.
"""
from __future__ import annotations

import argparse
import codecs
import collections
import hashlib
import json
import os
import re
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import time
import zipfile

from gate_support import active_gui_processes, paint_environment, read_json, sha256, utc_now, write_json

ROOT = Path(__file__).resolve().parents[3]
FORBIDDEN_NOTIFICATIONS = ('painting preview is incomplete', 'painting preparation',
                           'gpu drawing', '绘制准备未完成', '绘制预览未完成',
                           '绘制内存限制', '暂无法使用 GPU', 'GpuPaintPreviewIncomplete')
FORBIDDEN_NOTIFICATIONS += ('gpu_paint_preview_incomplete',)
FORBIDDEN_NOTIFICATIONS += ('painting data could not be prepared',)
REQUIRED_SCENARIOS = ('gpu_clear_reentry_history', 'gpu_history_tools_cut_save',
                      'gpu_saved_new_process_reopen_and_actual_slice', 'cpu_fallback_lifecycle',
                      'gpu_seam_exit_reentry', 'gpu_support_exit_reentry', 'gpu_fuzzy_exit_reentry')
SCENARIO_DIRECTORIES = dict(zip(REQUIRED_SCENARIOS, ('g0', 'g1', 'r0', 'c0', 's0', 'u0', 'f0')))
PAINTER_TARGETS = ('paint', 'seam', 'support', 'fuzzy')
NON_MMU_SCENARIOS = {'gpu_seam_exit_reentry': 'seam', 'gpu_support_exit_reentry': 'support',
                     'gpu_fuzzy_exit_reentry': 'fuzzy'}


class GuiTransportError(RuntimeError):
    pass


def require_callback_delivery(name, reply):
    if name == 'handle_app_cmd' and reply.get('code') != 0:
        raise GuiTransportError('GUI test callback delivery failed: '+str(reply.get('error', 'invalid callback response')))


def scenario_directory(output, identity):
    require(identity in SCENARIO_DIRECTORIES, 'Unregistered GUI scenario directory')
    return Path(output) / SCENARIO_DIRECTORIES[identity]


def validate_seed_paths(source, destination):
    # Native preset readers must also work without Windows long-path opt-ins.
    source, destination = Path(source).resolve(), Path(destination).resolve()
    longest = max((len(str(destination / entry.relative_to(source)))
                   for entry in source.rglob('*')), default=len(str(destination)))
    require(longest < 260, 'Windows preset paths exceed MAX_PATH; choose a shorter gate output directory')
    return longest


def audit_gui_report(report, source_digest, executable_digest):
    """Independently reject missing cases and invalid process/evidence claims."""
    issues = []
    def check(condition, message):
        if not condition:
            issues.append(message)
    check(type(report.get('schema_version')) is int and report['schema_version'] == 1, 'Unsupported GUI report schema')
    check(report.get('source_manifest_sha256') == source_digest, 'GUI source digest differs from this run')
    rows = report.get('scenarios')
    if not isinstance(rows, list) or not all(isinstance(row, dict) for row in rows):
        return {'status': 'failed', 'issues': issues + ['GUI scenarios must be an array of objects']}
    identifiers = [row.get('id') for row in rows]
    check(all(isinstance(value, str) for value in identifiers)
          and len(identifiers) == len(REQUIRED_SCENARIOS) and set(identifiers) == set(REQUIRED_SCENARIOS),
          'GUI required scenario inventory is missing, duplicated or unexpected')
    pids = []
    for row in rows:
        label = str(row.get('id'))
        if row.get('status') != 'passed':
            issues.append(label + ': required scenario did not pass')
            continue
        pid = row.get('native_pid')
        check(type(pid) is int and pid > 0, label + ': missing owned native PID')
        if type(pid) is int:
            pids.append(pid)
        check(type(row.get('exit_code')) is int and row['exit_code'] == 0,
              label + ': native process did not exit successfully')
        check(not row.get('cleanup_error'), label + ': forced or failed cleanup')
        check(not row.get('first_paint_warning'), label + ': painting warning was observed')
        check(not row.get('transport_failure'), label + ': test callback transport failed')
        check(row.get('executable_sha256') == executable_digest, label + ': executable digest differs')
        check(isinstance(row.get('checks'), list) and bool(row['checks']), label + ': no business checks recorded')
        if label.startswith('gpu_'):
            ledger = row.get('gl_buffer_lifetimes')
            if not isinstance(ledger, dict):
                ledger = {}
            check(row.get('requires_gpu_lifetime_evidence') is True
                  and ledger.get('verification_passed') is True and ledger.get('processes') == [pid],
                  label + ': GPU lifetime evidence is missing or belongs to another process')
        if label == 'gpu_history_tools_cut_save':
            try:
                from thumbnail_save_evidence import audit_active_painter_save
                receipt = row['active_save_receipt']
                directory = Path(row['artifact_directory']).resolve()
                project = Path(receipt['saved_project']).resolve()
                require(project.parent == directory and project.name == 'active-saved.3mf',
                        'Active painter save artifact is outside its isolated case')
                require('real_active_painter_save' in row['checks'], 'Active painter Save business check is missing')
                require(sha256(directory/'paint.profile.log') == row['profile_sha256'], 'Active Save native profile changed')
                actual = audit_active_painter_save(directory/'protocol.jsonl', directory/'paint.profile.log',
                                                   pid, receipt['request_binding'], project)
                require(actual == receipt, 'Active painter Save summary differs from raw production evidence')
            except Exception as error:
                issues.append(label+': '+str(error))
    check(len(set(pids)) == len(pids), 'GUI scenarios reused a native process')
    check(report.get('status') == 'passed', 'GUI driver did not report complete success')
    return {'status': 'passed' if not issues else 'failed', 'issues': issues,
            'required_scenarios': list(REQUIRED_SCENARIOS), 'observed_scenarios': identifiers}


def require(condition, reason):
    if not condition:
        raise RuntimeError(reason)


def render_to_client(canvas, x, y):
    # The viewport can exclude a sidebar without resizing native mouse space.
    # GLCanvas3D::on_mouse scales events only by its Retina pixel scale.
    scale = canvas['scale']
    require(scale > 0, 'Canvas pixel scale must be positive')
    return x / scale, y / scale


class Protocol:
    """Decode the legacy `command;JSONcommand;JSON` stream without recv boundaries."""
    def __init__(self):
        self.buffer = ''
        self.decoder = codecs.getincrementaldecoder('utf-8')()

    def feed(self, data):
        if isinstance(data, bytes):
            data = self.decoder.decode(data)
        self.buffer += data
        messages = []
        decoder = json.JSONDecoder()
        while ';' in self.buffer:
            command, pending = self.buffer.split(';', 1)
            try:
                value, end = decoder.raw_decode(pending)
            except json.JSONDecodeError:
                break
            require(isinstance(value, dict), 'Test response must be an object')
            messages.append((command, value))
            self.buffer = pending[end:]
        require(len(self.buffer) < 16 * 1024 * 1024, 'Unbounded/incomplete test response')
        return messages


def validate_reply(command, value, response_name, reply, pid):
    require(response_name == ('cmd_respone' if command in ('gpu_paint_test', 'trigger_load_project2', 'trigger_slice', 'reset_project') else command),
            'Unexpected GUI response command: ' + response_name)
    if command == 'gpu_paint_test' and reply.get('code') == 0:
        payload = reply.get('payload')
        require(isinstance(payload, dict), 'GUI reply payload must be an object')
        require(payload.get('request_id') == value['request_id'], 'GUI response request id mismatch')
        require(payload.get('native_pid') == pid, 'GUI response came from another PID')


def seed_profile(directory, *, filament_colors=None, strict_orthographic=False):
    """Only repository system presets, never a copy of a person's app data."""
    require(type(strict_orthographic) is bool, 'Strict orthographic seed opt-in must be bool')
    source = ROOT / 'resources/profiles'
    validate_seed_paths(source / 'Creality', directory / 'system/Creality')
    directory.mkdir(parents=True)
    system = directory / 'system'
    system.mkdir()
    shutil.copytree(source / 'Creality', system / 'Creality')
    shutil.copy2(source / 'Creality.json', system / 'Creality.json')
    filament = 'Hyper PLA @Creality K2 Plus 0.4 nozzle'
    colors = list(filament_colors) if filament_colors is not None else ['#00FF00', '#FF0000']
    require(2 <= len(colors) <= 16 and all(re.fullmatch(r'#[0-9a-fA-F]{6}', value) for value in colors),
            'Isolated profile requires 2–16 explicit RGB filament colors')
    config = {'app': {'language': 'en_US', 'single_instance': False, 'sync_user_preset': False,
                      'sync_system_preset': False, 'backup_switch': False, 'version': '7.0.0.0',
                      'user_mode': 'advanced', 'show_home_page': False, 'default_page': '1',
                      'is_first_install': '0', 'easy_print_mode': '0', 'stealth_mode': True, 'show_hints': False},
              'firstguide': {'finish': '1'}, 'header': 'CrealityPrint 7.0.0.0',
              'models': [{'vendor': 'Creality', 'model': 'Creality K2 Plus', 'nozzle_diameter': '0.4'}],
              'filaments': [filament],
              'presets': {'machine': 'Creality K2 Plus 0.4 nozzle',
                          'process': '0.16mm Standard @Creality K2 Plus 0.4 nozzle',
                           'filaments': [filament] * len(colors), 'filament_colors': ';'.join(colors)}}
    if filament_colors is not None:
        # Current PresetBundle restores material slots from machine-scoped
        # orca_presets. A raw STL has no project config to supply missing slots.
        # Keep the original two-color 3MF workflows' seed unchanged.
        machine = {'machine': config['presets']['machine'], 'process': config['presets']['process'],
                   'filament': filament, 'filament_colors': ','.join(colors),
                   'filament_multi_colors': ','.join(colors),
                   'filament_color_types': ','.join('1' for _ in colors)}
        machine.update({f'filament_{index:02d}': filament for index in range(1, len(colors))})
        config['orca_presets'] = [machine]
    if strict_orthographic:
        config['app']['use_perspective_camera'] = False
    text = json.dumps(config, indent=4, ensure_ascii=False)
    (directory / 'Creality.conf').write_bytes((text + '\n# MD5 checksum ' +
        hashlib.md5(text.encode()).hexdigest().upper() + '\n').encode())
    return {str(path.relative_to(directory)): sha256(path)
            for path in sorted(directory.rglob('*')) if path.is_file()}


def fresh_project(component_report):
    report_path = Path(component_report).resolve()
    report = read_json(report_path)
    entries = [t for t in report['tests'] if t['name'] == 'gpu_paint_application_pipeline']
    require(len(entries) == 1 and entries[0]['status'] == 'passed', 'Current application pipeline must pass')
    output = Path(entries[0]['stdout']).resolve()
    require(output.is_relative_to(report_path.parent), 'Pipeline stdout is outside this gate')
    lines = [line.removeprefix('ApplicationPipeline artifacts=') for line in
             output.read_text(encoding='utf-8-sig', errors='replace').splitlines()
             if line.startswith('ApplicationPipeline artifacts=')]
    require(len(lines) == 1, 'Current pipeline must identify exactly one retained artifact directory')
    directory = Path(lines[0]).resolve() / 'canonical'
    require(directory.is_relative_to(report_path.parent), 'Pipeline artifacts are outside this gate')
    project = directory / 'painted-project.3mf'
    require(project.is_file() and (directory / 'expected-model.json').is_file() and
            (directory / 'child-result.json').is_file(), 'Incomplete fresh-process pipeline evidence')
    from datetime import datetime
    start = datetime.fromisoformat(report['started_at']).timestamp()
    require(project.stat().st_mtime >= start - 2, 'Stale project was not created in this gate')
    with zipfile.ZipFile(project) as archive:
        require(archive.testzip() is None, 'Project ZIP CRC failed')
    return project


class Application:
    def __init__(self, executable, directory, report, *, filament_colors=None, accepted_height_evidence=False):
        require(type(accepted_height_evidence) is bool, 'accepted Height evidence opt-in must be boolean')
        self.accepted_height_evidence = accepted_height_evidence
        self.directory, self.report = directory, report
        self.process = self.channel = None
        self.output = self.error = self.transcript = None
        self.closing = False
        directory.mkdir()
        report['started_utc'] = utc_now()
        report['artifact_directory'] = str(directory.resolve())
        build = executable.parents[2]
        cache = build / 'CMakeCache.txt'
        # Keep the version/path contract explicit; do not discover a person's app data.
        version = '7.3'
        if cache.is_file():
            for line in cache.read_text(encoding='utf-8').splitlines():
                if line.startswith('CREALITYPRINT_DATA_VERSION:'):
                    version = line.split('=', 1)[1]
        generated = build / 'src/libslic3r/libslic3r_version.h'
        if generated.is_file() and re.search(r'#define\s+project_version_extra\s+"[^"]*alpha',
                                             generated.read_text(encoding='utf-8').lower()):
            version += ' Alpha'
        # The Windows production set_data_dir adds this suffix to --datadir.
        report['seed_manifest'] = seed_profile(directory / 'data' / 'Creality Print' / version,
                                               filament_colors=filament_colors)
        env, _ = paint_environment()
        env['CREALITY_PAINT_PROFILE'] = '1'
        env['CREALITY_PAINT_PROFILE_FILE'] = str(directory / 'paint.profile.log')
        if accepted_height_evidence:
            env['CREALITY_GPU_PAINT_I1_ACCEPTED_V2'] = '1'
        report['environment'] = {k: v for k, v in env.items() if 'PAINT' in k or k == '_NO_DEBUG_HEAP'}
        self.output = (directory / 'application.stdout.log').open('xb')
        self.error = (directory / 'application.stderr.log').open('xb')
        self.transcript = (directory / 'protocol.jsonl').open('x', encoding='utf-8')
        command = [str(executable), 'test#157369', '--datadir', str(directory / 'data')]
        self.process = subprocess.Popen(command, cwd=executable.parent, env=env,
                                        stdout=self.output, stderr=self.error)
        report.update(native_pid=self.process.pid, command=command, executable_sha256=sha256(executable))
        self.decoder, self.sequence = Protocol(), 0
        self.pending = collections.deque()
        deadline = time.monotonic() + 90
        while time.monotonic() < deadline:
            require(self.process.poll() is None, 'Owned GUI exited during startup')
            try:
                self.channel = socket.create_connection(('127.0.0.1', 12345), .3)
                self.channel.settimeout(.3)
                break
            except OSError:
                time.sleep(.1)
        require(self.channel is not None, 'GUI test transport did not start')
        while time.monotonic() < deadline:
            reply = self.request('app_ready', {}, allow_error=True)
            if reply.get('code') == 0:
                break
            time.sleep(.1)
        else:
            raise RuntimeError('Application did not finish real startup')
        state = self.state()
        require(state['native_pid'] == self.process.pid and state['test_mode'], 'GUI handshake PID/test mode mismatch')
        isolated = self.op('input_isolation')['state']['ui']['input']['isolated']
        require(isolated, 'Owned GUI process did not isolate replayed mouse input')

    def record(self, kind, value):
        self.transcript.write(json.dumps({'utc': utc_now(), 'kind': kind, 'value': value}, ensure_ascii=False) + '\n')
        self.transcript.flush()

    def request(self, command, value, *, timeout=60, allow_error=False):
        self.record('request', {'command': command, 'payload': value})
        data = (command + ';' + json.dumps(value, separators=(',', ':'))).encode('utf-8')
        require(len(data) < 1800, 'Request exceeds the legacy test transport packet bound')
        self.channel.sendall(data)
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            require(self.process.poll() is None, 'Owned GUI exited before response')
            if not self.pending:
                try:
                    data = self.channel.recv(1024 * 1024)
                except socket.timeout:
                    continue
                require(data, 'GUI disconnected without a response')
                self.pending.extend(self.decoder.feed(data))
            if self.pending:
                name, reply = self.pending.popleft()
                self.record('response', {'command': name, 'payload': reply})
                # The legacy channel also forwards unrelated application callback
                # notices. Keep their raw evidence without treating them as this
                # request's result or discarding subsequent solicited responses.
                if name == 'handle_app_cmd' and command != 'handle_app_cmd':
                    try:
                        require_callback_delivery(name, reply)
                    except GuiTransportError as error:
                        failure = {'native_pid': self.process.pid, 'utc': utc_now(),
                                   'outstanding_command': command, 'outstanding_request': value,
                                   'callback_response': reply, 'error': str(error)}
                        self.report.setdefault('transport_failure', failure)
                        self.record('transport_failure', failure)
                        write_json(self.directory/'transport-failure.json', failure)
                        raise
                    continue
                validate_reply(command, value, name, reply, self.process.pid)
                if not allow_error:
                    require(reply.get('code') == 0, 'GUI command failed: ' + str(reply.get('error')))
                payload = reply.get('payload')
                state = payload.get('state') if isinstance(payload, dict) else None
                if state is not None:
                    try:
                        verify_notifications(state)
                    except RuntimeError as error:
                        self.report.setdefault('first_paint_warning', {'utc': utc_now(), 'request': value,
                            'last_business_action': self.report.get('last_business_action'),
                            'notifications': state.get('notifications', []), 'error': str(error)})
                        if not self.closing:
                            raise
                return reply
        raise RuntimeError('GUI command timed out: ' + command)

    def op(self, name, **arguments):
        if name not in ('state', 'render', 'mouse'):
            self.report['last_business_action'] = dict(arguments, op=name)
        self.sequence += 1
        value = dict(arguments, op=name, native_pid=self.process.pid, request_id=f'r{self.sequence:05d}')
        return self.request('gpu_paint_test', value)['payload']

    def state(self, *, i1_metadata=False):
        require(type(i1_metadata) is bool, 'I1 metadata opt-in must be boolean')
        if i1_metadata:
            return self.op('state', i1_metadata=True)['state']
        return self.op('state')['state']

    def settled(self, *, paint=None, cut=None, painter=None, logical_closed=False, timeout=45):
        require(painter is None or painter is False or painter in PAINTER_TARGETS,
                'Unknown painter readiness target')
        deadline = time.monotonic() + timeout
        state = None
        while time.monotonic() < deadline:
            self.op('render')
            state = self.state()
            if not self.closing:
                verify_notifications(state)
            ready = state.get('project_page_state') in (0, 2)  # NotRequired / Ready, never Pending.
            if logical_closed:
                # Off + Ready may retain the manager slot until Page publication
                # and the real LeavingGizmo snapshot continuation have finished.
                ready = ready and (state.get('gizmo_name') == 'none' and
                                   state.get('gizmo_on') is False and state.get('project_page_state') == 0)
            if paint is not None:
                ready = ready and state['paint_on'] == paint
            if cut is not None:
                ready = ready and state['cut_on'] == cut
            if painter is False:
                ready = ready and not state.get('painter_on', state['paint_on'])
            elif painter is not None:
                ready = ready and state.get('painter_on') is True and state.get('painter_kind') == painter
            if state.get('painter_on', state['paint_on']):
                observed = state['painter']
                ready = ready and observed['can_begin'] and not observed['busy'] and not observed['failed']
                ready = ready and all(not m.get('last_render_provisional') and not m.get('lookup_fault_latched')
                                      for m in observed['meshes'])
            if ready:
                return state
            time.sleep(.05)
        write_json(self.directory / 'timeout-state.json', state)
        raise RuntimeError('Actual GUI never reached settled presentation/history state')

    def click(self, item, *, external_input_probe=False, painter='paint'):
        require(painter in PAINTER_TARGETS, 'Unknown paint gizmo target')
        self.op('ui', id=item, event='move')
        self.op('render')
        require(self.state()['ui']['input']['canvas_has_focus'],
                'Canvas focus was not prepared before the controlled UI press')
        self.op('ui', id=item, event='left_down')
        self.op('render')
        try:
            if item == 'erase_all':
                require(self.state()['ui']['rects'][item]['active'],
                        'ClearAll lost its active button before the controlled UI release')
            if external_input_probe:
                state = self.state()
                held = state['ui']['input']
                require(held['mouse_down_0'], 'Controlled UI press was lost before the external input probe')
                # A native motion with no held button must not overwrite the
                # test's owned press, even between its Down and Up commands.
                canvas = state['canvas']
                self.op('mouse', event='move', x=canvas['client_width']-2, y=canvas['client_height']-2, owned=False)
                observed = self.state()['ui']['input']
                require(observed['mouse_pos'] == held['mouse_pos'] and observed['mouse_down_0'],
                        'External wx input overwrote the controlled UI gesture')
        finally:
            self.op('ui', id=item, event='left_up')
            self.op('render')
        return self.settled(paint=True) if painter == 'paint' else self.settled(painter=painter)

    def enter(self, target='paint'):
        require(target in PAINTER_TARGETS, 'Unknown paint gizmo target')
        self.op('select_all')
        self.op('render')
        self.op('gizmo', target=target)
        self.op('view', direction='front', fit='selection')
        return self.settled(paint=True) if target == 'paint' else self.settled(painter=target)

    def stroke(self, lane=0, erase=False, *, painter='paint'):
        require(painter in PAINTER_TARGETS, 'Unknown stroke painter')
        state = self.settled(paint=True) if painter == 'paint' else self.settled(painter=painter)
        points = state['selection_projected_corners']
        require(len(points) == 8, 'A real selected cube projection is required')
        xs, ys = zip(*points)
        left, right, top, bottom = min(xs), max(xs), min(ys), max(ys)
        canvas = state['canvas']
        left, top = render_to_client(canvas, left, top)
        right, bottom = render_to_client(canvas, right, bottom)
        y = round(top + (bottom-top) * (.35 + lane * .15))
        # Use the right half of the projected face, clear of the left paint panel.
        start, end = round(left + (right-left)*.55), round(left + (right-left)*.75)
        button = 'right' if erase else 'left'
        self.op('mouse', event='move', x=start, y=y)
        self.op('render')
        self.op('mouse', event=button+'_down', x=start, y=y)
        self.op('render')
        for step in range(1, 7):
            self.op('mouse', event='drag', x=round(start+(end-start)*step/6), y=y, **{button: True})
            self.op('render')
        self.op('mouse', event=button+'_up', x=end, y=y)
        return self.settled(paint=True) if painter == 'paint' else self.settled(painter=painter)

    def close(self):
        self.closing = True
        if self.process is None:
            for handle in (self.output, self.error, self.transcript):
                if handle:
                    handle.close()
            return
        if self.process.poll() is None:
            try:
                require(self.channel is not None, 'Owned GUI failed before transport startup')
                state = self.state()
                if state.get('painter_on', state['paint_on']) or state['cut_on']:
                    self.op('gizmo', target='none')
                if state.get('gizmo_name') != 'none' or state.get('project_page_state') != 0:
                    self.settled(paint=False, cut=False, painter=False, logical_closed=True)
                self.op('quit')
                # Close this client's connection before waiting for native exit,
                # so a following owned application can rebind the legacy port.
                self.channel.shutdown(socket.SHUT_RDWR)
                self.channel.close()
                self.channel = None
                self.process.wait(timeout=30)
            except Exception as error:
                self.report['cleanup_error'] = str(error)
                # Only this Popen handle is eligible; never enumerate/kill other GUIs.
                self.process.terminate()
                self.process.wait(timeout=30)
        if self.channel:
            self.channel.close()
        for handle in (self.output, self.error, self.transcript):
            if handle:
                handle.close()
        self.report.update(exit_code=self.process.returncode, finished_utc=utc_now())
        require(not self.report.get('cleanup_error') and self.process.returncode == 0,
                'GUI did not close naturally with settled publication')
        profile_path = self.directory / 'paint.profile.log'
        if self.report.get('requires_gpu_lifetime_evidence'):
            from evidence import Findings
            from ledger import inspect_ledger
            findings = Findings()
            ledger = inspect_ledger(profile_path, findings, self.report['id'])
            self.report['gl_buffer_lifetimes'] = ledger
            self.report['gl_buffer_findings'] = findings.items
            require(ledger['verification_passed'] and ledger['processes'] == [self.process.pid],
                    'Production GUI buffer lifetimes did not balance for this native process')
        if profile_path.is_file():
            self.report['profile_sha256'] = sha256(profile_path)
        if self.report.get('first_paint_warning'):
            self.report['status'] = 'failed'
            self.report.setdefault('error', self.report['first_paint_warning']['error'])


def verify_notifications(state):
    text = json.dumps(state.get('notifications', []), ensure_ascii=False).casefold()
    require(not any(word.casefold() in text for word in FORBIDDEN_NOTIFICATIONS),
            'Production painting warning detected: ' + text)


def identity(state):
    meshes = state['painter']['meshes']
    require(meshes, 'No actual paint mesh was observed')
    result = []
    for mesh in meshes:
        if mesh.get('residency_semantic_valid'):
            result.append(mesh['residency_semantic']['visible_hash'])
        elif mesh.get('structural_store'):
            result.append(mesh['structural_store']['visible_hash'])
        elif mesh.get('initial_default_semantic'):
            result.append(initial_default_identity(state, mesh))
        else:
            raise RuntimeError('Settled paint has no independently observable semantic identity')
        require(type(result[-1]) is int and 0 <= result[-1] < 2**64,
                'Paint semantic identity must be an actual uint64 witness')
    return result


def initial_default_identity(state, mesh):
    """Empty first-stroke roots, witnessed without creating a production owner."""
    targets = {'paint': 'mmu_segmentation', 'seam': 'seam',
               'support': 'fdm_supports', 'fuzzy': 'fuzzy_skin'}
    target = state.get('painter_kind')
    canonical_target = targets.get(target)
    proof = mesh['initial_default_semantic']
    roots = mesh.get('source_facets')
    require(state.get('painter_on') is True and canonical_target is not None and
            state.get('painter_annotation_target') == canonical_target and
            mesh.get('annotation_target') == canonical_target and
            mesh.get('initialized') is True and mesh.get('page_native') is True and
            mesh.get('mesh_owner_matches_model') is True and
            type(mesh.get('committed_revision')) is int and mesh['committed_revision'] == 1 and
            type(mesh.get('dispatch_count')) is int and mesh['dispatch_count'] == 0 and
            mesh.get('mesh_hash_valid') is True and type(roots) is int and 0 < roots <= 4096 and
            isinstance(proof, dict) and proof.get('schema') == 'committed_source_mirror_page_semantic_v2' and
            type(proof.get('version')) is int and proof['version'] == 2 and
            type(proof.get('roots')) is int and proof['roots'] == roots and
            type(proof.get('mirror_roots')) is int and proof['mirror_roots'] == roots and
            type(proof.get('mirror_commit_revision')) is int and
            proof['mirror_commit_revision'] == mesh['committed_revision'] and
            type(proof.get('nodes')) is int and proof['nodes'] == roots and
            type(proof.get('default_state')) is int and proof['default_state'] == 0,
            'Invalid initial committed default-root witness')
    # Validate raw contents and epochs independently, including unrelated channels.
    paint_annotations(state)
    volumes = [v for v in state['volumes'] if v['volume_id'] == mesh.get('volume_id')]
    require(len(volumes) == 1, 'Initial default roots have no unique ModelVolume witness')
    volume = volumes[0]
    annotation = volume['paint_annotations'][target]
    epoch = mesh.get('model_annotation_timestamp')
    require(volume.get('source_facets') == roots and
            volume.get('registry_annotation_target') == canonical_target and
            annotation['annotation_empty'] is True and
            type(annotation.get('annotation_mapping_count')) is int and annotation['annotation_mapping_count'] == 0 and
            type(annotation.get('annotation_bitstream_bits')) is int and annotation['annotation_bitstream_bits'] == 0 and
            type(epoch) is int and 0 <= epoch < 2**64 and epoch == annotation['annotation_timestamp'],
            'Initial default-root witness disagrees with the raw target annotation or epoch')
    return proof.get('visible_hash')


def non_mmu_page_identity(state, *, allow_initial_default=False):
    """One hash domain: actual PageSemantic V2, never a structural Store hash."""
    targets = {'seam': 'seam', 'support': 'fdm_supports', 'fuzzy': 'fuzzy_skin'}
    target = targets.get(state.get('painter_kind'))
    require(state.get('painter_on') is True and target is not None and
            state.get('painter_annotation_target') == target,
            'Non-MMU semantic observation is not scoped to the active painter')
    meshes = state['painter']['meshes']
    require(isinstance(meshes, list) and meshes, 'No actual non-MMU paint mesh was observed')
    result = []
    for mesh in meshes:
        if mesh.get('residency_semantic_valid') is not True:
            require(allow_initial_default and bool(mesh.get('initial_default_semantic')),
                    'Non-MMU committed painting requires valid PageSemantic V2 residency')
            value = initial_default_identity(state, mesh)
        else:
            page = mesh.get('residency_semantic')
            roots, commit = mesh.get('source_facets'), mesh.get('committed_revision')
            require(mesh.get('mesh_owner_matches_model') is True and mesh.get('mesh_hash_valid') is True and
                    mesh.get('annotation_target') == target and
                    type(roots) is int and roots > 0 and type(commit) is int and 0 < commit < 2**64 and
                    isinstance(page, dict) and type(page.get('version')) is int and page['version'] == 2 and
                    type(page.get('roots')) is int and page['roots'] == roots and
                    type(page.get('default_state')) is int and page['default_state'] == 0 and
                    type(page.get('nodes')) is int and page['nodes'] >= roots and
                    type(page.get('structure_hash')) is int and 0 < page['structure_hash'] < 2**64 and
                    isinstance(page.get('revision'), dict) and
                    type(page['revision'].get('commit')) is int and page['revision']['commit'] == commit,
                    'Invalid or stale non-MMU PageSemantic V2 residency witness')
            value = page.get('visible_hash')
        require(type(value) is int and 0 < value < 2**64,
                'Non-MMU PageSemantic V2 identity must be an actual uint64 witness')
        result.append(value)
    return result


def cpu_annotation(state):
    volumes = state['volumes']
    require(volumes, 'CPU scenario has no actual model annotations')
    result = []
    for volume in volumes:
        value = volume.get('annotation_hash')
        require(volume.get('annotation_hash_schema') == 'fnv1a64_triangle_splitting_data_v1_le' and
                type(value) is int and 0 <= value < 2**64, 'Missing CPU annotation content witness')
        result.append(value)
    return result


def paint_annotations(state):
    """Read-only raw ModelVolume witnesses for every independent paint channel."""
    volumes = state.get('volumes')
    require(isinstance(volumes, list) and volumes, 'No actual model paint annotations')
    result = {target: [] for target in PAINTER_TARGETS}
    seen = set()
    for volume in volumes:
        volume_id = volume.get('volume_id')
        require(type(volume_id) is int and volume_id > 0 and volume_id not in seen,
                'Paint annotation volume identity is missing or duplicated')
        seen.add(volume_id)
        channels = volume.get('paint_annotations')
        require(isinstance(channels, dict), 'Missing independent paint annotation channels')
        for target in PAINTER_TARGETS:
            channel = channels.get(target)
            require(isinstance(channel, dict), 'Missing paint annotation channel: ' + target)
            value, empty = channel.get('annotation_hash'), channel.get('annotation_empty')
            timestamp = channel.get('annotation_timestamp')
            require(channel.get('annotation_hash_schema') == 'fnv1a64_triangle_splitting_data_v1_le'
                    and type(value) is int and 0 <= value < 2**64 and type(empty) is bool
                    and type(timestamp) is int and 0 <= timestamp < 2**64,
                    'Invalid paint annotation content witness: ' + target)
            result[target].append((volume_id, value, empty, timestamp))
    return result


def require_unchanged_channels(before, after, edited):
    require(edited in PAINTER_TARGETS, 'Unknown edited annotation channel')
    require(set(before) == set(PAINTER_TARGETS) and set(after) == set(PAINTER_TARGETS),
            'Incomplete independent annotation channel witnesses')
    require(all(before[target] == after[target] for target in PAINTER_TARGETS if target != edited),
            'Painting modified an unrelated annotation channel')


def require_gpu_stroke(state):
    profile = state['painter']['last_stroke']
    require(profile['gpu_supported_scope'] and profile['commit_route'] in ('page_native', 'gpu_readback') and
            profile['gpu_samples'] > 0 and profile['fallback_count'] == 0,
            'Expected an actual GPU commit; CPU replay cannot satisfy the GPU scenario')
    require(any(m.get('last_render_used_gpu') and not m.get('last_render_provisional') and
                not m.get('lookup_fault_latched') for m in state['painter']['meshes']),
            'Committed painting did not use the actual nonprovisional GPU renderer')


def close_after_case(app, report):
    """Preserve the first business failure; cleanup remains a separate failure."""
    if app is None:
        return
    primary = report.get('error')
    try:
        app.close()
    except Exception as error:
        report['status'] = 'failed'
        report.setdefault('cleanup_error', str(error))
        if not primary:
            report.setdefault('error', str(error))
            raise


def non_mmu_scenario(application, directory, report, project, target):
    """One real wx stroke, toolbar close, reentry, then lossless second close."""
    require(target in ('seam', 'support', 'fuzzy'), 'Expected a non-MMU paint target')
    app = Application.__new__(Application)
    try:
        app.__init__(application, directory, report)
        report['requires_gpu_lifetime_evidence'] = True
        report['painter_target'] = target
        app.op('acceleration', enabled=True)
        loaded = app.request('trigger_load_project2', {'file': str(project), 'discard_preset_changes': True})
        require(loaded['payload']['status'] == 'loaded', 'Non-MMU project import did not finish')
        entered = app.enter(target)
        before, before_annotations = non_mmu_page_identity(entered, allow_initial_default=True), paint_annotations(entered)
        require(all(row[2] for row in before_annotations[target]), 'Non-MMU fixture must start with an empty target annotation')
        first = app.stroke(painter=target)
        require_gpu_stroke(first)
        painted = non_mmu_page_identity(first)
        require(painted != before, 'Actual non-MMU wx stroke did not change visible painting')
        require_unchanged_channels(before_annotations, paint_annotations(first), target)
        # Use the real toolbar to close; do not invoke publication, model update,
        # CPU replay or owner transfer from this driver. Warnings remain failures.
        app.op('gizmo', target='none')
        exited = app.settled(paint=False, cut=False, painter=False, logical_closed=True)
        published = paint_annotations(exited)
        require(published[target] != before_annotations[target] and any(not row[2] for row in published[target]),
                'Non-MMU toolbar exit did not retain the actual painted ModelVolume annotation')
        require_unchanged_channels(before_annotations, published, target)
        reentered = app.enter(target)
        require(non_mmu_page_identity(reentered) == painted, 'Non-MMU reentry changed the painted visible semantics')
        require(paint_annotations(reentered) == published, 'Non-MMU reentry changed raw annotation content')
        app.op('gizmo', target='none')
        closed_again = app.settled(paint=False, cut=False, painter=False, logical_closed=True)
        require(paint_annotations(closed_again) == published, 'Second non-MMU exit changed retained annotation contents')
        report.update(status='passed', before_annotations=before_annotations, published_annotations=published,
                      painted_state=first, reentered_state=reentered, final_state=closed_again,
                      checks=['actual_non_mmu_toolbar_entry', 'real_wx_gpu_stroke', 'real_gpu_commit_and_renderer',
                              'toolbar_exit_without_paint_warning', 'target_annotation_published_nonempty',
                              'other_three_annotation_channels_unchanged', 'visible_semantics_survive_reentry',
                              'second_exit_preserves_raw_annotations'])
    except Exception as error:
        report.update(status='failed'); report.setdefault('error', str(error))
        raise
    finally:
        close_after_case(app, report)


def scenario(application, directory, report, project, gpu, *, clear_cycle=True):
    app = Application.__new__(Application)
    try:
        app.__init__(application, directory, report)
        report['requires_gpu_lifetime_evidence'] = gpu
        app.op('acceleration', enabled=gpu)
        loaded = app.request('trigger_load_project2', {'file': str(project), 'discard_preset_changes': True})
        require(loaded['payload']['status'] == 'loaded', 'Actual Plater load did not finish')
        entered = app.enter()
        if not clear_cycle:
            return history_scenario(app, directory, report, gpu, entered)
        blank = app.click('erase_all', external_input_probe=gpu)
        before = identity(blank) if gpu else None
        cpu_before = None if gpu else cpu_annotation(blank)
        if not gpu:
            require(all(v['annotation_empty'] for v in blank['volumes']), 'Actual CPU clear did not remove annotation')
        app.click('palette.2'); app.click('tool.circle')
        first = app.stroke()
        if gpu:
            require(identity(first) != before, 'Real wx stroke did not change committed painting')
            require(any(m.get('dispatch_count', 0) > 0 for m in first['painter']['meshes']), 'GPU stroke did not dispatch')
            require_gpu_stroke(first)
        else:
            require(not first['acceleration_enabled'] and not any(m.get('last_render_used_gpu') for m in first['painter']['meshes']),
                    'Forced CPU scenario unexpectedly used GPU')
            require(any(not v['annotation_empty'] for v in first['volumes']), 'Actual CPU stroke did not retain painted annotation')
            require(cpu_annotation(first) != cpu_before, 'CPU wx stroke did not change annotation contents')
        cleared = app.click('erase_all')
        if gpu:
            require(identity(cleared) == before, 'Clear all did not restore empty visible semantics')
        else:
            require(cpu_annotation(cleared) == cpu_before and all(v['annotation_empty'] for v in cleared['volumes']),
                    'CPU clear did not restore the empty annotation baseline')
        app.op('gizmo', target='none'); app.settled(paint=False, logical_closed=True)
        app.enter(); app.click('palette.2'); app.click('tool.circle')
        stroke1 = app.stroke(0)
        app.click('palette.1')
        stroke2 = app.stroke(1)
        if gpu:
            require(identity(stroke1) != identity(stroke2), 'Second stroke did not change painting')
            require_gpu_stroke(stroke1); require_gpu_stroke(stroke2)
        else:
            require(cpu_annotation(stroke1) != cpu_annotation(stroke2), 'Second CPU stroke did not change annotation')
        app.op('undo'); undone = app.settled(paint=True)
        require(undone['snapshot_time'] != stroke2['snapshot_time'], 'Undo did not navigate application history')
        if gpu:
            require(identity(undone) == identity(stroke1), 'Real Plater undo did not restore the first stroke')
        else:
            require(cpu_annotation(undone) == cpu_annotation(stroke1), 'CPU Plater undo did not restore actual annotation')
        app.op('redo'); redone = app.settled(paint=True)
        require(redone['snapshot_time'] != undone['snapshot_time'], 'Redo did not navigate application history')
        if gpu:
            require(identity(redone) == identity(stroke2), 'Real Plater redo did not restore both strokes')
            require(identity(redone) != before, 'Saved-project scenario must retain actual painted content')
        else:
            require(cpu_annotation(redone) == cpu_annotation(stroke2), 'CPU Plater redo did not restore actual annotation')
        for tool in ('sphere', 'triangle', 'height', 'fill', 'gap', 'circle'):
            changed = app.click('tool.' + tool)
            require(changed['ui']['rects']['tool.'+tool]['selected'], 'Actual tool selection did not change: ' + tool)
        # This is the real toolbar Paint -> Cut deferred-close path, then back.
        app.op('gizmo', target='cut'); app.settled(paint=False, cut=True)
        app.op('gizmo', target='paint'); resumed = app.settled(paint=True, cut=False)
        if gpu:
            require(identity(resumed) == identity(redone), 'Paint/Cut transition changed retained painting')
        app.op('gizmo', target='none'); app.settled(paint=False, cut=False, logical_closed=True)
        saved = directory / 'gui-saved.3mf'
        app.op('save', path=str(saved))
        with zipfile.ZipFile(saved) as archive:
            require(archive.testzip() is None, 'Actual GUI saved invalid ZIP3MF')
        report.update(status='passed', final_state=resumed, saved_project=str(saved), saved_sha256=sha256(saved),
                      checks=['real_wx_strokes', 'clear_leave_reenter', 'real_plater_undo_redo',
                              'all_paint_tool_selections', 'direct_paint_cut_toolbar_handoff', 'real_plater_save'])
        if gpu:
            report['checks'].append('owned_wx_input_isolation')
    except Exception as error:
        report.update(status='failed'); report.setdefault('error', str(error))
        raise
    finally:
        close_after_case(app, report)


def history_scenario(app, directory, report, gpu, initial):
    """Independent lifecycle so a clear/exit failure cannot conceal other flows."""
    before = identity(initial) if gpu else cpu_annotation(initial)
    app.click('palette.2'); app.click('tool.circle')
    first = app.stroke(0)
    app.click('palette.1')
    second = app.stroke(1)
    fingerprint = identity if gpu else cpu_annotation
    require(fingerprint(first) != before and fingerprint(second) != fingerprint(first),
            'Independent history scenario did not make two actual changes')
    if gpu:
        require_gpu_stroke(first); require_gpu_stroke(second)
    app.op('undo'); undone = app.settled(paint=True)
    require(fingerprint(undone) == fingerprint(first), 'Independent real Plater undo changed the wrong content')
    app.op('redo'); redone = app.settled(paint=True)
    require(fingerprint(redone) == fingerprint(second), 'Independent real Plater redo changed the wrong content')
    for tool in ('sphere', 'triangle', 'height', 'fill', 'gap', 'circle'):
        selected = app.click('tool.' + tool)
        require(selected['ui']['rects']['tool.'+tool]['selected'], 'Actual tool selection failed: ' + tool)
    app.op('gizmo', target='cut'); app.settled(paint=False, cut=True)
    app.op('gizmo', target='paint'); resumed = app.settled(paint=True, cut=False)
    require(fingerprint(resumed) == fingerprint(second), 'Independent Paint/Cut handoff changed painting')
    if gpu:
        # Preserve the original unpublished Paint -> Cut coverage above before
        # creating a fresh Page obligation for the extra public Save case.
        app.click('palette.2')
        active_stroke = app.stroke(1)
        require_gpu_stroke(active_stroke)
        require(identity(active_stroke) != identity(resumed), 'Painter-initiated Save needs one new real GPU stroke')
        from thumbnail_save_evidence import actual_active_painter_save
        report['active_save_receipt'] = actual_active_painter_save(app, directory, directory/'active-saved.3mf')
        resumed = app.settled(paint=True)
        require(identity(resumed) == identity(active_stroke), 'Public Save/reentry changed the new GPU stroke')
        published_identity = identity(resumed)
        app.click('palette.1')
        post_publication_stroke = app.stroke(0)
        require_gpu_stroke(post_publication_stroke)
        require(identity(post_publication_stroke) != published_identity,
                'GPU stroke after compatibility publication did not change visible painting')
        app.op('undo'); resumed = app.settled(paint=True)
        require(identity(resumed) == published_identity,
                'Real Plater undo after publication did not restore the saved Page value')
    app.op('gizmo', target='none'); app.settled(paint=False, cut=False, logical_closed=True)
    saved = directory / 'gui-saved.3mf'
    app.op('save', path=str(saved))
    with zipfile.ZipFile(saved) as archive:
        require(archive.testzip() is None, 'Independent actual GUI save failed ZIP CRC')
    report.update(status='passed', final_state=resumed, saved_project=str(saved), saved_sha256=sha256(saved),
                  checks=['independent_real_wx_strokes', 'actual_plater_undo_redo', 'all_tool_selections',
                          'direct_paint_cut_toolbar_handoff', 'real_plater_save']+
                         (['real_active_painter_save', 'gpu_stroke_after_compatibility_publication'] if gpu else []))


def reopen_scenario(application, directory, report, source):
    app = Application.__new__(Application)
    try:
        app.__init__(application, directory, report)
        report['requires_gpu_lifetime_evidence'] = True
        loaded = app.request('trigger_load_project2', {'file': source['saved_project'], 'discard_preset_changes': True})
        require(loaded['payload']['status'] == 'loaded', 'Fresh GUI process did not load its saved project')
        restored = app.enter()
        require(identity(restored) == identity(source['final_state']), 'Fresh GUI load changed saved visible painting')
        app.op('gizmo', target='none'); app.settled(paint=False, cut=False, logical_closed=True)
        sliced = app.request('trigger_slice', {}, timeout=180)
        require(sliced['payload']['status'] == 'sliced', 'Real application slice/Preview did not complete')
        # Real reset returns Preview -> primary View3D and discards only this test project.
        app.request('reset_project', {'skip_confirm': True, 'silent': True})
        state = app.state()
        require(state['object_count'] == 0, 'Owned project reset did not complete')
        report.update(status='passed', source_saved_sha256=source['saved_sha256'], restored_state=restored,
                      checks=['new_production_gui_process', 'real_plater_reload', 'visible_semantic_parity',
                              'actual_gui_slice_completion_and_preview', 'natural_project_reset'])
    except Exception as error:
        report.update(status='failed'); report.setdefault('error', str(error))
        raise
    finally:
        close_after_case(app, report)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--application', required=True)
    parser.add_argument('--output', required=True)
    parser.add_argument('--source-digest', required=True)
    parser.add_argument('--component-report')
    parser.add_argument('--project')
    parser.add_argument('--scenario', action='append', choices=REQUIRED_SCENARIOS,
                        help='Focused diagnostic; unexecuted required cases remain incomplete. Repeat to select more.')
    args = parser.parse_args(argv)
    output = Path(args.output).resolve()
    require(not output.exists(), 'GUI evidence directory must be new')
    output.mkdir(parents=True)
    report = {'schema_version': 1, 'status': 'failed', 'started_utc': utc_now(),
              'source_manifest_sha256': args.source_digest, 'scenarios': [],
              'coverage_notes': ['No global input injection. Uses the production canvas wx events and toolbar paths.',
                                 'Tool selection is covered; every tool algorithm remains covered by the component suite.',
                                 'Actual cut execution and file-dialog automation are not certified by this scenario.']}
    selected = set(args.scenario or REQUIRED_SCENARIOS)
    if 'gpu_saved_new_process_reopen_and_actual_slice' in selected:
        selected.add('gpu_history_tools_cut_save')  # Actual saved-file prerequisite.
    report['selected_scenarios'] = [identity for identity in REQUIRED_SCENARIOS if identity in selected]
    report['focused_diagnostic'] = selected != set(REQUIRED_SCENARIOS)
    try:
        require(os.name == 'nt', 'Windows application test mode is required')
        require(not active_gui_processes(), 'Existing GUI prevents isolated acceptance; none was terminated')
        with socket.socket() as check:
            check.bind(('127.0.0.1', 12345))
        project = Path(args.project).resolve() if args.project else fresh_project(args.component_report)
        report.update(input_project=str(project), input_sha256=sha256(project))
        for case_id, gpu, clear_cycle in (('gpu_clear_reentry_history', True, True),
                                          ('gpu_history_tools_cut_save', True, False),
                                          ('cpu_fallback_lifecycle', False, True)):
            if case_id not in selected:
                continue
            row = {'id': case_id, 'status': 'failed'}
            report['scenarios'].append(row)
            try:
                require(not active_gui_processes(), 'Another GUI prevents this independent scenario')
                scenario(Path(args.application).resolve(), scenario_directory(output, row['id']), row, project,
                         gpu, clear_cycle=clear_cycle)
            except Exception as error:
                row.update(status='failed'); row.setdefault('error', str(error))
                continue
            if gpu and not clear_cycle and 'gpu_saved_new_process_reopen_and_actual_slice' in selected:
                reopened = {'id': 'gpu_saved_new_process_reopen_and_actual_slice', 'status': 'failed'}
                report['scenarios'].append(reopened)
                try:
                    reopen_scenario(Path(args.application).resolve(), scenario_directory(output, reopened['id']), reopened, row)
                except Exception as error:
                    reopened.update(status='failed'); reopened.setdefault('error', str(error))
        for case_id, target in NON_MMU_SCENARIOS.items():
            if case_id not in selected:
                continue
            row = {'id': case_id, 'status': 'failed'}
            report['scenarios'].append(row)
            try:
                require(not active_gui_processes(), 'Another GUI prevents this independent non-MMU scenario')
                non_mmu_scenario(Path(args.application).resolve(), scenario_directory(output, case_id),
                                 row, project, target)
            except Exception as error:
                row.update(status='failed'); row.setdefault('error', str(error))
    except Exception as error:
        report['error'] = str(error)
    finally:
        present = {row['id'] for row in report['scenarios']}
        for identifier in REQUIRED_SCENARIOS:
            if identifier not in present:
                report['scenarios'].append({'id': identifier, 'status': 'incomplete',
                                            'reason': ('Not selected in this focused diagnostic' if identifier not in selected
                                                       else 'Prerequisite scenario or GUI startup did not complete')})
        report['status'] = ('passed' if not report.get('error')
                            and all(row['status'] == 'passed' for row in report['scenarios']) else 'failed')
        report['required_scenarios'] = list(REQUIRED_SCENARIOS)
        report['audit'] = audit_gui_report(report, args.source_digest, sha256(Path(args.application)))
        if report['audit']['status'] != 'passed':
            report['status'] = 'failed'
        report['finished_utc'] = utc_now()
        write_json(output / 'gui-report.json', report)
    return 0 if report['status'] == 'passed' else 1


if __name__ == '__main__':
    sys.exit(main())
