"""Launch an opt-in persistent Page session and leave it for physical manual input.

The helper keeps its one legacy protocol connection until the user closes the
window. It does not isolate input, poll state after handover, or close the app.
"""
from __future__ import annotations

import argparse
import collections
import hashlib
import json
from pathlib import Path
import re
import shutil
import socket
import subprocess
import time
import traceback

import cpu_page_lifecycle_gui as lifecycle_driver
from gui_gate import Application, Protocol, require, seed_profile
from gate_support import (gpu_exclusive, manifest_digest, paint_environment, sha256,
                          source_manifest, utc_now, write_json)
from run_native_component import verify_gui_policy

HERE, ROOT = lifecycle_driver.HERE, lifecycle_driver.ROOT


def start_manual_application(executable, directory, report, checkpoint):
    # Application.__init__ enables replay isolation permanently. Reuse its
    # protocol/actions while explicitly creating a non-isolated owned process.
    app = Application.__new__(Application)
    app.accepted_height_evidence = False
    app.directory, app.report = directory, report
    app.process = app.channel = None
    app.output = app.error = app.transcript = None
    app.closing = False
    directory.mkdir()
    build = executable.parents[2]
    version = '7.3'
    cache = build/'CMakeCache.txt'
    if cache.is_file():
        for line in cache.read_text(encoding='utf-8').splitlines():
            if line.startswith('CREALITYPRINT_DATA_VERSION:'):
                version = line.split('=', 1)[1]
    generated = build/'src/libslic3r/libslic3r_version.h'
    if generated.is_file() and re.search(r'#define\s+project_version_extra\s+"[^"]*alpha',
                                        generated.read_text(encoding='utf-8').lower()):
        version += ' Alpha'
    profile = directory/'data/Creality Print'/version
    report['seed_manifest'] = seed_profile(profile)
    # Localize only this freshly seeded profile; installed settings are untouched.
    config_path = profile/'Creality.conf'
    config = json.JSONDecoder().raw_decode(config_path.read_text(encoding='utf-8'))[0]
    config['app']['language'] = 'zh_CN'
    text = json.dumps(config, indent=4, ensure_ascii=False)
    config_path.write_bytes((text+'\n# MD5 checksum '+hashlib.md5(text.encode()).hexdigest().upper()+'\n').encode())
    environment, _ = paint_environment()
    environment['CREALITY_PAINT_PROFILE'] = '1'
    environment['CREALITY_PAINT_PROFILE_FILE'] = str(directory/'paint.profile.log')
    app.output = (directory/'application.stdout.log').open('xb')
    app.error = (directory/'application.stderr.log').open('xb')
    app.transcript = (directory/'protocol.jsonl').open('x', encoding='utf-8')
    command = [str(executable), 'test#157369', '--datadir', str(directory/'data')]
    app.process = subprocess.Popen(command, cwd=executable.parent, env=environment,
                                   stdout=app.output, stderr=app.error)
    app.decoder, app.sequence, app.pending = Protocol(), 0, collections.deque()
    report.update(native_pid=app.process.pid, command=command, artifact_directory=str(directory))
    checkpoint('starting_application', native_pid=app.process.pid)
    deadline = time.monotonic()+90
    try:
        while time.monotonic() < deadline:
            require(app.process.poll() is None, 'manual application exited during startup')
            try:
                app.channel = socket.create_connection(('127.0.0.1', 12345), .3)
                app.channel.settimeout(.3)
                break
            except OSError:
                time.sleep(.1)
        require(app.channel is not None, 'manual application test transport did not start')
        while time.monotonic() < deadline:
            if app.request('app_ready', {}, allow_error=True).get('code') == 0:
                break
            time.sleep(.1)
        else:
            raise RuntimeError('manual application did not complete startup')
        state = app.state()
        require(state.get('native_pid') == app.process.pid and state.get('test_mode') is True and
                state['ui']['input']['isolated'] is False, 'manual PID/input isolation differs')
    except Exception:
        # Return the owned handle even on startup failure so the caller can retain
        # the window; never replace this with Application.close().
        app.manual_startup_error = traceback.format_exc()
    return app


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--application', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    output, executable = args.output.resolve(), args.application.resolve()
    require(output.is_relative_to(ROOT/'out') and not output.exists(), 'fresh owned output required')
    original = lifecycle_driver.original.PROJECT
    require(sha256(original) == lifecycle_driver.original.ASSET_SHA, 'original painted model differs')
    output.mkdir(parents=True)
    project = output/'GPU-Page-hover-8461756-manual.3mf'
    shutil.copy2(original, project)
    shaders = output/'shaders'; shaders.mkdir()
    shutil.copy2(HERE/'resident_contour.vs', shaders/'resident_contour.vs')
    frozen = source_manifest(ROOT)
    write_json(output/'source_manifest.json', frozen)
    report = dict(schema='gpu_fill_cpu_page_lifecycle_manual_v1', status='preparing',
                  purpose='user-operated persistent CPU Page fill lifecycle experiment',
                  started_utc=utc_now(), automatic_close=False, ongoing_state_polling=False,
                  physical_mouse_isolated=False, acceptance_complete=False, performance_qualified=False,
                  source_sha256=manifest_digest(frozen),
                  executable_sha256=sha256(executable),
                  slicer_sha256=sha256(executable.with_name('CrealityPrint_Slicer.dll')),
                  original_project=str(original), project_copy=str(project), project_sha256=sha256(project),
                  manual_checks=['首次进入后切换填充并悬浮', '拖曳/填充来回切换',
                                 '退出涂抹工具后重新进入并悬浮', '新涂抹或擦除后重新悬浮',
                                 '填充点击、Undo/Redo', '边沿检测、Ctrl滚轮与Alt剖面交互'],
                  application={})

    def checkpoint(status, **values):
        report.update(status=status, updated_utc=utc_now(), **values)
        write_json(output/'session.json', report)
        print(status, flush=True)

    app = None
    with gpu_exclusive():
        report['desktop_before'] = verify_gui_policy(None)
        try:
            app = start_manual_application(executable, output/'app', report['application'], checkpoint)
            require(not getattr(app, 'manual_startup_error', None),
                    getattr(app, 'manual_startup_error', 'manual startup failed'))
            checkpoint('loading_original_model_copy')
            loaded = app.request('trigger_load_project2',
                                 dict(file=str(project), discard_preset_changes=True), timeout=240)
            require(loaded['payload']['status'] == 'loaded', 'manual project copy did not load')
            app.op('select_all')
            state = app.settled(paint=False, timeout=180)
            require(len(state['volumes']) == 1 and state['volumes'][0]['source_facets'] == 8461756 and
                    not state['volumes'][0]['annotation_empty'], 'loaded model/painting differs')
            # Persistent opt-in exists before the first paint-tool render.
            report['arm_before_entry'] = lifecycle_driver.arm(app, shaders)
            lifecycle_driver.lifecycle(report['arm_before_entry'], attached=True)
            checkpoint('preparing_paint_tool')
            entered = lifecycle_driver.enter_tool(app)
            lifecycle_driver.deferred_selectors(entered)
            armed = lifecycle_driver.hover_state(app)
            lifecycle_driver.lifecycle(armed, attached=True)
            report['handover_hover'] = armed
            require(entered['ui']['input']['isolated'] is False, 'physical mouse became isolated')
            write_json(output/'handover-state.json', entered)
            write_json(output/'handover-hover.json', armed)
            checkpoint('ready_for_manual_testing', handover_utc=utc_now())
        except Exception as error:
            checkpoint('manual_setup_error_window_retained', error=str(error), traceback=traceback.format_exc())
        # Keep the one protocol client alive. No post-handover commands, render
        # polling, replay isolation, timeout, auto-quit, or process termination.
        if app is not None and app.process is not None:
            code = app.process.wait()
            checkpoint('application_exited', exit_code=code)
            if app.channel is not None:
                app.channel.close()
            for handle in (app.output, app.error, app.transcript):
                if handle is not None:
                    handle.close()
    return 0 if report.get('handover_utc') and report.get('exit_code') == 0 else 1


if __name__ == '__main__':
    raise SystemExit(main())
