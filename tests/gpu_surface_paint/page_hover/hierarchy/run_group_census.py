"""Owned complete-group byte census; oracle-guided capacity only, not a hover query."""
import argparse
import json
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
sys.path.insert(0, str(HERE))
import run_native_component as component
native = component.native
require = native.require
SCHEMA = 'gpu_fill_group_census_v1'
SHADERS = component.SHADERS + ('complete_group_census.cs',)
TOKEN = component.TOKEN


def parse_args(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, required=True)
    parser.add_argument('--project', type=Path, default=native.DEFAULT_PROJECT)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--budget-mib', type=int, choices=(32,64,128), default=32)
    parser.add_argument('--deadline-ms', type=int, default=60000)
    parser.add_argument('--coexist-with-pid', type=int)
    args = parser.parse_args(argv)
    if not 1 <= args.deadline_ms <= 180000: parser.error('deadline-ms must be 1..180000')
    if args.coexist_with_pid is not None and not 0 < args.coexist_with_pid <= 0xffffffff:
        parser.error('coexist-with-pid must be a single positive process ID')
    return args


def member_blocks(path, facets):
    blocks = set()
    with path.open(encoding='ascii') as source:
        for line in source:
            member = json.loads(line)
            require(isinstance(member, list) and len(member) == 4 and
                    all(type(x) is int and 0 <= x <= 0xffffffff for x in member) and member[0] < facets,
                    'invalid reference member')
            blocks.add(member[0]//256*256)
    require(bool(blocks), 'empty reference member stream')
    return sorted(blocks)


def preserve_worker_evidence(report, output):
    worker_path = output/'worker-report.json'
    worker = native.read_json(worker_path) if worker_path.is_file() else {}
    if worker:
        report['worker_evidence'] = worker
        report['worker_report'] = str(worker_path)
        if worker.get('error'): report['worker_error'] = worker['error']
    data = output/'native-group-census.json'
    if data.is_file(): report['native_group_census'] = native.read_json(data)
    return worker

REFERENCE_REPORT = native.ROOT/'out/native-component-reference-preflight-01/report.json'
REFERENCE_SOURCE = native.ROOT/'out/native-component-original-coexist-01/artifacts/source-manifest.json'
REFERENCE_CODE_SHA = '75cdf5f9c5df9fb9e89cee260b7415af8461d26356ee043e49502d08ce9c2957'
REFERENCE_REPORT_SHA = '907e6849c6aed234793a3cd7505948aaad5d8608ef45d12ded3c4fd4ce4655e0'
REFERENCE_MEMBERS_SHA = 'c41141468347eaa4f019c528a83a77a607b602481d4d9f5787e8dc6bb094d37f'
REFERENCE_SOURCE_SHA = '3fb91e6b4334534757221a47506244a27357765c32d73b21c513b7f277d866d9'
REFERENCE_FILES = {'groups':'c959217cd152f83f2a23460f6a158d031314f97a174f2d3d9ad9991c8d1cfcdd',
 'labels':'8cf099c7e62d1513dd52851ef65477688680ad1efafa22335bd1ba745490b5aa',
 'mixed_roots':'04bf4e2100512c0b9b8ca42e92639738db439c89a7c82daad2f886c097c38c2a',
 'topology':'b15423edd589dc55068abfe316b7b9fec7ef6753522548388277edfd8111ad6d'}
FIELDS = {'schema','shader_directory','output','ranges_manifest','budget_mib','deadline_ms','block_roots','material','mode','clip'}


def frozen_ranges():
    report = native.read_json(REFERENCE_REPORT); source = native.read_json(REFERENCE_SOURCE)
    members = Path(report['members_path'])
    require(native.sha256(REFERENCE_REPORT) == REFERENCE_REPORT_SHA and
            native.sha256(HERE/'direct_reference.py') == REFERENCE_CODE_SHA and
            native.sha256(REFERENCE_SOURCE) == REFERENCE_SOURCE_SHA and
            native.sha256(members) == REFERENCE_MEMBERS_SHA and report.get('complete') is True and
            report.get('reference_code_sha256') == REFERENCE_CODE_SHA and
            report.get('members_sha256') == REFERENCE_MEMBERS_SHA and
            report.get('source_manifest_sha256') == REFERENCE_SOURCE_SHA and
            report.get('annotation_token') == TOKEN and report.get('member_count') == 137147 and
            source.get('annotation_token') == TOKEN and source.get('source_facets') == native.FACETS,
            'independent reference evidence differs')
    for name, digest in REFERENCE_FILES.items():
        descriptor = source['files'][name]; path = REFERENCE_SOURCE.parent/descriptor['path']
        require(descriptor['sha256'] == digest and path.is_file() and not path.is_symlink() and
                native.sha256(path) == digest, 'closed reference source differs: '+name)
    begins = member_blocks(members, native.FACETS)
    require(len(begins) == 2621, 'reference block count differs')
    return dict(schema='gpu_fill_group_census_ranges_v1', oracle_guided_capacity_only=True,
                source_facets=native.FACETS, block_roots=256, seed=component.SEED, material=4,
                mode='same_color', clip='inactive', ranges=[[x,min(256,native.FACETS-x)] for x in begins],
                reference_report=dict(path=str(REFERENCE_REPORT),sha256=REFERENCE_REPORT_SHA),
                reference_members=dict(path=str(members),sha256=REFERENCE_MEMBERS_SHA),
                reference_code=dict(path=str(HERE/'direct_reference.py'),sha256=REFERENCE_CODE_SHA),
                source_manifest=dict(path=str(REFERENCE_SOURCE),sha256=REFERENCE_SOURCE_SHA),
                source_files=source['files'])


def validate_config(config):
    require(isinstance(config,dict) and set(config)==FIELDS and config['schema']==SCHEMA and
            type(config['budget_mib']) is int and config['budget_mib'] in (32,64,128) and
            type(config['deadline_ms']) is int and 1 <= config['deadline_ms'] <= 180000 and
            type(config['block_roots']) is int and config['block_roots']==256 and
            type(config['material']) is int and config['material']==4 and
            config['mode']=='same_color' and config['clip']=='inactive', 'unsupported census config')
    shader, output, ranges = (Path(config[k]) for k in ('shader_directory','output','ranges_manifest'))
    require(shader.is_absolute() and output.is_absolute() and ranges.is_absolute() and
            output.name=='native-group-census.json' and output.parent.is_dir() and not output.exists() and
            ranges.is_file() and all((shader/name).is_file() for name in SHADERS), 'census paths/shaders differ')
    return config


def capacity_assessment(rows, alignment, fixed_bytes):
    from complete_group_layout import CompleteGroupCounts, layout, budget_assessment
    spans = 0
    for row in rows:
        counts = CompleteGroupCounts(*(row[k] for k in ('nodes','groups','members','frontiers','boundaries')))
        actual = layout(counts, alignment)
        require(row['raw_bytes']==actual.raw_bytes and row['span_bytes']==actual.span_bytes,
                'native census byte layout differs from independent checked layout')
        spans += actual.span_bytes
    budgets = {}
    for mib in (32,64,128):
        assessment = budget_assessment(fixed_bytes, spans, 0, 0, mib*1024*1024)
        budgets[str(mib)] = dict(total_bytes=assessment.total_bytes, fits=assessment.fits,
                                  available_candidate_bytes=assessment.available_candidate_bytes)
    return dict(evidence='modeled_complete_group_cache_not_allocated', fixed_bytes=fixed_bytes,
                candidate_cache_bytes=spans, old_result_bytes=0, pending_retired_bytes=0, budgets=budgets)


def validate_native(data, config, pid, ranges):
    require(data.get('schema')==SCHEMA and type(data.get('native_pid')) is int and data['native_pid']==pid and
            data.get('gui_started') is False and data.get('hidden_context') is True and
            data.get('source_facets')==native.FACETS and type(data.get('source_facets')) is int and
            data.get('annotation_token')==TOKEN and type(data.get('annotation_token')) is int and
            data.get('annotation_unchanged') is True and data.get('source_origin')=='StoreProjection' and
            not data.get('native_error') and data.get('arm_source',{}).get('identity'), 'census source identity differs')
    c=data['census']; retirement=data['retirement']
    require(c.get('oracle_guided_capacity_only') is True and type(c.get('complete')) is bool and
            native.integer(c.get('errors')) and c.get('requested_ranges')==len(ranges) and
            native.integer(c.get('completed_ranges')) and c['completed_ranges']<=len(ranges) and
            type(c.get('budget_bytes')) is int and c['budget_bytes']==config['budget_mib']*1024*1024 and
            native.integer(c.get('owned_live_bytes')) and native.integer(c.get('owned_peak_bytes')) and
            c['owned_live_bytes']<=c['owned_peak_bytes']<=c['budget_bytes'] and native.finite(c.get('elapsed_ms')),
            'census counters, budget or timing invalid')
    rows=c['rows']; require(isinstance(rows,list) and len(rows)==c['completed_ranges'], 'census rows differ')
    for row, (begin,count) in zip(rows,ranges):
        require(isinstance(row,dict) and row.get('begin')==begin and row.get('count')==count and
                all(native.integer(row.get(k)) for k in ('nodes','edges','groups','members','frontiers','boundaries','ports','raw_bytes','span_bytes')) and
                row['raw_bytes']==96+16*row['groups']+20*row['members']+20*row['frontiers']+36*row['boundaries'] and
                row['span_bytes']>=row['raw_bytes'], 'census row differs')
    keys=('nodes','edges','groups','members','frontiers','boundaries','ports','raw_bytes','span_bytes')
    totals=c.get('totals_counts')
    require(isinstance(totals,dict) and all(native.integer(totals.get(k)) and
            totals[k]==sum(row[k] for row in rows) for k in keys), 'census totals differ from rows')
    require((c['complete'] and c['errors']==0 and c.get('stop_reason')=='' and len(rows)==len(ranges)) or
            (not c['complete'] and isinstance(c.get('stop_reason'),str) and bool(c['stop_reason'])), 'census completeness invalid')
    require(retirement.get('pending_batches')==0 and native.integer(retirement.get('collected_bytes')) and
            retirement['collected_bytes']>=c['owned_live_bytes'] and native.integer(retirement.get('deleted_buffers')) and
            (c['owned_live_bytes']==0 or retirement['deleted_buffers']>0), 'census retirement invalid')
    return dict(status='recorded_complete_census' if c['complete'] else 'recorded_incomplete_census',
                correctness_qualified=False, performance_qualified=False, acceptance_complete=False,
                gui_tested=False, oracle_guided_capacity_only=True)

import subprocess
import time


def closed_artifacts(output):
    result = native.closed_native_artifacts(output)
    path = output/'native-group-census.json'
    if path.is_file(): result[str(path)] = native.sha256(path)
    return result


def owned_worker_command(freeze_path):
    return [sys.executable, str(Path(__file__).resolve()), '--worker', str(freeze_path)]

def run_worker(freeze_path):
    native.in_owned_job()
    freeze = native.read_json(freeze_path); output = Path(freeze['output'])
    coexistence = freeze.get('coexisting_gui')
    deadline = freeze['deadline_monotonic_s']
    report = dict(schema=SCHEMA, status='failed_census_diagnostic', acceptance_complete=False,
                  correctness_qualified=False, gui_tested=False, started_utc=native.utc_now())
    report.update(component.diagnostic_qualification(coexistence is not None))
    report['coexisting_gui_frozen'] = coexistence
    process = sampler = None
    gui_phase = 'external_instance_before_native'
    try:
        with native.gpu_exclusive():
            report['external_instance_before_native'] = component.verify_gui_policy(coexistence)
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
            report['external_instance_after_native'] = component.verify_gui_policy(coexistence)
            safety = report['process_safety']
            require(report['natural_native_exit'] and not safety['memory_guard_failure'] and not safety['query_errors'] and
                    not safety['sampler_errors'] and safety['samples'] > 0, 'native exit or memory evidence invalid')
            metrics = native.read_json(output/'metrics.json')
            require(metrics.get('passed') is True and metrics.get('cases') and
                    all(case.get('passed') is True for case in metrics['cases']), 'production metrics failed')
            data = native.read_json(output/'native-group-census.json')
            report['native_group_census'] = data
            report.update(validate_native(data, freeze['config'], process.pid, freeze['ranges']))
        manifest = output/'artifacts'/'source-manifest.json'
        source = component.finalize_snapshot(manifest, expected_identity=data['arm_source']['identity'])
        for name, digest in REFERENCE_FILES.items():
            require(source['files'][name]['sha256']==digest, 'actual source differs from reference: '+name)
        report['closed_source_manifest_sha256'] = native.sha256(manifest)
        report['source_bytes_match_reference'] = True
        census = data['census']
        if census['complete']:
            require(census.get('fixed_future_bytes') == 7958120+10485888+131072 and
                    type(census.get('fixed_future_bytes')) is int and
                    native.integer(census.get('alignment'), 1), 'future fixed accounting or alignment differs')
            report['capacity_assessment'] = capacity_assessment(census['rows'], census['alignment'], census['fixed_future_bytes'])
        native.remaining(deadline)
    except (OSError, ValueError, KeyError, TypeError, RuntimeError, subprocess.TimeoutExpired) as error:
        report.update(status='failed_census_diagnostic', correctness_qualified=False, error=str(error))
        if isinstance(error, component.GuiPolicyError): report[gui_phase] = error.observation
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
                report['external_instance_final'] = component.verify_gui_policy(coexistence)
            except (OSError, ValueError, RuntimeError, subprocess.TimeoutExpired) as error:
                report.update(status='failed_census_diagnostic', correctness_qualified=False,
                              coexistence_error=str(error))
                if isinstance(error, component.GuiPolicyError): report['external_instance_final'] = error.observation
        report.update(component.diagnostic_qualification(coexistence is not None))
        try:
            native.bookend(freeze); report['inputs_unchanged'] = True
        except (OSError, RuntimeError) as error:
            report.update(status='failed_census_diagnostic', correctness_qualified=False,
                          inputs_unchanged=False, input_error=str(error))
        report['finished_utc'] = native.utc_now()
        try:
            report['artifact_hashes'] = closed_artifacts(output)
        except (OSError, RuntimeError) as error:
            report.update(status='failed_census_diagnostic', correctness_qualified=False,
                          artifact_error=str(error), artifact_hashes={})
        native.write_json(output/'worker-report.json', report)
    return 0 if report['status'].startswith('recorded_') and not report.get('error') else 1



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
            coexistence = component.read_process_metadata(args.coexist_with_pid)
        except (OSError, ValueError, RuntimeError, subprocess.TimeoutExpired) as error:
            report = dict(schema=SCHEMA, status='failed_census_diagnostic', correctness_qualified=False,
                          coexisting_gui_requested_pid=args.coexist_with_pid, coexisting_gui_frozen=None, error=str(error))
            report.update(component.diagnostic_qualification(True))
            native.write_json(output/'report.json', report)
            print(report['status']+' '+str(output/'report.json'))
            return 1
    shaders = output/'shaders'; shaders.mkdir()
    from component_contacts import shader_source
    from complete_group_census import shader_source as census_shader_source
    for name in SHADERS:
        payload = (shader_source().encode('utf-8') if name == 'component_contacts.cs' else census_shader_source().encode('utf-8') if name == 'complete_group_census.cs' else (HERE/name).read_bytes())
        (shaders/name).write_bytes(payload)
    manifest = frozen_ranges()
    ranges_path = output/'ranges-manifest.json'; native.write_json(ranges_path, manifest)
    config = dict(schema=SCHEMA, shader_directory=str(shaders), output=str(output/'native-group-census.json'),
                  ranges_manifest=str(ranges_path), budget_mib=args.budget_mib, deadline_ms=args.deadline_ms,
                  block_roots=256, material=4, mode='same_color', clip='inactive')
    validate_config(config)
    config_path = output/'config.json'; native.write_json(config_path, config)
    resources = output/'shader-resources'
    resource_bindings = native.stage_resources(native.ROOT/'resources', resources)
    command = [str(executable), str(resources), str(output/'app-data'), str(project),
               str(output/'metrics.json'), '--group-census', str(config_path)]
    sources = native.source_manifest(native.ROOT)
    paths = [executable, project, config_path, ranges_path, REFERENCE_REPORT, REFERENCE_SOURCE, HERE/'direct_reference.py', Path(manifest['reference_members']['path']), *[REFERENCE_SOURCE.parent/x['path'] for x in manifest['source_files'].values()], *shaders.iterdir()]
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
                  source_manifest_sha256=native.manifest_digest(sources), native_command=command, config=config, ranges=manifest['ranges'],
                  deadline_monotonic_s=time.monotonic()+600, coexisting_gui=coexistence)
    native.write_json(freeze_path, freeze)
    report = dict(schema=SCHEMA, status='failed_census_diagnostic', acceptance_complete=False,
                  correctness_qualified=False, gui_tested=False, config=config, native_command=command,
                  source_manifest_sha256=freeze['source_manifest_sha256'], executable_sha256=native.sha256(executable),
                  asset_sha256=native.ASSET_SHA)
    report.update(component.diagnostic_qualification(coexistence is not None))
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
        report.update(status='failed_census_diagnostic', correctness_qualified=False, error=str(error))
    finally:
        try:
            preserve_worker_evidence(report, output)
        except (OSError, ValueError) as error:
            report['evidence_error'] = str(error)
        report.update(component.diagnostic_qualification(coexistence is not None))
        report['artifact_hashes'] = {str(path): native.sha256(path) for path in output.iterdir() if path.is_file()}
        native.write_json(output/'report.json', report)
    print(report['status']+' '+str(output/'report.json'))
    return 0 if report['status'].startswith('recorded_') and not report.get('error') else 1


if __name__ == '__main__':
    raise SystemExit(main())
