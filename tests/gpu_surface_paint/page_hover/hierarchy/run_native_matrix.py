"""Serial baseline/retain-valid diagnostics for four pinned source-root windows."""
from __future__ import annotations

import argparse
import copy
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import run_native_blocks as native
from packed_audit import audit_matrix, collect_mode

WINDOWS = (('ordinary', 0, 4096), ('overflow', 2689536, 2048),
           ('fragmented', 4469248, 1024), ('stop', 4509696, 1024))
MODES = ('baseline', 'retain_valid')
POLICY = dict(budget_mib=32, block_roots=256, max_blocks=64, deadline_ms=30000)
CPU_TIMINGS = ('identity', 'topology', 'upload', 'submit', 'fence_poll', 'readback', 'artifact_export')
GPU_TIMINGS = ('canonical', 'count', 'prefix', 'writeleaf', 'adjacency', 'forest', 'pack')
SCHEMA = 'gpu_fill_native_matrix_v1'


def validate_bindings(bindings):
    for name in ('source_manifest_sha256', 'executable_sha256', 'asset_sha256'):
        value = bindings.get(name)
        native.require(isinstance(value, str) and len(value) == 64 and
                       all(c in '0123456789abcdef' for c in value), 'invalid frozen binding: '+name)
    shaders = bindings.get('shader_sha256', {})
    native.require(set(shaders) == set(native.SHADERS) and all(isinstance(value, str) and
                   len(value) == 64 and all(c in '0123456789abcdef' for c in value)
                   for value in shaders.values()), 'missing or invalid frozen shader bindings')


def validate_attempt(record, begin, count):
    native.require(not record.get('load_error'),record.get('load_error','native evidence could not be loaded'))
    report, data = record['report'], record['native_window']
    native.require(record['mode'] in MODES, 'unknown diagnostic mode')
    native.require(report.get('acceptance_complete') is False and report.get('gui_tested') is False,
                   'window report claims acceptance or GUI coverage')
    native.require(not report.get('error'), report.get('error', 'native window failed'))
    config = report['config']
    for key, value in dict(POLICY, root_begin=begin, root_count=count).items():
        native.require(type(config.get(key)) is int and config[key] == value,
                       'matrix window or policy differs: '+key)
    validate_bindings(record['bindings'])
    for name in ('source_manifest_sha256', 'executable_sha256', 'asset_sha256'):
        native.require(report.get(name) == record['bindings'][name], 'report binding differs: '+name)
    status = native.validate_native(data, config, data['native_pid'])
    native.require(report.get('status') == status, 'native result differs from window report')
    diagnostics = data['block_window']['diagnostics']
    native.require(diagnostics.get('mode') == record['mode'], 'diagnostic mode differs')
    for kind, fields in (('cpu_ms', CPU_TIMINGS), ('gpu_interval_ms', GPU_TIMINGS)):
        native.require(all(native.finite(diagnostics.get(kind, {}).get(name)) for name in fields),
                       'missing or invalid split timing: '+kind)
    for kind in ('attempted', 'accepted', 'discarded', 'replayed'):
        native.require(all(native.integer(diagnostics.get(kind, {}).get(name))
                           for name in ('blocks', 'roots', 'leaves', 'edges')),
                       'missing or invalid repeated-work counters: '+kind)
    native.require(isinstance(diagnostics.get('ledger'), list), 'missing diagnostic attempt ledger')
    return status


def aggregate(records):
    """Normalize supplied evidence; native execution and independent audit stay separate."""
    result = dict(schema=SCHEMA, status='failed_native_matrix_diagnostic', acceptance_complete=False,
                  gui_tested=False, bindings=None, windows=[], comparisons=[], errors=[])
    groups = {name: [] for name, _, _ in WINDOWS}
    for record in records:
        if record.get('window') not in groups:
            result['errors'].append('unknown matrix window: '+str(record.get('window')))
        else:
            groups[record['window']].append(copy.deepcopy(record))
    partial = False
    for name, begin, count in WINDOWS:
        attempts = groups[name]
        row = dict(name=name, root_begin=begin, root_count=count, attempts=attempts)
        result['windows'].append(row)
        for mode in MODES:
            selected = [item for item in attempts if item.get('mode') == mode]
            if len(selected) != 1:
                result['errors'].append(name+'/'+mode+': expected exactly one attempt')
        for attempt in attempts:
            attempt['split_timing_available'] = False
            try:
                status = validate_attempt(attempt, begin, count)
                attempt['validated_status'] = status
                attempt['split_timing_available'] = True
                partial |= status == 'recorded_partial_window_diagnostic'
                if result['bindings'] is None:
                    result['bindings'] = copy.deepcopy(attempt['bindings'])
                native.require(attempt['bindings'] == result['bindings'], 'frozen inputs differ across matrix')
            except (KeyError, TypeError, ValueError, RuntimeError) as error:
                attempt['validated_status'] = 'failed_native_window_diagnostic'
                attempt['validation_error'] = str(error)
                result['errors'].append(name+'/'+str(attempt.get('mode'))+': '+str(error))
    audit = audit_matrix(records)
    result['independent_audit'] = audit
    if audit['status'] == 'failed_output_audit':
        result['errors'].append('independent packed-output audit failed')
    for name,_,_ in WINDOWS:
        proof = audit['windows'].get(name,{})
        candidate = next((item for item in groups[name] if item.get('mode') == 'retain_valid'),{})
        pinned = bool(candidate.get('report',{}).get('config',{}).get('diagnostics',{}).get('final_ranges'))
        comparison = dict(window=name,status='comparison_unavailable',
                          comparison_label='frozen_partition_control' if pinned else 'adaptive_retention',
                          reasons=proof.get('reasons',['independent packed-artifact same-work audit is required']))
        if proof.get('same_work') is True and not result['errors']:
            pair = {item['mode']:item for item in groups[name]}
            comparison.update(status='same_work_verified',
                timing_scope='native diagnostic scan including audit readback/export; not GUI latency or FPS',
                measurements={})
            for mode in MODES:
                window = pair[mode]['native_window']['block_window']
                diagnostics = window['diagnostics']
                comparison['measurements'][mode] = dict(scan_wall_ms=window['scan_wall_ms'],
                    native_gpu_interval_ms=window['native_gpu_interval_ms'],
                    **{key:copy.deepcopy(diagnostics[key]) for key in
                       ('cpu_ms','gpu_interval_ms','attempted','accepted','discarded','replayed')})
            baseline = comparison['measurements']['baseline']['scan_wall_ms']
            candidate = comparison['measurements']['retain_valid']['scan_wall_ms']
            if candidate > 0:
                comparison['native_scan_wall_ratio_baseline_over_retain_valid'] = baseline/candidate
            comparison['attempted_work_avoided'] = {
                key:comparison['measurements']['baseline']['attempted'][key]-
                    comparison['measurements']['retain_valid']['attempted'][key]
                for key in ('blocks','roots','leaves','edges')}
        result['comparisons'].append(comparison)
    if not result['errors']:
        result['status'] = ('recorded_partial_matrix_diagnostic' if partial else
                            'recorded_complete_matrix_diagnostic')
    return result


def current_bindings(build, project):
    executable = build/'tests/gpu_surface_paint/Release/gpu_paint_imported_scene_display_probe.exe'
    return dict(source_manifest_sha256=native.manifest_digest(native.source_manifest(native.ROOT)),
                executable_sha256=native.sha256(executable), asset_sha256=native.sha256(project),
                shader_sha256={name: native.sha256(HERE/name) for name in native.SHADERS})


def completed_baseline_partition(record):
    try:
        window = record['native_window']['block_window']
        if record['mode'] != 'baseline' or window['complete_range'] is not True:
            return None
        config = record['report']['config']
        validate_attempt(record,config['root_begin'],config['root_count'])
        checked = collect_mode(record)
        native.require(not checked['missing'] and checked['coverage'] ==
                       [config['root_begin'],config['root_begin']+config['root_count']] and
                       all(0 < count <= config['block_roots'] for _,count in checked['partition']),
                       'baseline artifacts do not prove the complete bounded partition')
        return checked['partition']
    except (OSError,KeyError,TypeError,ValueError,RuntimeError):
        return None


def candidate_arguments(baseline, output, name, *, pin_final_partition=False):
    arguments = ['--retain-valid']
    if pin_final_partition and baseline:
        partition = completed_baseline_partition(baseline)
        if partition is not None:
            path = Path(output)/(name+'-final-ranges.json')
            native.write_json(path,partition)
            arguments += ['--final-ranges',str(path)]
    return arguments


def read_attempt(output, name, mode, execution):
    record = dict(window=name,mode=mode,report_path=str(output/'report.json'),execution=execution,
                  report=dict(status='failed_native_window_diagnostic'))
    errors = []
    # Rejected runs can still contain completed rows and a retirement receipt.
    # Preserve those documents before deciding whether their evidence qualifies.
    for key, filename in (('report','report.json'), ('native_window','native-window.json')):
        try:
            record[key] = native.read_json(output/filename)
        except (OSError,KeyError,TypeError,ValueError,RuntimeError) as error:
            errors.append(str(error))
    try:
        freeze = native.read_json(output/'execution-freeze.json')
        report = record['report']
        bindings = {key: report[key] for key in ('source_manifest_sha256', 'executable_sha256', 'asset_sha256')}
        staged = Path(freeze['config']['shader_directory'])
        bindings['shader_sha256'] = {name: freeze['bindings'][str((staged/name).resolve())] for name in native.SHADERS}
        record['bindings'] = bindings
        native.bookend(freeze)
        for path, digest in report['artifact_hashes'].items():
            native.require(native.sha256(path) == digest, 'native evidence changed: '+path)
    except (OSError,KeyError,TypeError,ValueError,RuntimeError) as error:
        errors.append(str(error))
    if execution.get('exit_code') != 0 or execution.get('timed_out') is not False:
        errors.append('owned native runner failed or exceeded its deadline')
    if errors:
        record['load_error'] = '; '.join(errors)
    return record


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path)
    parser.add_argument('--project', type=Path, default=native.DEFAULT_PROJECT)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--pin-final-partition',action='store_true',
                        help='run an explicit frozen-partition control using audited complete baseline artifacts')
    parser.add_argument('--attempt', type=Path, action='append', default=[],
                        help='aggregate an existing attempt envelope without launching native work')
    args = parser.parse_args(argv)
    if not args.attempt and args.build_dir is None:
        parser.error('--build-dir is required for native execution')
    output = args.output.resolve()
    native.require(output.is_relative_to(native.ROOT/'out') and output != native.ROOT/'out' and not output.exists(),
                   'output must be a fresh directory within workspace out')
    output.mkdir(parents=True)
    records, errors = [], []
    started = native.utc_now()
    try:
        if args.attempt:
            records = [native.read_json(path) for path in args.attempt]
        else:
            build, project = args.build_dir.resolve(), args.project.resolve()
            frozen = current_bindings(build, project)
            native.write_json(output/'matrix-freeze.json', frozen)
            env, _ = native.paint_environment()
            stop = False
            for mode in MODES:
                for name, begin, count in WINDOWS:
                    native.require(current_bindings(build, project) == frozen, 'matrix frozen inputs changed')
                    target = output/(name+'-'+mode)
                    command = [sys.executable, '-X', 'utf8', str(HERE/'run_native_blocks.py'),
                        '--build-dir', str(build), '--project', str(project), '--output', str(target),
                        '--root-begin', str(begin), '--root-count', str(count), '--diagnostics']
                    for key, value in POLICY.items():
                        command += ['--'+key.replace('_', '-'), str(value)]
                    if mode == 'retain_valid':
                        baseline = next((item for item in records if item.get('window') == name and
                                         item.get('mode') == 'baseline'),None)
                        command += candidate_arguments(baseline,output,name,
                                                       pin_final_partition=args.pin_final_partition)
                    execution = native.run_logged(command, native.ROOT, env, output, name+'-'+mode, timeout=660)
                    record = read_attempt(target,name,mode,execution)
                    if not record.get('load_error') and record.get('bindings') != frozen:
                        record['load_error'] = 'native attempt differs from matrix freeze'
                    records.append(record)
                    native.write_json(output/'attempts.json', records)
                    # The native driver's Job owns its family and its 600s cap.
                    # If its launcher outlives that bound, launch no further GPU work.
                    if execution['timed_out']:
                        errors.append('owned native launcher exceeded its deadline; matrix stopped')
                        stop = True
                        break
                if stop:
                    break
            native.require(current_bindings(build, project) == frozen, 'matrix frozen inputs changed')
    except (OSError, KeyError, TypeError, ValueError, RuntimeError) as error:
        errors.append(str(error))
    report = aggregate(records)
    report.update(started_utc=started, finished_utc=native.utc_now(), execution_errors=errors)
    report['parameters'] = dict(pin_final_partition=args.pin_final_partition)
    if errors:
        report['status'] = 'failed_native_matrix_diagnostic'
    native.write_json(output/'report.json', report)
    print(report['status']+' '+str(output/'report.json'))
    return 0 if report['status'].startswith('recorded_') else 1


if __name__ == '__main__':
    raise SystemExit(main())
