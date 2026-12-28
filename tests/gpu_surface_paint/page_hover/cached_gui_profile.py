"""Post-endpoint observations of Painter frame logs, not GUI latency or FPS.

The log timestamp is submission of the log record, not frame start. Event
windows therefore establish temporal association only. Renderer render_count
is a per-mesh counter, not the canvas frame serial or a current-query receipt.
"""
from bisect import bisect_right


def _require(condition, message):
    if not condition:
        raise ValueError(message)


def _integer(value, name, minimum=0):
    _require(type(value) is int and minimum <= value <= (1 << 64)-1,
             'invalid integer: '+name)
    return value


def _field(fields, name, minimum=0):
    value = fields.get(name)
    _require(isinstance(value, str) and value.isascii() and value.isdecimal(),
             'missing or invalid frame field: '+name)
    return _integer(int(value), name, minimum)


def _frames(text):
    _require(isinstance(text, str), 'profile text required')
    frames = []
    for line_number, line in enumerate(text.splitlines(), 1):
        tokens = line.split()
        if 'phase=gpu_paint_render_frame' not in tokens:
            continue
        fields = {}
        for token in tokens:
            if '=' not in token:
                continue
            key, value = token.split('=', 1)
            _require(key not in fields, 'duplicate frame field: '+key)
            fields[key] = value
        _require(fields.get('clock') == 'steady_us', 'frame clock must be steady_us')
        frame = dict(line=line_number, pid=_field(fields, 'pid', 1),
                     mesh_idx=_field(fields, 'mesh_idx'), ts_us=_field(fields, 'ts_us', 1),
                     render_count=_field(fields, 'render_count', 1),
                     render_path=fields.get('render_path'), kind='other')
        _require(isinstance(frame['render_path'], str) and bool(frame['render_path']), 'render path missing')
        if frame['render_path'] == 'large_exact_committed_cached_background':
            _require(_field(fields, 'hover_cache_hit') == 1 and
                     ('stable_frame_cache_hit' not in fields or _field(fields, 'stable_frame_cache_hit') == 1) and
                     _field(fields, 'draw_calls') == 0 and
                     _field(fields, 'submitted_vertices') == 0 and
                     _field(fields, 'model_body_draw') == 0,
                     'contradictory cached-background frame')
            frame['kind'] = 'cached_background'
        elif frame['render_path'] == 'committed_active_roots':
            _require(_field(fields, 'stable_frame_cache_hit') == 0 and
                     _field(fields, 'model_body_draw') == 1 and
                     _field(fields, 'implicit_source_body_draw') == 1 and
                     _field(fields, 'source_body_draw_vertices', 1) > 0 and
                     _field(fields, 'draw_calls', 1) > 0 and
                     _field(fields, 'submitted_vertices', 1) > 0,
                     'contradictory source-body frame')
            frame['kind'] = 'source_body'
        for key in ('cpu_total_us', 'draw_calls', 'submitted_vertices', 'source_body_draw_vertices'):
            if key in fields:
                frame[key] = _field(fields, key)
        if 'stable_frame_cache_match_reason' in fields:
            frame['cache_miss_reason'] = fields['stable_frame_cache_match_reason']
        gpu_keys = ('last_gpu_draw_time_render_count', 'last_gpu_draw_time_us')
        _require(all(key in fields for key in gpu_keys) or all(key not in fields for key in gpu_keys),
                 'partial delayed GPU sample')
        if gpu_keys[0] in fields:
            reference, duration = (_field(fields, key) for key in gpu_keys)
            _require(reference <= frame['render_count'] and (reference > 0 or duration == 0),
                     'invalid delayed GPU sample reference')
            if reference:
                frame['gpu_sample'] = dict(render_count=reference, gpu_us=duration)
        frames.append(frame)
    return frames


def attribute_frames(profile_text, rows, *, native_pid, stream_end_us, mesh_idx=0):
    """Associate log-record times with half-open native event windows.

    Read the profile only after the measured stream. Supply stream_end_us from
    the final native activity observation, not Python's clock or the last log
    timestamp. Later log records may report GPU samples for earlier frames;
    those samples are joined by (pid, mesh_idx, render_count), never by arrival.
    Missing/foreign/out-of-window samples stay explicit. This returns no pass
    decision and never turns rows' current/drawn_us into a frame observation.
    """
    _integer(native_pid, 'native_pid', 1)
    _integer(mesh_idx, 'mesh_idx')
    _integer(stream_end_us, 'stream_end_us', 1)
    _require(isinstance(rows, (list, tuple)) and bool(rows), 'nonempty event rows required')
    events, starts = [], []
    for index, row in enumerate(rows):
        _require(isinstance(row, dict), 'event row must be an object')
        start = _integer(row.get('event_us'), 'event_us', 1)
        finished = _integer(row.get('handler_finished_us'), 'handler_finished_us', 1)
        drawn = _integer(row.get('drawn_us'), 'drawn_us', 1)
        _require(type(row.get('current')) is bool, 'current must be boolean')
        _require(start <= finished <= stream_end_us and
                 (not row['current'] or finished <= drawn <= stream_end_us), 'invalid event clock ordering')
        if starts:
            _require(start > starts[-1] and events[-1]['handler_finished_us'] <= start,
                     'event clocks overlap or are unordered')
            events[-1]['end_us'] = start
        starts.append(start)
        events.append(dict(index=index, event_us=start, handler_finished_us=finished,
                           drawn_us=drawn, current=row['current'], end_us=stream_end_us,
                           frame_counts=dict(cached_background=0, source_body=0, other=0, pre_handler=0),
                           render_counts=[], frames=[], gpu_samples=[], frames_without_gpu_sample=[]))
    _require(starts[-1] < stream_end_us, 'last event requires an explicit later endpoint')
    result = dict(schema='cached_gui_frame_attribution_v1',
                  scope='native log-record times within event windows; not frame starts or proven event causality',
                  event_causality_proven=False, gui_fps_measured=False,
                  native_pid=native_pid, mesh_idx=mesh_idx, stream_end_us=stream_end_us,
                  events=events, unattributed_frames=[], unattributed_gpu_samples=[],
                  duplicate_gpu_sample_observations=0, attributed_frame_count=0)
    by_key, assignments, samples = {}, {}, {}
    for frame in _frames(profile_text):
        key = (frame['pid'], frame['mesh_idx'], frame['render_count'])
        _require(key not in by_key, 'duplicate renderer frame identity')
        by_key[key] = frame
        event_index = bisect_right(starts, frame['ts_us'])-1
        reason = None
        if key[:2] != (native_pid, mesh_idx):
            reason = 'foreign_pid_or_mesh'
        elif event_index < 0 or frame['ts_us'] >= stream_end_us:
            reason = 'outside_event_windows'
        else:
            event = events[event_index]
            kind = frame['kind']
            if frame['ts_us'] < event['handler_finished_us']:
                kind = 'pre_handler'
            event['frame_counts'][kind] += 1
            event['render_counts'].append(frame['render_count'])
            event['frames'].append({k: v for k, v in frame.items() if k != 'gpu_sample'})
            result['attributed_frame_count'] += 1
            assignments[key] = (event_index, kind)
        if reason:
            result['unattributed_frames'].append(dict(frame, reason=reason))
        if 'gpu_sample' in frame:
            sample = dict(frame['gpu_sample'], pid=frame['pid'], mesh_idx=frame['mesh_idx'],
                          observed_at_render_count=frame['render_count'], observed_us=frame['ts_us'])
            reference = key[:2]+(sample['render_count'],)
            previous = samples.get(reference)
            if previous:
                _require(previous['gpu_us'] == sample['gpu_us'], 'conflicting delayed GPU sample')
                result['duplicate_gpu_sample_observations'] += 1
            else:
                samples[reference] = sample
    for key, sample in samples.items():
        source = by_key.get(key)
        assignment = assignments.get(key)
        if source:
            _require(source['ts_us'] <= sample['observed_us'], 'GPU sample precedes referenced frame log')
        if key[:2] != (native_pid, mesh_idx):
            reason = 'foreign_pid_or_mesh'
        elif source is None:
            reason = 'referenced_frame_missing'
        elif assignment is None:
            reason = 'outside_event_windows'
        elif assignment[1] == 'pre_handler':
            reason = 'pre_handler'
        else:
            events[assignment[0]]['gpu_samples'].append(sample)
            continue
        result['unattributed_gpu_samples'].append(dict(sample, reason=reason))
    for event in events:
        sampled = {sample['render_count'] for sample in event['gpu_samples']}
        event['frames_without_gpu_sample'] = [frame['render_count'] for frame in event['frames']
            if frame['ts_us'] >= event['handler_finished_us'] and frame['render_count'] not in sampled]
    return result
