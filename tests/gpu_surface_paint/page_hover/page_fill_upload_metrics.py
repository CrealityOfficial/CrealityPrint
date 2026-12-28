"""Actual native log counters within one sealed-to-committed queue transaction.

Log record timestamps are not frame starts. Upload totals are cumulative work,
not physical GPU residency; these observations cannot certify GUI FPS or latency.
"""
from collections import Counter
import re


SCHEMA = 'gpu_page_fill_upload_window_v1'
_PHASES = {'gpu_paint_queue', 'gpu_paint_paged_store_draw', 'gpu_paint_render_frame'}
_COUNTERS = ('loaded_blocks', 'uploaded_bytes', 'staged_bytes', 'page_prepare_us', 'block_load_cpu_us')


def _require(condition, message):
    if not condition:
        raise ValueError(message)


def _number(value, name, minimum=0):
    _require(isinstance(value, str) and value.isascii() and value.isdecimal(), 'invalid ' + name)
    result = int(value)
    _require(minimum <= result <= 0xffffffffffffffff, 'out of range ' + name)
    return result


def _field(row, name, minimum=0):
    _require(name in row, 'missing ' + name)
    return _number(row[name], name, minimum)


def _flag(row, name):
    result = _field(row, name) if name in row else 0
    _require(result <= 1, 'non-binary ' + name)
    return result


def _records(text):
    _require(isinstance(text, str), 'profile text required')
    result = []
    for index, line in enumerate(text.splitlines()):
        pairs = re.findall(r'\b([A-Za-z_]\w*)=([^\s]+)', line)
        if not any(key == 'phase' and value in _PHASES for key, value in pairs):
            continue
        row = dict(pairs)
        _require(len(row) == len(pairs), 'duplicate key in relevant log record')
        _require(row.get('clock') == 'steady_us', 'native steady_us clock required')
        row['_pid'] = _field(row, 'pid', 1)
        row['_seq'] = _field(row, 'seq', 1)
        row['_time'] = _field(row, 'ts_us')
        row['_line'] = index
        result.append(row)
    return result


def parse_commit_window(profile_text, *, queue_id=2, mesh_idx=0, native_pid=None):
    """Reject incomplete/ambiguous transactions; report temporal work association.

    Distinct production route records can share render_count. Record counts and
    unique render counts are therefore separate. No current-frame GPU timing is
    inferred from delayed timer queries or from the Page preparation log record.
    """
    for value, name, minimum in ((queue_id, 'queue_id', 1), (mesh_idx, 'mesh_idx', 0)):
        _require(type(value) is int and minimum <= value <= 0xffffffff, 'invalid ' + name)
    _require(native_pid is None or type(native_pid) is int and 0 < native_pid <= 0xffffffff,
             'invalid native_pid')
    records = _records(profile_text)
    markers = [row for row in records if row['phase'] == 'gpu_paint_queue' and 'queue_id' in row and
               _field(row, 'queue_id', 1) == queue_id and (native_pid is None or row['_pid'] == native_pid)]
    pids = {row['_pid'] for row in markers}
    _require(len(pids) == 1, 'missing or ambiguous native process for queue')
    native_pid = pids.pop()
    starts = [row for row in markers if row.get('result') == 'sealed']
    ends = [row for row in markers if row.get('result') == 'committed']
    _require(len(starts) == len(ends) == 1, 'exactly one sealed and committed marker required')
    start, end = starts[0], ends[0]
    _require(start['_line'] < end['_line'] and start['_seq'] < end['_seq'] and start['_time'] < end['_time'],
             'reversed native commit window')
    executing = [row for row in markers if row.get('result') == 'executing']
    _require(len(executing) == 1 and start['_line'] < executing[0]['_line'] < end['_line'],
             'one ordered executing marker required')
    stroke_id = _field(executing[0], 'stroke_id', 1)
    _require(_field(end, 'stroke_id', 1) == stroke_id, 'executor stroke changed before commit')
    for row in markers:
        if start['_line'] <= row['_line'] <= end['_line']:
            _require(row.get('result') not in {'paused', 'cancelled', 'rejected', 'failed'},
                     'queue failed inside successful commit window')
    window = [row for row in records if row['_pid'] == native_pid and
              start['_line'] <= row['_line'] <= end['_line']]
    sequences = set()
    previous_seq, previous_time = start['_seq'] - 1, start['_time']
    for row in window:
        _require(row['_seq'] not in sequences and previous_seq < row['_seq'] <= end['_seq'] and
                 previous_time <= row['_time'] <= end['_time'], 'unordered/duplicate native record')
        sequences.add(row['_seq'])
        previous_seq, previous_time = row['_seq'], row['_time']
    sums = dict.fromkeys(_COUNTERS, 0)
    page_rows, frame_rows, routes, counts, render_counts = [], [], Counter(), Counter(), set()
    for row in window:
        if row['phase'] == 'gpu_paint_queue' or _field(row, 'mesh_idx') != mesh_idx:
            continue
        if row['phase'] == 'gpu_paint_paged_store_draw':
            values = {key: _field(row, key) for key in _COUNTERS}
            _require(values['block_load_cpu_us'] <= values['page_prepare_us'], 'block load exceeds inclusive preparation')
            for key, value in values.items():
                sums[key] += value
            page_rows.append(values)
        else:
            render_counts.add(_field(row, 'render_count', 1))
            route = row.get('render_path')
            _require(isinstance(route, str) and bool(route), 'missing render path')
            routes[route] += 1
            cached = _flag(row, 'live_hierarchy_cached_base')
            restored = _flag(row, 'stable_frame_cache_restored')
            skipped = _flag(row, 'cached_canonical_roots_skipped')
            origin = _flag(row, 'parent_page_origin_reuse')
            prepare = _field(row, 'archive_prepare_us') if 'archive_prepare_us' in row else 0
            counts.update(cached_base_records=cached, restored_records=restored, skipped_parent_records=skipped,
                          parent_origin_reuse_records=origin,
                          cached_background_records=int(route == 'large_exact_committed_cached_background'),
                          expensive_cached_base_records=int(bool(cached and prepare)))
            frame_rows.append(row)
    _require(bool(frame_rows), 'no actual render records in native commit window')
    return dict(schema=SCHEMA, queue_id=queue_id, native_pid=native_pid, mesh_idx=mesh_idx, stroke_id=stroke_id,
                sealed_seq=start['_seq'], committed_seq=end['_seq'], sealed_us=start['_time'], committed_us=end['_time'],
                elapsed_us=end['_time'] - start['_time'], paged_draw_records=len(page_rows),
                paged_draw_records_with_load=sum(row['loaded_blocks'] > 0 for row in page_rows),
                render_records=len(frame_rows), unique_render_counts=len(render_counts),
                route_records=dict(sorted(routes.items())), frame_counts=dict(counts), **sums,
                scope='log record work temporally inside sealed-to-committed; block load is included in page preparation',
                event_causality_proven=False, physical_vram_measured=False, gui_fps_measured=False,
                acceptance_complete=False)


def require_reduced_upload_work(reference, candidate):
    """Compare observed work, without approving a baseline or a latency target.

    The caller must separately bind the executable, asset, input and shader
    identities, plus exact rendered color/depth and committed semantic evidence.
    """
    _require(reference.get('schema') == candidate.get('schema') == SCHEMA, 'unsupported metrics schema')
    _require(all(reference.get(key) == candidate.get(key) for key in ('queue_id', 'mesh_idx')),
             'different queue or mesh scope')
    for key in ('uploaded_bytes', 'loaded_blocks'):
        before, after = reference.get(key), candidate.get(key)
        _require(type(before) is int and type(after) is int and 0 <= after < before,
                 'no strict reduction in ' + key)
    return dict(saved_uploaded_bytes=reference['uploaded_bytes'] - candidate['uploaded_bytes'],
                saved_loaded_blocks=reference['loaded_blocks'] - candidate['loaded_blocks'],
                latency_target_certified=False, rendered_correctness_certified=False,
                performance_baseline_approved=False, acceptance_complete=False)
