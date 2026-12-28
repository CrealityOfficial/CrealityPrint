"""Owned native same-color component diagnostic and independent full comparison."""
from __future__ import annotations

import argparse
import ctypes
from datetime import datetime, timedelta
from itertools import zip_longest
import json
import math
from pathlib import Path
import struct
import subprocess
import sys
import time

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parent))
import run_native_blocks as native

SCHEMA = 'gpu_fill_native_component_v1'
SEED = [1141818, 0, 0, 0]
TOKEN = 15439889346104766820
SHADERS = ('canonical.cs', 'block_source.cs', 'block_build.cs', 'block_pack.cs', 'component_labels.cs', 'component_claim.cs',
           'component_port_pack.cs', 'component_cache_probe.cs', 'component_contacts.cs')
COMPLETE_GROUP_SHADERS = ('complete_group_census.cs', 'complete_group_pack.cs', 'complete_group_replay.cs')
CPU_SPARSE_SHADERS = ('resident_contour.vs',)
FIELDS = {'schema', 'shader_directory', 'output', 'artifact_directory', 'budget_mib',
          'deadline_ms', 'seed', 'material', 'mode', 'clip'}
require = native.require


class GuiPolicyError(RuntimeError):
    def __init__(self, message, observation):
        super().__init__(message)
        self.observation = observation


def diagnostic_qualification(nonexclusive):
    result = dict(nonexclusive_diagnostic=bool(nonexclusive), performance_qualified=False,
                  acceptance_complete=False, gui_tested=False)
    if nonexclusive: result['cold_target_met'] = None
    return result


def read_process_metadata(pid):
    """Read identity only; no handle capable of terminating the external process is opened."""
    require(type(pid) is int and 0 < pid <= 0xffffffff, 'coexisting PID must be explicitly specified and positive')
    script = ("$ErrorActionPreference='Stop'; $coexistProcess=Get-Process -Id "+str(pid)+" -ErrorAction Stop; "
              "[pscustomobject]@{Id=$coexistProcess.Id;Name=$coexistProcess.ProcessName;Path=$coexistProcess.Path;"
              "CreationTimeUtc=$coexistProcess.StartTime.ToUniversalTime().ToString('o')} | ConvertTo-Json -Compress")
    queried = subprocess.run(['powershell.exe', '-NoLogo', '-NoProfile', '-Command', script],
                             capture_output=True, text=True, timeout=10)
    require(queried.returncode == 0, 'coexisting process metadata unavailable: '+queried.stderr.strip())
    raw = json.loads(queried.stdout)
    require(isinstance(raw, dict) and type(raw.get('Id')) is int and raw['Id'] == pid and
            isinstance(raw.get('Name'), str) and raw['Name'].casefold() == 'crealityprint' and isinstance(raw.get('Path'), str) and
            isinstance(raw.get('CreationTimeUtc'), str), 'coexisting process identity differs')
    executable = Path(raw['Path'])
    require(executable.is_absolute() and executable.is_file() and executable.name.casefold() == 'crealityprint.exe',
            'coexisting executable must be an absolute existing CrealityPrint.exe')
    created = raw['CreationTimeUtc']
    require(datetime.fromisoformat(created.replace('Z', '+00:00')).utcoffset() == timedelta(0),
            'coexisting process creation time must be UTC')
    return dict(pid=pid, process_name=raw['Name'], executable=str(executable.resolve()),
                executable_sha256=native.sha256(executable), creation_time_utc=created)


def verify_gui_policy(frozen):
    observation = dict(gui_processes=None, observed_utc=native.utc_now(), external_instance=None)
    try:
        guis = native.active_gui_processes()
        observation['gui_processes'] = guis
        if frozen is None:
            require(not guis, 'existing GUI; no process was terminated')
            return observation
        require(type(frozen.get('pid')) is int and 0 < frozen['pid'] <= 0xffffffff and
                len(guis) == 1 and type(guis[0].get('Id')) is int and
                guis[0]['Id'] == frozen['pid'] and isinstance(guis[0].get('Path'), str) and
                str(Path(guis[0]['Path']).resolve()).casefold() == frozen['executable'].casefold(),
                'unexpected GUI or missing/stale authorized coexisting instance')
        current = read_process_metadata(frozen['pid'])
        observation['external_instance'] = current
        require(current == frozen, 'coexisting process changed identity or PID was reused')
        return observation
    except (OSError, ValueError, KeyError, TypeError, RuntimeError, subprocess.TimeoutExpired) as error:
        observation['error'] = str(error)
        raise GuiPolicyError(str(error), observation) from error


def owned_worker_command(freeze_path):
    # Registered ownership preflight requires executable and driver in slots0/1.
    return [sys.executable, str(Path(__file__).resolve()), '--worker', str(freeze_path)]


def reference_admission(available_bytes=None):
    if available_bytes is None:
        class MemoryStatus(ctypes.Structure):
            _fields_ = [('length', ctypes.c_uint32), ('load', ctypes.c_uint32)]+[
                (name, ctypes.c_uint64) for name in ('total_phys', 'avail_phys', 'total_page', 'avail_page',
                                                    'total_virtual', 'avail_virtual', 'avail_extended')]
        status = MemoryStatus(); status.length = ctypes.sizeof(status)
        query = ctypes.WinDLL('kernel32', use_last_error=True).GlobalMemoryStatusEx
        query.argtypes = [ctypes.POINTER(MemoryStatus)]; query.restype = ctypes.c_int
        require(query(ctypes.byref(status)), 'cannot query live reference memory headroom')
        available_bytes = int(status.avail_phys)
    required = (512+64)*1024*1024
    require(type(available_bytes) is int and available_bytes >= required,
            'insufficient physical headroom for512MiB reference plus64MiB safety')
    return dict(available_physical_bytes=available_bytes, required_bytes=required, observed_utc=native.utc_now())


def preserve_worker_evidence(report, output):
    worker_path = output/'worker-report.json'
    worker = native.read_json(worker_path) if worker_path.is_file() else {}
    if worker:
        report['worker_evidence'] = worker
        report['worker_report'] = str(worker_path)
        if worker.get('error'): report['worker_error'] = worker['error']
    data = output/'native-component.json'
    if data.is_file(): report['native_component'] = native.read_json(data)
    reference = output/'reference'/'report.json'
    if reference.is_file(): report['reference'] = native.read_json(reference)
    return worker


def parse_args(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, required=True)
    parser.add_argument('--project', type=Path, default=native.DEFAULT_PROJECT)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--engine', choices=('component', 'complete-groups', 'cpu-sparse'), default='component')
    parser.add_argument('--stat-readback-mode', choices=('per_task', 'task_mask'))
    parser.add_argument('--budget-mib', type=int, choices=(32, 64, 128), default=32)
    parser.add_argument('--host-budget-mib', type=int, choices=(128,))
    parser.add_argument('--deadline-ms', type=int, default=60000)
    parser.add_argument('--coexist-with-pid', type=int,
                        help='explicit nonexclusive diagnostic beside the frozen authorized CrealityPrint instance')
    args = parser.parse_args(argv)
    if args.stat_readback_mode is not None and args.engine != 'complete-groups':
        parser.error('stat-readback-mode requires complete-groups')
    if args.engine in ('component', 'cpu-sparse') and args.budget_mib != 32:
        parser.error(args.engine+' engine requires 32 MiB')
    if args.engine == 'cpu-sparse':
        args.host_budget_mib = 128 if args.host_budget_mib is None else args.host_budget_mib
    elif args.host_budget_mib is not None:
        parser.error('host-budget-mib requires cpu-sparse')
    if not 1 <= args.deadline_ms <= 60000:
        parser.error('deadline-ms must be1..60000')
    if args.coexist_with_pid is not None and not 0 < args.coexist_with_pid <= 0xffffffff:
        parser.error('coexist-with-pid must be a single positive process ID')
    return args


def validate_config(config, *, engine='component'):
    require(engine in ('component', 'complete-groups', 'cpu-sparse'), 'unsupported component engine')
    fields = FIELDS | ({'host_budget_mib'} if engine == 'cpu-sparse' else set())
    optional = {'stat_readback_mode'} if engine == 'complete-groups' else set()
    require(isinstance(config, dict) and fields <= set(config) <= fields | optional and config['schema'] == SCHEMA,
            'native component config fields/schema')
    if engine == 'cpu-sparse':
        require(type(config['host_budget_mib']) is int and config['host_budget_mib'] == 128,
                'CPU sparse host budget must be128MiB')
    require(config.get('stat_readback_mode', 'per_task') in ('per_task', 'task_mask'),
            'unsupported statistics readback mode')
    require(type(config['budget_mib']) is int and config['budget_mib'] in ((32, 64, 128) if engine == 'complete-groups' else (32,)) and
            type(config['deadline_ms']) is int and 1 <= config['deadline_ms'] <= 60000 and
            type(config['material']) is int and config['material'] == 4 and
            config['seed'] == SEED and all(type(v) is int for v in config['seed']) and
            config['mode'] == 'same_color' and config['clip'] == 'inactive', 'unsupported component request')
    shader, output, artifacts = (Path(config[key]) for key in ('shader_directory', 'output', 'artifact_directory'))
    require(shader.is_absolute() and output.is_absolute() and artifacts.is_absolute() and
            output.name == 'native-component.json' and output.parent.is_dir() and not output.exists() and
            artifacts.is_dir() and not artifacts.is_symlink() and not any(artifacts.iterdir()) and
            artifacts.resolve() == output.parent.resolve()/'artifacts' and
            all((shader/name).is_file() for name in shader_names(engine)), 'native component needs fresh isolated paths/shaders')
    return config


def shader_names(engine):
    return CPU_SPARSE_SHADERS if engine == 'cpu-sparse' else SHADERS + (COMPLETE_GROUP_SHADERS if engine == 'complete-groups' else ())


def validate_cpu_sparse(component, config):
    require(type(config.get('host_budget_mib')) is int and config['host_budget_mib'] == 128 and
            'stat_readback_mode' not in config and 'stat_readback_mode' not in component,
            'CPU sparse host budget/statistics mode differs')
    require(type(config.get('deadline_ms')) is int and 1 <= config['deadline_ms'] <= 60000 and
            type(config.get('material')) is int and config['material'] == 4 and
            isinstance(config.get('seed'), list) and config['seed'] == SEED and
            all(type(value) is int for value in config['seed']) and
            config.get('mode') == 'same_color' and config.get('clip') == 'inactive',
            'CPU sparse fixed config request differs')
    require(component.get('engine') == 'cpu_sparse' and component.get('cpu_selector_prepared') is False and
            component.get('cpu_full_leaf_graph_prepared') is False and component.get('cpu_sparse_traversal') is True and
            component.get('gui_outline_tested') is False and
            not ({'canonical_dispatches', 'fine_builds'} & set(component)), 'CPU sparse engine/evidence differs')
    require(type(component.get('material')) is int and component['material'] == 4 and
            isinstance(component.get('seed'), list) and component['seed'] == SEED and
            all(type(value) is int for value in component['seed']) and
            component.get('mode') == 'same_color' and component.get('clip') == 'inactive',
            'CPU sparse fixed request differs')
    require(type(component.get('host_limit_bytes')) is int and component['host_limit_bytes'] == 128*1024*1024 and
            native.integer(component.get('host_live_bytes')) and native.integer(component.get('host_peak_bytes')) and
            component['host_live_bytes'] <= component['host_peak_bytes'] <= component['host_limit_bytes'] and
            component.get('host_scope_valid') is True, 'CPU sparse host ownership evidence differs')
    require(native.finite(component.get('cold_ready_ms')) and component['cold_ready_ms'] == component.get('query_wall_ms') and
            type(component.get('draw_ready')) is bool and component['draw_ready'] == component.get('complete') and
            native.integer(component.get('contour_count')) and type(component.get('contour_payload_verified')) is bool,
            'CPU sparse ready endpoint/contour evidence differs')
    profile = component.get('cost_profile')
    require(isinstance(profile, dict) and profile.get('schema') == 'gpu_fill_cpu_sparse_cost_v1',
            'CPU sparse cost profile missing or schema differs')
    stages, residual = profile.get('stage_wall_ms'), profile.get('unattributed_wall_ms')
    require(isinstance(stages, dict) and set(stages) == {'source_prepare', 'traversal', 'contour_upload'} and
            all(native.finite(value) for value in stages.values()) and native.finite(residual) and
            abs(sum(stages.values())+residual-component['cold_ready_ms']) <= max(0.05, component['cold_ready_ms']*1e-6),
            'CPU sparse exclusive wall accounting differs')
    api = profile.get('api')
    require(isinstance(api, dict) and all(native.integer(api.get(key)) for key in ('read_calls', 'read_bytes')) and
            native.finite(api.get('read_wall_ms')) and
            all(native.integer(profile.get(key)) for key in ('root_cache_hits', 'group_cache_hits', 'cache_misses',
                'cache_evictions', 'summary_count', 'contact_count', 'operation_count')),
            'CPU sparse nested source/counter evidence differs')
    if component.get('complete'):
        require(component['contour_payload_verified'] and
                (component['contour_count'] == 0 or stages['contour_upload'] > 0),
                'CPU sparse completion lacks contour upload verification')
    else:
        require('members_path' not in component and 'boundary_path' not in component,
                'incomplete CPU sparse candidate published output streams')


def validate_cost_profile(component):
    mode = component.get('stat_readback_mode')
    require(mode in ('per_task', 'task_mask'), 'complete-group statistics readback mode missing or invalid')
    profile = component.get('cost_profile')
    require(isinstance(profile, dict) and profile.get('schema') == 'gpu_fill_complete_group_cost_v1' and
            profile.get('gpu_timing_scope') == 'canonical_only', 'complete-group cost profile missing or scope differs')
    stages = profile.get('stage_wall_ms')
    names = {'pre_run', 'cold_prepare', 'fine', 'labels', 'census', 'cache_pack',
             'replay_prepare', 'replay_execute_wait', 'replay_readback', 'frontier',
             'pending_grouping', 'request_checks', 'final_validation'}
    require(isinstance(stages, dict) and set(stages) == names and
            all(native.finite(value) for value in stages.values()), 'stage wall fields invalid')
    wall, residual = component.get('query_wall_ms'), profile.get('unattributed_wall_ms')
    require(native.finite(wall) and type(residual) in (int, float) and
            math.isfinite(residual) and residual >= -0.05 and
            abs(sum(stages.values())+residual-wall) <= max(0.05, wall*1e-6) and
            native.finite(component.get('preparation_wall_ms')) and
            abs(stages['pre_run']-component['preparation_wall_ms']) <= 0.01,
            'exclusive stage wall accounting differs')
    api = profile.get('api')
    require(isinstance(api, dict) and
            all(native.integer(api.get(k)) for k in ('dispatch_calls', 'wait_calls', 'read_calls', 'read_bytes')) and
            all(native.finite(api.get(k)) for k in ('dispatch_wall_ms', 'wait_wall_ms', 'read_wall_ms')),
            'nested API counters invalid')
    require(all(native.integer(profile.get(k)) for k in ('fine_nodes', 'fine_edges', 'stat_read_calls', 'stat_read_bytes')) and
            native.integer(component.get('cache_replays')) and
            profile['stat_read_calls'] == (component['cache_replays'] if mode == 'per_task' else 0) and
            profile['stat_read_bytes'] == profile['stat_read_calls']*20 and
            api['read_calls'] >= profile['stat_read_calls'] and api['read_bytes'] >= profile['stat_read_bytes'],
            'statistics readback counters differ')
    canonical = profile.get('canonical')
    require(isinstance(canonical, dict) and type(canonical.get('started')) is bool and
            'completed_probe_wall_ms' in canonical and
            type(canonical.get('complete')) is bool and native.integer(canonical.get('rounds')) and
            all(native.finite(canonical.get(k)) for k in ('gpu_interval_ms', 'upload_wall_ms', 'submit_wall_ms',
                'fence_api_wall_ms', 'fence_elapsed_ms', 'readback_wall_ms')), 'canonical cost fields invalid')
    require(canonical['rounds'] == component.get('canonical_dispatches'), 'canonical dispatch counters differ')
    if canonical['complete']:
        require(canonical['started'] and canonical['rounds'] > 0 and
                native.finite(canonical.get('completed_probe_wall_ms')), 'canonical completion is unmeasured')
    else:
        require(canonical.get('completed_probe_wall_ms') is None, 'incomplete canonical wall must be null')
    if not canonical['started']:
        require(not canonical['complete'] and canonical['rounds'] == 0 and
                all(canonical[k] == 0 for k in ('gpu_interval_ms', 'upload_wall_ms', 'submit_wall_ms',
                    'fence_api_wall_ms', 'fence_elapsed_ms', 'readback_wall_ms')), 'unstarted canonical work fabricated')
    return profile


def validate_native(data, config, pid, *, nonexclusive_diagnostic=False, engine='component'):
    require(data.get('schema') == SCHEMA and type(data.get('native_pid')) is int and data['native_pid'] == pid,
            'component schema/PID differs from owned process')
    require(data.get('gui_started') is False and data.get('hidden_context') is True and
            type(data.get('source_facets')) is int and data['source_facets'] == native.FACETS and
            type(data.get('annotation_token')) is int and data['annotation_token'] == TOKEN and
            data.get('annotation_unchanged') is True and data.get('source_origin') == 'StoreProjection' and
            data.get('neighbor_input') == 'borrowed_production_facet_topology', 'component production source/GUI differs')
    require(data.get('ssbo_range_restore_verified') is True, 'native SSBO range restoration evidence missing or failed')
    require(not data.get('native_error'), 'native component rejected: '+str(data.get('native_error')))
    require(data.get('arm_source', {}).get('identity'), 'component source identity missing')
    require(type(config.get('budget_mib')) is int and config['budget_mib'] in
            ((32, 64, 128) if engine == 'complete-groups' else (32,)), 'native component budget is unsupported')
    component, retirement = data['component'], data['retirement']
    require(engine in ('component', 'complete-groups', 'cpu-sparse') and
            (engine != 'complete-groups' or component.get('engine') == 'complete_groups'),
            'native component engine differs')
    if engine != 'cpu-sparse':
        require(component.get('cpu_selector_prepared') is False and component.get('cpu_leaf_graph_prepared') is False and
                type(component.get('weighted_forest_dispatches')) is int and component['weighted_forest_dispatches'] == 0 and
                component.get('gui_outline_tested') is False, 'component substituted a CPU/weighted path or claimed GUI evidence')
    for key in ('seed', 'material', 'mode', 'clip'):
        require(component.get(key) == config[key], 'component predicate differs: '+key)
    require(type(component.get('budget_bytes')) is int and component['budget_bytes'] == config['budget_mib']*1024*1024 and
            native.integer(component.get('owned_live_bytes')) and native.integer(component.get('owned_peak_bytes')) and
            component['owned_live_bytes'] <= component['owned_peak_bytes'] <= component['budget_bytes'],
            'component requested-byte budget differs')
    require(native.finite(component.get('query_wall_ms')) and type(component.get('complete')) is bool and
            native.integer(component.get('errors')), 'component counters/timing invalid')
    if engine == 'complete-groups':
        require(component.get('stat_readback_mode') == config.get('stat_readback_mode', 'per_task'),
                'component statistics readback mode differs from config')
        validate_cost_profile(component)
    if engine == 'cpu-sparse':
        validate_cpu_sparse(component, config)
    else:
        require(native.finite(component.get('preparation_wall_ms')) and
                native.integer(component.get('canonical_dispatches')) and native.integer(component.get('fine_builds')),
                'component preparation/dispatch evidence missing or invalid')
        if component['preparation_wall_ms'] >= config['deadline_ms']:
            require(component['owned_live_bytes'] == 0 and component['canonical_dispatches'] == 0 and
                    component['fine_builds'] == 0, 'expired component preparation allocated or dispatched query work')
    if component['complete']:
        require(component['errors'] == 0 and component.get('stop_reason') == '', 'errored component claims completeness')
        require(component['query_wall_ms'] <= config['deadline_ms'], 'complete component exceeded diagnostic deadline')
    else:
        require(isinstance(component.get('stop_reason'), str) and bool(component['stop_reason']),
                'incomplete component lacks explicit reason')
    require(type(retirement.get('pending_batches')) is int and retirement['pending_batches'] == 0 and
            native.integer(retirement.get('collected_bytes')) and retirement['collected_bytes'] >= component['owned_live_bytes'] and
            native.integer(retirement.get('deleted_buffers')) and
            (component['owned_live_bytes'] == 0 or retirement['deleted_buffers'] > 0), 'component work has not retired')
    summary = dict(status='recorded_complete_component_diagnostic' if component['complete'] else 'recorded_incomplete_component_diagnostic',
                correctness_qualified=False, cold_target_met=component['complete'] and component['query_wall_ms'] <= 3000,
                acceptance_complete=False, gui_tested=False)
    summary.update(diagnostic_qualification(nonexclusive_diagnostic))
    return summary


def finalize_snapshot(path, *, expected_facets=native.FACETS, expected_token=TOKEN,
                      expected_identity, expected_seed=SEED):
    """Called only after the owned native child and all its writers have closed."""
    path = Path(path)
    require(path.is_file() and not path.is_symlink() and path.stat().st_size <= 1024*1024, 'source manifest missing/oversized')
    manifest = native.read_json(path)
    require(manifest.get('schema') == 'gpu_fill_component_source_v1' and
            type(manifest.get('source_facets')) is int and manifest['source_facets'] == expected_facets and
            type(manifest.get('annotation_token')) is int and manifest['annotation_token'] == expected_token and
            manifest.get('source_identity') == expected_identity and manifest.get('seed') == expected_seed and
            manifest.get('material') == 4 and manifest.get('mode') == 'same_color' and manifest.get('clip') == 'inactive',
            'source manifest identity/predicate differs')
    groups, mixed = manifest.get('group_count'), manifest.get('mixed_count')
    require(native.integer(groups) and native.integer(mixed) and mixed <= expected_facets, 'source manifest counts')
    sizes = dict(labels=expected_facets, mixed_roots=mixed*8, groups=groups*16, topology=expected_facets*24)
    require(set(manifest.get('files', {})) == set(sizes), 'source-only snapshot file set differs')
    allowed = {path.resolve()}
    for name, size in sizes.items():
        descriptor = manifest['files'][name]
        require(isinstance(descriptor, dict) and type(descriptor.get('bytes')) is int and descriptor['bytes'] == size and
                isinstance(descriptor.get('path'), str), 'source byte descriptor differs: '+name)
        relative = Path(descriptor['path'])
        raw = path.parent/relative
        require(not relative.is_absolute() and len(relative.parts) == 1 and raw.is_file() and not raw.is_symlink() and
                raw.resolve().parent == path.parent.resolve() and raw.stat().st_size == size and raw.resolve() not in allowed,
                'source file escaped snapshot or byte size differs: '+name)
        allowed.add(raw.resolve())
        digest = native.sha256(raw)
        require('sha256' not in descriptor or descriptor['sha256'] == digest, 'closed snapshot changed: '+name)
        descriptor['sha256'] = digest
    require({item.resolve() for item in path.parent.iterdir()} == allowed, 'snapshot contains non-source artifacts')
    temporary = path.with_name(path.name+'.closed')
    with temporary.open('x', encoding='utf-8', newline='\n') as output:
        json.dump(manifest, output, indent=2); output.write('\n')
    temporary.replace(path)
    return manifest


def compare_records(component, reference, output):
    """Read every candidate/reference record; SHA256 never substitutes for equality."""
    from direct_reference import canonical_order, normalize_boundary_records
    require(reference.get('complete') is True, 'independent reference is incomplete')
    output = Path(output).resolve()
    paths = [Path(component[name]) for name in ('members_path', 'boundary_path')]
    for path in paths:
        require(path.is_file() and not path.is_symlink() and path.resolve().parent == output,
                'candidate stream escaped isolated output')
    require(paths[0].stat().st_size <= 262144*16 and paths[0].stat().st_size % 16 == 0 and
            paths[1].stat().st_size <= 131072*32 and paths[1].stat().st_size % 32 == 0,
            'candidate record capacities/byte strides differ')
    # Both hard-cap streams plus conservative Python tuple/sort overhead stay below512MiB.
    members = sorted(struct.iter_unpack('<4I', paths[0].read_bytes()), key=canonical_order)
    require(len(set(members)) == len(members), 'duplicate canonical candidate members')
    boundary = normalize_boundary_records(struct.iter_unpack('<8I', paths[1].read_bytes()))
    for values, key in ((members, 'members_path'), (boundary, 'boundary_path')):
        with Path(reference[key]).open('r', encoding='ascii') as expected:
            for index, (actual, line) in enumerate(zip_longest(values, expected)):
                require(actual is not None and line is not None and list(actual) == json.loads(line),
                        'all-record comparison mismatch '+key+' record '+str(index))
    return dict(all_records_equal=True, member_count=len(members), normalized_boundary_count=len(boundary))


def closed_artifacts(output):
    result = native.closed_native_artifacts(output)
    for name in ('native-component.json', 'candidate-members.bin', 'candidate-boundary.bin'):
        path = output/name
        if path.is_file(): result[str(path)] = native.sha256(path)
    reference = output/'reference'
    if reference.is_dir():
        for path in reference.iterdir():
            require(path.is_file() and not path.is_symlink() and path.resolve().parent == reference.resolve(),
                    'reference artifact escaped isolated directory')
            result[str(path)] = native.sha256(path)
    for name in ('direct-reference.stdout.log', 'direct-reference.stderr.log'):
        path = output/name
        if path.is_file(): result[str(path)] = native.sha256(path)
    return result


def run_worker(freeze_path):
    native.in_owned_job()
    freeze = native.read_json(freeze_path); output = Path(freeze['output'])
    coexistence = freeze.get('coexisting_gui')
    deadline = freeze['deadline_monotonic_s']
    report = dict(schema=SCHEMA, status='failed_component_diagnostic', acceptance_complete=False,
                  correctness_qualified=False, gui_tested=False, started_utc=native.utc_now())
    report.update(diagnostic_qualification(coexistence is not None))
    report['coexisting_gui_frozen'] = coexistence
    process = sampler = None
    gui_phase = 'external_instance_before_native'
    try:
        with native.gpu_exclusive():
            report['external_instance_before_native'] = verify_gui_policy(coexistence)
            native.remaining(deadline); native.bookend(freeze)
            from large_height_gate import ProcessSampler
            with (output/'native.stdout.log').open('xb') as stdout, (output/'native.stderr.log').open('xb') as stderr:
                process = subprocess.Popen(freeze['native_command'], cwd=native.ROOT,
                    env=native.runtime_environment(Path(freeze['build']), output/'paint.profile.log'),
                    stdout=stdout, stderr=stderr, creationflags=subprocess.CREATE_NO_WINDOW)
                report['native_pid'] = process.pid
                sampler = ProcessSampler(process, output/'process-memory.jsonl'); sampler.start()
                report['native_exit_code'] = process.wait(timeout=native.remaining(deadline))
                report['process_safety'] = sampler.close(); sampler = None
            report['natural_native_exit'] = report['native_exit_code'] == 0
            gui_phase = 'external_instance_after_native'
            report['external_instance_after_native'] = verify_gui_policy(coexistence)
            safety = report['process_safety']
            require(report['natural_native_exit'] and not safety['memory_guard_failure'] and not safety['query_errors'] and
                    not safety['sampler_errors'] and safety['samples'] > 0, 'native exit or memory evidence invalid')
            metrics = native.read_json(output/'metrics.json')
            require(metrics.get('passed') is True and metrics.get('cases') and
                    all(case.get('passed') is True for case in metrics['cases']), 'production metrics failed')
            data = native.read_json(output/'native-component.json')
            report['native_component'] = data
            report.update(validate_native(data, freeze['config'], process.pid,
                                          nonexclusive_diagnostic=coexistence is not None,
                                          engine=freeze.get('engine', 'component')))
        # The native child has exited and its GPU mutex is released before independent CPU traversal.
        manifest = output/'artifacts'/'source-manifest.json'
        source = finalize_snapshot(manifest, expected_identity=data['arm_source']['identity'])
        report['closed_source_manifest_sha256'] = native.sha256(manifest)
        before_comparison = closed_artifacts(output)
        native.remaining(deadline)
        if data['component']['complete']:
            report['reference_memory_admission'] = reference_admission()
            command = [sys.executable, '-X', 'utf8', str(HERE/'direct_reference.py'),
                       '--source', str(manifest), '--output', str(output/'reference')]
            report['reference_execution'] = native.run_logged(command, native.ROOT,
                native.runtime_environment(Path(freeze['build'])), output, 'direct-reference', timeout=native.remaining(deadline))
            reference = native.read_json(output/'reference'/'report.json')
            report['reference'] = reference
            require(report['reference_execution']['exit_code'] == 0 and reference.get('complete') is True and
                    reference.get('source_identity') == source['source_identity'] and
                    reference.get('source_manifest_sha256') == report['closed_source_manifest_sha256'],
                    'independent reference failed or source identity differs')
            report['comparison_memory_admission'] = reference_admission()
            report['comparison'] = compare_records(data['component'], reference, output)
            report.update(status='recorded_verified_component_diagnostic', correctness_qualified=True)
        else:
            report['reference'] = dict(complete=False, status='not_run_for_incomplete_candidate')
        require(native.sha256(manifest) == report['closed_source_manifest_sha256'], 'source manifest changed during comparison')
        for path, digest in before_comparison.items():
            require(native.sha256(path) == digest, 'closed native/source evidence changed during comparison: '+path)
        native.remaining(deadline)
    except (OSError, ValueError, KeyError, TypeError, RuntimeError, subprocess.TimeoutExpired) as error:
        report.update(status='failed_component_diagnostic', correctness_qualified=False, error=str(error))
        if isinstance(error, GuiPolicyError): report[gui_phase] = error.observation
    finally:
        if process is not None and process.poll() is None:
            process.terminate()
            try: process.wait(timeout=5)
            except subprocess.TimeoutExpired: process.kill(); process.wait(timeout=5)
            report['natural_native_exit'] = False
        if sampler is not None:
            try: report['process_safety'] = sampler.close()
            except (OSError, RuntimeError) as error: report['sampling_error'] = str(error)
        if coexistence is not None:
            try:
                report['external_instance_final'] = verify_gui_policy(coexistence)
            except (OSError, ValueError, RuntimeError, subprocess.TimeoutExpired) as error:
                report.update(status='failed_component_diagnostic', correctness_qualified=False,
                              coexistence_error=str(error))
                if isinstance(error, GuiPolicyError): report['external_instance_final'] = error.observation
        report.update(diagnostic_qualification(coexistence is not None))
        try:
            native.bookend(freeze); report['inputs_unchanged'] = True
        except (OSError, RuntimeError) as error:
            report.update(status='failed_component_diagnostic', correctness_qualified=False,
                          inputs_unchanged=False, input_error=str(error))
        report['finished_utc'] = native.utc_now()
        try:
            report['artifact_hashes'] = closed_artifacts(output)
        except (OSError, RuntimeError) as error:
            report.update(status='failed_component_diagnostic', correctness_qualified=False,
                          artifact_error=str(error), artifact_hashes={})
        native.write_json(output/'worker-report.json', report)
    return 0 if report['status'].startswith('recorded_') and not report.get('error') else 1


def shader_payload(name):
    if name in CPU_SPARSE_SHADERS:
        return (HERE.parent/name).read_bytes()
    if name == 'component_contacts.cs':
        from component_contacts import shader_source
    elif name == 'complete_group_census.cs':
        from complete_group_census import shader_source
    elif name == 'complete_group_pack.cs':
        from complete_group_pack import shader_source
    else:
        return (HERE/name).read_bytes()
    return shader_source().encode('utf-8')


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    if len(argv) == 2 and argv[0] == '--worker': return run_worker(Path(argv[1]).resolve())
    args = parse_args(argv)
    build, project, output = args.build_dir.resolve(), args.project.resolve(), args.output.resolve()
    require(output.is_relative_to(native.ROOT/'out') and output != native.ROOT/'out' and not output.exists(),
            'component output must be fresh within workspace out')
    executable = build/'tests/gpu_surface_paint/Release/gpu_paint_imported_scene_display_probe.exe'
    require(executable.is_file(), 'build the native probe first')
    require(project.is_file() and project.stat().st_size == 163589588 and native.sha256(project) == native.ASSET_SHA,
            'original painted asset bytes differ')
    output.mkdir(parents=True); (output/'artifacts').mkdir(); (output/'app-data').mkdir()
    coexistence = None
    if args.coexist_with_pid is not None:
        try:
            coexistence = read_process_metadata(args.coexist_with_pid)
        except (OSError, ValueError, RuntimeError, subprocess.TimeoutExpired) as error:
            report = dict(schema=SCHEMA, status='failed_component_diagnostic', correctness_qualified=False,
                          coexisting_gui_requested_pid=args.coexist_with_pid, coexisting_gui_frozen=None, error=str(error))
            report.update(diagnostic_qualification(True))
            native.write_json(output/'report.json', report)
            print(report['status']+' '+str(output/'report.json'))
            return 1
    shaders = output/'shaders'; shaders.mkdir()
    for name in shader_names(args.engine):
        (shaders/name).write_bytes(shader_payload(name))
    config = dict(schema=SCHEMA, shader_directory=str(shaders), output=str(output/'native-component.json'),
                  artifact_directory=str(output/'artifacts'), budget_mib=args.budget_mib, deadline_ms=args.deadline_ms,
                  seed=SEED, material=4, mode='same_color', clip='inactive')
    if args.engine == 'complete-groups':
        config['stat_readback_mode'] = args.stat_readback_mode or 'per_task'
    elif args.engine == 'cpu-sparse':
        config['host_budget_mib'] = args.host_budget_mib
    validate_config(config, engine=args.engine)
    config_path = output/'config.json'; native.write_json(config_path, config)
    resources = output/'shader-resources'
    resource_bindings = native.stage_resources(native.ROOT/'resources', resources)
    command = [str(executable), str(resources), str(output/'app-data'), str(project),
               str(output/'metrics.json'), {'component': '--component', 'complete-groups': '--complete-groups',
                                          'cpu-sparse': '--cpu-sparse'}[args.engine], str(config_path)]
    sources = native.source_manifest(native.ROOT)
    paths = [executable, project, config_path, *shaders.iterdir()]
    for directory in [build/'src/Release', executable.parent]+[Path(p)/'bin' for p in native._prefixes(build)]:
        if directory.is_dir(): paths.extend(directory.glob('*.dll'))
    bindings = {str(native.ROOT/name): digest for name, digest in sources.items()}
    bindings.update({str(path.resolve()): native.sha256(path) for path in paths}); bindings.update(resource_bindings)
    if coexistence is not None:
        bindings[coexistence['executable']] = coexistence['executable_sha256']
    freeze_path = output/'execution-freeze.json'; job_path = output/'owned-job.json'
    worker_command = owned_worker_command(freeze_path)
    job = dict(schema='obs27_owned_gui_job_v1', command=worker_command, cwd=str(native.ROOT), timeout_ms=600000,
               sample_ms=50, stdout=str(output/'owned.stdout.log'), stderr=str(output/'owned.stderr.log'),
               result=str(output/'owned-job-result.json'))
    native.write_json(job_path, job); bindings[str(job_path)] = native.sha256(job_path)
    freeze = dict(schema=SCHEMA, build=str(build), output=str(output), source_files=sources, bindings=bindings,
                  source_manifest_sha256=native.manifest_digest(sources), native_command=command, config=config, engine=args.engine,
                  deadline_monotonic_s=time.monotonic()+600, coexisting_gui=coexistence)
    native.write_json(freeze_path, freeze)
    report = dict(schema=SCHEMA, status='failed_component_diagnostic', acceptance_complete=False,
                  correctness_qualified=False, gui_tested=False, config=config, native_command=command,
                  source_manifest_sha256=freeze['source_manifest_sha256'], executable_sha256=native.sha256(executable),
                  asset_sha256=native.ASSET_SHA)
    report.update(diagnostic_qualification(coexistence is not None))
    report['coexisting_gui_frozen'] = coexistence
    launcher_environment = native.runtime_environment(build, output/'launcher.profile.log')
    launcher_environment['PYTHONUTF8'] = '1'
    try:
        report['execution'] = native.run_logged(native.powershell_script(native.VERIFY/'run_owned_gui.ps1', ['-ManifestPath', job_path]),
            native.ROOT, launcher_environment, output, 'owned-launcher',
            timeout=native.remaining(freeze['deadline_monotonic_s']))
        worker = preserve_worker_evidence(report, output)
        actual = native.read_json(job['result']); report['owned_job'] = actual
        require(report['execution']['exit_code'] == 0 and not report['execution']['timed_out'] and
                actual.get('schema') == 'obs27_owned_gui_job_result_v1' and actual.get('exit_code') == 0 and
                actual.get('cwd') == str(native.ROOT) and actual.get('command') == worker_command and
                actual.get('timed_out') is False and type(actual.get('timeout_ms')) is int and actual['timeout_ms'] == 600000 and
                native.integer(actual.get('memory_samples'), 1) and
                actual.get('ownership') == 'existing NativeRunner suspended child assigned to KILL_ON_JOB_CLOSE Job before resume',
                'owned component Job failed or its evidence differs')
        require(worker.get('natural_native_exit') is True and worker.get('inputs_unchanged') is True and not worker.get('error'),
                'worker lacks natural exit/unchanged inputs: '+str(worker.get('error')))
        for path, digest in worker['artifact_hashes'].items():
            require(native.sha256(path) == digest, 'closed component evidence changed: '+path)
        report.update(worker); report['worker_report'] = str(output/'worker-report.json')
        native.bookend(freeze)
    except (OSError, ValueError, KeyError, TypeError, RuntimeError) as error:
        report.update(status='failed_component_diagnostic', correctness_qualified=False, error=str(error))
    finally:
        try:
            preserve_worker_evidence(report, output)
        except (OSError, ValueError) as error:
            report['evidence_error'] = str(error)
        report.update(diagnostic_qualification(coexistence is not None))
        report['artifact_hashes'] = {str(path): native.sha256(path) for path in output.iterdir() if path.is_file()}
        native.write_json(output/'report.json', report)
    print(report['status']+' '+str(output/'report.json'))
    return 0 if report['status'].startswith('recorded_') and not report.get('error') else 1


if __name__ == '__main__':
    raise SystemExit(main())
