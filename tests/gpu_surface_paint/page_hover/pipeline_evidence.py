"""Validate optional CPU wall observations; never interpret them as GPU time/FPS."""
def require(value, reason):
    if not value: raise ValueError(reason)


def integer(value, minimum=0):
    return type(value) is int and minimum <= value <= (1 << 64)-1


def phase(value):
    require(isinstance(value,dict) and integer(value.get('calls')) and integer(value.get('ns')), 'invalid phase')
    require(value['calls'] > 0 or value['ns'] == 0, 'elapsed phase without a call')
    return value['ns']


def validate_ring(value, *, worker):
    require(isinstance(value,dict) and value.get('capacity') == 16 and integer(value.get('total')) and
            integer(value.get('overwritten')), 'invalid timeline ring')
    if not worker and 'records' not in value:
        require(value.get('details_in_default_observation') is False and
                value['overwritten']==max(0,value['total']-16), 'unexplained missing pipeline history detail')
        return []
    require(isinstance(value.get('records'),list), 'missing worker history')
    records=value['records'];total=value['total']
    require(len(records)==min(total,16) and value['overwritten']==max(0,total-16), 'timeline ring loses unreported rows')
    if worker and 'columns' in value:
        columns=['request','parameter_generation','session_id','request_us','submit_us','worker_start_us',
                 'worker_finish_us','publish_us','outcome']
        require(value['columns']==columns and all(isinstance(row,list) and len(row)==len(columns) for row in records),
                'compact worker timeline columns differ')
        records=[dict(zip(columns,row),enabled=True) for row in records]
    for row in records:
        timeline=row if worker else row.get('timeline',{})
        require(isinstance(timeline,dict) and timeline.get('enabled') is True and
                all(integer(timeline.get(k),1) for k in ('request','parameter_generation','session_id')) and
                timeline.get('outcome') in ('queued','running','completed','published','cancelled','failed','consumed','drawn'),
                'unbound timeline record')
    return records


def validate_pipeline(state, *, expected_capture):
    require(state.get('pipeline_diagnostics') is True and state.get('capture_vertices') is expected_capture,
            'pipeline mode differs')
    costs=state.get('upload_costs');timeline=state.get('pipeline_timeline')
    require(isinstance(costs,dict) and costs.get('schema')=='cpu_contour_upload_costs_v1' and
            costs.get('enabled') is True and costs.get('complete') is True and
            costs.get('capture_vertices') is expected_capture and integer(costs.get('clock_reads'),1),
            'complete upload costs unavailable')
    require(isinstance(timeline,dict) and timeline.get('enabled') is True and timeline.get('outcome')=='drawn' and
            timeline.get('request')==state['request'] and timeline.get('parameter_generation')==state['parameter_generation'] and
            integer(timeline.get('session_id'),1), 'pipeline request identity differs')
    order=('request_us','submit_us','worker_start_us','worker_finish_us','publish_us','gui_poll_us',
           'upload_begin_us','upload_end_us','first_draw_us')
    require(all(integer(timeline.get(k),1) for k in order) and
            all(timeline[a]<=timeline[b] for a,b in zip(order,order[1:])), 'pipeline clock order differs')
    require(integer(costs.get('begin_us'),1) and integer(costs.get('end_us'),costs['begin_us']) and
            timeline['upload_begin_us']<=costs['begin_us']<=costs['end_us']<=timeline['upload_end_us'],
            'upload wall escapes GUI upload interval')
    names=('preflight','shader_read','buffer_create_bind','buffer_data','bindings','fence_create_flush','wait_loop')
    phases={name:phase(costs.get(name)) for name in names}
    shader=costs.get('shader');require(isinstance(shader,dict) and integer(shader.get('clock_reads'),1),'shader costs absent')
    phases.update({'shader_'+name:phase(shader.get(name)) for name in ('setup','compile','link')})
    exclusive=sum(phases.values());wall=(costs['end_us']-costs['begin_us'])*1000
    require(costs.get('exclusive_phase_sum_ns')==exclusive and exclusive<=wall+1000,
            'exclusive phases overlap or exceed the microsecond wall interval')
    require(shader['compile']['calls']==2 and shader['link']['calls']==1 and costs['shader_read']['calls']==1,
            'successful upload shader phases differ')
    expected_buffers=1 if state['edges'] else 0
    require(costs['buffer_data']['calls']==expected_buffers and costs['buffer_create_bind']['calls']==expected_buffers,
            'buffer phases differ from actual contour size')
    guard,driver=phase(costs.get('wait_guard')),phase(costs.get('wait_call'))
    require(guard+driver<=phases['wait_loop'], 'nested wait costs were double-counted or escape their parent')
    counters=('wait_polls','already_signaled','condition_satisfied','timeouts','wait_failed','last_wait_status')
    require(all(integer(costs.get(k)) for k in counters) and costs['wait_polls']>=1 and
            costs['wait_polls']==sum(costs[k] for k in ('already_signaled','condition_satisfied','timeouts','wait_failed')) and
            costs['wait_polls']==costs['wait_call']['calls']==costs['wait_guard']['calls'] and
            costs['wait_failed']==0 and costs['already_signaled']+costs['condition_satisfied']==1 and
            costs['last_wait_status'] in (0x911a,0x911c), 'invalid successful fence wait record')
    history=validate_ring(state.get('worker_history'),worker=True)
    validate_ring(state.get('pipeline_history'),worker=False)
    require(any(row['session_id']==timeline['session_id'] and row['request']==timeline['request'] and
                row['parameter_generation']==timeline['parameter_generation'] for row in history),
            'current worker publication absent from history')
    return dict(request=state['request'],parameter_generation=state['parameter_generation'],
                upload_wall_us=wall//1000,exclusive_phase_sum_ns=exclusive,
                phase_wall_ms={k:v/1e6 for k,v in phases.items()},
                submit_to_start_us=timeline['worker_start_us']-timeline['submit_us'],
                worker_us=timeline['worker_finish_us']-timeline['worker_start_us'],
                worker_to_gui_us=timeline['gui_poll_us']-timeline['worker_finish_us'],
                worker_to_publish_us=timeline['publish_us']-timeline['worker_finish_us'],
                publish_to_gui_us=timeline['gui_poll_us']-timeline['publish_us'],
                gui_to_upload_us=timeline['upload_begin_us']-timeline['gui_poll_us'],
                upload_to_draw_us=timeline['first_draw_us']-timeline['upload_end_us'],
                request_to_draw_us=timeline['first_draw_us']-timeline['request_us'],
                wait_polls=costs['wait_polls'],timeouts=costs['timeouts'],
                worker_history_overwritten=state['worker_history']['overwritten'],gui_fps_measured=False)


def collect_protocol(path, *, expected_capture):
    import json
    records={}
    with path.open(encoding='utf-8') as stream:
        for line in stream:
            require(line.endswith('\n'), 'unclosed protocol record')
            value=json.loads(line)
            if value.get('kind')!='response': continue
            for key in ('value','payload','payload'):
                value=value.get(key,{}) if isinstance(value,dict) else {}
            state=value.get('page_hover') if isinstance(value,dict) else None
            if not isinstance(state,dict) or not state.get('ready'): continue
            derived=validate_pipeline(state,expected_capture=expected_capture)
            timeline=state['pipeline_timeline'];key=(timeline['request'],timeline['parameter_generation'],timeline['session_id'])
            bound=dict(derived,mode=state.get('mode'),angle_degrees=state.get('angle_degrees'),clip_ratio=state.get('clip_ratio'),
                       selected=state.get('selected'),edges=state.get('edges'),cpu_selection_ms=state.get('cpu_selection_ms'),
                       source_commit_revision=state.get('source_commit_revision'),source_mesh_revision=state.get('source_mesh_revision'))
            previous=records.get(key)
            require(previous is None or previous==bound, 'completed request costs changed after publication')
            records[key]=bound
    require(records, 'no complete instrumented requests')
    return list(records.values())


def summarize(records):
    from statistics import median
    require(bool(records), 'no pipeline records')
    groups={}
    for row in records:
        name='active_clip' if row['clip_ratio'] else 'edge_detection' if row['angle_degrees']>=0 else 'same_color'
        groups.setdefault(name,[]).append(row)
    result={}
    keys=('upload_wall_us','submit_to_start_us','worker_us','worker_to_publish_us','publish_to_gui_us',
          'worker_to_gui_us','gui_to_upload_us','upload_to_draw_us','request_to_draw_us','wait_polls','timeouts')
    for name,rows in groups.items():
        result[name]=dict(requests=len(rows),median={key:median(row[key] for row in rows) for key in keys},
            max={key:max(row[key] for row in rows) for key in keys},
            median_phase_wall_ms={key:median(row['phase_wall_ms'][key] for row in rows) for key in rows[0]['phase_wall_ms']})
    return dict(groups=result,scope='instrumented CPU wall intervals; stages can overlap GPU work',
                gpu_time_measured=False,gui_fps_measured=False,acceptance_complete=False)
