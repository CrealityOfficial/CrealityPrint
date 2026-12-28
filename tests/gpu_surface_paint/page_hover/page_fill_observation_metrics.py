"""Audit actual live-command response intervals, not pure hash or GPU time."""
from collections import Counter, defaultdict
from datetime import datetime, timezone
import json
from statistics import median

SCHEMA = 'gpu_fill_live_observation_window_v1'


def _require(condition, reason):
    if not condition:
        raise ValueError(reason)


def _timestamp(row):
    value = row.get('utc')
    _require(isinstance(value, str), 'missing protocol timestamp')
    try:
        result = datetime.fromisoformat(value.replace('Z', '+00:00'))
        _require(result.utcoffset() is not None, 'naive protocol timestamp')
        return result.astimezone(timezone.utc)
    except (ValueError, TypeError, OverflowError) as error:
        raise ValueError('invalid aware protocol timestamp') from error


def _milliseconds(begin, end):
    delta = end - begin
    return ((delta.days * 86400 + delta.seconds) * 1000000 + delta.microseconds) / 1000


def _summary(values):
    return dict(count=len(values), total=sum(values), median=median(values) if values else None,
                min=min(values) if values else None, max=max(values) if values else None)


def _unique_object(pairs):
    result = dict(pairs)
    _require(len(result) == len(pairs), 'duplicate protocol JSON key')
    return result


def parse_observation_window(transcript_text, *, start_request_id, end_request_id, native_pid):
    """Match the inclusive start/end requests and their real solicited replies.

    Response intervals include command execution, GUI queueing, observer work,
    and transport. Summed response time cannot be subtracted as pure hash cost.
    Unrelated notices and other PID requests with different IDs are excluded.
    """
    _require(isinstance(transcript_text, str), 'protocol text required')
    _require(type(native_pid) is int and 0 < native_pid <= 0xffffffff, 'invalid native PID')
    _require(all(isinstance(value, str) and bool(value) for value in (start_request_id, end_request_id)),
             'nonempty start/end request IDs required')
    records = []
    for line in transcript_text.splitlines():
        if not line.strip():
            continue
        try:
            row = json.loads(line, object_pairs_hook=_unique_object)
        except (ValueError, TypeError) as error:
            raise ValueError('malformed protocol JSONL') from error
        _require(isinstance(row, dict), 'protocol record must be an object')
        records.append(row)

    requests, responses = [], defaultdict(list)
    for index, row in enumerate(records):
        value = row.get('value')
        if not isinstance(value, dict):
            continue
        payload = value.get('payload')
        if row.get('kind') == 'request' and value.get('command') == 'gpu_paint_test' and isinstance(payload, dict):
            requests.append((index, row, payload))
        elif row.get('kind') == 'response' and isinstance(payload, dict):
            result = payload.get('payload')
            if isinstance(result, dict) and isinstance(result.get('request_id'), str):
                responses[result['request_id']].append((index, row, value, payload, result))

    request_id_counts = Counter(item[2].get('request_id') for item in requests
                                if isinstance(item[2].get('request_id'), str))

    def marker(identifier):
        candidates = [item for item in requests if item[2].get('request_id') == identifier]
        _require(len(candidates) == 1, 'missing or duplicate request marker: ' + identifier)
        _require(type(candidates[0][2].get('native_pid')) is int and candidates[0][2]['native_pid'] == native_pid,
                 'request marker PID differs')
        return candidates[0]

    start, end = marker(start_request_id), marker(end_request_id)
    _require(start[0] <= end[0], 'reversed observation window')
    end_replies = responses[end_request_id]
    _require(len(end_replies) == 1, 'missing or duplicate end response')
    end_line = end_replies[0][0]
    _require(end_line > end[0], 'end response precedes its request')
    selected = []
    for item in requests:
        index, _, payload = item
        if start[0] <= index <= end_line:
            _require(type(payload.get('native_pid')) is int and 0 < payload['native_pid'] <= 0xffffffff,
                     'in-window request missing native PID')
            if payload['native_pid'] == native_pid:
                selected.append(item)
    _require(bool(selected) and selected[0][0] == start[0] and selected[-1][0] == end[0],
             'window includes requests beyond the declared end')
    for _, _, payload in selected:
        _require(isinstance(payload.get('request_id'), str) and bool(payload['request_id']),
                 'invalid in-window request ID')
    selected_ids = {item[2]['request_id'] for item in selected}
    for identifier, replies in responses.items():
        for reply_index, _, envelope, _, result in replies:
            if start[0] <= reply_index <= end_line and envelope.get('command') == 'cmd_respone' and result.get('native_pid') == native_pid:
                _require(identifier in selected_ids, 'in-window response has no matching request')

    seen, observations = set(), []
    last_response_line, last_response_time = -1, None
    for index, row, payload in selected:
        identifier = payload.get('request_id')
        _require(isinstance(identifier, str) and bool(identifier) and identifier not in seen,
                 'missing or duplicate in-window request ID')
        seen.add(identifier)
        _require(request_id_counts[identifier] == 1,
                 'request ID reused across protocol')
        op, scope = payload.get('op'), payload.get('observation', 'full')
        _require(isinstance(op, str) and bool(op) and scope in ('full', 'activity'), 'invalid live op/scope')
        replies = responses[identifier]
        _require(len(replies) == 1, 'missing or duplicate response: ' + identifier)
        reply_index, reply, envelope, outer, result = replies[0]
        _require(index > last_response_line and index < reply_index <= end_line,
                 'overlapping or reversed command response')
        _require(envelope.get('command') == 'cmd_respone' and type(outer.get('code')) is int and outer['code'] == 0,
                 'failed or mismatched solicited response')
        _require(type(result.get('native_pid')) is int and result['native_pid'] == native_pid, 'response PID differs')
        if op in ('mouse', 'render', 'state', 'undo', 'redo'):
            expected, forbidden = ('activity', 'state') if scope == 'activity' else ('state', 'activity')
            _require(isinstance(result.get(expected), dict) and forbidden not in result, 'response observation scope differs')
            _require(type(result[expected].get('native_pid')) is int and result[expected]['native_pid'] == native_pid,
                     'observed state PID differs')
        began, finished = _timestamp(row), _timestamp(reply)
        _require(began <= finished and (last_response_time is None or last_response_time <= began),
                 'nonmonotonic or overlapping protocol timestamps')
        observation = dict(request_id=identifier, op=op, observation=scope, request_utc=row['utc'],
                           response_utc=reply['utc'], response_ms=_milliseconds(began, finished))
        if 'event' in payload:
            observation['event'] = payload['event']
        observations.append(observation)
        last_response_line, last_response_time = reply_index, finished

    scopes = {name: [] for name in ('full', 'activity')}
    ops = defaultdict(list)
    for row in observations:
        scopes[row['observation']].append(row['response_ms'])
        ops[row['observation'] + '/' + row['op']].append(row['response_ms'])
    return dict(schema=SCHEMA, native_pid=native_pid, start_request_id=start_request_id, end_request_id=end_request_id,
                request_count=len(observations), full_requests=len(scopes['full']), activity_requests=len(scopes['activity']),
                request_ids=[row['request_id'] for row in observations], observations=observations,
                window_ms=_milliseconds(_timestamp(start[1]), _timestamp(end_replies[0][1])),
                summed_response_ms=sum(row['response_ms'] for row in observations),
                response_ms={key: _summary(value) for key, value in scopes.items()},
                op_response_ms={key: _summary(value) for key, value in sorted(ops.items())},
                scope='response intervals include actions and observations; not pure hash cost or full GPU time',
                product_speedup_proven=False, gui_fps_measured=False, acceptance_complete=False)
