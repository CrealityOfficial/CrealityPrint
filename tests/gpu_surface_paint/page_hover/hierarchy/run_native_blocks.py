"""Owned hidden-GL block window diagnostic; never launches the application GUI."""
from __future__ import annotations

import argparse
import ctypes
import math
import os
from pathlib import Path
import subprocess
import sys
import time

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[3]
VERIFY = HERE.parents[1] / 'verification'
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(VERIFY))
from native_resources import stage_resources
from gate_support import (active_gui_processes, gpu_exclusive, manifest_digest,
                          paint_environment, powershell_script, read_json,
                          run_logged, sha256, source_manifest, utc_now, write_json)

SCHEMA = 'gpu_fill_native_window_v1'
FACETS = 8461756
ASSET_SHA = '3393bf8896dce45551634a3e63a2d16e88e1a3ee05567a3856054145e3c2af5e'
DEFAULT_PROJECT = Path(r'D:\tmp2\test-gpu-paint-3mf\test-840M-model-large-area-paint-new-save-8.3mf')
SHADERS = ('canonical.cs', 'block_source.cs', 'block_build.cs', 'block_pack.cs')
CLOSED_NATIVE_ARTIFACTS = ('native.stdout.log', 'native.stderr.log', 'paint.profile.log',
                           'process-memory.jsonl', 'metrics.json', 'native-window.json')


def require(value, message):
    if not value:
        raise RuntimeError(message)


def remaining(deadline, *, now=None):
    value = deadline - (time.monotonic() if now is None else now)
    require(value > 0, '600-second overall native deadline exceeded')
    return value


def parse_args(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, required=True)
    parser.add_argument('--project', type=Path, default=DEFAULT_PROJECT)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--budget-mib', type=int, choices=(32, 64, 128), default=32)
    parser.add_argument('--block-roots', type=int, choices=(256, 1024, 4096), default=256)
    parser.add_argument('--root-begin', type=int, default=0)
    parser.add_argument('--root-count', type=int, default=256)
    parser.add_argument('--max-blocks', type=int, default=64)
    parser.add_argument('--deadline-ms', type=int, default=30000)
    parser.add_argument('--diagnostics', action='store_true')
    parser.add_argument('--retain-valid', action='store_true')
    parser.add_argument('--final-ranges', type=Path)
    parser.add_argument('--fail-export-once', action='store_true', help='test-only real artifact-open rejection')
    args = parser.parse_args(argv)
    if not (0 <= args.root_begin < FACETS and 0 < args.root_count <= FACETS-args.root_begin):
        parser.error('root window must be nonempty and within the original 8461756 facets')
    if not (1 <= args.max_blocks <= 64 and 1 <= args.deadline_ms <= 30000):
        parser.error('max-blocks must be 1..64 and deadline-ms must be 1..30000')
    if args.retain_valid and not args.diagnostics:
        parser.error('--retain-valid requires --diagnostics')
    if args.final_ranges is not None and not (args.diagnostics and args.retain_valid):
        parser.error('--final-ranges requires --diagnostics and --retain-valid')
    if args.fail_export_once and not args.diagnostics:
        parser.error('--fail-export-once requires --diagnostics')
    return args


def integer(value, minimum=0):
    return type(value) is int and value >= minimum


def finite(value):
    return type(value) in (int, float) and math.isfinite(value) and value >= 0


def load_final_ranges(path, begin, count, block_roots):
    ranges = read_json(path)
    require(isinstance(ranges, list) and 0 < len(ranges) <= 64, 'final partition must contain 1..64 ranges')
    cursor, end = begin, begin+count
    for item in ranges:
        require(isinstance(item, list) and len(item) == 2 and integer(item[0]) and integer(item[1], 1) and
                item[0] == cursor and item[1] <= block_roots and item[1] <= end-cursor,
                'final partition differs from exact bounded coverage')
        cursor += item[1]
    require(cursor == end, 'final partition does not cover the requested window')
    return ranges


def closed_native_artifacts(output):
    # Outer Job/launcher logs can still change after this worker exits.
    result = {str(output/name): sha256(output/name) for name in CLOSED_NATIVE_ARTIFACTS
              if (output/name).is_file()}
    artifacts = output/'artifacts'
    if artifacts.is_dir():
        for path in artifacts.iterdir():
            require(path.is_file() and not path.is_symlink() and path.resolve().parent == artifacts.resolve(),
                    'diagnostic artifact escaped its isolated directory')
            result[str(path)] = sha256(path)
    return result


def validate_native(data, config, pid):
    require(data.get('schema') == SCHEMA and type(data.get('native_pid')) is int and data['native_pid'] == pid,
            'native schema/PID differs from the owned process')
    require(data.get('native_error', '') == '' and data.get('native_state', 'block_scan_finished') == 'block_scan_finished',
            'native diagnostic rejected: '+str(data.get('native_error', data.get('native_state'))))
    require(data.get('gui_started') is False and data.get('hidden_context') is True,
            'native probe did not use the hidden context without a GUI')
    require(data.get('source_facets') == FACETS and type(data.get('source_facets')) is int and
            type(data.get('annotation_token')) is int and data.get('annotation_token') == 15439889346104766820 and
            data.get('annotation_unchanged') is True,
            'original geometry or painted annotation differs')
    require(data.get('neighbor_input') == 'borrowed_production_facet_topology' and
            data.get('source_origin') == 'StoreProjection', 'native source was substituted')
    arm, window, retirement = data['arm_source'], data['block_window'], data['retirement']
    source = window['source']
    require(arm.get('identity') and all(integer(value) for value in arm['identity']) and
            integer(arm.get('borrowed_gpu_bytes'), 1) and
            source.get('identity') == arm['identity'] and source.get('borrowed_gpu_bytes') == arm['borrowed_gpu_bytes'],
            'borrowed production source changed during the native window')
    require(source.get('cpu_selector_prepared') is False and source.get('cpu_leaf_graph_prepared') is False,
            'native scan prepared an unbounded CPU selector or leaf graph')
    for name in ('block_roots', 'max_blocks', 'deadline_ms'):
        require(type(window.get(name)) is int and window[name] == config[name], 'native window differs: '+name)
    begin, end = config['root_begin'], config['root_begin']+config['root_count']
    require(type(window.get('source_root_begin')) is int and type(window.get('source_root_end')) is int and
            window.get('source_root_begin') == begin and window.get('source_root_end') == end and
            integer(window.get('next_source_root')) and begin <= window['next_source_root'] <= end and
            integer(window.get('processed_source_roots')) and
            window['processed_source_roots'] == window['next_source_root']-begin, 'native root progress is inconsistent')
    require(type(window.get('complete_range')) is bool and type(window.get('complete_scan')) is bool and
            window['complete_range'] == (window['next_source_root'] == end) and
            window['complete_scan'] == (begin == 0 and end == FACETS and window['complete_range']),
            'partial native window was presented as a complete scan')
    reason = window.get('stop_reason')
    require((window['complete_range'] and reason == '') or
            (not window['complete_range'] and reason in ('bounded scan deadline', 'bounded block count')),
            'native construction failed or stopped outside the bounded diagnostic policy')
    require(type(window.get('budget_bytes')) is int and window.get('budget_bytes') == config['budget_mib']*1024*1024 and
            integer(window.get('owned_live_bytes')) and integer(window.get('owned_peak_bytes')) and
            window['owned_live_bytes'] <= window['owned_peak_bytes'] <= window['budget_bytes'],
            'native allocation budget or ownership differs')
    require(integer(window.get('blocks'), 1) and window['processed_source_roots'] > 0 and
            window['blocks'] <= config['max_blocks'] and
            all(finite(window.get(name)) for name in ('scan_wall_ms', 'native_gpu_interval_ms')) and
            finite(source.get('cpu_source_prepare_ms')) and window.get('outline_generated') is False and
            window.get('acceptance_complete') is False, 'native counters, timing or diagnostic scope is invalid')
    require(type(retirement.get('pending_batches')) is int and retirement['pending_batches'] == 0 and
            integer(retirement.get('collected_bytes')) and retirement['collected_bytes'] >= window['owned_live_bytes'] and
            integer(retirement.get('deleted_buffers')) and
            (window['owned_live_bytes'] == 0 or retirement['deleted_buffers'] > 0), 'native scratch was not safely retired')
    return 'recorded_complete_window_diagnostic' if window['complete_range'] else 'recorded_partial_window_diagnostic'


def runtime_environment(build, profile=None):
    env, _ = paint_environment()
    paths = [build/'src/Release', build/'tests/gpu_surface_paint/Release'] + [Path(value)/'bin' for value in _prefixes(build)]
    env['PATH'] = os.pathsep.join(str(path) for path in paths) + os.pathsep + env.get('PATH', '')
    env['CREALITY_PAINT_PROFILE_FILE'] = str(profile or Path(os.devnull))
    return env


def bookend(freeze):
    changed = [path for path, digest in freeze['bindings'].items() if not Path(path).is_file() or sha256(path) != digest]
    require(not changed, 'frozen inputs changed: '+', '.join(changed[:8]))
    require(source_manifest(ROOT) == freeze['source_files'], 'source files changed during the diagnostic')


def in_owned_job():
    require(os.name == 'nt', 'native diagnostic requires Windows')
    api = ctypes.WinDLL('kernel32', use_last_error=True)
    api.GetCurrentProcess.restype = ctypes.c_void_p
    api.IsProcessInJob.argtypes = (ctypes.c_void_p, ctypes.c_void_p, ctypes.POINTER(ctypes.c_int))
    api.IsProcessInJob.restype = ctypes.c_int
    value = ctypes.c_int()
    require(api.IsProcessInJob(api.GetCurrentProcess(), None, ctypes.byref(value)) and value.value,
            'worker must inherit the existing owned Windows Job before native creation')


def run_worker(freeze_path):
    in_owned_job()
    freeze = read_json(freeze_path)
    output = Path(freeze['output'])
    report = dict(schema=SCHEMA, status='failed_native_window_diagnostic', acceptance_complete=False,
                  gui_tested=False, started_utc=utc_now(), native_command=freeze['native_command'])
    process = sampler = None
    try:
        with gpu_exclusive():
            require(not active_gui_processes(), 'existing GUI; no process was terminated')
            remaining(freeze['deadline_monotonic_s'])
            bookend(freeze)
            from large_height_gate import ProcessSampler
            with (output/'native.stdout.log').open('xb') as stdout, (output/'native.stderr.log').open('xb') as stderr:
                process = subprocess.Popen(freeze['native_command'], cwd=ROOT,
                    env=runtime_environment(Path(freeze['build']), output/'paint.profile.log'), stdout=stdout, stderr=stderr,
                    creationflags=subprocess.CREATE_NO_WINDOW)
                report['native_pid'] = process.pid
                sampler = ProcessSampler(process, output/'process-memory.jsonl')
                sampler.start()
                report['native_exit_code'] = process.wait(timeout=remaining(freeze['deadline_monotonic_s']))
                report['natural_native_exit'] = report['native_exit_code'] == 0
                report['process_safety'] = sampler.close(); sampler = None
            safety = report['process_safety']
            require(report['native_exit_code'] == 0 and not safety['memory_guard_failure'] and
                    not safety['query_errors'] and not safety['sampler_errors'] and safety['samples'] > 0,
                    'owned native process failed or memory safety evidence is incomplete')
            metrics = read_json(output/'metrics.json')
            require(metrics.get('passed') is True and metrics.get('cases') and
                    all(case.get('passed') is True for case in metrics['cases']), 'production native metrics failed')
            data = read_json(output/'native-window.json')
            report['native_window'] = data
            report['status'] = validate_native(data, freeze['config'], process.pid)
            remaining(freeze['deadline_monotonic_s'])
    except (OSError, ValueError, KeyError, TypeError, RuntimeError, subprocess.TimeoutExpired) as error:
        report.update(status='failed_native_window_diagnostic', error=str(error))
    finally:
        if process is not None and process.poll() is None:
            process.terminate()
            try: process.wait(timeout=5)
            except subprocess.TimeoutExpired: process.kill(); process.wait(timeout=5)
            report['natural_native_exit'] = False
        if sampler is not None:
            try: report['process_safety'] = sampler.close()
            except (OSError, RuntimeError) as error: report['sampling_error'] = str(error)
        try:
            bookend(freeze)
            report['inputs_unchanged'] = True
        except (OSError, RuntimeError) as error:
            report.update(status='failed_native_window_diagnostic', inputs_unchanged=False, input_error=str(error))
        report['finished_utc'] = utc_now()
        report['artifact_hashes'] = closed_native_artifacts(output)
        write_json(output/'worker-report.json', report)
    return 0 if report['status'].startswith('recorded_') and not report.get('error') else 1


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    if len(argv) == 2 and argv[0] == '--worker':
        return run_worker(Path(argv[1]).resolve())
    args = parse_args(argv)
    build, project, output = args.build_dir.resolve(), args.project.resolve(), args.output.resolve()
    require(output.is_relative_to(ROOT/'out') and output != ROOT/'out' and not output.exists(),
            'output must be a fresh directory within workspace out')
    executable = build/'tests/gpu_surface_paint/Release/gpu_paint_imported_scene_display_probe.exe'
    require(executable.is_file(), 'build gpu_paint_imported_scene_display_probe first')
    require(project.is_file() and project.stat().st_size == 163589588 and sha256(project) == ASSET_SHA,
            'original painted 3MF is missing or its pinned bytes differ')
    output.mkdir(parents=True)
    staged = output/'shaders'; staged.mkdir()
    for name in SHADERS:
        temporary = staged/(name+'.plaintext-fixture')
        temporary.write_bytes((HERE/name).read_bytes()); temporary.replace(staged/name)
        require(sha256(staged/name) == sha256(HERE/name), 'staged shader differs: '+name)
    config = dict(schema=SCHEMA, shader_directory=str(staged), budget_mib=args.budget_mib,
                  block_roots=args.block_roots, root_begin=args.root_begin, root_count=args.root_count,
                  max_blocks=args.max_blocks, deadline_ms=args.deadline_ms, output=str(output/'native-window.json'))
    if args.diagnostics:
        artifacts = output/'artifacts'; artifacts.mkdir()
        ranges = load_final_ranges(args.final_ranges, args.root_begin, args.root_count, args.block_roots) if args.final_ranges else []
        config['diagnostics'] = dict(retain_valid=args.retain_valid, artifact_directory=str(artifacts), final_ranges=ranges)
        if args.fail_export_once:
            config['diagnostics']['fail_export_once'] = True
    config_path = output/'config.json'; write_json(config_path, config)
    app_data = output/'app-data'; app_data.mkdir()
    resources = output/'shader-resources'
    resource_bindings = stage_resources(ROOT/'resources', resources)
    native_command = [str(executable), str(resources), str(app_data), str(project),
                      str(output/'metrics.json'), '--block-window', str(config_path)]
    sources = source_manifest(ROOT)
    paths = [executable, project, config_path, *staged.iterdir()]
    if args.final_ranges is not None:
        paths.append(args.final_ranges.resolve())
    env = runtime_environment(build, output/'launcher.profile.log')
    for path in [build/'src/Release', executable.parent] + [Path(value)/'bin' for value in _prefixes(build)]:
        if path.is_dir(): paths += list(path.glob('*.dll'))
    bindings = {str(ROOT/name): digest for name, digest in sources.items()}
    bindings.update({str(path.resolve()): sha256(path) for path in paths})
    bindings.update(resource_bindings)
    freeze_path, job_path = output/'execution-freeze.json', output/'owned-job.json'
    command = [sys.executable, str(Path(__file__).resolve()), '--worker', str(freeze_path)]
    job = dict(schema='obs27_owned_gui_job_v1', command=command, cwd=str(ROOT), timeout_ms=600000, sample_ms=50,
               stdout=str(output/'owned.stdout.log'), stderr=str(output/'owned.stderr.log'), result=str(output/'owned-job-result.json'))
    write_json(job_path, job)
    bindings[str(job_path)] = sha256(job_path)
    freeze = dict(schema=SCHEMA, build=str(build), output=str(output), source_files=sources, bindings=bindings,
                  source_manifest_sha256=manifest_digest(sources), native_command=native_command, config=config,
                  deadline_monotonic_s=time.monotonic()+600)
    write_json(freeze_path, freeze)
    report = dict(schema=SCHEMA, status='failed_native_window_diagnostic', acceptance_complete=False, gui_tested=False,
                  source_manifest_sha256=freeze['source_manifest_sha256'], executable_sha256=sha256(executable),
                  asset_sha256=ASSET_SHA, native_command=native_command, config=config)
    try:
        report['execution'] = run_logged(powershell_script(VERIFY/'run_owned_gui.ps1', ['-ManifestPath', job_path]),
            ROOT, env, output, 'owned-launcher', timeout=remaining(freeze['deadline_monotonic_s']))
        actual_job = read_json(job['result']); report['owned_job'] = actual_job
        worker = read_json(output/'worker-report.json')
        report['worker_report'] = str(output/'worker-report.json')
        if worker.get('error'):
            report['worker_error'] = worker['error']
        require(report['execution']['exit_code'] == 0 and report['execution']['timed_out'] is False and
                actual_job.get('exit_code') == 0 and
                actual_job.get('schema') == 'obs27_owned_gui_job_result_v1' and actual_job.get('cwd') == str(ROOT) and
                actual_job.get('timed_out') is False and actual_job.get('command') == command and
                type(actual_job.get('timeout_ms')) is int and actual_job.get('timeout_ms') == 600000 and
                integer(actual_job.get('memory_samples'), 1) and
                actual_job.get('ownership') == 'existing NativeRunner suspended child assigned to KILL_ON_JOB_CLOSE Job before resume',
                'actual owned Job did not complete the bounded native driver')
        require(worker.get('natural_native_exit') is True and worker.get('inputs_unchanged') is True and not worker.get('error'),
                'worker lacks natural native exit or unchanged input evidence')
        for path, digest in worker['artifact_hashes'].items():
            require(sha256(path) == digest, 'worker evidence changed: '+path)
        report['status'] = validate_native(read_json(output/'native-window.json'), config, worker['native_pid'])
        report['worker_report'] = str(output/'worker-report.json')
        bookend(freeze)
    except (OSError, ValueError, KeyError, TypeError, RuntimeError) as error:
        report.update(status='failed_native_window_diagnostic', error=str(error))
    finally:
        report['artifact_hashes'] = {str(path): sha256(path) for path in output.iterdir() if path.is_file()}
        write_json(output/'report.json', report)
    print(report['status']+' '+str(output/'report.json'))
    return 0 if report['status'].startswith('recorded_') and not report.get('error') else 1


def _prefixes(build):
    cache = build/'CMakeCache.txt'
    if cache.is_file():
        for line in cache.read_text(encoding='utf-8-sig').splitlines():
            if line.startswith('CMAKE_PREFIX_PATH:'):
                return [value for value in line.partition('=')[2].split(';') if value]
    return []


if __name__ == '__main__':
    raise SystemExit(main())
