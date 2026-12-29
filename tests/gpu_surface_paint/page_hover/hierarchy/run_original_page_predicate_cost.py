"""Owned CPU-only original Page predicate costs; source preparation is separate."""
from __future__ import annotations
import argparse
import json
import math
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import time

HERE=Path(__file__).resolve().parent
sys.path.insert(0,str(HERE))
import run_native_blocks as native
from run_native_component import diagnostic_qualification,read_process_metadata,verify_gui_policy
from run_cpu_sparse_page import REFERENCE_HASHES,validate_safety
from direct_reference import normalize_boundary_records,_normalize_segments,_segment_record

SCHEMA='gpu_fill_original_page_predicate_cost_v1'
require=native.require


def expected_queries(phase,order='baseline_first'):
    rows=[('same_color',False),('angle30_plain',False),('angle30_profiled',True),('angle30_repeat',False)]
    require(phase in ('profile_first','full','reuse'),'unknown phase')
    require(order in ('baseline_first','reuse_first'),'unknown candidate order')
    require(phase=='reuse' or order=='baseline_first','non-reuse phase cannot reverse candidate order')
    if phase=='reuse':
        a=['A_angle30_first','A_angle30_repeat']+[f'A_angle{v}' for v in (31,32,45,60)]+['A_clip37','A_clip38','A_angle30_seed1654141','A_same_color']
        c=['C_angle30_firstbuild','C_angle30_repeat']+[f'C_angle{v}' for v in (31,32,45,60)]+['C_clip37','C_clip38','C_angle30_seed1654141','C_same_color']
        baseline=[(name,False) for name in a]+[('B_angle30_profiled',True)]
        reused=[(name,False) for name in c]+[('D_angle30_profiled',True)]
        return baseline+reused if order=='baseline_first' else reused+baseline
    return rows if phase=='profile_first' else rows+[(f'angle{a}',False) for a in (31,32,45,60)]+[('clip37',False),('clip38',False)]


def query_parameters(name):
    name=name[2:] if name.startswith(('A_','B_','C_','D_')) else name
    clipped=name in ('clip37','clip38');root=1654141 if clipped or name=='angle30_seed1654141' else 1046698
    angle=90. if clipped else -1. if name=='same_color' else float(name[5:].split('_')[0])
    plane=[.5,-.5,.7071067690849304,-67.19061279296875 if name=='clip37' else -62.02210235595703] if clipped else [0.,0.,0.,0.]
    return dict(seed_key=[root,0,0,0],angle_degrees=angle,clip_active=clipped,clip_plane=plane)


def validate_metrics(data):
    require(isinstance(data,dict),'metrics must be an object')
    for key,value in dict(schema=SCHEMA,status='recorded_complete',source_provenance=1,facets=8461756,
        vertices=4244886,canonical_nodes=99472248,setup_excluded_from_queries=True,
        original_annotation_retained=True,acceptance_complete=False,performance_qualified=False,
        gui_tested=False,gpu_tested=False).items():
        require(type(data.get(key)) is type(value) and data[key]==value,'native scope differs: '+key)
    expected=expected_queries(data.get('phase'),data.get('order','baseline_first'));rows=data.get('queries')
    require(isinstance(rows,list) and [(x.get('name'),x.get('profile_enabled')) for x in rows]==expected,'query matrix differs')
    for row in rows:
        require(all(row.get(key)==value for key,value in query_parameters(row['name']).items()),'named query parameters differ')
        require(row.get('complete') is True and row.get('reference_complete') is True,'complete independent reference missing')
        reused=data['phase']=='reuse' and row['name'].startswith(('C_','D_'))
        require(row.get('local_reuse') is reused and row.get('source_provenance')==1,'source/reuse baseline differs')
        for key,limit in [('host_peak_bytes',128<<20),('source_content_peak_bytes',16<<20)]:
            require(native.integer(row.get(key)) and row[key]<=limit,'query budget differs: '+key)
        for key,value in dict(host_control_reserve_bytes=131072,cache_blocks=32,validation_batch=256,
            children_memo=True,encoding_pages=1,timing_includes_source_teardown=True).items():
            require(type(row.get(key)) is type(value) and row[key]==value,'query policy differs: '+key)
        require(type(row.get('cpu_selection_ms')) in (int,float) and math.isfinite(row['cpu_selection_ms']) and
            row['cpu_selection_ms']>0 and native.finite(row.get('source_destroy_ms')),'query timing missing')
        for key in ('costs','query_costs','predicate_costs'):
            require(isinstance(row.get(key),dict) if row['profile_enabled'] else row.get(key) is None,'profile payload differs')
        require(native.integer(row.get('member_count'),1) and row.get('reference_member_count')==row['member_count'],'reference count differs')
        name=row['name'][2:] if data['phase']=='reuse' else row['name']
        fixed=137147 if name=='same_color' else (124181 if name.startswith('angle30_') and name!='angle30_seed1654141' else 125088 if name=='angle31' else None)
        if fixed:require(row['member_count']==fixed,'original independent member inventory differs')
        if reused:
            require(row.get('cache_binding_current') is True,'reused graph lacks current source/epoch binding')
            require(native.integer(row.get('graph_bytes')) and row['graph_bytes']<=32<<20,'graph cache cap exceeded')
            require(native.finite(row.get('graph_build_ms')),'graph build cost missing')
            graph=row.get('graph',{})
            require(graph.get('builds')==1 and native.integer(graph.get('nodes'),row['member_count']) and
                native.integer(graph.get('contacts'),1) and native.integer(graph.get('binding_checks'),1) and
                native.integer(graph.get('identity_checks'),1) and graph.get('cache_bytes')==row['graph_bytes'] and
                native.integer(graph.get('peak_cache_bytes')) and row['graph_bytes']<=graph['peak_cache_bytes']<=32<<20,
                'reused graph proof/capacity counters incomplete')
            if row['name']=='C_angle30_firstbuild':
                require(row['graph_build_ms']>0 and row['cpu_selection_ms']>=row['graph_build_ms'],'first graph build excluded from query timing')
            else:require(row['graph_build_ms']==0,'warm graph query unexpectedly rebuilt cache')
    if data['phase']=='reuse':
        identity=data.get('source_identity')
        require(isinstance(identity,dict) and identity.get('annotation_token')==15439889346104766820 and
            all(native.integer(identity.get(key),1) for key in ('mesh_revision','domain_revision','commit_revision',
                'page_visible_hash','page_structure_hash','page_logical_nodes')) and
            all(row.get('source_identity')==identity for row in rows),'candidate/cache source identity changed')
        scope=data.get('candidate_lifetime_scope',{})
        require(scope.get('closed') is True and scope.get('graph_destroyed_before_close') is True and
            scope.get('previous_results_retained') is False and scope.get('limit_bytes')==128<<20 and
            native.integer(scope.get('peak_bytes')) and scope['peak_bytes']<=128<<20,
            'joint candidate/cache lifetime ownership evidence missing')
        require(scope.get('remaining_bytes_before_close')==0,'candidate/cache tracked allocation survived scope')
        require(all(row.get('selection_query_ordinal')==i and row.get('first_selection_in_process') is (i==0)
                    for i,row in enumerate(rows)),'cold-first selection order evidence differs')
        if data['order']=='reuse_first':require(data.get('graph_released_before_baseline') is True,'baseline retained unused graph')
    return dict(query_count=len(rows),candidate_metrics_valid=True,acceptance_complete=False,performance_qualified=False)


def timing_observation(data):
    rows={x['name']:x for x in data['queries']}
    result=dict(scope='CPU endpoints after source setup; build included in first reuse request; no GUI FPS or exclusive qualification')
    if data['phase']=='reuse':
        pairs=[]
        for name,baseline in rows.items():
            if not name.startswith('A_'):continue
            reused=rows['C_'+('angle30_firstbuild' if name=='A_angle30_first' else name[2:])]
            pairs.append(dict(state=name[2:],baseline_ms=baseline['cpu_selection_ms'],reuse_ms=reused['cpu_selection_ms'],
                ratio=reused['cpu_selection_ms']/baseline['cpu_selection_ms'],graph_build_ms=reused['graph_build_ms']))
        result.update(pairs=pairs,order=data['order'],whole_process_first_request=data['queries'][0]['name'],
            whole_process_first_ms=data['queries'][0]['cpu_selection_ms'],
            profiled_graph_vs_profiled_baseline_ratio=rows['D_angle30_profiled']['cpu_selection_ms']/rows['B_angle30_profiled']['cpu_selection_ms'])
    else:
        result['profile_probe_overhead_ratio']=rows['angle30_profiled']['cpu_selection_ms']/(
            (rows['angle30_plain']['cpu_selection_ms']+rows['angle30_repeat']['cpu_selection_ms'])/2)
    return result


def compare_all(data,output):
    comparisons=[]
    for row in data['queries']:
        def artifact(key):
            path=Path(row[key]);require(path.is_file() and not path.is_symlink() and path.resolve().parent==output.resolve(),'record path escaped output')
            return path
        mp,bp=artifact('members_path'),artifact('boundary_path')
        require(mp.stat().st_size<=262144*16 and bp.stat().st_size<=131072*32,'candidate export cap exceeded')
        members=mp.read_bytes();boundary=bp.read_bytes()
        require(len(members)==row['member_count']*16 and len(boundary)==row['boundary_count']*32,'partial candidate export')
        actual=sorted(struct.iter_unpack('<4I',members));require(len(set(actual))==len(actual),'duplicate candidate member')
        expected_path=artifact('reference_members_path');require(expected_path.stat().st_size<=32<<20,'reference member export cap exceeded')
        expected=[tuple(json.loads(x)) for x in expected_path.read_text().splitlines()]
        require(actual==expected,'complete independent members differ: '+row['name'])
        reference_boundary=artifact('reference_boundary_path');require(reference_boundary.stat().st_size<=32<<20,'reference boundary export cap exceeded')
        raw=[json.loads(x) for x in reference_boundary.read_text().splitlines()]
        require(len(raw)==row['reference_boundary_count'],'partial independent boundary')
        segments=[_segment_record(x[0],tuple(x[1:3]),tuple(x[3:5]),x[5]) for x in raw]
        require(normalize_boundary_records(struct.iter_unpack('<8I',boundary))==_normalize_segments(segments),
            'complete independent normalized boundary differs: '+row['name'])
        comparisons.append(dict(name=row['name'],all_records_equal=True,member_count=len(actual)))
    return comparisons


def artifacts(output):
    names=['metrics.json','native.stdout.log','native.stderr.log','paint.profile.log','process-memory.jsonl']
    paths=[output/name for name in names]+sorted(output.glob('query-*'))
    require(all(p.is_file() and not p.is_symlink() for p in paths),'closed evidence missing')
    return {str(p):native.sha256(p) for p in paths}


def fail(report,error,key='error'):
    report.update(status='failed',correctness_qualified=False)
    report[key]=str(error)


def finalize_inputs(report,freeze):
    try:
        native.bookend(freeze);report['inputs_unchanged']=True
    except (OSError,ValueError,KeyError,TypeError,RuntimeError) as error:
        report['inputs_unchanged']=False;fail(report,error,'input_error')


def verify_records(report,data,output):
    # Imported child reports and scalar validation never grant qualification.
    report.update(status='failed',correctness_qualified=False)
    report.update(validate_metrics(data))
    comparisons=compare_all(data,output)
    require(len(comparisons)==len(data['queries']) and all(x.get('all_records_equal') is True for x in comparisons),
            'complete record comparisons missing')
    report['comparisons']=comparisons
    report['timing_observation']=timing_observation(data)


def validate_closed_worker(child,output):
    require(child.get('schema')==SCHEMA and child.get('status')=='recorded_complete' and
        child.get('correctness_qualified') is True and child.get('natural_native_exit') is True and
        type(child.get('native_exit_code')) is int and child['native_exit_code']==0 and child.get('inputs_unchanged') is True,
        'closed worker failed native exit/input/qualification evidence')
    require(not any(child.get(k) for k in ('error','input_error','final_evidence_error','sampling_error','native_metrics_error')),
            'closed worker contains failure evidence')
    require(child.get('artifact_hashes')==artifacts(output),'closed worker artifact hashes differ')
    require(child.get('native_metrics')==native.read_json(output/'metrics.json'),'closed worker native metrics differ')
    validate_safety(child.get('process_safety'));validate_metrics(child['native_metrics'])


def finish_qualification(report,records_verified):
    valid=records_verified and report.get('inputs_unchanged') is True and report.get('natural_native_exit') is True and \
        report.get('native_exit_code')==0 and not any(report.get(k) for k in
        ('error','input_error','final_evidence_error','sampling_error','coexistence_error','native_metrics_error'))
    report.update(status='recorded_complete' if valid else 'failed',correctness_qualified=bool(valid))


def worker(freeze_path):
    native.in_owned_job();freeze=native.read_json(freeze_path);output=Path(freeze['output']);coexist=freeze.get('coexisting_gui')
    report=dict(schema=SCHEMA,status='failed',correctness_qualified=False,started_utc=native.utc_now())
    report.update(diagnostic_qualification(coexist is not None));process=sampler=None;records_verified=False
    try:
        native.bookend(freeze);report['external_instance_before_native']=verify_gui_policy(coexist)
        from large_height_gate import ProcessSampler
        with (output/'native.stdout.log').open('xb') as out,(output/'native.stderr.log').open('xb') as err:
            process=subprocess.Popen(freeze['native_command'],cwd=native.ROOT,
                env=native.runtime_environment(Path(freeze['build']),output/'paint.profile.log'),stdout=out,stderr=err,
                creationflags=subprocess.CREATE_NO_WINDOW)
            report['native_pid']=process.pid;sampler=ProcessSampler(process,output/'process-memory.jsonl');sampler.start()
            report['native_exit_code']=process.wait(timeout=native.remaining(freeze['deadline_monotonic_s']))
            report['natural_native_exit']=True;report['process_safety']=sampler.close();sampler=None
        validate_safety(report['process_safety']);require(report['native_exit_code']==0,'native CPU diagnostic failed')
        data=native.read_json(output/'metrics.json');report['native_metrics']=data
        verify_records(report,data,output);records_verified=True
    except (OSError,ValueError,KeyError,TypeError,RuntimeError,subprocess.TimeoutExpired) as error:
        fail(report,error)
        if (output/'metrics.json').is_file():
            try:report['native_metrics']=native.read_json(output/'metrics.json')
            except (OSError,ValueError) as read_error:fail(report,read_error,'native_metrics_error')
    finally:
        if process is not None and process.poll() is None:
            process.terminate()
            try:process.wait(timeout=5)
            except subprocess.TimeoutExpired:process.kill();process.wait(timeout=5)
            report['natural_native_exit']=False
        if sampler is not None:
            try:report['process_safety']=sampler.close()
            except (OSError,ValueError,RuntimeError) as error:fail(report,error,'sampling_error')
        try:
            report['external_instance_final']=verify_gui_policy(coexist);finalize_inputs(report,freeze)
            report['artifact_hashes']=artifacts(output)
        except (OSError,ValueError,KeyError,TypeError,RuntimeError) as error:fail(report,error,'final_evidence_error')
        finish_qualification(report,records_verified)
        report['finished_utc']=native.utc_now();native.write_json(output/'worker-report.json',report)
    return 0 if report['correctness_qualified'] else 1


def main(argv=None):
    argv=sys.argv[1:] if argv is None else argv
    if len(argv)==2 and argv[0]=='--worker':return worker(Path(argv[1]).resolve())
    parser=argparse.ArgumentParser(description=__doc__);parser.add_argument('--build-dir',type=Path,required=True)
    parser.add_argument('--output',type=Path,required=True);parser.add_argument('--phase',choices=('profile_first','full','reuse'),default='profile_first')
    parser.add_argument('--order',choices=('baseline_first','reuse_first'),default='baseline_first')
    parser.add_argument('--coexist-with-pid',type=int);args=parser.parse_args(argv)
    output=args.output.resolve();build=args.build_dir.resolve()
    require(output.is_relative_to(native.ROOT/'out') and output!=native.ROOT/'out' and not output.exists(),'fresh isolated output required')
    require(args.coexist_with_pid is None or 0<args.coexist_with_pid<=0xffffffff,'explicit positive coexist PID required')
    require(args.phase=='reuse' or args.order=='baseline_first','--order reuse_first requires --phase reuse')
    executable=build/'tests/gpu_surface_paint/Release/gpu_paint_working_page_cache_gl_tests.exe'
    require(executable.is_file(),'native executable missing');output.mkdir(parents=True)
    report=dict(schema=SCHEMA,status='failed',correctness_qualified=False,started_utc=native.utc_now());freeze=None;records_verified=False
    try:
        coexist=read_process_metadata(args.coexist_with_pid) if args.coexist_with_pid is not None else None
        report.update(diagnostic_qualification(coexist is not None));report['external_instance_before_staging']=verify_gui_policy(coexist)
        project=native.DEFAULT_PROJECT;require(project.is_file() and project.stat().st_size==163589588 and native.sha256(project)==native.ASSET_SHA,'original project changed')
        bindings={str(project.resolve()):native.ASSET_SHA};references={}
        for name,digest in REFERENCE_HASHES.items():
            source=native.ROOT/'out/cpu-sparse-original-final-02/reference'/name
            require(source.is_file() and native.sha256(source)==digest,'pinned reference changed')
            target=output/('pinned-'+name);shutil.copyfile(source,target);bindings[str(source.resolve())]=digest;bindings[str(target.resolve())]=digest;references[name]=str(target)
        config=output/'config.json';native.write_json(config,dict(project=str(project),output=str(output),phase=args.phase,order=args.order,
            reference_members=references['members.jsonl'],reference_boundary=references['boundary.jsonl']))
        bindings[str(config)]=native.sha256(config)
        paths=[executable]
        for folder in [build/'src/Release',executable.parent]+[Path(p)/'bin' for p in native._prefixes(build)]:
            if folder.is_dir():paths.extend(folder.glob('*.dll'))
        bindings.update({str(p.resolve()):native.sha256(p) for p in paths})
        sources=native.source_manifest(native.ROOT);bindings.update({str(native.ROOT/name):digest for name,digest in sources.items()})
        if coexist:bindings[coexist['executable']]=coexist['executable_sha256']
        freeze_path=output/'execution-freeze.json';worker_command=[sys.executable,str(Path(__file__).resolve()),'--worker',str(freeze_path)]
        job_path=output/'owned-job.json';job=dict(schema='obs27_owned_gui_job_v1',command=worker_command,cwd=str(native.ROOT),
            timeout_ms=900000,sample_ms=50,stdout=str(output/'owned.stdout.log'),stderr=str(output/'owned.stderr.log'),result=str(output/'owned-job-result.json'))
        native.write_json(job_path,job);bindings[str(job_path)]=native.sha256(job_path)
        command=[str(executable),'--original-page-predicate-cpu',str(config)]
        freeze=dict(schema=SCHEMA,build=str(build),output=str(output),source_files=sources,bindings=bindings,
            source_manifest_sha256=native.manifest_digest(sources),native_command=command,
            deadline_monotonic_s=time.monotonic()+900,coexisting_gui=coexist)
        native.write_json(freeze_path,freeze);report.update(native_command=command,source_manifest_sha256=freeze['source_manifest_sha256'],
            executable_sha256=native.sha256(executable),execution_freeze_sha256=native.sha256(freeze_path))
        report['execution']=native.run_logged(native.powershell_script(native.VERIFY/'run_owned_gui.ps1',['-ManifestPath',job_path]),
            native.ROOT,native.runtime_environment(build,output/'launcher.profile.log'),output,'owned-launcher',timeout=910)
        actual=native.read_json(job['result']);report['owned_job']=actual
        require(report['execution']['exit_code']==0 and not report['execution']['timed_out'] and actual.get('exit_code')==0 and
            actual.get('command')==worker_command and actual.get('cwd')==str(native.ROOT) and not actual.get('timed_out') and
            actual.get('ownership')=='existing NativeRunner suspended child assigned to KILL_ON_JOB_CLOSE Job before resume','owned Job failed')
        child=native.read_json(output/'worker-report.json');validate_closed_worker(child,output)
        report.update(child);verify_records(report,native.read_json(output/'metrics.json'),output);records_verified=True
    except (OSError,ValueError,KeyError,TypeError,RuntimeError) as error:
        fail(report,error)
        if (output/'worker-report.json').is_file():
            try:report['worker']=native.read_json(output/'worker-report.json')
            except (OSError,ValueError) as read_error:fail(report,read_error,'native_metrics_error')
    finally:
        if freeze:finalize_inputs(report,freeze)
        finish_qualification(report,records_verified)
        report['finished_utc']=native.utc_now();native.write_json(output/'report.json',report)
    return 0 if report.get('correctness_qualified') else 1


if __name__=='__main__':raise SystemExit(main())
