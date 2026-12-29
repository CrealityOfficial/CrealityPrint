"""Bounded real-wx angle/clip diagnostic; production selector oracle is independent."""
from __future__ import annotations

import argparse
from collections import defaultdict
import json
import hashlib
import math
from pathlib import Path
import shutil
import struct
import time

from cpu_page_gui import (CpuPageApplication, activity_frame, integer,
                          validate_painter_presentation)
from gui_assertions import capture, visible_contour, white_delta
from gui_gate import require, require_gpu_stroke
from gate_support import (gpu_exclusive, manifest_digest, sha256, source_manifest, utc_now, write_json)
from run_native_component import diagnostic_qualification, read_process_metadata, verify_gui_policy

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
SCHEMA = 'gpu_fill_cpu_page_predicate_gui_v1'
MAX_MEMBERS, MAX_SEGMENTS = 30000, 90000
PARAMETERS = ('mode', 'angle_degrees', 'clip_ratio', 'clip_plane', 'clip_active', 'parameter_generation')


def normalize_world_edges(edges):
    """Exact dyadic source-local geometry; preserve overlap and duplicate failures."""
    require(isinstance(edges, (list, tuple)) and len(edges) <= MAX_SEGMENTS, 'bounded complete world segments required')
    lines = defaultdict(list)
    for edge in edges:
        require(isinstance(edge, (list, tuple)) and len(edge) == 2, 'edge must contain two endpoints')
        points = []
        for point in edge:
            require(isinstance(point, (list, tuple)) and len(point) == 3, 'world endpoint must have three coordinates')
            words = []
            for value in point:
                require(type(value) in (int, float) and math.isfinite(value), 'nonfinite world geometry')
                scaled = value*(1 << 20)
                require(abs(scaled) < 1 << 42 and abs(scaled-round(scaled)) < .01,
                        'fixture world geometry is not exactly dyadic at oracle precision')
                words.append(round(scaled))
            points.append(tuple(words))
        a, b = sorted(points)
        direction = tuple(y-x for x, y in zip(a, b))
        divisor = math.gcd(*direction)
        require(divisor > 0, 'zero-length boundary')
        d = tuple(value//divisor for value in direction)
        cross = (a[1]*d[2]-a[2]*d[1], a[2]*d[0]-a[0]*d[2], a[0]*d[1]-a[1]*d[0])
        lines[d+cross].append((a, b))
    result = []
    for segments in lines.values():
        merged = None
        for a, b in sorted(segments):
            if merged is not None and a <= merged[1]:
                require(a == merged[1], 'duplicate or overlapping complete boundary evidence')
                merged = (merged[0], b)
            else:
                if merged is not None: result.append(merged)
                merged = (a, b)
        if merged is not None: result.append(merged)
    return sorted(result)


def ui_parameters(value):
    require(isinstance(value, dict) and value.get('mode') in ('same_color', 'edge_detection'),
            'real fill mode unavailable')
    for key in ('angle_degrees', 'clip_ratio'):
        require(type(value.get(key)) in (int, float) and math.isfinite(value[key]), 'real fill scalar unavailable: '+key)
    require(0 <= value['clip_ratio'] <= 1 and
            (value['angle_degrees'] == -1 if value['mode'] == 'same_color' else 0 <= value['angle_degrees'] <= 90),
            'production fill scalar outside its bounds')
    return {key:value[key] for key in ('mode', 'angle_degrees', 'clip_ratio')}


def send_wheel(app, x, y, rotation, *, control=False, alt=False, shift=False):
    require(integer(x) and integer(y) and type(rotation) is int and rotation in (-120, 120) and
            all(type(value) is bool for value in (control, alt, shift)), 'one real wheel notch and boolean modifiers required')
    reply = app.op('mouse', event='wheel', x=x, y=y, rotation=rotation, delta=120,
                   control=control, alt=alt, shift=shift, owned=True, observation='activity')
    observed = reply.get('mouse_dispatch', {})
    require(observed.get('schema') == 'native_wx_mouse_dispatch_v1' and observed.get('event') == 'wheel' and
            observed.get('native_pid') == app.process.pid and integer(observed.get('native_pid'), 1),
            'wheel receipt is not from the actual owned native event')
    expected = dict(x=x, y=y, rotation=rotation, delta=120, control=control, alt=alt, shift=shift,
                    owned=True, owned_event=True, wheel_axis='vertical')
    require(all(type(observed.get(key)) is type(value) and observed[key] == value for key, value in expected.items()) and
            integer(observed.get('started_us')) and integer(observed.get('finished_us')) and
            observed['finished_us'] >= observed['started_us'], 'actual wheel event fields or clock differ')
    before = ui_parameters(observed.get('fill_parameters_before'))
    after = ui_parameters(observed.get('fill_parameters_after'))
    wanted = dict(before); sign = 1 if rotation > 0 else -1
    if control:
        if before['mode'] == 'edge_detection': wanted['angle_degrees'] = min(90, max(0, before['angle_degrees']+sign))
    elif alt:
        wanted['clip_ratio'] = min(1, max(0, before['clip_ratio']+sign*.01))
    require(after['mode'] == wanted['mode'] and all(abs(after[key]-wanted[key]) <= 1e-6 for key in
            ('angle_degrees', 'clip_ratio')), 'real wheel did not apply production step, bounds or Ctrl/Alt priority')
    activity = ui_parameters(reply.get('activity', {}).get('painter'))
    require(activity == after, 'numeric UI state was deferred after the actual wheel handler')
    return dict(dispatch=observed, parameters=after, activity=reply.get('activity'))

IDENTITY = ('request','current_request','seed_key','physical_seed','seed_state','selected','processed',
            'edges','drawn_edges','source_commit_revision','source_mesh_revision','source_provenance',
            'borrowed_position_buffer','borrowed_index_buffer','gpu_outline_buffer',
            'page_archive_borrowed','shared_topology','shared_geometry')+PARAMETERS
TIMINGS = ('cpu_selection_ms','source_prepare_ms','seed_ms','source_wait_ms','bootstrap_setup_ms',
           'contour_upload_ms','request_to_ready_ms','request_to_first_draw_ms')


def validate_ready(state, *, max_members=MAX_MEMBERS, max_segments=MAX_SEGMENTS):
    require(isinstance(state,dict) and state.get('engine')=='cpu_page' and state.get('armed') is True and
            state.get('state')=='ready' and state.get('ready') is True and state.get('predicates') is True,
            'current predicate result is incomplete')
    require(integer(state.get('request'),1) and type(state.get('current_request')) is int and
            state['request']==state['current_request'] and state.get('source_current') is True,
            'predicate query is stale')
    require(integer(state.get('selected'),1) and state['selected']<=max_members and
            type(state.get('processed')) is int and state['processed']==state['selected'] and
            integer(state.get('edges')) and state['edges']<=max_segments and
            type(state.get('drawn_edges')) is int and state['drawn_edges']==state['edges'] and
            integer(state.get('draws'),1) and type(state.get('gpu_errors')) is int and state['gpu_errors']==0,
            'predicate result has partial membership, contours or failed draws')
    require(integer(state.get('seed_state')) and state['seed_state']<=64 and state.get('unsupported_clip') is False,
            'predicate seed/clip is unsupported')
    for key in ('borrowed_position_buffer','borrowed_index_buffer'):
        require(integer(state.get(key),1), 'missing borrowed native GL buffer '+key)
    require(integer(state.get('gpu_outline_buffer'),1 if state['edges'] else 0), 'missing actual contour buffer')
    for key in ('page_archive_borrowed','shared_topology','shared_geometry'):
        require(state.get(key) is True, 'predicate engine copied or lost production owner '+key)
    ui_parameters(state)
    require(type(state.get('clip_active')) is bool and integer(state.get('parameter_generation'),1) and
            isinstance(state.get('clip_plane'),list) and len(state['clip_plane'])==4 and
            all(type(v) in (int,float) and math.isfinite(v) for v in state['clip_plane']),
            'exact angle/clip generation unavailable')
    for key in TIMINGS:
        require(type(state.get(key)) in (int,float) and math.isfinite(state[key]) and state[key]>=0,
                'invalid timing '+key)
    require(state['request_to_first_draw_ms']>=state['request_to_ready_ms'], 'draw predates completion')
    for key in ('host_peak_bytes','source_content_peak_bytes','configured_source_content_bytes'):
        require(integer(state.get(key)), 'missing tracked memory '+key)
    require(state['host_peak_bytes']<=128*1024*1024 and
            state['source_content_peak_bytes']<=state['configured_source_content_bytes']<=16*1024*1024,
            'unchanged query memory budget exceeded')
    require(not state.get('error'), 'ready query retains an error')
    return state


def validate_predicate_witness(before_reply,snapshot_reply,after_reply,target,pid,initial,*,validator=validate_ready):
    observed = snapshot_reply.get('snapshot',{}).get('n1_observation',{})
    validate_painter_presentation(observed,target,pid)
    before,after = validator(before_reply.get('page_hover')),validator(after_reply.get('page_hover'))
    validator(initial)
    require(all(key in initial and key in before and key in after and initial[key]==before[key]==after[key]
                for key in IDENTITY), 'ROI source, complete counts or parameters changed across swap')
    bf,sf,af = (activity_frame(reply,pid) for reply in (before_reply,snapshot_reply,after_reply))
    native_before=int(observed['frame']['before_frame_serial'],16)
    native_swap=int(observed['frame']['swap_frame_serial'],16)
    require(bf<=native_before and sf>=native_swap and af>=sf and after['draws']>before['draws'],
            'predicate frame evidence is stale or out of order')
    rows=after.get('draw_receipts')
    require(isinstance(rows,list) and 1<=len(rows)<=8, 'missing fixed native draw receipt ring')
    exact=[row for row in rows if isinstance(row,dict) and row.get('frame_serial')==native_swap]
    require(len(exact)==1, 'predicate swap needs exactly one actual draw receipt')
    row=exact[0]
    keys=('request','source_mesh_revision','source_commit_revision','borrowed_position_buffer',
          'borrowed_index_buffer','seed_key','selected','edges','drawn_edges')+PARAMETERS[1:]
    require(all(row.get(key)==after[key] and type(row.get(key)) is type(after[key]) for key in keys) and
            type(row.get('contour_buffer')) is int and row['contour_buffer']==after['gpu_outline_buffer'] and
            integer(row.get('draws'),1) and before['draws']<row['draws']<=after['draws'] and
            integer(row.get('drawn_us'),1), 'exact native draw has stale/partial ROI, parameters, buffer or ordinal')
    return observed,after,row


def observe_swap(app,target,initial,attempts,*,validator=validate_ready):
    row=dict(before=app.op('page_hover',action='state',observation='activity'))
    attempts.append(row)
    row['snapshot']=app.op('snapshot',n1_observation=True,n1_consumer='painter',expected_target=target,
                           observation='activity')
    row['after']=app.op('page_hover',action='state',observation='activity')
    observed,query,draw=validate_predicate_witness(row['before'],row['snapshot'],row['after'],target,
                                                 app.process.pid,initial,validator=validator)
    row['exact_predicate_swap_witness']=True
    return observed,query,draw


def wheel_clocks(dispatch):
    start,end=dispatch.get('started_us'),dispatch.get('finished_us')
    require(integer(start) and integer(end,start),'real native wheel interval unavailable')
    return dict(event_us=start,handler_finished_us=end,handler_ms=(end-start)/1000.)


def query_signature(query):
    keys=('seed_key','physical_seed','seed_state','selected','processed','edges','drawn_edges',
          'source_commit_revision','source_mesh_revision','source_provenance',
          'borrowed_position_buffer','borrowed_index_buffer')+PARAMETERS[:-1]
    require(all(key in query for key in keys),'qualified oracle query signature is incomplete')
    return {key:query[key] for key in keys}


def qualified_query(query,signatures):
    signature=query_signature(query)
    matching=[value for value in signatures if value==signature]
    require(len(matching)==1,'timed complete ROI does not match one independently qualified exact parameter state')
    return matching[0]


def grade_stream(rows,hz,seconds,wall_seconds=5.):
    require(hz in (10,20) and seconds==5. and len(rows)==hz*int(seconds), 'finite5s event stream required')
    require(all(integer(row.get('event_us')) and integer(row.get('drawn_us')) and
                type(row.get('current')) is bool for row in rows), 'stream lacks real event/current draw clocks')
    base=rows[0]['event_us']
    require(all(a['event_us']<b['event_us'] for a,b in zip(rows,rows[1:])), 'wheel event clocks not increasing')
    counts=[0]*int(seconds);inputs=[0]*int(seconds);latency=[];accepted=[]
    for row in rows:
        require(row['drawn_us']>=row['event_us'], 'draw predates native wheel')
        second=(row['event_us']-base)//1000000
        if second<len(inputs):inputs[second]+=1
        if row['current']:
            latency.append((row['drawn_us']-row['event_us'])/1000.)
            second=(row['drawn_us']-base)//1000000
            if second<len(counts):counts[second]+=1
            accepted.append(row['drawn_us'])
    accepted.sort()
    gap=max([seconds*1000] if not accepted else [(accepted[0]-base)/1000.,
        (base+int(seconds*1000000)-accepted[-1])/1000.]+[(b-a)/1000. for a,b in zip(accepted,accepted[1:])])
    input_span=(rows[-1]['event_us']-base)/1000000.+1./hz
    input_gap=max((b['event_us']-a['event_us'])/1000. for a,b in zip(rows,rows[1:]))
    input_rate=(4.95<=wall_seconds<=5.1 and input_span<=5.05 and input_gap<=200 and
                all(n>=hz-1 for n in inputs))
    return dict(current_complete_per_full_second=counts,native_input_events_per_full_second=inputs,
        native_input_window_seconds=input_span,max_native_input_gap_ms=input_gap,
        actual_wall_seconds=wall_seconds,actual_input_rate_target_met=input_rate,
        max_event_to_draw_ms=max(latency) if latency else None,missed_current_updates=sum(not r['current'] for r in rows),
        max_accepted_draw_gap_ms=gap,warm_100ms_target_met=all(r['current'] for r in rows) and bool(latency) and max(latency)<=100,
        cadence_target_met=input_rate and all(n>=10 for n in counts) and gap<=200,
        timing_scope='native wx handler start to current complete actual Painter draw; not SwapBuffers or GUI FPS',
        actual_gui_fps_tested=False)


def owned_artifact(value,key,directory):
    path=Path(value.get(key,'')).resolve()
    require(path.is_file() and path.parent==directory.resolve() and not path.is_symlink(), 'unowned oracle/export artifact '+key)
    return path


def read_jsonl(path,limit):
    rows=[]
    with path.open('r',encoding='ascii') as stream:
        for line in stream:
            require(len(rows)<limit and len(line)<=2048, 'bounded oracle artifact exceeded')
            rows.append(json.loads(line))
    return rows


def canonical_members(rows):
    require(len(rows)<=MAX_MEMBERS, 'too many independent members')
    for key in rows:
        require(isinstance(key,(list,tuple)) and len(key)==4 and all(integer(v) and v<=0xffffffff for v in key)
                and key[3]<=31, 'malformed canonical oracle member')
        path=key[1]|key[2]<<32
        require(path<(1<<(2*key[3])) if key[3] else path==0, 'canonical oracle path exceeds depth')
    result=sorted(tuple(key) for key in rows)
    require(len(set(result))==len(result), 'duplicate canonical member evidence')
    return result


def compare_oracle(exported,oracle,query,candidate_dir,oracle_dir):
    validate_ready(query)
    keys=('request','seed_key','source_commit_revision','source_mesh_revision')+PARAMETERS
    for value in (exported,oracle):
        require(value.get('complete') is True and value.get('coordinate_space')=='source_local' and
                all(key in value and value[key]==query[key] and type(value[key]) is type(query[key]) for key in keys) and
                type(value.get('material')) is int and value['material']==query['seed_state'] and
                type(value.get('member_count')) is int and value['member_count']==query['selected'],
                'complete oracle/export is not the exact current source/parameter query')
    require(oracle.get('production_selector_oracle') is True and oracle.get('candidate_members_consumed') is False and
            oracle.get('live_selector_materialized') is False, 'oracle is not an independent private production selector')
    require(exported.get('gpu_payload_audited') is True and type(exported.get('boundary_count')) is int and
            exported['boundary_count']==query['edges'] and type(exported.get('contour_gpu_bytes')) is int and
            exported['contour_gpu_bytes']==query['edges']*32<=32*1024*1024, 'full GPU contour audit differs')
    packed=owned_artifact(exported,'members_path',candidate_dir).read_bytes()
    require(len(packed)==query['selected']*16, 'binary member stream is partial')
    members=canonical_members(list(struct.iter_unpack('<4I',packed)))
    reference=canonical_members(read_jsonl(owned_artifact(oracle,'members_path',oracle_dir),MAX_MEMBERS))
    require(members==reference, 'all complete canonical members differ from production selector')
    candidate_edges=read_jsonl(owned_artifact(exported,'world_boundary_path',candidate_dir),MAX_SEGMENTS)
    oracle_edges=read_jsonl(owned_artifact(oracle,'boundary_path',oracle_dir),MAX_SEGMENTS)
    require(len(candidate_edges)==query['edges'] and integer(oracle.get('boundary_count')) and
            len(oracle_edges)==oracle['boundary_count'], 'complete geometric boundary stream is partial')
    actual=normalize_world_edges(candidate_edges);expected=normalize_world_edges(oracle_edges)
    require(actual==expected, 'all normalized complete boundaries differ from production selector')
    return dict(all_records_equal=True,member_count=len(members),normalized_boundary_count=len(actual),
                members_sha256=hashlib.sha256(json.dumps(members,separators=(',',':')).encode('ascii')).hexdigest(),
                normalized_boundary_sha256=hashlib.sha256(json.dumps(actual,separators=(',',':')).encode('ascii')).hexdigest(),
                oracle='private production TriangleSelector over current immutable Page receipt',
                coordinate_space='source_local',candidate_raw_boundary_count=len(candidate_edges),
                oracle_raw_boundary_count=len(oracle_edges))


def write_cube(path):
    vertices=[(-1.,-1.,0.),(1.,-1.,0.),(-1.,1.,0.),(1.,1.,0.),
              (-1.,-1.,2.),(1.,-1.,2.),(-1.,1.,2.),(1.,1.,2.)]
    faces=[(0,1,5),(0,5,4),(2,6,7),(2,7,3),(0,4,6),(0,6,2),
           (1,3,7),(1,7,5),(0,2,3),(0,3,1),(4,5,7),(4,7,6)]
    text=['solid predicate_cube']
    for face in faces:
        text += ['facet normal 0 0 0','outer loop']
        text += ['vertex '+' '.join(str(v) for v in vertices[index]) for index in face]
        text += ['endloop','endfacet']
    path.write_text('\n'.join(text+['endsolid predicate_cube','']),encoding='ascii')


def interior_brush_clearance(side):
    # The chosen root centroid is side/3 from the square silhouette and
    # side/(3sqrt2) from the internal face diagonal, before any Page query.
    clearance=side/(3.*math.sqrt(2.))
    require(clearance>.4,'minimum real Circle brush does not fit strictly inside the chosen source triangle')
    return clearance


def patch_brush_geometry(side,radius):
    require(type(radius) in (int,float) and math.isfinite(radius) and radius>0,
            'actual production Circle radius is not finite and positive')
    clearance=interior_brush_clearance(side)
    require(radius<clearance,'actual Circle radius does not fit inside the chosen source triangle')
    return dict(source_triangle_interior_distance=clearance,actual_cursor_radius=radius)


def require_interior_blue_patch(image,depth):
    from array import array
    width,height=image.size;values=array('f');values.frombytes(depth)
    require(len(values)==width*height,'fixture image/depth dimensions differ')
    rgb=image.convert('RGB').load();blue=[];surface=[]
    for y in range(height):
        for x in range(600,width):
            if values[(height-1-y)*width+x]>=.999999:continue
            r,g,b=rgb[x,y]
            is_blue=b>20 and b>r*1.5 and b>g*1.2
            orange=r>20 and r>g*1.2 and g>b*1.3
            if is_blue:blue.append((x,y))
            if is_blue or orange:surface.append((x,y))
    require(len(blue)>=30 and surface,'real Circle did not produce a visible blue patch')
    bbox=lambda points:(min(p[0] for p in points),min(p[1] for p in points),
                        max(p[0] for p in points),max(p[1] for p in points))
    material,object_box=bbox(blue),bbox(surface)
    gaps=(material[0]-object_box[0],material[1]-object_box[1],
          object_box[2]-material[2],object_box[3]-material[3])
    require(min(gaps)>=16,'blue fixture reaches model silhouette; strict orange contour pixel oracle is not applicable')
    return dict(blue_pixels=len(blue),blue_bbox=material,visible_surface_bbox=object_box,
                minimum_silhouette_clearance_pixels=min(gaps))


def slider(app,item,fraction):
    require(0<=fraction<=1,'bounded real slider position required')
    for event in ('move','left_down','left_up'):
        app.op('ui',id=item,event=event,x_fraction=fraction,observation='activity')
        app.op('render',observation='activity')
    return app.op('state',observation='activity')['activity']


def wait_ready(app,parameters=None,timeout=30,*,validator=validate_ready):
    deadline=time.monotonic()+timeout
    while time.monotonic()<deadline:
        app.op('render',observation='activity')
        state=app.op('page_hover',action='state',observation='activity')['page_hover']
        require(state.get('armed') is True and state.get('state')!='rejected','actual predicate query rejected: '+str(state))
        if state.get('ready') and state.get('draws',0)>0:
            validator(state)
            if parameters is None or all(state.get(k)==v for k,v in parameters.items()):return state
        time.sleep(.002)
    raise RuntimeError('finite predicate GUI query deadline exceeded')


def wait_outcome(app,parameters,point=None,timeout=5.,*,validator=validate_ready):
    deadline=time.monotonic()+timeout;first_frame=None;observations=[]
    while time.monotonic()<deadline:
        app.op('render',observation='activity')
        reply=app.op('page_hover',action='state',observation='activity');observations.append(reply)
        state=reply['page_hover'];activity=reply.get('activity',{})
        require(state.get('armed') is True and state.get('state')!='rejected',
                'predicate settlement rejected instead of a valid ready/empty hit: '+str(state))
        actual=ui_parameters(activity.get('painter'))
        require(actual==parameters,'actual numeric parameters changed while settling a stationary clip request')
        if point is not None:stationary_input(activity,point)
        frame=activity_frame(reply,app.process.pid)
        if first_frame is None:first_frame=frame
        if state.get('ready') and state.get('source_current') and all(state.get(k)==v for k,v in parameters.items()):
            return dict(kind='ready',query=validator(state),actual_parameters=actual,observations=observations)
        if frame>first_frame and state.get('state')=='inactive' and state.get('ready') is False:
            # A no-hit has no current query; its retained scalar fields describe the prior query.
            return dict(kind='inactive',query=state,actual_parameters=actual,observations=observations)
        time.sleep(.002)
    raise RuntimeError('bounded real clip request did not settle ready or inactive')


def source_projection_receipt(state,image,*,max_source_facets=2048):
    width,height=image.size;canvas=state.get('canvas',{});camera=state.get('camera',{})
    require(integer(state.get('native_pid'),1) and integer(state.get('project_id'),1) and
            state.get('object_count')==1 and state.get('selection_empty') is False and
            canvas.get('render_width')==width and canvas.get('render_height')==height and
            camera.get('viewport')==[0,0,width,height], 'model white-pixel scope lacks an owned sole selection/viewport')
    volumes,scene=state.get('volumes'),state.get('scene_volumes')
    require(isinstance(volumes,list) and len(volumes)==1 and isinstance(scene,list) and len(scene)==1 and
            integer(volumes[0].get('source_facets'),1) and volumes[0]['source_facets']<=max_source_facets and
            integer(volumes[0].get('volume_id'),1),'model white-pixel scope has missing or unbounded source geometry')
    target=scene[0].get('n1_target',{})
    require(target.get('project')==format(state['project_id'],'016x') and
            target.get('volume')==format(volumes[0]['volume_id'],'016x'), 'projected source belongs to a foreign target')
    for key in ('view','projection'):
        require(isinstance(camera.get(key),list) and len(camera[key])==16 and
                all(type(v) in (int,float) and math.isfinite(v) for v in camera[key]), 'invalid native projection camera')
    corners=state.get('selection_projected_corners')
    require(isinstance(corners,list) and len(corners)==8 and all(isinstance(p,list) and len(p)==2 and
        all(type(v) in (int,float) and math.isfinite(v) for v in p) and
        0<=p[0]<=width and 0<=p[1]<=height for p in corners),'invalid or offscreen native source bounding-box projection')
    xs,ys=zip(*corners)
    bounds=[max(600,math.floor(min(xs))-8),max(0,math.floor(min(ys))-8),
            min(width,math.ceil(max(xs))+9),min(height,math.ceil(max(ys))+9)]
    require(bounds[0]<bounds[2] and bounds[1]<bounds[3],'projected source has no visible tested viewport extent')
    return dict(bounds=bounds,projected_corners=corners,camera=camera,native_pid=state['native_pid'],
        project_id=state['project_id'],volume_id=volumes[0]['volume_id'],source_facets=volumes[0]['source_facets'],
        target=target,render_dimensions=[width,height],scope='selected source projection plus8px raster footprint within x>=600 viewport',
        includes_background=True,all_canvas_white_absence_claimed=False)


def new_white_pixels(before,after,bounds=None):
    require(before.size==after.size,'white absence snapshot dimensions changed')
    a,b=before.convert('RGB').load(),after.convert('RGB').load();width,height=before.size
    # Include background within the native source projection: stale GL_LINES can
    # leave a ghost after all foreground is clipped. Outside HUD pixels are not this model's draw evidence.
    bounds=bounds if bounds is not None else [600,0,width,height]
    require(isinstance(bounds,list) and len(bounds)==4 and all(integer(v) for v in bounds) and
            600<=bounds[0]<bounds[2]<=width and 0<=bounds[1]<bounds[3]<=height,'invalid model white-pixel bounds')
    return sum(min(b[x,y])>=220 and min(a[x,y])<200 for y in range(bounds[1],bounds[3]) for x in range(bounds[0],bounds[2]))


def empty_hit_case(app,point,parameters,prefix,paint_before,*,validator=validate_ready,projection=source_projection_receipt):
    result=wait_outcome(app,parameters,point,validator=validator)
    require(result['kind']=='inactive','expected production empty ray hit stayed selectable')
    projection_before=app.state()
    hovered,hover_image,hover_depth=capture(app,prefix.with_name(prefix.name+'-hover'))
    white_scope=projection(projection_before,hover_image)
    canvas=app.op('state',observation='activity')['activity']['canvas']
    app.op('mouse',event='move',x=canvas['client_width']-2,y=canvas['client_height']-2,owned=True,observation='activity')
    app.op('render',observation='activity')
    baseline,image,depth=capture(app,prefix.with_name(prefix.name+'-away'))
    require(hover_depth==depth,'empty-hit contour changed model depth')
    require(projection(app.state(),image)==white_scope,'empty-hit source projection changed across paired snapshots')
    stale=new_white_pixels(image,hover_image,white_scope['bounds'])
    require(stale==0,'empty production ray hit retained stale white contour')
    require(paint_identity(app.state())==paint_before,'empty-hit clipping changed source paint or live selector')
    result.update(hover_snapshot=hovered,away_snapshot=baseline,stale_white_pixels=stale,paint_unchanged=True,white_pixel_scope=white_scope)
    app.op('mouse',event='move',x=point['x'],y=point['y'],owned=True,observation='activity')
    return result


def projected_point(app,image,depth,color,allowed_roots=None):
    from array import array
    values=app.op('page_hover',action='project_roots',roots=list(range(12)),observation='activity')['page_hover']
    require(values.get('source_current') is True,'fixture projection has no current shared source')
    width,height=image.size; z=array('f');z.frombytes(depth)
    require(len(z)==width*height,'fixture projection/depth dimensions differ')
    rgb=image.convert('RGB').load();points=[]
    for p in values.get('points',[]):
        require(integer(p.get('root')) and all(type(p.get(k)) in (int,float) and math.isfinite(p[k])
                for k in ('x','y','depth')),'malformed pure fixture projection')
        if allowed_roots is not None and p['root'] not in allowed_roots:continue
        x,y=round(p['x']),round(p['y'])
        if not(610<=x<width-20 and 80<=y<height-70 and 0<=p['depth']<.999999):continue
        if abs(z[(height-1-y)*width+x]-p['depth'])>.00005:continue
        good=True
        for dy in (-2,0,2):
            for dx in (-2,0,2):
                r,g,b=rgb[x+dx,y+dy]
                good &= (g>20 and g>r*1.5 and g>b*1.2) if color=='green' else (r>20 and r>g*1.2 and g>b*1.3)
        if good:points.append((p['root'],x,y,p))
    require(points,'no independently projected visible '+color+' fixture source centroid')
    root,x,y,p=min(points)
    activity=app.op('state',observation='activity')['activity'];canvas=activity['canvas']
    require(canvas['render_width']==width and canvas['render_height']==height,'fixture input/render spaces differ')
    return dict(root=root,x=round(x*canvas['client_width']/width),y=round(y*canvas['client_height']/height),
                projected_x=x,projected_y=y,projected_depth=p['depth'],projections=values)


def stroke_at(app,point):
    for event in ('move','left_down','left_up'):
        app.op('mouse',event=event,x=point['x'],y=point['y'],owned=True,observation='activity')
        app.op('render',observation='activity')
    state=app.settled(paint=True,timeout=120);require_gpu_stroke(state)
    return state


def paint_identity(state):
    from gui_gate import identity
    return dict(semantic=identity(state),durable=[(v['volume_id'],v['paint_annotations'],v['annotation_token'])
                                               for v in state['volumes']],
                selectors=[{key:s[key] for key in ('source_geometry_deferred','paint_state_deferred',
                    'fill_host_bytes','fill_content_revision')} for s in state['painter']['selectors']])


def export_oracle(app,query,prefix):
    candidate=prefix.with_name(prefix.name+'-candidate');oracle_dir=prefix.with_name(prefix.name+'-oracle')
    exported=app.op('page_hover',action='export',directory=str(candidate),request=query['request'],
                    observation='activity')['page_hover']
    oracle=app.op('page_hover',action='predicate_oracle',directory=str(oracle_dir),request=query['request'],
                  observation='activity')['page_hover']
    compared=compare_oracle(exported,oracle,query,candidate,oracle_dir)
    return dict(exported=exported,oracle=oracle,comparison=compared)


def semantic_case(app,point,target,output,name,paint_before,*,white=True):
    started=time.monotonic();query=wait_ready(app);attempts=[]
    presented,query,draw=observe_swap(app,target,query,attempts)
    result=dict(query=query,presentation_attempts=attempts,presentation=presented,draw=draw,
                query_to_swap_observation_ms=(time.monotonic()-started)*1000)
    result.update(export_oracle(app,query,output/name))
    activity=app.op('state',observation='activity')['activity'];canvas=activity['canvas']
    app.op('mouse',event='move',x=canvas['client_width']-2,y=canvas['client_height']-2,owned=True,observation='activity')
    app.op('render',observation='activity')
    hidden=app.op('page_hover',action='state',observation='activity')['page_hover']
    require(not hidden.get('ready') and hidden.get('state')!='pending','leaving retained publishable old result')
    projection_before=app.state() if not white else None
    before,image,depth=capture(app,output/(name+'-before'))
    app.op('mouse',event='move',x=point['x'],y=point['y'],owned=True,observation='activity')
    recovered=wait_ready(app)
    identity=('seed_key','seed_state','selected','edges','source_mesh_revision','source_commit_revision')+PARAMETERS[:-1]
    require(all(recovered[k]==query[k] for k in identity),'identical cursor/parameters did not recover complete ROI')
    after,drawn,drawn_depth=capture(app,output/(name+'-after'))
    require(depth==drawn_depth,'predicate contour changed actual scene depth')
    result['snapshots']=dict(before=before,after=after)
    white_scope=source_projection_receipt(projection_before,image) if not white else None
    if white_scope is not None:
        require(source_projection_receipt(app.state(),drawn)==white_scope,'zero-contour source projection changed across paired snapshots')
        result['white_pixel_scope']=white_scope
    result['pixels']=visible_contour(image,drawn,depth,drawn_depth,'orange') if white else dict(
        new_white_pixels=new_white_pixels(image,drawn,white_scope['bounds']),changed_depth_pixels=0,
        empty_contour_expected=query['edges']==0)
    if not white and query['edges']==0:require(result['pixels']['new_white_pixels']==0,'empty region boundary drew white pixels')
    require(paint_identity(app.state())==paint_before,'read-only predicate hover changed painting or live selector')
    result['read_only_paint_unchanged']=True
    return result


def set_edge_angle(app,point,degrees,*,validator=validate_ready):
    require(type(degrees) is int and 0<=degrees<=90,'bounded integer desired angle required')
    app.click('fill.edge_detection')
    slider(app,'fill.angle',0. if degrees<45 else 1.)
    app.op('mouse',event='move',x=point['x'],y=point['y'],owned=True,observation='activity')
    current=ui_parameters(app.op('state',observation='activity')['activity']['painter'])['angle_degrees']
    for _ in range(91):
        if current==degrees:return wait_ready(app,validator=validator)
        require(abs(current-degrees)>=1,'real angle slider did not land on an integer endpoint')
        event=send_wheel(app,point['x'],point['y'],120 if current<degrees else -120,control=True)
        current=event['parameters']['angle_degrees']
    raise RuntimeError('bounded real angle setup did not converge')


def stream(app,point,hz,modifier,output,name,signatures):
    rows=[];start=time.monotonic();previous=None
    for index in range(hz*5):
        target=start+index/hz
        delay=target-time.monotonic()
        if delay>0:time.sleep(delay)
        event=send_wheel(app,point['x'],point['y'],120 if index%2==0 else -120,
                         control=modifier=='control',alt=modifier=='alt')
        stationary_input(event['activity'],point)
        finished=event['dispatch']['finished_us'];deadline=start+(index+1)/hz
        clock=wheel_clocks(event['dispatch'])
        row=dict(clock,index=index,event=event,current=False,drawn_us=clock['event_us'],observations=[])
        rows.append(row)
        while True:
            reply=app.op('page_hover',action='state',observation='activity')
            row['observations'].append(reply)
            state=reply['page_hover']
            if state.get('ready') and state.get('source_current') and all(state.get(k)==v for k,v in event['parameters'].items()):
                validate_ready(state)
                qualified_query(state,signatures)
                candidates=[r for r in state.get('draw_receipts',[]) if r.get('request')==state['request'] and
                    r.get('parameter_generation')==state['parameter_generation'] and
                    all(r.get(k)==state[k] for k in ('angle_degrees','clip_ratio','clip_plane','clip_active',
                        'selected','edges','drawn_edges','seed_key','source_mesh_revision','source_commit_revision',
                        'borrowed_position_buffer','borrowed_index_buffer')) and
                    r.get('contour_buffer')==state['gpu_outline_buffer'] and
                    integer(r.get('frame_serial'),1) and r['frame_serial']<=activity_frame(reply,app.process.pid) and
                    integer(r.get('draws'),1) and r['draws']<=state['draws'] and integer(r.get('drawn_us'),finished)]
                if candidates:
                    draw=min(candidates,key=lambda r:r['drawn_us'])
                    row.update(current=True,drawn_us=draw['drawn_us'],draw=draw,query=state)
                    if previous and event['parameters']!=previous['parameters']:
                        require(state['parameter_generation']>previous['generation'],'stationary parameter change reused generation')
                    previous=dict(parameters=event['parameters'],generation=state['parameter_generation'])
                    break
            require(state.get('state')!='rejected','continuous predicate query rejected: '+str(state))
            if time.monotonic()>=deadline:break
            app.op('render',observation='activity')
        # Every sent notch remains recorded even when timing could not complete it.
    remaining=start+5.-time.monotonic()
    if remaining>0:time.sleep(remaining)
    elapsed=time.monotonic()-start
    path=output/(name+'-stream.json');write_json(path,rows)
    summary=grade_stream(rows,hz,5.,elapsed)
    summary.update(events_path=str(path),events=len(rows),requested_hz=hz,requested_seconds=5.,
                   qualified_query_signatures=signatures,all_events_numeric_ui_immediate=True,
                   fixed_client_position=[point['x'],point['y']],snapshot_readbacks_in_timing=False,
                   oracle_export_in_timing=False)
    return summary


def stationary_input(activity,point):
    value=activity.get('ui',{}).get('input',{})
    mouse=value.get('mouse_pos',{})
    require(type(mouse.get('x')) in (int,float) and type(mouse.get('y')) in (int,float) and
            abs(mouse['x']-point['x'])<.01 and abs(mouse['y']-point['y'])<.01 and
            value.get('mouse_down_0') is False and value.get('want_capture_mouse') is False,
            'real wheel cursor moved, button stayed held, or ImGui captured the viewport input')


def hide_without_paint(app,output,name,baseline):
    canvas=app.op('state',observation='activity')['activity']['canvas']
    app.op('mouse',event='move',x=canvas['client_width']-2,y=canvas['client_height']-2,owned=True,observation='activity')
    app.op('render',observation='activity')
    value=app.op('page_hover',action='state',observation='activity')['page_hover']
    require(not value.get('ready') and value.get('state')!='pending','old predicate result remains publishable')
    require(paint_identity(app.state())==baseline,'cancellation changed source painting')
    return value


def exercise(app,shaders,output,report):
    app.op('select_all');app.op('view',direction='front',fit='selection')
    loaded=app.settled(paint=False,timeout=120)
    require(len(loaded['volumes'])==1 and loaded['volumes'][0]['source_facets']==12,'generated cube was not imported intact')
    app.enter();app.click('tool.sphere');app.click('palette.4')
    scalar=slider(app,'cursor.radius',1.)
    require(scalar['painter']['cursor_radius']>=4.,'maximum real sphere does not cover the2mm cube')
    armed=app.op('page_hover',action='arm',engine='cpu_page',predicates=True,reuse=report.get('reuse_graph_requested',False),directory=str(shaders),
                 observation='activity')['page_hover']
    require(armed.get('armed') is True and armed.get('predicates') is True and
            (armed.get('reuse_graph') is True if report.get('reuse_graph_requested') else
             armed.get('reuse_graph',False) is False),'predicate experiment cache mode not armed')
    app.op('render',observation='activity')
    _,green_image,green_depth=capture(app,output/'fixture-green')
    initial_point=projected_point(app,green_image,green_depth,'green')
    report['sphere_producer']=stroke_at(app,initial_point)
    app.click('tool.fill');app.click('fill.same_color')
    app.op('mouse',event='move',x=initial_point['x'],y=initial_point['y'],owned=True,observation='activity')
    initial=wait_ready(app)
    oracle_dir=output/'initial-all-orange-oracle'
    oracle=app.op('page_hover',action='predicate_oracle',directory=str(oracle_dir),request=initial['request'],
                  observation='activity')['page_hover']
    keys=canonical_members(read_jsonl(owned_artifact(oracle,'members_path',oracle_dir),MAX_MEMBERS))
    require(oracle.get('production_selector_oracle') is True and oracle.get('candidate_members_consumed') is False and
            oracle.get('material')==4 and oracle.get('request')==initial['request'] and
            oracle.get('seed_key')==initial['seed_key'] and oracle.get('source_commit_revision')==initial['source_commit_revision'] and
            oracle.get('source_mesh_revision')==initial['source_mesh_revision'] and
            keys==[(root,0,0,0) for root in range(12)] and initial['selected']==12 and initial['edges']==0,
            'real sphere did not produce a complete all-orange root fixture')
    report['initial_all_orange']=dict(query=initial,oracle=oracle,all12_root_keys_proved=True)
    app.click('tool.circle');app.click('palette.2')
    patch_scalar=slider(app,'cursor.radius',0.)
    report['circle_source_clearance']=patch_brush_geometry(2.,patch_scalar['painter']['cursor_radius'])
    report['circle_producer']=stroke_at(app,initial_point)
    app.click('tool.fill');app.click('fill.same_color')
    activity=app.op('state',observation='activity')['activity'];canvas=activity['canvas']
    app.op('mouse',event='move',x=canvas['client_width']-2,y=canvas['client_height']-2,owned=True,observation='activity')
    app.op('render',observation='activity')
    _,orange_image,orange_depth=capture(app,output/'fixture-two-colors')
    report['interior_blue_patch']=require_interior_blue_patch(orange_image,orange_depth)
    point=projected_point(app,orange_image,orange_depth,'orange')
    report['seed_pixel']=point
    before=app.state();paint_before=paint_identity(before);target=before['scene_volumes'][0]['n1_target']
    report['read_only_paint_baseline']=paint_before
    profile=app.directory/'paint.profile.log';profile_begin=profile.stat().st_size
    app.op('mouse',event='move',x=point['x'],y=point['y'],owned=True,observation='activity')
    checks=report['semantic_cases']={}
    checks['same_color']=semantic_case(app,point,target,output,'same-color',paint_before)
    sentinel=send_wheel(app,point['x'],point['y'],120,control=True)
    stationary_input(sentinel['activity'],point)
    require(sentinel['parameters']['angle_degrees']==-1,'same-color negative angle sentinel changed')
    report['same_color_ctrl_sentinel']=sentinel
    set_edge_angle(app,point,89)
    checks['angle89']=semantic_case(app,point,target,output,'angle89',paint_before)
    event=send_wheel(app,point['x'],point['y'],120,control=True)
    stationary_input(event['activity'],point);wait_ready(app,event['parameters'])
    checks['angle90']=semantic_case(app,point,target,output,'angle90',paint_before)
    require(checks['angle89']['comparison']['member_count']<checks['angle90']['comparison']['member_count'],
            'actual cube did not exercise a true adjacent-normal threshold transition')
    report['angle89_to90_event']=event
    saturated=send_wheel(app,point['x'],point['y'],120,control=True)
    require(saturated['parameters']['angle_degrees']==90,'upper angle bound exceeded')
    set_edge_angle(app,point,0)
    low=send_wheel(app,point['x'],point['y'],-120,control=True)
    require(low['parameters']['angle_degrees']==0,'lower angle bound exceeded')
    checks['angle0']=semantic_case(app,point,target,output,'angle0',paint_before)
    report['angle_bounds']=dict(lower=low,upper=saturated)
    set_edge_angle(app,point,89)
    both=send_wheel(app,point['x'],point['y'],120,control=True,alt=True)
    stationary_input(both['activity'],point)
    require(both['parameters']['angle_degrees']==90 and both['parameters']['clip_ratio']==0,
            'Ctrl did not take priority over Alt')
    wait_ready(app,both['parameters']);report['ctrl_alt_priority']=both
    # Preserve the front-view Ctrl evidence before testing the production odd-hit clip rule.
    performance=report['continuous_streams']={}
    for hz in (10,20):
        set_edge_angle(app,point,89)
        low=semantic_case(app,point,target,output,f'ctrl-{hz}hz-low-qualified',paint_before)
        event=send_wheel(app,point['x'],point['y'],120,control=True);wait_ready(app,event['parameters'])
        high=semantic_case(app,point,target,output,f'ctrl-{hz}hz-high-qualified',paint_before)
        require(low['comparison']['members_sha256']!=high['comparison']['members_sha256'],
                'timed Ctrl pair has no independently proved actual ROI change')
        checks[f'ctrl_{hz}hz_qualified']=[low,high]
        send_wheel(app,point['x'],point['y'],-120,control=True);wait_ready(app)
        performance[f'ctrl_{hz}hz']=stream(app,point,hz,'control',output,f'ctrl-{hz}hz',
                                          [query_signature(row['query']) for row in (low,high)])
        checks[f'ctrl_{hz}hz_final']=semantic_case(app,point,target,output,f'ctrl-{hz}hz-final',paint_before)
    set_edge_angle(app,point,90)
    alt_events=[]
    for _ in range(25):
        event=send_wheel(app,point['x'],point['y'],120,alt=True)
        stationary_input(event['activity'],point);alt_events.append(event)
    # A clipped single closed cube has one remaining ray hit: production deliberately returns no hit.
    checks['front_partial_clip_empty']=empty_hit_case(app,point,event['parameters'],output/'front-partial-clip',paint_before)
    report['front_partial_clip_events']=alt_events
    report['front_partial_clip_rule']='production odd remaining ray-hit count returns empty; no rear-face claim'
    for _ in range(26):
        if event['parameters']['clip_ratio']==0:break
        event=send_wheel(app,point['x'],point['y'],-120,alt=True);stationary_input(event['activity'],point)
    require(event['parameters']['clip_ratio']==0,'Alt down did not restore zero clipping')
    wait_ready(app,event['parameters'])
    checks['zero_clip_recovery']=semantic_case(app,point,target,output,'zero-clip',paint_before)
    require(checks['zero_clip_recovery']['comparison']==checks['angle90']['comparison'],
            'zero clip did not recover complete original selection')
    slider(app,'fill.clip',1.)
    app.op('mouse',event='move',x=point['x'],y=point['y'],owned=True,observation='activity')
    parameters=ui_parameters(app.op('state',observation='activity')['activity']['painter'])
    checks['fully_clipped_empty']=empty_hit_case(app,point,parameters,output/'fully-clipped',paint_before)
    slider(app,'fill.clip',0.)
    app.op('mouse',event='move',x=point['x'],y=point['y'],owned=True,observation='activity');wait_ready(app)
    control=send_wheel(app,point['x'],point['y'],120)
    require(control['parameters']==ui_parameters(control['dispatch']['fill_parameters_before']),
            'unmodified wheel changed fill parameters')
    report['unmodified_wheel']=control
    # Keep the actual front plane normal while observing valid even-hit rays from the side.
    app.op('view',direction='iso_front_right',fit='selection')
    hide_without_paint(app,output,'iso-before',paint_before)
    _,iso_image,iso_depth=capture(app,output/'iso-source-before')
    point=projected_point(app,iso_image,iso_depth,'orange',allowed_roots=[6,7,10,11])
    report['iso_seed_pixel']=point
    app.op('mouse',event='move',x=point['x'],y=point['y'],owned=True,observation='activity')
    set_edge_angle(app,point,90)
    scan=report['clip_pair_search']=[];previous=None;pair=None
    for notch in range(31):
        if notch:
            event=send_wheel(app,point['x'],point['y'],120,alt=True)
            parameters=event['parameters']
        else:parameters=ui_parameters(app.op('state',observation='activity')['activity']['painter'])
        outcome=wait_outcome(app,parameters,point);record=dict(notch=notch,outcome=outcome);scan.append(record)
        if outcome['kind']=='ready':
            # This bounded, post-endpoint oracle call cannot feed candidate selection or stream timing.
            evidence=export_oracle(app,outcome['query'],output/f'iso-scan-{notch}')
            record.update(evidence)
            if previous is not None and previous['notch']==notch-1 and                     previous['comparison']['members_sha256']!=record['comparison']['members_sha256']:
                pair=(previous,record);break
            previous=record
        else:previous=None
    require(pair is not None,'bounded actual Alt search found no adjacent ready states with a complete independent ROI change')
    report['changing_clip_pair']=dict(low_parameters=pair[0]['outcome']['actual_parameters'],
        high_parameters=pair[1]['outcome']['actual_parameters'],
        low_members_sha256=pair[0]['comparison']['members_sha256'],high_members_sha256=pair[1]['comparison']['members_sha256'])
    for hz in (10,20):
        # Revisit the exact discovered low/high pair with real notches, then qualify both full displayed states.
        send_wheel(app,point['x'],point['y'],-120,alt=True);wait_ready(app,pair[0]['outcome']['actual_parameters'])
        low=semantic_case(app,point,target,output,f'alt-{hz}hz-low-qualified',paint_before)
        event=send_wheel(app,point['x'],point['y'],120,alt=True);wait_ready(app,event['parameters'])
        high=semantic_case(app,point,target,output,f'alt-{hz}hz-high-qualified',paint_before)
        require(low['comparison']['members_sha256']!=high['comparison']['members_sha256'] and
                (low['query']['clip_active'] or high['query']['clip_active']),
                'timed Alt pair does not prove a real active-plane ROI change')
        checks[f'alt_{hz}hz_qualified']=[low,high]
        send_wheel(app,point['x'],point['y'],-120,alt=True);wait_ready(app)
        performance[f'alt_{hz}hz']=stream(app,point,hz,'alt',output,f'alt-{hz}hz',
                                         [query_signature(row['query']) for row in (low,high)])
        checks[f'alt_{hz}hz_final']=semantic_case(app,point,target,output,f'alt-{hz}hz-final',paint_before)
        # Streams have an even event count and end at the low state. Return to high for the next requalification.
        send_wheel(app,point['x'],point['y'],120,alt=True);wait_ready(app)
    slider(app,'fill.clip',0.)
    app.op('view',direction='front',fit='selection')
    point=report['seed_pixel']
    app.op('mouse',event='move',x=point['x'],y=point['y'],owned=True,observation='activity');wait_ready(app)
    report['continuous_targets_met']=all(value['cadence_target_met'] and value['warm_100ms_target_met']
                                          for value in performance.values())
    report['leave_cancel']=hide_without_paint(app,output,'leave',paint_before)
    app.click('tool.circle')
    report['tool_change']=app.op('page_hover',action='state',observation='activity')['page_hover']
    require(not report['tool_change'].get('ready'),'tool change retained fill contour')
    app.click('tool.fill');app.click('fill.same_color')
    app.op('mouse',event='move',x=point['x'],y=point['y'],owned=True,observation='activity');wait_ready(app)
    from history_case import exercise as history_exercise
    report['history']=history_exercise(app,point['x'],point['y'],4,2)
    restored=paint_identity(app.state())
    require(all(restored[key]==paint_before[key] for key in ('semantic','durable')),
            'real history did not restore original fixture painting')
    require([(s['source_geometry_deferred'],s['paint_state_deferred'],s['fill_host_bytes']) for s in restored['selectors']]==
            [(s['source_geometry_deferred'],s['paint_state_deferred'],s['fill_host_bytes']) for s in paint_before['selectors']],
            'real history materialized the live CPU selector')
    with profile.open('rb') as stream_file:
        stream_file.seek(profile_begin)
        legacy=[line for line in stream_file.read().decode('utf-8',errors='replace').splitlines()
                if 'phase=gpu_paint_hierarchy_legacy_selector_preflight' in line]
    require(not legacy,'predicate hover or Ctrl wheel entered full legacy selector preflight')
    report['legacy_selector_preflight_calls']=0
    app.op('gizmo',target='none',observation='activity');app.settled(paint=False,logical_closed=True,timeout=120)
    deadline=time.monotonic()+30
    while True:
        retired=app.op('page_hover',action='collect_block_retirement',observation='activity')['page_hover']
        if retired['block_retirement']['pending_batches']==0:break
        require(time.monotonic()<deadline,'owned predicate contours did not finish retirement');time.sleep(.01)
    released=app.op('page_hover',action='state',observation='activity')['page_hover']
    require(released.get('armed') is False and all(released.get('release',{}).get(key) is True for key in
        ('owned_buffers_deleted','owned_programs_deleted','owned_vao_deleted')),'owned predicate resources survived close')
    if report.get('reuse_graph_requested'):
        closed=released.get('release',{}).get('cpu_session',{})
        require(closed.get('session_closed') is True and closed.get('session_valid') is True and
                all(type(closed.get(key)) is int and closed[key]==0 for key in
                    ('session_live_bytes','session_live_leases','cache_bytes')),
                'small cached GUI worker or leased output survived close')
    report['release']=dict(state=released,retirement=retired)
    from cpu_page_predicate_repick_gui import exercise as layered_exercise
    report['layered_repick']=layered_exercise(app,shaders,output/'layered-repick')


def main(argv=None):
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--application',type=Path,required=True)
    parser.add_argument('--output',type=Path,required=True)
    parser.add_argument('--coexist-with-pid',type=int)
    parser.add_argument('--reuse-graph',action='store_true')
    args=parser.parse_args(argv)
    if args.coexist_with_pid is not None and not 0<args.coexist_with_pid<=0xffffffff:
        parser.error('--coexist-with-pid must be a positive explicit Windows PID')
    output=args.output.resolve();executable=args.application.resolve()
    require(output.is_relative_to(ROOT/'out') and output!=ROOT/'out' and not output.exists(),
            'predicate GUI output must be a fresh workspace out child')
    require(executable.is_file() and executable.with_name('CrealityPrint_Slicer.dll').is_file(),
            'build the test-enabled application and DLL first')
    output.mkdir(parents=True);fixture=output/'predicate-cube.stl';write_cube(fixture)
    shaders=output/'shaders';shaders.mkdir();shutil.copyfile(HERE/'resident_contour.vs',shaders/'resident_contour.vs')
    sources=source_manifest(ROOT);inputs={str(ROOT/name):digest for name,digest in sources.items()}
    inputs.update({str(path.resolve()):sha256(path) for path in
                   [executable,fixture,*executable.parent.glob('*.dll'),*shaders.iterdir()]})
    report=dict(schema=SCHEMA,status='failed',acceptance_complete=False,performance_qualified=False,
        gui_fps_tested=False,gui_tested=False,gpu_outline_tested=False,started_utc=utc_now(),case={},
        source_manifest_sha256=manifest_digest(sources),executable_sha256=sha256(executable),
        asset_sha256=sha256(fixture),scope='test-only small current-Page production-selector predicate parity and real wx wheel',
        coexisting_gui_requested_pid=args.coexist_with_pid,coexisting_gui_frozen=None,
        original_large_model_timing_qualified=False,reuse_graph_requested=args.reuse_graph)
    report.update(diagnostic_qualification(args.coexist_with_pid is not None))
    app=None;coexistence=None
    try:
        if args.coexist_with_pid is not None:
            coexistence=read_process_metadata(args.coexist_with_pid);report['coexisting_gui_frozen']=coexistence
            inputs[coexistence['executable']]=coexistence['executable_sha256']
        write_json(output/'execution-freeze.json',dict(source_files=sources,bindings=inputs,coexisting_gui=coexistence))
        with gpu_exclusive():
            report['external_instance_before_gui']=verify_gui_policy(coexistence)
            try:
                app=CpuPageApplication.__new__(CpuPageApplication)
                app.__init__(executable,output/'app',report['case'],filament_colors=
                             ['#00FF00','#0066FF','#FF00AA','#FF8800'])
                loaded=app.request('trigger_load_project2',dict(file=str(fixture),discard_preset_changes=True),timeout=120)
                require(loaded['payload']['status']=='loaded','actual generated STL import failed')
                exercise(app,shaders,output,report)
                if coexistence is not None:
                    report['external_instance_after_gui_work']=read_process_metadata(coexistence['pid'])
                    require(report['external_instance_after_gui_work']==coexistence,'external PID identity changed')
                report.update(status='passed_stage_only' if report['continuous_targets_met'] else 'functional_passed_targets_missed',
                              functional_passed=True,gui_tested=True,gpu_outline_tested=True)
            finally:
                if app is not None:app.close()
            report['external_instance_after_gui_close']=verify_gui_policy(coexistence)
        safety=report['case']['process_safety']
        require(safety.get('samples',0)>0 and not any(safety.get(key) for key in
            ('memory_guard_failure','query_errors','sampler_errors')),'owned process memory safety evidence failed')
        require(report['case'].get('exit_code')==0 and not report['case'].get('cleanup_error'),'owned GUI did not close naturally')
    except Exception as error:
        report.update(status='failed',error=str(error))
        if hasattr(error,'observation'):report['gui_policy_failure']=error.observation
    finally:
        try:
            report['external_instance_final']=verify_gui_policy(coexistence)
            report['inputs_unchanged']=all(Path(path).is_file() and sha256(Path(path))==digest for path,digest in inputs.items())
            report['source_manifest_unchanged']=source_manifest(ROOT)==sources
            if not report['inputs_unchanged'] or not report['source_manifest_unchanged']:
                report.update(status='failed',error='predicate GUI diagnostic inputs changed during execution')
            report['artifact_hashes']={str(path):sha256(path) for path in output.rglob('*') if path.is_file() and
                not path.is_symlink() and 'data' not in path.relative_to(output).parts and path.name!='report.json'}
        except Exception as error:
            report.update(status='failed',input_error=str(error))
            if hasattr(error,'observation'):report['gui_policy_failure']=error.observation
        report['finished_utc']=utc_now();write_json(output/'report.json',report)
    print(json.dumps(dict(status=report['status'],error=report.get('error'),report=str(output/'report.json'))))
    return 0 if report['status']=='passed_stage_only' else 1


if __name__=='__main__':
    raise SystemExit(main())
