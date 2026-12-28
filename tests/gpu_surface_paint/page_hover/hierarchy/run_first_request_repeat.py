"""Three serial owned native first-query observations; no GUI/performance acceptance."""
from __future__ import annotations

import argparse
import math
from pathlib import Path
import statistics

import run_cpu_sparse_page as driver

native = driver.native
require = native.require
SCHEMA = 'gpu_fill_first_request_repeat_v1'
RUN_COUNT = 3


def summarize(values):
    require(len(values)==RUN_COUNT and all(type(value) in (int,float) and
            math.isfinite(value) and value>0 for value in values),
            'statistics require all three finite positive first-query samples')
    return dict(count=RUN_COUNT, samples_ms=list(values), min_ms=min(values), median_ms=statistics.median(values),
                max_ms=max(values), mean_ms=statistics.mean(values), sample_stddev_ms=statistics.stdev(values))


def freeze_inputs(build):
    executable = build/'tests/gpu_surface_paint/Release/gpu_paint_working_page_cache_gl_tests.exe'
    require(executable.is_file(), 'build gpu_paint_working_page_cache_gl_tests first')
    require(driver.LARGE_PROJECT.is_file() and driver.LARGE_PROJECT.stat().st_size==163589588 and
            native.sha256(driver.LARGE_PROJECT)==driver.LARGE_PROJECT_SHA, 'original large project missing/changed')
    sources = native.source_manifest(native.ROOT)
    paths = [executable]
    for directory in [build/'src/Release', executable.parent]+[Path(p)/'bin' for p in native._prefixes(build)]:
        if directory.is_dir(): paths.extend(directory.glob('*.dll'))
    bindings = {str(native.ROOT/name): digest for name,digest in sources.items()}
    bindings.update({str(path.resolve()): native.sha256(path) for path in paths})
    bindings[str(driver.LARGE_PROJECT.resolve())] = driver.LARGE_PROJECT_SHA
    for name,digest in driver.REFERENCE_HASHES.items():
        path = native.ROOT/'out/cpu-sparse-original-final-02/reference'/name
        require(path.is_file() and native.sha256(path)==digest, 'frozen original oracle changed: '+name)
        bindings[str(path.resolve())] = digest
    return dict(schema=SCHEMA, source_files=sources, bindings=bindings,
                source_manifest_sha256=native.manifest_digest(sources), executable=str(executable.resolve()),
                executable_sha256=native.sha256(executable))


def _verify_artifacts(output, report, freeze):
    require(native.sha256(output/'execution-freeze.json')==report.get('execution_freeze_sha256'),
            'first-request child execution freeze changed')
    hashes = report.get('artifact_hashes')
    required = {str(output/name) for name in ('metrics.json','worker-report.json','execution-freeze.json','owned-job-result.json')}
    require(isinstance(hashes,dict) and required<=set(hashes), 'first-request child closed artifacts missing')
    for name,digest in hashes.items():
        path = Path(name)
        require(path.is_file() and not path.is_symlink() and path.resolve().parent==output and
                native.sha256(path)==digest, 'first-request child artifact changed: '+name)
    # Shared source/runtime/asset bindings are checked by the aggregate bookend;
    # this also keeps copied references and staged resources immutable after each run.
    for name,digest in freeze['bindings'].items():
        path = Path(name)
        if path.resolve().is_relative_to(output):
            require(path.is_file() and native.sha256(path)==digest, 'first-request staged input changed: '+name)


def collect_run(output, frozen, seen_pids):
    output = output.resolve()
    report = native.read_json(output/'report.json')
    freeze = native.read_json(output/'execution-freeze.json')
    require(report.get('schema')==driver.SCHEMA and report.get('status')=='recorded_complete' and
            report.get('correctness_qualified') is True and report.get('selection_complete') is True and
            report.get('inputs_unchanged') is True and report.get('natural_native_exit') is True and
            type(report.get('native_exit_code')) is int and report['native_exit_code']==0,
            'first-request child is incomplete, changed, or did not exit naturally')
    require(all(report.get(key) is False for key in ('nonexclusive_diagnostic','performance_qualified',
            'acceptance_complete','gui_tested','gpu_outline_tested')) and
            report.get('coexisting_gui_requested_pid') is None and report.get('coexisting_gui_frozen') is None and
            freeze.get('coexisting_gui') is None, 'first-request repetition requires exclusive non-GUI scope')
    for key in ('external_instance_before_staging','external_instance_before_native',
                'external_instance_after_native','external_instance_final'):
        observed = report.get(key)
        require(isinstance(observed,dict) and observed.get('gui_processes')==[] and
                observed.get('external_instance') is None and not observed.get('error'),
                'first-request external GUI evidence differs: '+key)
    require(freeze.get('large_cost') is True and freeze.get('single_page_first_request') is True and
            all(freeze.get(key) is False for key in ('encoding_granularity_experiments',
                'cache_check_experiments','memoized_page_experiments')),
            'first-request child mode differs')
    require(report.get('source_manifest_sha256')==frozen['source_manifest_sha256'] and
            freeze.get('source_manifest_sha256')==frozen['source_manifest_sha256'] and
            freeze.get('source_files')==frozen['source_files'] and
            report.get('executable_sha256')==frozen['executable_sha256'] and
            all(freeze.get('bindings',{}).get(path)==digest for path,digest in frozen['bindings'].items()),
            'first-request source/runtime/asset/oracle identity changed between processes')
    execution,job = report.get('execution'),report.get('owned_job')
    require(isinstance(execution,dict) and type(execution.get('exit_code')) is int and execution['exit_code']==0 and
            execution.get('timed_out') is False and isinstance(job,dict) and type(job.get('exit_code')) is int and
            job['exit_code']==0 and job.get('timed_out') is False and job.get('ownership')==
            'existing NativeRunner suspended child assigned to KILL_ON_JOB_CLOSE Job before resume' and
            native.read_json(output/'owned-job-result.json')==job, 'first-request owned child did not finish cleanly')
    driver.validate_safety(report.get('process_safety'))
    _verify_artifacts(output,report,freeze)
    worker = driver.validate_closed_evidence(output,freeze)
    for key in ('status','correctness_qualified','selection_complete','native_pid','native_exit_code',
                'natural_native_exit','inputs_unchanged','native_metrics'):
        require(report.get(key)==worker.get(key), 'first-request parent/closed worker differs: '+key)
    pid = report.get('native_pid')
    require(native.integer(pid,1) and pid not in seen_pids, 'native processes must have distinct observed PIDs')
    metrics = report['native_metrics']; query = metrics['queries'][0]
    require(type(metrics.get('setup_total_ms')) in (int,float) and math.isfinite(metrics['setup_total_ms']) and
            metrics['setup_total_ms']>0, 'first-request setup timing missing/invalid')
    seen_pids.add(pid)
    return dict(report=str(output/'report.json'), report_sha256=native.sha256(output/'report.json'),
                native_pid=pid, cpu_selection_ms=query['cpu_selection_ms'], setup_total_ms=metrics['setup_total_ms'],
                query=query)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir',type=Path,required=True)
    parser.add_argument('--output',type=Path,required=True)
    args = parser.parse_args(argv)
    build,output = args.build_dir.resolve(),args.output.resolve()
    require(output.is_relative_to(native.ROOT/'out') and output!=native.ROOT/'out' and not output.exists(),
            'repeat output must be a fresh directory inside workspace out')
    output.mkdir(parents=True)
    report = dict(schema=SCHEMA,status='recorded_incomplete',required_runs=RUN_COUNT,runs=[],statistics=None,
                  correctness_qualified=False,performance_qualified=False,acceptance_complete=False,gui_tested=False,
                  gpu_outline_tested=False,started_utc=native.utc_now(),
                  scope='three fresh native processes; sole first selection after Page/WORK preparation; OS/CPU cache warmth uncontrolled')
    frozen = None
    try:
        driver.verify_gui_policy(None)
        frozen = freeze_inputs(build); native.write_json(output/'repeat-freeze.json',frozen)
        report['repeat_freeze_sha256'] = native.sha256(output/'repeat-freeze.json')
        report.update(source_manifest_sha256=frozen['source_manifest_sha256'],executable_sha256=frozen['executable_sha256'])
        seen_pids = set()
        for index in range(RUN_COUNT):
            native.bookend(frozen); driver.verify_gui_policy(None)
            run_output = output/('run-%02d'%(index+1))
            # Each call owns a fresh native process and its own exclusive GPU lock.
            code = driver.main(['--build-dir',str(build),'--output',str(run_output),
                                '--large-cost','--single-page-first-request'])
            require(code==0, 'first-request run %d failed; remaining runs were not started'%(index+1))
            report['runs'].append(collect_run(run_output,frozen,seen_pids))
            native.bookend(frozen); driver.verify_gui_policy(None)
        for run in report['runs']:
            path = Path(run['report'])
            require(path.is_file() and native.sha256(path)==run['report_sha256'], 'earlier first-request report changed')
            _verify_artifacts(path.parent,native.read_json(path),native.read_json(path.parent/'execution-freeze.json'))
        report['statistics'] = summarize([run['cpu_selection_ms'] for run in report['runs']])
        report.update(status='recorded_complete',correctness_qualified=True)
    except (OSError,ValueError,KeyError,TypeError,RuntimeError) as error:
        report.update(status='recorded_incomplete',correctness_qualified=False,statistics=None,error=str(error))
    finally:
        if frozen is not None:
            try:
                native.bookend(frozen); driver.verify_gui_policy(None)
                require(native.sha256(output/'repeat-freeze.json')==report['repeat_freeze_sha256'], 'repeat execution identity changed')
                report['inputs_unchanged'] = True
            except (OSError,ValueError,KeyError,TypeError,RuntimeError) as error:
                report.update(status='recorded_incomplete',correctness_qualified=False,statistics=None,
                              inputs_unchanged=False,final_evidence_error=str(error))
        report['finished_utc'] = native.utc_now()
        native.write_json(output/'report.json',report)
    print(report['status']+' '+str(output/'report.json'))
    return 0 if report['correctness_qualified'] else 1


if __name__=='__main__': raise SystemExit(main())
