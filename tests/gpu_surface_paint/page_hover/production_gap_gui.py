"""Owned real-wx Gap preview/Perform regression on the default production route.

The small archive encodes two adjacent components, states 0 and 2, both below
0.2 square mm. It checks one-pass exchange through actual saved face values.
--project accepts only the pinned 8M asset and reports a separate diagnostic.
--perform-large also checks one actual large Gap commit and its Undo/Redo.
--dependency-check records the old selector-dependent tool transition first.
"""
from __future__ import annotations

import argparse
from array import array
import json
import math
from pathlib import Path
import re
import time
import traceback
import xml.etree.ElementTree as ET
import zipfile

import production_fill_gui as common
from cpu_page_fill_batch_gui import page_value
from cpu_page_large_parent_gui import click_item, paint
from cpu_page_lifecycle_gui import enter_tool, deferred_selectors
from page_fill_live_observation import LiveFillObservation
from page_fill_upload_metrics import parse_commit_window
from production_triangle_gui import history_pair
from gui_assertions import capture
from gui_gate import require, verify_notifications
from gate_support import changed_inputs, gpu_exclusive, manifest_digest, sha256, source_manifest, utc_now, write_json
from run_native_component import read_process_metadata, verify_gui_policy

ROOT = common.ROOT
NS = 'http://schemas.microsoft.com/3dmanufacturing/core/2015/02'


def write_fixture(path):
    """3MF core mesh + the production paint_color attribute, no model mutation API.

    bbs_3mf.cpp appends paint_color to mmu_segmentation; ModelVolume.cpp reads
    reversed hex nibbles. Model.cpp CONST_FILAMENTS[2] is "8"; zero is absent.
    The unscaled mesh has physical component areas below 0.2 square mm.
    """
    require(not path.exists(), 'fixture must be a fresh owned file')
    vertices = ((0,0,0),(.3,0,0),(0,.3,0),(0,0,.3))
    faces = ((0,2,1),(0,1,3),(0,3,2),(1,2,3))
    vertex_xml = ''.join(f'<vertex x="{x}" y="{y}" z="{z}"/>' for x,y,z in vertices)
    face_xml = ''.join(f'<triangle v1="{a}" v2="{b}" v3="{c}"'+
        (' paint_color="8"' if i>=2 else '')+'/>' for i,(a,b,c) in enumerate(faces))
    model = (f'<?xml version="1.0" encoding="UTF-8"?><model unit="millimeter" xml:lang="en-US" xmlns="{NS}">'
        '<resources><object id="1" type="model" name="Gap two-component exchange"><mesh><vertices>'+vertex_xml+
        '</vertices><triangles>'+face_xml+'</triangles></mesh></object></resources>'
        '<build><item objectid="1" transform="1 0 0 0 1 0 0 0 1 120 120 0"/></build></model>')
    entries = {'3D/3dmodel.model':model,
        '[Content_Types].xml':'<?xml version="1.0" encoding="UTF-8"?><Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types"><Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/><Default Extension="model" ContentType="application/vnd.ms-package.3dmanufacturing-3dmodel+xml"/></Types>',
        '_rels/.rels':'<?xml version="1.0" encoding="UTF-8"?><Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Target="/3D/3dmodel.model" Id="rel0" Type="http://schemas.microsoft.com/3dmanufacturing/2013/01/3dmodel"/></Relationships>'}
    with zipfile.ZipFile(path,'x',zipfile.ZIP_DEFLATED) as archive:
        for name,text in entries.items():archive.writestr(name,text)


def read_fixture_states(path):
    """Read actual exporter faces, not preview colors or aggregate color counts."""
    meshes=[]
    with zipfile.ZipFile(path) as archive:
        require(archive.testzip() is None,'3MF ZIP CRC failed')
        for name in archive.namelist():
            if name.lower().endswith('.model'):
                meshes.extend(ET.fromstring(archive.read(name)).findall('.//{'+NS+'}mesh'))
    require(len(meshes)==1,'small fixture must retain exactly one actual mesh')
    mesh=meshes[0]
    vertices=[tuple(float(v.attrib[k]) for k in ('x','y','z')) for v in mesh.findall('./{'+NS+'}vertices/{'+NS+'}vertex')]
    faces=mesh.findall('./{'+NS+'}triangles/{'+NS+'}triangle')
    require(len(faces)==4,'small fixture face inventory changed')
    states=[];areas=[];edges={}
    for face in faces:
        code=face.get('paint_color','')
        require(code in ('','0','8'),'fixture unexpectedly gained subdivision or another material: '+code)
        states.append(2 if code=='8' else 0)
        indices=[int(face.attrib[k]) for k in ('v1','v2','v3')]
        a,b,c=(vertices[i] for i in indices)
        u=[b[i]-a[i] for i in range(3)];v=[c[i]-a[i] for i in range(3)]
        cross=(u[1]*v[2]-u[2]*v[1],u[2]*v[0]-u[0]*v[2],u[0]*v[1]-u[1]*v[0])
        areas.append(math.sqrt(sum(x*x for x in cross))*.5)
        for i in range(3):
            edge=(indices[i],indices[(i+1)%3]);edges[edge]=edges.get(edge,0)+1
    return dict(states=states,triangles=len(faces),component_areas=[sum(areas[:2]),sum(areas[2:])],
        closed_reciprocal=all(count==1 and edges.get((b,a))==1 for (a,b),count in edges.items()))


def verify_swap(before,after):
    require(before['states']==[0,0,2,2] and after['states']==[2,2,0,0] and
        before['triangles']==after['triangles']==4 and before['closed_reciprocal'] and after['closed_reciprocal'],
        'Perform did not exchange both complete components once (including state 0)')
    require(all(0<x<.2 for x in before['component_areas']) and
        all(abs(a-b)<1e-8 for a,b in zip(before['component_areas'],after['component_areas'])),
        'saved local geometry/area changed')
    return dict(all_roots_swapped=True,source_states=before['states'],target_states=after['states'],
        local_component_areas=before['component_areas'],oracle='actual exported paint_color on every source face')


def profile_text(app):
    return (app.directory/'paint.profile.log').read_text(encoding='utf-8',errors='replace')


def validate_profile(text,pid):
    rows=[]
    for line in text.splitlines():
        row=dict(re.findall(r'\b(\w+)=([^\s]+)',line))
        if row.get('pid')!=str(pid):continue
        require(row.get('phase') not in ('gpu_paint_fill_exact_prepare',
            'gpu_paint_hierarchy_legacy_selector_preflight','gpu_paint_test_page_fill'),
            'Gap expanded a complete selector or used the experimental route: '+line)
        require(not (row.get('phase')=='gpu_paint_queue' and row.get('result')=='paused'),
            'Gap paused painting: '+line)
        rows.append(row)
    return rows


def dependency_check(app,report):
    click_item(app,'tool.gap')
    # Retain evidence before assertions: old executables do not have page_gap.
    state=app.state();report['gap_dependency_state']=state
    report['gap_dependency_profile']=profile_text(app)
    deferred_selectors(state)
    validate_profile(report['gap_dependency_profile'],app.process.pid)
    return state


def observation(app):
    value=app.op('page_gap',observation='activity').get('page_gap')
    require(isinstance(value,dict) and value.get('production') is True and
        type(value.get('attached')) is bool and value.get('state') in ('inactive','pending','ready','rejected'),
        'actual production Gap observation unavailable')
    return value


def validate_ready(value,threshold,facets):
    require(value.get('production') is True and value.get('attached') is True and
        value.get('state')=='ready' and not value.get('error'),'Gap analysis is not complete/current')
    for key in ('request','source_commit_revision'):
        require(type(value.get(key)) is int and value[key]>0,'missing Gap source/request identity: '+key)
    for key in ('analysis_builds','analysis_reuses','scanned_roots','small_components','candidate_cells','host_peak_bytes','page_reads'):
        require(type(value.get(key)) is int and value[key]>=0,'invalid Gap work evidence: '+key)
    require(value['host_peak_bytes']<=128*1024*1024,'Gap exceeded its joint Host cap')
    for key in ('threshold','analysis_ms','plan_ms'):
        require(type(value.get(key)) in (int,float) and math.isfinite(value[key]) and value[key]>=0,
            'invalid actual Gap measurement: '+key)
    require(abs(value['threshold']-threshold)<1e-6,'Gap presented an obsolete threshold')
    require((threshold==0 and value['candidate_cells']==0) or value['scanned_roots']==facets,
        'Gap presented a partial whole-model scan')
    if value['candidate_cells']:
        require(type(value.get('preview_draws')) is int and value['preview_draws']>0 and
            type(value.get('preview_generation')) is int and value['preview_generation']==value['request'],
            'CPU Gap completion is not a current actual GPU preview draw')
    return value


def wait_ready(app,threshold,facets):
    deadline=min(app.deadline,time.monotonic()+90)
    while time.monotonic()<deadline:
        reply=app.op('render',observation='activity');verify_notifications(reply['activity'])
        require(not reply['activity']['painter']['failed'],'Gap paused the queue')
        value=observation(app)
        require(value['state']!='rejected' and not value.get('error'),'Gap analysis rejected: '+str(value))
        if value['state']=='ready':
            if value.get('candidate_cells',0)>0 and (value.get('preview_draws',0)<=0 or
                    value.get('preview_generation')!=value.get('request')):
                time.sleep(.02)
                continue
            validate_ready(value,threshold,facets)
            deferred_selectors(app.state())
            return value
        time.sleep(.02)
    raise RuntimeError('Gap did not publish a complete current plan before the diagnostic deadline')


def validate_wheel(reply,pid,point,rotation,*,control):
    value=reply.get('mouse_dispatch',{})
    expected=dict(schema='native_wx_mouse_dispatch_v1',clock='steady_clock_us',native_pid=pid,
        event='wheel',x=point[0],y=point[1],rotation=rotation,delta=120,wheel_axis='vertical',
        alt=not control,control=control,shift=False,owned=True,owned_event=True)
    require(rotation in (-120,120) and all(type(value.get(k)) is type(v) and value[k]==v for k,v in expected.items()),
        'Gap wheel did not traverse the owned native input route')
    require(type(value.get('started_us')) is int and type(value.get('finished_us')) is int and
        0<=value['started_us']<=value['finished_us'],'invalid actual wheel clock')
    before,after=value.get('fill_parameters_before',{}),value.get('fill_parameters_after',{})
    require(before.get('mode')==after.get('mode')=='gap' and all(type(p.get(k)) in (int,float)
        and math.isfinite(p[k]) for p in (before,after) for k in ('gap_area','clip_ratio','angle_degrees')),
        'Gap actual before/after parameters unavailable')
    changed='gap_area' if control else 'clip_ratio';unchanged='clip_ratio' if control else 'gap_area'
    step=.2 if control else .01;maximum=5. if control else 1.
    expected_value=min(maximum,max(0.,before[changed]+(step if rotation>0 else -step)))
    require(abs(after[changed]-expected_value)<1e-6 and after[unchanged]==before[unchanged] and
        after['angle_degrees']==before['angle_degrees'],'Gap wheel changed the wrong predicate or step')
    require(all(reply.get('activity',{}).get('painter',{}).get(k)==v for k,v in after.items()),
        'wheel result differs from live painter parameters')
    return value


def wheel(app,point,rotation,*,control):
    reply=app.op('mouse',event='wheel',x=point[0],y=point[1],rotation=rotation,
        delta=120,control=control,alt=not control,owned=True,observation='activity')
    return validate_wheel(reply,app.process.pid,point,rotation,control=control)


def foreground_point(app,output):
    shot,image,raw=capture(app,output)
    depth=array('f');depth.frombytes(raw);width,height=image.size
    candidates=[(abs(x-width*.65)+abs(y-height*.5),x,y) for y in range(100,height-80,3)
        for x in range(max(620,width//3),width-50,3)
        if math.isfinite(depth[(height-1-y)*width+x]) and 0<=depth[(height-1-y)*width+x]<.999999]
    require(candidates,'no actual foreground pixel for stationary native wheel input')
    _,x,y=min(candidates)
    point=common.original.to_client(dict(x=x,y=y),app.op('state',observation='activity')['activity'],image)
    app.op('mouse',event='move',x=point[0],y=point[1],owned=True,observation='activity')
    return point,(shot,image,raw)


def preview_image_evidence(before,after):
    _,a,raw_a=before;_,b,raw_b=after
    require(a.size==b.size and raw_a==raw_b,'Gap preview changed actual scene depth')
    width,height=a.size;depth=array('f');depth.frombytes(raw_a)
    require(len(depth)==width*height,'snapshot depth dimensions differ')
    first,second=a.convert('RGBA').tobytes(),b.convert('RGBA').tobytes()
    foreground=changed=0
    for y in range(height):
        for x in range(620,width):
            z=depth[(height-1-y)*width+x]
            if math.isfinite(z) and 0<=z<.999999:
                foreground+=1;i=(y*width+x)*4
                changed+=first[i:i+4]!=second[i:i+4]
    require(foreground>=30 and changed>=30,'no actual model-colored Gap preview at unchanged depth')
    return dict(model_foreground_pixels=foreground,model_rgba_changed_pixels=changed,
        scene_depth_equal=True,scope='observable color override; exact per-pixel shading is not certified')


def validate_wireframe_key(reply,pid,before):
    value=reply.get('key_dispatch',{})
    expected=dict(schema='native_wx_key_dispatch_v1',clock='steady_clock_us',native_pid=pid,
        event='press',key='return',alt=True,shift=True,control=False,owned=True,owned_event=True,
        wireframe_before=before,wireframe_after=not before)
    require(all(type(value.get(k)) is type(v) and value[k]==v for k,v in expected.items()),
        'wireframe shortcut did not traverse owned native keys or actually toggle the view')
    require(type(value.get('started_us')) is int and type(value.get('finished_us')) is int and
        0<=value['started_us']<=value['finished_us'],'invalid actual key clock')
    return value


def wireframe_cycle(app,output,report,facets,source_plan):
    baseline=page_value(app.state());previous=capture(app,output/'wireframe-before')
    evidence=report['wireframe']=dict(before_snapshot=previous[0],toggles=[])
    last_plan=source_plan
    for before in (False,True):
        dispatch=validate_wireframe_key(app.op('key',event='press',key='return',alt=True,shift=True,
            control=False,owned=True,observation='activity'),app.process.pid,before)
        plan=wait_ready(app,source_plan['threshold'],facets)
        require(all(plan[k]==source_plan[k] for k in
            ('request','analysis_builds','candidate_cells','source_commit_revision')),
            'wireframe changed Gap classification, source or request')
        if plan['candidate_cells']:
            require(plan['preview_draws']>last_plan['preview_draws'],
                'wireframe did not produce a new actual current Gap preview draw')
        current=capture(app,output/('wireframe-off' if before else 'wireframe-on'))
        checkpoint=app.state();deferred_selectors(checkpoint)
        require(page_value(checkpoint)==baseline,'wireframe modified complete Page data')
        image=preview_image_evidence(previous,current)
        evidence['toggles'].append(dict(dispatch=dispatch,plan=plan,snapshot=current[0],image=image))
        previous=current;last_plan=plan
    evidence['complete_page_unchanged']=True


def alt_clip(app,output,report,point,facets,source_plan):
    baseline=capture(app,output/'clip-baseline');events=[];probes=[];changed=0
    for batch in range(10):
        for _ in range(5):
            events.append(wheel(app,point,120,control=False))
            app.op('render',observation='activity')
        plan=wait_ready(app,.2,facets)
        require(plan['candidate_cells']==source_plan['candidate_cells'] and
            plan['analysis_builds']==source_plan['analysis_builds'] and
            plan['source_commit_revision']==source_plan['source_commit_revision'],
            'clip changed Gap classification or rebuilt source analysis')
        current=capture(app,output/f'clip-{batch:02d}')
        changed=common.changed_model_depth(baseline[2],current[2],baseline[1].size)
        probes.append(dict(plan=plan,snapshot=current[0],changed_depth_pixels=changed))
        if changed>=30:break
    require(changed>=30,'actual Alt input did not cut model depth within 50 notches')
    restored=None
    for _ in events:
        restored=wheel(app,point,-120,control=False)
        app.op('render',observation='activity')
    require(restored and abs(restored['fill_parameters_after']['clip_ratio'])<1e-6,
        'reverse Alt input failed to restore zero clip')
    recovered=wait_ready(app,.2,facets)
    restored_image=capture(app,output/'clip-restored')
    require(restored_image[2]==baseline[2],'zero clip did not restore original model depth')
    report['alt_clip']=dict(dispatches=events,probes=probes,recovered=recovered,
        restored_snapshot=restored_image[0],complete_depth_restored=True,classification_unchanged=True)


def save_fixture(app,output):
    app.op('save',path=str(output),normal_save_action=True)
    require(output.is_file(),'production Save did not export fixture')
    return read_fixture_states(output)


def parse_tiny_commit_work(text,*,queue_id,native_pid):
    """Four-face work receipt; short draws need not emit sampled render-frame logs."""
    require(type(queue_id) is int and 0<queue_id<=0xffffffff and
        type(native_pid) is int and 0<native_pid<=0xffffffff,'invalid tiny queue/process identity')
    def number(row,key,minimum=0):
        value=row.get(key)
        require(isinstance(value,str) and value.isascii() and value.isdecimal() and
            minimum<=int(value)<=0xffffffffffffffff,'invalid tiny native counter: '+key)
        return int(value)
    phases={'gpu_paint_queue','gpu_paint_region_queue','gpu_paint_paged_store_draw','gpu_paint_live_frame_route'}
    rows=[]
    for line,text_line in enumerate(text.splitlines()):
        pairs=re.findall(r'\b([A-Za-z_]\w*)=([^\s]+)',text_line);row=dict(pairs)
        if row.get('phase') not in phases:continue
        require(len(row)==len(pairs),'duplicate tiny native record key')
        if number(row,'pid',1)!=native_pid:continue
        require(row.get('clock')=='steady_us','tiny native steady clock required')
        row['_line']=line;row['_seq']=number(row,'seq',1);row['_time']=number(row,'ts_us');rows.append(row)
    markers=[r for r in rows if r['phase']=='gpu_paint_queue' and number(r,'queue_id',1)==queue_id]
    selected=[]
    for result in ('sealed','executing','committed'):
        found=[r for r in markers if r.get('result')==result]
        require(len(found)==1,'one tiny '+result+' marker required');selected.append(found[0])
    start,executing,end=selected
    require(start['_line']<executing['_line']<end['_line'] and start['_time']<end['_time'],
        'tiny commit markers are out of order')
    stroke=number(executing,'stroke_id',1)
    require(number(end,'stroke_id',1)==stroke,'tiny committed stroke differs from executing stroke')
    window=[r for r in rows if start['_line']<=r['_line']<=end['_line']]
    last_seq=start['_seq']-1;last_time=start['_time']
    for row in window:
        require(last_seq<row['_seq']<=end['_seq'] and last_time<=row['_time']<=end['_time'],
            'unordered tiny native records')
        last_seq=row['_seq'];last_time=row['_time']
        if row['phase']=='gpu_paint_queue':
            require(number(row,'queue_id',1)==queue_id and row.get('result') not in
                ('paused','cancelled','rejected','failed'),'foreign or failed tiny queue inside commit window')
    accepted=[r for r in window if r['phase']=='gpu_paint_region_queue']
    require(len(accepted)==1 and accepted[0].get('result')=='accepted' and
        number(accepted[0],'queue_id',1)==queue_id and number(accepted[0],'operation')==2 and
        accepted[0]['_line']<executing['_line'],'tiny receipt lacks one ordered Gap admission')
    routes={};last_route=last_render=0
    for row in window:
        if row['phase']!='gpu_paint_live_frame_route':continue
        require(number(row,'mesh_idx')==0 and number(row,'stroke_id',1)==stroke and
            number(row,'rendered_with_gpu')==1 and row.get('renderer_path_state')=='gpu' and
            row.get('selected_source') in ('committed','working'),'tiny route has a foreign source or no actual GPU draw')
        require(all(number(row,key)==0 for key in ('cpu_render_count','provisional_display','working_failed',
            'capacity_blocked','hierarchy_fault_latched','exact_legacy_baseline_rendered')),
            'tiny route reported CPU rendering, provisional output or a fault')
        route=number(row,'route_frame',1);render=number(row,'gpu_render_count',1)
        require(route>last_route and render>last_render and row['_line']>executing['_line'],
            'tiny route counters are not ordered actual draws')
        routes[render]=row['_line'];last_route=route;last_render=render
    counters=('loaded_blocks','uploaded_bytes','staged_bytes','page_prepare_us','block_load_cpu_us')
    stroke_work=dict.fromkeys(counters,0);idle_work=dict.fromkeys(counters,0);stroke_rows=idle_rows=0
    for row in window:
        if row['phase']!='gpu_paint_paged_store_draw':continue
        require(number(row,'mesh_idx')==0 and number(row,'source_facets',1)==4 and
            row.get('result')=='submitted' and number(row,'consumer_poll_failed')==0 and
            number(row,'batches',1)>0 and number(row,'roots_submitted',1)>0 and row['_line']>executing['_line'],
            'tiny Page draw has wrong geometry, no submission or a fault')
        row_stroke=number(row,'stroke_id');render=number(row,'render_count',1)
        require(row_stroke in (0,stroke),'tiny Page draw belongs to another stroke')
        if row_stroke:
            require(render in routes and row['_line']<routes[render],'tiny Page work lacks its actual GPU route')
            target=stroke_work;stroke_rows+=1
        else:target=idle_work;idle_rows+=1
        values={key:number(row,key) for key in counters}
        require(values['block_load_cpu_us']<=values['page_prepare_us'],'tiny block load exceeds inclusive preparation')
        for key,value in values.items():target[key]+=value
    require(routes and stroke_rows,'tiny receipt requires actual GPU routes and matching Page work')
    return dict(schema='gpu_gap_tiny_commit_work_v1',native_pid=native_pid,queue_id=queue_id,stroke_id=stroke,
        mesh_idx=0,source_facets=4,sealed_seq=start['_seq'],committed_seq=end['_seq'],
        elapsed_us=end['_time']-start['_time'],actual_route_records=len(routes),
        paged_draw_records=stroke_rows+idle_rows,stroke_paged_draw_records=stroke_rows,idle_paged_draw_records=idle_rows,
        stroke_work=stroke_work,idle_work=idle_work,**{key:stroke_work[key]+idle_work[key] for key in counters},
        scope='all Page work temporally inside queue window; stroke and idle groups conserve totals; routes bind executing stroke',
        sampled_render_frames_required=False,event_causality_proven=False,physical_vram_measured=False,
        gui_fps_measured=False,gui_latency_measured=False,performance_qualified=False,acceptance_complete=False)


def large_page_scale(value):
    roots,nodes=value.get('roots'),value.get('nodes')
    require(type(roots) is int and roots==8461756 and type(nodes) is int and nodes>=roots and
        (nodes-roots)%4==0,'large canonical Page node/root inventory is unavailable or invalid')
    return dict(source_mesh_facets=roots,canonical_roots=roots,canonical_folded_nodes=nodes,
        canonical_leaf_lower_bound=(3*nodes+roots)//4,physical_leaf_count_inferred=False,
        scope='baseline canonical four-child forest; physical Page subdivision may retain more leaves')


def parse_large_gap_costs(text,native_pid,plans):
    identities={(p['request'],p['source_commit_revision'],p['threshold']) for p in plans}
    require(identities,'large Gap cost evidence incomplete: no observed Ready requests')
    fields=('seq','ts_us','request','source_commit_revision','roots','leaves','enumerated_nodes','enumeration_batches','enumeration_reloads',
        'contact_frames','contact_seek_steps','page_reads','memo_hits','memo_entries','authority_calls',
        'check_calls','host_peak_bytes')
    records=[];unmatched=[];previous=None
    for line in text.splitlines():
        pairs=re.findall(r'\b([A-Za-z_]\w*)=([^\s]+)',line);row=dict(pairs)
        if row.get('phase')!='gpu_paint_page_gap_costs' or row.get('pid')!=str(native_pid) or row.get('result')!='complete':continue
        require(len(pairs)==len(row) and row.get('clock')=='steady_us','large Gap cost evidence incomplete: invalid native record')
        observed={}
        for key in fields:
            raw=row.get(key)
            require(isinstance(raw,str) and raw.isascii() and raw.isdecimal() and int(raw)<=0xffffffffffffffff,
                'large Gap cost evidence incomplete: missing/invalid '+key)
            observed[key]=int(raw)
        require(observed['seq']>0 and observed['request']>0 and observed['source_commit_revision']>0 and
            observed['roots']==8461756 and observed['leaves']>0 and
            0<observed['host_peak_bytes']<=128*1024*1024,'large Gap cost evidence incomplete: scope or Host budget')
        try:analysis_ms=float(row['analysis_ms']);threshold=float(row['threshold'])
        except (KeyError,ValueError):raise RuntimeError('large Gap cost evidence incomplete: analysis_ms/threshold')
        require(math.isfinite(analysis_ms) and analysis_ms>0 and math.isfinite(threshold) and 0<threshold<=5,
            'large Gap cost evidence incomplete: analysis_ms/threshold')
        require(previous is None or observed['seq']>previous['seq'] and observed['ts_us']>=previous['ts_us'],
            'large Gap cost evidence incomplete: unordered analyses')
        observed.update(analysis_ms=analysis_ms,threshold=threshold,native_record=row);previous=observed
        matches=any(observed['request']==request and observed['source_commit_revision']==revision and
            abs(threshold-wanted)<1e-6 for request,revision,wanted in identities)
        (records if matches else unmatched).append(observed)
    require(records and {p['source_commit_revision'] for p in plans}<={r['source_commit_revision'] for r in records},
        'large Gap cost evidence incomplete: a Ready source version lacks matching native request costs')
    return dict(schema='gpu_gap_large_analysis_costs_v1',complete=True,native_pid=native_pid,records=records,
        unmatched_complete_records=unmatched,
        scope='complete native analyses matched to actual Ready request/source/threshold; baseline folded counts are not physical traversal equality',
        performance_qualified=False,acceptance_complete=False)


def perform_gap(app,live,report,baseline,facets,source_plan):
    require(source_plan['candidate_cells']>0,'Perform requires a nonempty current Gap plan')
    rows=validate_profile(profile_text(app),app.process.pid)
    before_seq=max((int(row.get('seq',0)) for row in rows),default=0)
    began=time.monotonic();start=f'r{app.sequence+1:05d}'
    click_item(app,'gap.perform')
    after=live.wait_settled(app,report,'gap_perform',began=began,start_request_id=start)
    deferred_selectors(after);changed=page_value(after)
    require(changed!=baseline,'Perform changed no complete Page data')
    accepted=[r for r in validate_profile(profile_text(app),app.process.pid) if
        r.get('phase')=='gpu_paint_region_queue' and r.get('result')=='accepted' and
        r.get('operation')=='2' and int(r.get('seq',0))>before_seq]
    require(len(accepted)==1,'Perform did not submit one real Gap transaction')
    report['perform_queue']=accepted[0]
    work_parser=parse_tiny_commit_work if facets==4 else parse_commit_window
    report['perform_native_work']=work_parser(profile_text(app),queue_id=int(accepted[0]['queue_id']),
        native_pid=app.process.pid)
    history_pair(app,live,report,'gap',baseline,changed)
    revised=wait_ready(app,source_plan['threshold'],facets)
    require(revised['source_commit_revision']>source_plan['source_commit_revision'],
        'post-Perform analysis retained old Page version')
    report['after_perform']=revised
    validate_profile(profile_text(app),app.process.pid)
    return changed


def exercise(app,output,report,*,large=False,dependency_only=False,perform_large=False):
    require(not perform_large or large and not dependency_only,'large Perform requires the pinned large project and full diagnostic')
    live=LiveFillObservation('activity',verify_notifications=verify_notifications)
    app.op('select_all');loaded=app.settled(paint=False,timeout=180)
    facets=8461756 if large else 4
    require(len(loaded['volumes'])==1 and loaded['volumes'][0]['source_facets']==facets and
        not loaded['volumes'][0]['annotation_empty'],'actual painted fixture differs')
    if not large and not dependency_only:
        source=save_fixture(app,output/'loaded.3mf')
        require(source['states']==[0,0,2,2] and source['closed_reciprocal'] and
            all(0<a<.2 for a in source['component_areas']),'actual imported states/local geometry differ')
        report['loaded_fixture']=source
    initial=enter_tool(app);deferred_selectors(initial)
    dependency_check(app,report)
    if dependency_only:
        report['dependency_check_passed']=True
        return
    baseline=page_value(app.state())
    if large:
        require(len(baseline)==1,'large diagnostic requires one complete Page')
        report['baseline_page_value']=baseline
        report['large_page_scale']=large_page_scale(baseline[0])
    zero=wait_ready(app,0.,facets);report['zero_threshold']=zero
    point,zero_image=foreground_point(app,output/'zero-threshold')
    report['native_wheel_point']=dict(client=point,snapshot=zero_image[0])
    report['ctrl_up']=wheel(app,point,120,control=True)
    first=wait_ready(app,.2,facets);report['first_plan']=first
    if not large:require(first['small_components']==2 and first['candidate_cells']==4,'small fixture plan is incomplete')
    preview=capture(app,output/'preview')
    actual=validate_ready(observation(app),.2,facets)
    require(actual['request']==first['request'] and actual['source_commit_revision']==first['source_commit_revision'],
        'snapshot belongs to a different Gap source/plan')
    report['preview_snapshot']=preview[0]
    if first['candidate_cells']:
        report['preview_image_evidence']=preview_image_evidence(zero_image,preview)
    report['ctrl_replay']=wheel(app,point,120,control=True)
    replay=wait_ready(app,.4,facets)
    require(replay['analysis_builds']==first['analysis_builds'] and replay['analysis_reuses']>first['analysis_reuses'] and
        replay['request']>first['request'],'threshold change rebuilt analysis or reused an obsolete request')
    report['threshold_reuse']=replay
    report['ctrl_restore']=wheel(app,point,-120,control=True);first=wait_ready(app,.2,facets)
    alt_clip(app,output,report,point,facets,first)
    wireframe_cycle(app,output,report,facets,wait_ready(app,.2,facets))
    require(page_value(app.state())==baseline,'Gap preview/wheels changed complete Page data')
    transitions=report['tool_transitions']=[]
    for tool in ('tool.triangle','tool.fill','tool.circle'):
        click_item(app,tool);app.op('render',observation='activity')
        inactive=observation(app)
        require(inactive['state']=='inactive','leaving Gap retained active overrides')
        checkpoint=app.state();deferred_selectors(checkpoint)
        require(page_value(checkpoint)==baseline,'tool change modified Page data')
        click_item(app,'tool.gap');current=wait_ready(app,.2,facets)
        transitions.append(dict(tool=tool,off=inactive,on=current))
    if large:
        commit=report['large_commit']=dict(requested=perform_large,status='skipped',commit_verified=False,
            candidate_cells=current['candidate_cells'],reason='not_requested' if not perform_large else 'empty_current_plan')
        if perform_large and current['candidate_cells']:
            commit.update(status='incomplete',reason='commit_or_history_not_verified')
            perform_gap(app,live,report,baseline,facets,current)
            commit.update(status='passed',commit_verified=True,reason='',
                scope='one actual Gap transaction and complete Page Undo/Redo; original asset is not saved')
        measured_plans=[report['first_plan']]+[item['on'] for item in transitions]
        if 'after_perform' in report:measured_plans.append(report['after_perform'])
        report['large_analysis_costs']=parse_large_gap_costs(profile_text(app),app.process.pid,measured_plans)
        report.update(diagnostic_complete=True,performance_qualified=False,
            scope='complete 8M preview, threshold replay, clip, wireframe and mode lifecycle; large_commit records optional submission evidence')
        return
    changed=perform_gap(app,live,report,baseline,facets,current)
    app.op('gizmo',target='none');app.settled(paint=False,logical_closed=True,timeout=180)
    report['after_exit']=observation(app)
    require(report['after_exit']['state']=='inactive','exit retained Gap work/overrides')
    saved=save_fixture(app,output/'performed.3mf')
    report['one_pass_exchange']=verify_swap(source,saved)
    returned=enter_tool(app);deferred_selectors(returned)
    require(page_value(returned)==changed,'exit/Save/reentry changed complete Page semantics')
    click_item(app,'tool.gap');report['reentered_plan']=wait_ready(app,.2,facets)
    brushed=paint(app,live,report,point,'version_changing_brush',3,large=False)
    deferred_selectors(brushed)
    require(page_value(brushed)!=changed,'actual Brush did not change the source version')
    click_item(app,'tool.gap');current=wait_ready(app,.2,facets)
    require(current['source_commit_revision']>report['reentered_plan']['source_commit_revision'],
        'Gap failed to invalidate after actual Brush edit')
    report['after_brush']=current
    validate_profile(profile_text(app),app.process.pid)
    report.update(behavior_complete=True,lifecycle_complete=True,pixel_correctness_qualified=False,
        performance_qualified=False,profile_evidence=dict(legacy_selector_prepares=0,experimental_route=False))


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--application',type=Path,required=True)
    parser.add_argument('--output',type=Path,required=True)
    parser.add_argument('--project',type=Path)
    parser.add_argument('--perform-large',action='store_true',help='also submit one actual Gap operation in the isolated 8M instance; never save the input')
    parser.add_argument('--dependency-check',action='store_true')
    parser.add_argument('--coexist-with-pid',type=int)
    args=parser.parse_args();output=args.output.resolve();executable=args.application.resolve()
    require(not args.perform_large or args.project and not args.dependency_check,
        '--perform-large requires --project and cannot be combined with --dependency-check')
    require(output.is_relative_to(ROOT/'out') and not output.exists(),'fresh owned output required')
    output.mkdir(parents=True)
    project=args.project.resolve() if args.project else output/'gap-exchange.3mf'
    if args.project:require(sha256(project)==common.original.ASSET_SHA,'large diagnostic must use the pinned original 8M asset')
    else:write_fixture(project)
    asset=sha256(project);frozen=source_manifest(ROOT)
    shaders=common.bind_runtime_shaders(executable,ROOT/'resources/shaders')
    binaries=common.runtime_binary_manifest(executable)
    write_json(output/'source_manifest.json',frozen);write_json(output/'shader_manifest.json',shaders)
    report=dict(schema='production_gap_page_gui_v1',status='failed',acceptance_complete=False,
        started_utc=utc_now(),case=dict(id='production_gap_page',requires_gpu_lifetime_evidence=True),
        source_sha256=manifest_digest(frozen),shader_sha256=manifest_digest(shaders),
        executable_sha256=sha256(executable),runtime_binaries=binaries,project=str(project),asset_sha256=asset,
        default_route=True,arm_commands_allowed=False,dependency_check_only=args.dependency_check,
        perform_large_requested=args.perform_large,
        performance_qualified=False)
    coexist=read_process_metadata(args.coexist_with_pid) if args.coexist_with_pid else None
    app=None
    with gpu_exclusive():
        report['external_before']=verify_gui_policy(coexist)
        try:
            app=common.ProductionApplication.__new__(common.ProductionApplication)
            app.__init__(executable,output/'app',report['case'],filament_colors=['#00FF00','#0066FF','#FF00AA','#FF8800'])
            loaded=app.request('trigger_load_project2',dict(file=str(project),discard_preset_changes=True),timeout=180)
            require(loaded['payload']['status']=='loaded','real project import failed')
            exercise(app,output,report,large=bool(args.project),dependency_only=args.dependency_check,
                perform_large=args.perform_large)
            report['status']='passed_dependency_check' if args.dependency_check else 'passed_large_diagnostic' if args.project else 'passed_targeted_gui'
        except Exception as error:
            report['error']=str(error);report['traceback']=traceback.format_exc()
        finally:
            write_json(output/'report.json',report)
            if app is not None:
                app.closing=True
                try:
                    if app.process is not None and app.process.poll() is None and app.channel is not None:
                        state=app.state()
                        if state.get('paint_on'):
                            if state['painter']['failed']:app.op('undo');app.settled(paint=True,timeout=120)
                            app.op('gizmo',target='none');app.settled(paint=False,logical_closed=True,timeout=180)
                except Exception as error:
                    report['cleanup_error']=str(error);report['status']='failed'
                finally:
                    try:app.close()
                    except Exception as error:report['close_error']=str(error);report['status']='failed'
            try:
                report['external_after']=verify_gui_policy(coexist)
                report['changed_inputs']=changed_inputs(frozen,source_manifest(ROOT))
                common.runtime_binary_manifest(executable,expected=binaries)
                require(not report['changed_inputs'] and shaders==common.bind_runtime_shaders(executable,ROOT/'resources/shaders') and
                    asset==sha256(project) and report['executable_sha256']==sha256(executable),
                    'source/binary/shaders/original asset changed during actual Gap GUI run')
            except Exception as error:report['identity_error']=str(error);report['status']='failed'
            report['finished_utc']=utc_now();write_json(output/'report.json',report)
    print(json.dumps({key:report.get(key) for key in ('status','error','cleanup_error','close_error')}))
    return 0 if report['status'].startswith('passed_') else 1


if __name__=='__main__':raise SystemExit(main())
