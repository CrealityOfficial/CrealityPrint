"""Original painted 8.46M-facet Page predicates and real stationary wheel diagnostic."""
from __future__ import annotations

import argparse
from contextvars import ContextVar
import hashlib
import json
from pathlib import Path
import shutil
import struct
import time

import cpu_page_gui as original
import cpu_page_predicate_gui as small
from direct_reference import D, _normalize_segments, _segment_record, normalize_boundary_records
from gate_support import gpu_exclusive, manifest_digest, sha256, source_manifest, utc_now, write_json
from gui_assertions import capture, visible_contour, white_delta, assert_hidden, unchanged_paint
from gui_gate import Application, require
from cached_gui_profile import attribute_frames
from pipeline_evidence import validate_pipeline, collect_protocol, summarize as summarize_pipeline
from cpu_page_reference_raster import compare_reference_raster, validate_oracle
from cpu_page_gpu_probe import validate_gpu_probe
from run_native_component import diagnostic_qualification, read_process_metadata, verify_gui_policy

HERE, ROOT = original.HERE, original.ROOT
SCHEMA = 'gpu_fill_original_page_predicate_gui_v1'
FACETS = 8461756
MAX_MEMBERS, MAX_SEGMENTS = 262144, 131072
MAX_REFERENCE_CALLS = 7
MAX_CLIP_SEARCH_NOTCHES = 100
EXPECTED_REUSE = ContextVar('original_predicate_expected_reuse', default=None)
EXPECTED_PIPELINE = ContextVar('original_predicate_expected_pipeline', default=None)


def revoke_qualification(report):
    for key in ('functional_passed','targets_met','correctness_qualified','performance_qualified','acceptance_complete',
                'pipeline_evidence_complete','gpu_evidence_complete'):
        report[key] = False


class OriginalPredicateApplication(original.CpuPageApplication):
    def op(self, name, **arguments):
        if name != 'page_hover' or arguments.get('action') != 'large_predicate_oracle':
            return super().op(name, **arguments)
        self.report['last_business_action'] = dict(arguments, op=name)
        self.sequence += 1
        value = dict(arguments, op=name, native_pid=self.process.pid, request_id=f'r{self.sequence:05d}')
        return self.request('gpu_paint_test', value, timeout=125)['payload']


def validate_ready(state):
    small.validate_ready(state, max_members=MAX_MEMBERS, max_segments=MAX_SEGMENTS)
    expected = EXPECTED_REUSE.get()
    if expected is not None:
        require(state.get('reuse_graph') is expected, 'requested query cache mode changed after arm')
    mode=EXPECTED_PIPELINE.get()
    if mode is not None:
        require(state.get('pipeline_diagnostics') is mode[0] and state.get('capture_vertices') is mode[1],
                'requested pipeline instrumentation changed after arm')
        if mode[0]:validate_pipeline(state,expected_capture=mode[1])
    if state.get('reuse_graph') is True:
        require(state.get('cache_ready') is True and state.get('session_pending') is False and
                original.integer(state.get('cache_builds'), 1) and original.integer(state.get('cache_queries'), 1) and
                original.integer(state.get('cache_bytes'), 1) and state['cache_bytes'] <= 32*1024*1024 and
                original.integer(state.get('session_peak_bytes'), 1) and state['session_peak_bytes'] <= 128*1024*1024 and
                original.integer(state.get('session_live_bytes')) and
                state['session_live_bytes'] <= state['session_peak_bytes'] and
                original.integer(state.get('session_live_leases'), 1) and state['session_live_leases'] <= 2 and
                original.integer(state.get('session_cancelled')) and original.integer(state.get('session_fallbacks')),
                'cached query lacks a complete graph and bounded owning session')
    return state


def source_projection_receipt(state, image):
    return small.source_projection_receipt(state, image, max_source_facets=FACETS)


def canonical_members(rows):
    require(len(rows) <= MAX_MEMBERS, 'large member capacity exceeded')
    for key in rows:
        require(isinstance(key, (list, tuple)) and len(key) == 4 and
                all(original.integer(word) and word <= 0xffffffff for word in key) and
                key[0] < FACETS and key[3] <= 31, 'invalid large canonical member')
        require((key[1] | key[2] << 32) < (1 << (2*key[3])) if key[3] else key[1] == key[2] == 0,
                'large canonical path exceeds depth')
    result = sorted(tuple(key) for key in rows)
    require(len(set(result)) == len(result), 'duplicate large canonical members')
    return result


def normalize_segments(rows):
    require(len(rows) <= MAX_SEGMENTS, 'large reference boundary capacity exceeded')
    segments = []
    for row in rows:
        require(isinstance(row, (list, tuple)) and len(row) == 6 and
                all(type(value) is int for value in row), 'invalid exact root-UV boundary')
        root, u0, v0, u1, v1, other = row
        require(0 <= root < FACETS and (0 <= other < FACETS or other == 0xffffffff) and
                all(0 <= value <= D for value in (u0, v0, u1, v1)) and
                u0+v0 <= D and u1+v1 <= D and (u0, v0) != (u1, v1),
                'root-UV boundary outside exact source triangle')
        segments.append(_segment_record(root, (u0, v0), (u1, v1), other))
    return _normalize_segments(segments)


def digest_records(rows):
    return hashlib.sha256(json.dumps(rows, separators=(',', ':')).encode('ascii')).hexdigest()


def candidate_records(exported, query, directory):
    validate_ready(query)
    require(exported.get('complete') is True and exported.get('gpu_payload_audited') is True and
            type(exported.get('member_count')) is int and exported['member_count'] == query['selected'] and
            type(exported.get('boundary_count')) is int and exported['boundary_count'] == query['edges'] and
            type(exported.get('contour_gpu_bytes')) is int and exported['contour_gpu_bytes'] == query['edges']*32 <= 32*1024*1024,
            'large candidate complete GPU payload differs')
    members_path = small.owned_artifact(exported, 'members_path', directory)
    boundaries_path = small.owned_artifact(exported, 'boundary_path', directory)
    require(members_path.stat().st_size == query['selected']*16 and
            boundaries_path.stat().st_size == query['edges']*32, 'partial large candidate streams')
    members = canonical_members(list(struct.iter_unpack('<4I', members_path.read_bytes())))
    raw_edges = list(struct.iter_unpack('<8I', boundaries_path.read_bytes()))
    require(all(edge[0] < FACETS and (edge[7] < FACETS or edge[7] == 0xffffffff) for edge in raw_edges),
            'large candidate boundary source root differs')
    edges = normalize_boundary_records(raw_edges)
    return members, edges


def compare_oracle(exported, oracle, query, candidate_dir, oracle_dir):
    members, boundaries = candidate_records(exported, query, candidate_dir)
    keys = small.PARAMETERS + ('request', 'seed_key', 'source_commit_revision', 'source_mesh_revision')
    for value, space in ((exported, 'source_local'), (oracle, 'source_root_barycentric_u31')):
        require(value.get('complete') is True and value.get('coordinate_space') == space and
                all(key in value and type(value[key]) is type(query[key]) and value[key] == query[key] for key in keys) and
                type(value.get('material')) is int and value['material'] == query['seed_state'] and
                type(value.get('member_count')) is int and value['member_count'] == query['selected'],
                'large oracle/export is not the exact complete current query')
    require(oracle.get('production_selector_oracle') is True and oracle.get('candidate_members_consumed') is False and
            oracle.get('baseline_closure_verified') is True and oracle.get('live_selector_materialized') is False,
            'large production oracle has no independent complete baseline closure')
    reference = canonical_members(small.read_jsonl(small.owned_artifact(oracle, 'members_path', oracle_dir), MAX_MEMBERS))
    segments = small.read_jsonl(small.owned_artifact(oracle, 'boundary_segments_path', oracle_dir), MAX_SEGMENTS)
    require(type(oracle.get('boundary_count')) is int and len(segments) == oracle['boundary_count'],
            'partial large oracle boundaries')
    expected = normalize_segments(segments)
    require(members == reference, 'all large canonical members differ from production selector')
    require(boundaries == expected, 'all exact root-UV boundaries differ from production selector')
    return dict(all_records_equal=True, member_count=len(members), normalized_boundary_count=len(boundaries),
        members_sha256=digest_records(members), normalized_boundary_sha256=digest_records(boundaries),
        candidate_raw_boundary_count=query['edges'], oracle_raw_boundary_count=len(segments),
        oracle='closed regional private production TriangleSelector over current immutable Page',
        coordinate_space='source_root_exact_barycentric_D_2^31')


def export_oracle(app, query, prefix, reference, *, reference_enabled=True):
    candidate, oracle_dir = prefix.with_name(prefix.name+'-candidate'), prefix.with_name(prefix.name+'-oracle')
    exported = app.op('page_hover', action='export', directory=str(candidate), request=query['request'], observation='activity')['page_hover']
    result = dict(exported=exported, correctness_qualified=False, reference_status='incomplete')
    if not reference_enabled:
        result['reference_error'] = 'bounded reference phase unavailable or earlier admission failed'
        return result
    try:
        oracle = app.op('page_hover', action='large_predicate_oracle', directory=str(oracle_dir), request=query['request'],
            reference_members=reference['members_path'], reference_boundary=reference['boundary_path'], observation='activity')['page_hover']
    except RuntimeError as error:
        result['reference_error'] = str(error)
        return result
    result['oracle'] = oracle
    if oracle.get('complete') is not True:
        result['reference_error'] = oracle.get('reference_error', oracle.get('error', 'regional production oracle incomplete'))
        return result
    result['comparison'] = compare_oracle(exported, oracle, query, candidate, oracle_dir)
    result.update(correctness_qualified=True, reference_status='complete')
    return result


def changing_pair(low, high):
    return low.get('correctness_qualified') is True and high.get('correctness_qualified') is True and \
        low['comparison']['members_sha256'] != high['comparison']['members_sha256']


def reference_changing_pair(low, high):
    return low.get('reference_correctness_qualified') is True and high.get('reference_correctness_qualified') is True and \
        low['comparison']['members_sha256'] != high['comparison']['members_sha256']


def functional_evidence_complete(checks, streams, ctrl_qualified, alt_qualified, *, findings=(),
                                 strict_raster_required=False, strict_raster_complete=False):
    expected = {f'{modifier}_{hz}hz':hz for modifier in ('ctrl','alt') for hz in (10,20)}
    complete_inputs = set(streams) == set(expected) and all(
        type(streams[name].get('events')) is int and streams[name]['events'] == hz*5 and
        streams[name].get('requested_hz') == hz and streams[name].get('requested_seconds') == 5. and
        streams[name].get('status') != 'incomplete' and not streams[name].get('error')
        for name,hz in expected.items())
    semantic = ('same_color','ctrl_low','ctrl_high','alt_low','alt_high')
    complete_cases = set(semantic+('empty_hit','zero_clip_recovery')).issubset(checks) and \
        checks['empty_hit'].get('kind') == 'inactive' and checks['empty_hit'].get('stale_white_pixels') == 0 and \
        checks['empty_hit'].get('paint_unchanged') is True
    pixels = [checks.get(name, {}).get('pixel_visibility_qualified') is True for name in semantic]
    return bool(ctrl_qualified and alt_qualified and complete_inputs and complete_cases and all(pixels) and not findings and
                (not strict_raster_required or strict_raster_complete))


def timing_targets(checks, streams, *, findings=(), strict_raster_required=False, strict_raster_complete=False):
    cold = [row['cold_3s_target_met'] for row in checks.values() if 'cold_3s_target_met' in row]
    cold_met = bool(cold) and all(value is True for value in cold)
    warm_met = bool(streams) and all(row.get('cadence_target_met') is True and
                                    row.get('warm_100ms_target_met') is True for row in streams.values())
    return dict(cold_3s_targets_met=cold_met, continuous_targets_met=warm_met,
                strict_pixel_findings_absent=not findings, targets_met=cold_met and warm_met and not findings and
                (not strict_raster_required or strict_raster_complete))


def validate_transition(before, after, event):
    require(after.get('armed') is True and after.get('state') != 'rejected', 'wheel transition rejected')
    if after.get('state') == 'inactive':
        require(after.get('ready') is False and after.get('drawn_edges') == 0,
                'empty-hit wheel retained a drawable previous contour')
        return
    changed = any(before.get(key) != value for key, value in event['parameters'].items())
    if changed:
        unstarted_setup = before.get('state') == 'waiting_source_setup' and before.get('ready') is False and \
            before.get('dirty') is True and before.get('source_current') is False and before.get('seed_key') is None and all(
                type(before.get(key)) is int and before[key] == 0 for key in
                ('selected','processed','edges','drawn_edges','gpu_outline_buffer','gpu_outline_bytes'))
        # Setup may be waiting for retirement before there is any worker/result to cancel.
        cancellation_increment = 0 if unstarted_setup else 1
        require(original.integer(after.get('request'), before['request']+1) and
                original.integer(after.get('parameter_generation'), before['parameter_generation']+1) and
                original.integer(after.get('cancelled'), before.get('cancelled', 0)+cancellation_increment),
                'wheel retained the previous request, generation or uncancelled result')
    if after.get('ready'):
        require(after.get('source_current') is True and after.get('request') == after.get('current_request') and
                all(after.get(key) == value for key, value in event['parameters'].items()),
                'wheel republished an old ready query')


def wait_ready(app, parameters=None):
    return small.wait_ready(app, parameters, validator=validate_ready)


def outcome(app, point, parameters, timeout=4.):
    try:
        return small.wait_outcome(app, parameters, point, timeout=timeout, validator=validate_ready)
    except RuntimeError as error:
        return dict(kind='incomplete', error=str(error), actual_parameters=parameters)


def contour_pixels(image, drawn, depth, drawn_depth, name, snapshots, report):
    require(depth == drawn_depth, 'original-model contour changed actual scene depth')
    try:
        return dict(pixels=visible_contour(image, drawn, depth, drawn_depth, 'orange'), pixel_visibility_qualified=True)
    except AssertionError as error:
        message = str(error)
        kind = 'outside_seeded_material' if message.startswith('white contour outside seeded visible material:') else \
               'insufficient_white_pixels' if message.startswith('no visible white contour:') else None
        if kind is None: raise
        pixels = dict(new_white_pixels=white_delta(image, drawn, depth).histogram()[255],
                      changed_depth_pixels=0, error=message)
        report.setdefault('findings', []).append(dict(kind='strict_pixel_visibility_failure', case=name,
            error=message, visibility_failure_kind=kind, pixels=pixels, snapshots=snapshots,
            correctness_qualified=False, pixel_visibility_qualified=False))
        return dict(pixels=pixels, pixel_visibility_qualified=False, visibility_failure_kind=kind)


def validate_reference_fault(receipt, state, request):
    require(receipt.get('complete') is False and receipt.get('state') == 'failed' and
            'injected' in receipt.get('error', '') and receipt.get('candidate_receipt_suppressed') is True,
            'reference draw fault did not stay unqualified and suppressed')
    frame = receipt.get('suppressed_frame_serial')
    matches = [row for row in state.get('reference_skip_receipts', []) if len(row) == 4 and row[:2] == [frame, request]]
    require(original.integer(frame, 1) and len(matches) == 1 and matches[0][2] == matches[0][3],
            'failed reference draw polluted the actual candidate draw counter')


def observe_reference(app, query, manifest, output, *, fault=False, gpu_evidence=False):
    armed = app.op('page_hover', action='reference_raster_arm', request=query['request'],
                   oracle_manifest=str(manifest), output_directory=str(output), fail_after_reference_draw=fault,
                   capture_vertices=gpu_evidence, capture_samples=gpu_evidence,
                   observation='activity')['page_hover']
    receipt = None; state = {}
    for _ in range(4):
        app.op('render', observation='activity')
        state = app.op('page_hover', action='state', observation='activity')['page_hover']
        receipt = state.get('reference_raster')
        require(isinstance(receipt, dict), 'reference raster lifecycle disappeared')
        if receipt.get('state') in ('complete', 'failed'): break
    return armed['arm_identity'], receipt, state


def strict_raster_case(app, query, prefix, reference, report):
    result = dict(complete=False, candidate_performance_evidence=False)
    try:
        require(report.get('reference_calls', 0) < MAX_REFERENCE_CALLS, 'bounded raster reference call budget exhausted')
        report['reference_calls'] = report.get('reference_calls', 0)+1
        oracle_dir = prefix.with_name(prefix.name+'-oracle')
        oracle = app.op('page_hover', action='large_predicate_oracle', directory=str(oracle_dir),
                        request=query['request'], reference_members=reference['members_path'],
                        reference_boundary=reference['boundary_path'], export_raster=True,
                        observation='activity')['page_hover']
        result['oracle'] = oracle
        require(oracle.get('complete') is True, 'independent raster oracle incomplete')
        candidate_dir = prefix.with_name(prefix.name+'-candidate')
        exported = app.op('page_hover', action='export', directory=str(candidate_dir), request=query['request'],
                          observation='activity')['page_hover']
        result['comparison'] = compare_oracle(exported, oracle, query, candidate_dir, oracle_dir)
        manifest = small.owned_artifact(oracle, 'oracle_manifest_path', oracle_dir)
        frozen = validate_oracle(manifest, oracle['oracle_float_identity'])
        result['frozen_inputs'] = frozen
        if not report.get('reference_draw_fault_tested'):
            _, failed, failed_state = observe_reference(app, query, manifest, prefix.with_name(prefix.name+'-fault'), fault=True)
            result['draw_fault'] = dict(receipt=failed, skips=failed_state.get('reference_skip_receipts'))
            validate_reference_fault(failed, failed_state, query['request'])
            report['reference_draw_fault_tested'] = True
        expected, receipt, state = observe_reference(app, query, manifest, prefix,
                                                     gpu_evidence=report.get('gpu_evidence_requested',False))
        result.update(expected_identity=expected, receipt=receipt, skips=state.get('reference_skip_receipts'))
        if report.get('gpu_evidence_requested'):
            result['gpu_evidence']=validate_gpu_probe(receipt.get('gpu_probe',{}),expected,manifest,prefix/'gpu-probe-analysis')
            result['gpu_evidence_complete']=True
        checked = compare_reference_raster(result['receipt'], expected)
        require(checked['artifacts'][:3] == frozen, 'independent raster inputs changed after arm')
        result.update(complete=True, strict_comparison=checked)
    except (ValueError, RuntimeError) as error:
        result['error'] = str(error)
    finally:
        # The independent second frame never serves as a candidate presentation.
        app.op('render', observation='activity')
    return result


def semantic_case(app, point, target, output, name, paint_before, reference, report, *, qualify=True):
    started = time.monotonic(); query = wait_ready(app); attempts = []
    presented, query, draw = small.observe_swap(app, target, query, attempts, validator=validate_ready)
    result = dict(query=query, presentation_attempts=attempts, presentation=presented, draw=draw,
        observed_request_to_draw_ms=query['request_to_first_draw_ms'], cold_3s_target_met=query['request_to_first_draw_ms'] <= 3000,
        query_to_swap_observation_ms=(time.monotonic()-started)*1000, actual_gui_fps_tested=False)
    reference_enabled = qualify and not report.get('reference_admission_failed') and \
        report.get('reference_calls', 0) < MAX_REFERENCE_CALLS and app.deadline-time.monotonic() > 165
    if reference_enabled: report['reference_calls'] = report.get('reference_calls', 0)+1
    result.update(export_oracle(app, query, output/name, reference, reference_enabled=reference_enabled))
    if reference_enabled and not result['correctness_qualified']: report['reference_admission_failed'] = True
    members, boundaries = candidate_records(result['exported'], query, output/(name+'-candidate'))
    result['candidate_digest'] = dict(members_sha256=digest_records(members), boundary_sha256=digest_records(boundaries))
    canvas = app.op('state', observation='activity')['activity']['canvas']
    app.op('mouse', event='move', x=canvas['client_width']-2, y=canvas['client_height']-2, owned=True, observation='activity')
    app.op('render', observation='activity')
    hidden = app.op('page_hover', action='state', observation='activity')['page_hover']
    require(not hidden.get('ready') and hidden.get('state') != 'pending', 'old original-model contour stayed publishable')
    before, image, depth = capture(app, output/(name+'-before'))
    scope = source_projection_receipt(app.state(), image) if not query['edges'] else None
    app.op('mouse', event='move', x=point['x'], y=point['y'], owned=True, observation='activity')
    recovered = wait_ready(app)
    identity = ('seed_key','seed_state','selected','edges','source_mesh_revision','source_commit_revision')+small.PARAMETERS[:-1]
    require(all(recovered[key] == query[key] for key in identity), 'same original-model cursor did not recover complete query')
    after, drawn, drawn_depth = capture(app, output/(name+'-after'))
    require(depth == drawn_depth, 'original-model contour changed actual scene depth')
    result['snapshots'] = dict(before=before, after=after)
    if query['edges']:
        result.update(contour_pixels(image, drawn, depth, drawn_depth, name, result['snapshots'], report))
    else:
        result['pixels'] = dict(new_white_pixels=small.new_white_pixels(image, drawn, scope['bounds']), changed_depth_pixels=0)
        result['pixel_visibility_qualified'] = True
    result['reference_correctness_qualified'] = result['correctness_qualified']
    result['correctness_qualified'] = result['correctness_qualified'] and result['pixel_visibility_qualified']
    if not query['edges']:
        require(source_projection_receipt(app.state(), drawn) == scope, 'zero-edge source projection changed across snapshots')
        require(result['pixels']['new_white_pixels'] == 0, 'zero-edge original region drew white pixels')
        result['white_pixel_scope'] = scope
    require(small.paint_identity(app.state()) == paint_before, 'predicate hover changed original painting or selector')
    if report.get('strict_raster_requested') and qualify and name in ('alt-low','alt-high'):
        result['strict_raster'] = strict_raster_case(app, recovered, output/(name+'-raster'), reference, report)
        require(small.paint_identity(app.state()) == paint_before, 'strict raster observation changed painting or live selector')
    return result


def stream(app, point, hz, modifier, output, name, signatures):
    rows = []; start = time.monotonic()
    try:
        return _stream(app, point, hz, modifier, output, name, signatures, rows, start)
    except Exception:
        write_json(output/(name+'-stream.json'), rows)
        raise


def stream_profile(app, rows, output, name):
    if not hasattr(app, 'directory'): return {}  # Unit fixture has no native process/log.
    profile = app.directory/'paint.profile.log'
    require(profile.is_file(), 'actual stream profile is missing')
    endpoint = app.op('page_hover', action='state', observation='activity')['activity']['observed_us']
    require(original.integer(endpoint, rows[-1]['event_us']+1), 'native stream endpoint missing')
    raw = profile.read_bytes()
    committed = raw.rfind(b'\n')+1
    attributed = attribute_frames(raw[:committed].decode('utf-8'), rows,
                                  native_pid=app.process.pid, stream_end_us=endpoint)
    require(attributed['attributed_frame_count'] > 0, 'actual stream profile has no associated frames')
    profile_path = output/(name+'-profile.json'); write_json(profile_path, attributed)
    return dict(profile_path=str(profile_path), profile_endpoint_us=endpoint, profile_reads_in_timing=False,
                uncommitted_profile_tail_bytes=len(raw)-committed,
                profile_window_scope='log times through post-timing state observation; not the five-second input window')


def _stream(app, point, hz, modifier, output, name, signatures, rows, start):
    for index in range(hz*5):
        delay = start+index/hz-time.monotonic()
        if delay > 0: time.sleep(delay)
        before = app.op('page_hover', action='state', observation='activity')['page_hover']
        event = small.send_wheel(app, point['x'], point['y'], 120 if index%2 == 0 else -120,
                                 control=modifier == 'control', alt=modifier == 'alt')
        small.stationary_input(event['activity'], point)
        clock = small.wheel_clocks(event['dispatch'])
        row = dict(clock, index=index, event=event, before=before, current=False, drawn_us=clock['event_us'], observations=[],
                   render_rpc_ms=[], state_rpc_ms=[])
        rows.append(row); deadline = start+(index+1)/hz
        def measured(name, **arguments):
            began = time.monotonic()
            reply = app.op(name, **arguments)
            row['render_rpc_ms' if name == 'render' else 'state_rpc_ms'].append((time.monotonic()-began)*1000.)
            return reply
        measured('render', observation='activity')
        while True:
            reply = measured('page_hover', action='state', observation='activity'); row['observations'].append(reply)
            state = reply['page_hover']; validate_transition(before, state, event)
            small.stationary_input(reply['activity'], point)
            if state.get('ready') and state.get('source_current') and all(state.get(k) == v for k,v in event['parameters'].items()):
                validate_ready(state)
                if signatures: small.qualified_query(state, signatures)
                receipts = [r for r in state.get('draw_receipts', []) if r.get('request') == state['request'] and
                    all(r.get(k) == state[k] for k in ('parameter_generation','angle_degrees','clip_ratio','clip_plane','clip_active',
                        'selected','edges','drawn_edges','seed_key','source_mesh_revision','source_commit_revision',
                        'borrowed_position_buffer','borrowed_index_buffer')) and r.get('contour_buffer') == state['gpu_outline_buffer'] and
                    original.integer(r.get('frame_serial'), 1) and r['frame_serial'] <= original.activity_frame(reply, app.process.pid) and
                    original.integer(r.get('drawn_us'), event['dispatch']['finished_us']) and
                    original.integer(r.get('draws'), 1) and r['draws'] <= state['draws']]
                if receipts:
                    draw = min(receipts, key=lambda receipt:receipt['drawn_us'])
                    row.update(current=True, drawn_us=draw['drawn_us'], draw=draw, query=state,
                               correctness_qualified=bool(signatures)); break
            if time.monotonic() >= deadline: break
            measured('render', observation='activity')
    delay = start+5-time.monotonic()
    if delay > 0: time.sleep(delay)
    elapsed = time.monotonic()-start; path = output/(name+'-stream.json'); write_json(path, rows)
    summary = small.grade_stream(rows, hz, 5., elapsed)
    summary.update(events_path=str(path), events=len(rows), requested_hz=hz, requested_seconds=5.,
        independently_qualified_pair=bool(signatures), qualified_query_signatures=signatures,
        all_events_numeric_ui_immediate=True, old_ready_republication_rejected=True,
        fixed_client_position=[point['x'],point['y']], snapshot_readbacks_in_timing=False, oracle_export_in_timing=False)
    # These reads occur after elapsed/grade_stream are frozen. Delayed GPU
    # samples are joined to their original render_count, never to the log row
    # that happens to publish them.
    summary.update(stream_profile(app, rows, output, name))
    return summary


def probe(app, point, parameters, output, name):
    result = outcome(app, point, parameters)
    if result['kind'] != 'ready': return result
    directory = output/(name+'-candidate')
    exported = app.op('page_hover', action='export', directory=str(directory), request=result['query']['request'],
                      observation='activity')['page_hover']
    members, boundaries = candidate_records(exported, result['query'], directory)
    result.update(exported=exported, candidate_digest=digest_records(members),
        candidate_boundary_digest=digest_records(boundaries),
        seed_inside_original_component=original.seed_in_reference(result['query']['seed_key'], app.original_members))
    return result


def candidate_pair(low, high):
    return low.get('kind') == high.get('kind') == 'ready' and low.get('seed_inside_original_component') is True and \
        high.get('seed_inside_original_component') is True and low['candidate_digest'] != high['candidate_digest']


def visibly_changing_pair(low, high):
    return low.get('pixel_visibility_qualified') is True and high.get('pixel_visibility_qualified') is True and \
        low['candidate_digest']['members_sha256'] != high['candidate_digest']['members_sha256']


def diagnostic_changing_pair(low, high):
    return all(row.get('pixels', {}).get('new_white_pixels', 0) >= 30 and
               (row.get('pixel_visibility_qualified') is True or row.get('visibility_failure_kind') == 'outside_seeded_material')
               for row in (low, high)) and low['candidate_digest']['members_sha256'] != high['candidate_digest']['members_sha256']


def visibility_precheck(app, point, target, output, name, paint_before, reference, report, modifier, record):
    def notch(rotation):
        event = small.send_wheel(app, point['x'], point['y'], rotation,
                                 control=modifier == 'control', alt=modifier == 'alt')
        small.stationary_input(event['activity'], point)
    notch(-120)
    low = semantic_case(app, point, target, output, name+'-low', paint_before, reference, report, qualify=False)
    notch(120)
    high = semantic_case(app, point, target, output, name+'-high', paint_before, reference, report, qualify=False)
    record['candidate_visibility_precheck'] = dict(low=low, high=high, oracle_requested=False,
        visibly_changing_pair=visibly_changing_pair(low, high), diagnostic_changing_pair=diagnostic_changing_pair(low, high),
        diagnostic_only=not visibly_changing_pair(low, high))
    return record['candidate_visibility_precheck']['diagnostic_changing_pair']


def find_control_pair(app, point, target, output, paint_before, reference, report):
    search = report['pair_search']['control']
    attempted = []
    # Start near the real default, rather than choosing the first subpixel leaf at zero degrees.
    for section, angles in enumerate((range(30,91), range(0,31))):
        if app.deadline-time.monotonic() < 220: break
        set_angle(app, point, angles.start)
        parameters = small.ui_parameters(app.op('state', observation='activity')['activity']['painter'])
        previous = probe(app, point, parameters, output, f'ctrl-scan-{section}-{angles.start}')
        search.append(previous); attempted.append(angles.start)
        for angle in angles[1:]:
            if app.deadline-time.monotonic() < 220: break
            event = small.send_wheel(app, point['x'], point['y'], 120, control=True)
            small.stationary_input(event['activity'], point)
            current = probe(app, point, event['parameters'], output, f'ctrl-scan-{section}-{angle}')
            search.append(current); attempted.append(angle)
            if candidate_pair(previous, current) and visibility_precheck(app, point, target, output,
                    f'ctrl-visible-{section}-{angle}', paint_before, reference, report, 'control', current):
                report['control_search_coverage'] = dict(attempted_angles=attempted, termination='diagnostic_changing_pair_found')
                return previous, current
            previous = current
    report['control_search_coverage'] = dict(attempted_angles=attempted, termination='owned_session_time_reserve'
        if app.deadline-time.monotonic() < 220 else 'full_range_exhausted')
    return None


def set_angle(app, point, angle):
    return small.set_edge_angle(app, point, angle, validator=validate_ready)


def adjust_clip(app, point, ratio):
    actual = small.ui_parameters(app.op('state', observation='activity')['activity']['painter'])
    for _ in range(101):
        if abs(actual['clip_ratio']-ratio) < 1e-6: return actual
        event = small.send_wheel(app, point['x'], point['y'], 120 if actual['clip_ratio'] < ratio else -120, alt=True)
        small.stationary_input(event['activity'], point); actual = event['parameters']
    raise RuntimeError('bounded real Alt setup did not converge')


def arm_engine(app, shaders, reuse, *, pipeline_costs=False, capture_vertices=False):
    armed = app.op('page_hover', action='arm', engine='cpu_page', predicates=True, reuse=reuse,
                   pipeline_diagnostics=pipeline_costs, capture_vertices=capture_vertices,
                   directory=str(shaders), observation='activity')['page_hover']
    require(armed.get('armed') is True and armed.get('predicates') is True and
            (armed.get('reuse_graph') is True if reuse else armed.get('reuse_graph', False) is False),
            'large predicate engine did not arm the explicitly requested cache mode')
    if pipeline_costs or capture_vertices:
        require(armed.get('pipeline_diagnostics') is pipeline_costs and armed.get('capture_vertices') is capture_vertices,
                'large predicate diagnostic instrumentation did not arm the requested flags')
    return armed


def validate_session_release(state, expected_reuse):
    if not expected_reuse: return
    closed = state.get('release', {}).get('cpu_session', {})
    require(isinstance(closed, dict) and closed.get('session_closed') is True and closed.get('session_valid') is True and
            type(closed.get('session_peak_bytes')) is int and 0 < closed['session_peak_bytes'] <= 128*1024*1024 and
            all(type(closed.get(key)) is int and closed[key] == 0 for key in
                ('session_live_bytes','session_live_leases','cache_bytes')),
            'cached GUI session did not release its worker scope and all leases')


def exercise(app, shaders, reference, members, output, report):
    app.original_members = members
    app.op('select_all'); app.op('view', direction='right', fit='selection')
    loaded = app.settled(paint=False, timeout=180)
    require(len(loaded['volumes']) == 1 and loaded['volumes'][0]['source_facets'] == FACETS and
            not loaded['volumes'][0]['annotation_empty'], 'original painted geometry differs')
    app.enter(); app.op('view', direction='front', fit='selection')
    arm_engine(app, shaders, report.get('reuse_graph_requested', False),
               pipeline_costs=report.get('pipeline_costs_requested', False),
               capture_vertices=report.get('gpu_evidence_requested', False))
    deadline = time.monotonic()+180
    while not app.state()['ui']['rects'].get('tool.fill', {}).get('enabled'):
        require(time.monotonic() < deadline, 'actual large fill tool never became ready')
        app.op('render'); time.sleep(.1)
    app.click('tool.fill'); app.click('fill.same_color')
    before = app.state(); paint_before = small.paint_identity(before)
    report['read_only_paint_baseline'] = paint_before
    target = before['scene_volumes'][0]['n1_target']
    _, image, depth = capture(app, output/'original-source')
    pixel = original.project_seed(app, members, image, depth, output)
    activity = app.op('state', observation='activity')['activity']
    x, y = original.to_client(pixel, activity, image)
    point = dict(pixel, x=x, y=y); report['seed_pixel'] = point
    profile = app.directory/'paint.profile.log'; profile_begin = profile.stat().st_size
    app.op('mouse', event='move', x=x, y=y, owned=True, observation='activity')
    checks = report['semantic_cases'] = {}
    baseline = checks['same_color'] = semantic_case(app, point, target, output, 'same-color', paint_before, reference, report)
    require(baseline['query']['selected'] == 137147 and baseline['query']['edges'] == 56345 and
            original.seed_in_reference(baseline['query']['seed_key'], members), 'original complete baseline counts/seed differ')
    baseline['pinned_original_comparison'] = original.check_export(baseline['exported'], baseline['query'],
                                                                  output/'same-color-candidate', reference)
    baseline['pinned_original_correctness_qualified'] = True
    report['source_setup'] = {key:baseline['query'][key] for key in
        ('source_prepare_ms','source_wait_ms','seed_ms','bootstrap_setup_ms','bootstrap_performed',
         'source_provenance','source_commit_revision','source_mesh_revision')}
    report['warm_targets_qualification'] = 'nonexclusive observed targets only; no performance qualification'
    pair_search = report['pair_search'] = dict(control=[], alt=[])
    # Candidate-only discovery cannot supply an answer to the independent selector.
    ctrl_pair = find_control_pair(app, point, target, output, paint_before, reference, report)
    performance = report['continuous_streams'] = {}
    if ctrl_pair:
        low_angle, high_angle = (row['actual_parameters']['angle_degrees'] for row in ctrl_pair)
        set_angle(app, point, int(low_angle))
        ctrl_low = checks['ctrl_low'] = semantic_case(app, point, target, output, 'ctrl-low', paint_before, reference, report)
        small.send_wheel(app, x, y, 120, control=True)
        ctrl_high = checks['ctrl_high'] = semantic_case(app, point, target, output, 'ctrl-high', paint_before, reference, report)
        ctrl_qualified = changing_pair(ctrl_low, ctrl_high)
        ctrl_reference_qualified = reference_changing_pair(ctrl_low, ctrl_high)
    else:
        low_angle, high_angle, ctrl_qualified = 30, 31, False
        ctrl_reference_qualified = False
        report['control_pair_incomplete'] = 'bounded scan found no adjacent differing original-component pair with >=30 actual white pixels in both states'
    report['control_pair_qualified'] = ctrl_qualified
    report['control_reference_pair_qualified'] = ctrl_reference_qualified
    for hz in (10,20):
        if app.deadline-time.monotonic() < 90:
            performance[f'ctrl_{hz}hz'] = dict(status='incomplete', error='owned600s session budget', events=0,
                requested_hz=hz, requested_seconds=5., cadence_target_met=False, warm_100ms_target_met=False); continue
        set_angle(app, point, int(low_angle))
        signatures = [small.query_signature(checks[name]['query']) for name in ('ctrl_low','ctrl_high')] if ctrl_reference_qualified else []
        performance[f'ctrl_{hz}hz'] = stream(app, point, hz, 'control', output, f'ctrl-{hz}hz', signatures)
    # Keep the actual front clipping plane while changing the view to find valid even-hit rays.
    set_angle(app, point, 90)
    small.hide_without_paint(app, output, 'before-iso', paint_before)
    app.op('view', direction='iso_front_right', fit='selection')
    _, iso_image, iso_depth = capture(app, output/'iso-source')
    iso_projection = output/'iso-projection'; iso_projection.mkdir()
    iso_pixel = original.project_seed(app, members, iso_image, iso_depth, iso_projection)
    iso_activity = app.op('state', observation='activity')['activity']
    ix, iy = original.to_client(iso_pixel, iso_activity, iso_image)
    iso_point = dict(iso_pixel, x=ix, y=iy); report['iso_seed_pixel'] = iso_point
    app.op('mouse', event='move', x=ix, y=iy, owned=True, observation='activity')
    params = small.ui_parameters(iso_activity['painter'])
    previous = probe(app, iso_point, params, output, 'alt-scan-0'); pair_search['alt'].append(previous)
    alt_pair = None
    for notch in range(1, MAX_CLIP_SEARCH_NOTCHES+1):
        if app.deadline-time.monotonic() < 220: break
        event = small.send_wheel(app, ix, iy, 120, alt=True); small.stationary_input(event['activity'], iso_point)
        current = probe(app, iso_point, event['parameters'], output, f'alt-scan-{notch}'); pair_search['alt'].append(current)
        if current['kind'] == 'inactive' and 'empty_hit' not in checks:
            checks['empty_hit'] = small.empty_hit_case(app, iso_point, event['parameters'], output/'alt-empty-hit', paint_before,
                validator=validate_ready, projection=source_projection_receipt)
        if candidate_pair(previous, current) and (previous['query']['clip_active'] or current['query']['clip_active']) and \
                visibility_precheck(app, iso_point, target, output, f'alt-visible-{notch}', paint_before, reference,
                                    report, 'alt', current):
            alt_pair = (previous, current); break
        previous = current
    attempted_notches = len(pair_search['alt'])-1
    report['alt_search_coverage'] = dict(max_notches=MAX_CLIP_SEARCH_NOTCHES, attempted_notches=attempted_notches,
        full_zero_to_one_attempted=attempted_notches == MAX_CLIP_SEARCH_NOTCHES,
        termination='changing_pair_found' if alt_pair else
                    'full_range_exhausted' if attempted_notches == MAX_CLIP_SEARCH_NOTCHES else 'owned_session_time_reserve',
        unattempted_notches=MAX_CLIP_SEARCH_NOTCHES-attempted_notches)
    if alt_pair:
        low_ratio, high_ratio = (row['actual_parameters']['clip_ratio'] for row in alt_pair)
        adjust_clip(app, iso_point, low_ratio); wait_ready(app)
        alt_low = checks['alt_low'] = semantic_case(app, iso_point, target, output, 'alt-low', paint_before, reference, report)
        small.send_wheel(app, ix, iy, 120, alt=True)
        alt_high = checks['alt_high'] = semantic_case(app, iso_point, target, output, 'alt-high', paint_before, reference, report)
        alt_qualified = changing_pair(alt_low, alt_high)
        alt_reference_qualified = reference_changing_pair(alt_low, alt_high)
    else:
        low_ratio, high_ratio, alt_qualified = 0., .01, False
        alt_reference_qualified = False
        report['alt_pair_incomplete'] = 'bounded scan found no adjacent active-plane differing original-component pair with >=30 actual white pixels in both states'
    report['alt_pair_qualified'] = alt_qualified
    report['alt_reference_pair_qualified'] = alt_reference_qualified
    for hz in (10,20):
        if app.deadline-time.monotonic() < 90:
            performance[f'alt_{hz}hz'] = dict(status='incomplete', error='owned600s session budget', events=0,
                requested_hz=hz, requested_seconds=5., cadence_target_met=False, warm_100ms_target_met=False); continue
        adjust_clip(app, iso_point, low_ratio)
        outcome(app, iso_point, small.ui_parameters(app.op('state', observation='activity')['activity']['painter']))
        signatures = [small.query_signature(checks[name]['query']) for name in ('alt_low','alt_high')] if alt_reference_qualified else []
        performance[f'alt_{hz}hz'] = stream(app, iso_point, hz, 'alt', output, f'alt-{hz}hz', signatures)
    empty_search = report['empty_hit_search'] = []
    parameters = small.ui_parameters(app.op('state', observation='activity')['activity']['painter'])
    for _ in range(101):
        if 'empty_hit' in checks or app.deadline-time.monotonic() < 90: break
        current = outcome(app, iso_point, parameters); empty_search.append(current)
        if current['kind'] == 'inactive':
            checks['empty_hit'] = small.empty_hit_case(app, iso_point, parameters, output/'final-empty-hit', paint_before,
                validator=validate_ready, projection=source_projection_receipt)
            break
        if parameters['clip_ratio'] >= 1.: break
        event = small.send_wheel(app, ix, iy, 120, alt=True); small.stationary_input(event['activity'], iso_point)
        parameters = event['parameters']
    if 'empty_hit' not in checks:
        report['incomplete_empty_hit'] = 'bounded stationary real Alt search did not observe an inactive hit within owned session time'
    # Restore the same front view, zero plane and complete durable original painting.
    small.slider(app, 'fill.clip', 0.)
    app.op('view', direction='front', fit='selection'); app.click('fill.same_color')
    app.op('mouse', event='move', x=x, y=y, owned=True, observation='activity')
    recovered = wait_ready(app)
    require(recovered['selected'] == 137147 and recovered['edges'] == 56345 and
            original.seed_in_reference(recovered['seed_key'], members), 'zero clipping did not recover complete original component')
    checks['zero_clip_recovery'] = dict(query=recovered)
    lifecycle = report['lifecycle'] = {}
    small.hide_without_paint(app, output, 'leave', paint_before)
    lifecycle['leave'] = assert_hidden(app, image, depth, output/'leave')
    app.op('mouse', event='move', x=x, y=y, owned=True, observation='activity')
    pending = app.op('page_hover', action='state', observation='activity')['page_hover']
    require(pending.get('state') == 'pending', 'supersession did not observe an actual pending large worker')
    canvas = app.op('state', observation='activity')['activity']['canvas']
    app.op('mouse', event='move', x=canvas['client_width']-2, y=canvas['client_height']-2, owned=True, observation='activity')
    superseded = lifecycle['superseded'] = assert_hidden(app, image, depth, output/'superseded')
    require(superseded['state']['request'] > pending['request'] and superseded['state']['cancelled'] > pending['cancelled'],
            'pending large result was not cancelled and superseded')
    app.op('mouse', event='move', x=x, y=y, owned=True, observation='activity'); wait_ready(app)
    app.click('tool.circle'); lifecycle['tool_change'] = assert_hidden(app, image, depth, output/'tool-change')
    unchanged_paint(before, app.state())
    require(small.paint_identity(app.state()) == paint_before, 'large diagnostic changed painting/live selector')
    with profile.open('rb') as stream_file:
        stream_file.seek(profile_begin)
        legacy = [line for line in stream_file.read().decode('utf-8', errors='replace').splitlines()
                  if 'phase=gpu_paint_hierarchy_legacy_selector_preflight' in line]
    require(not legacy, 'large predicate route entered legacy full CPU selector preflight')
    report['legacy_selector_preflight_calls'] = 0
    app.op('gizmo', target='none', observation='activity'); app.settled(paint=False, logical_closed=True, timeout=120)
    deadline = time.monotonic()+30
    while True:
        retirement = app.op('page_hover', action='collect_block_retirement', observation='activity')['page_hover']
        if retirement['block_retirement']['pending_batches'] == 0: break
        require(time.monotonic() < deadline, 'owned large contour retirement deadline'); time.sleep(.01)
    released = app.op('page_hover', action='state', observation='activity')['page_hover']
    require(released.get('armed') is False and all(released.get('release', {}).get(key) is True for key in
        ('owned_buffers_deleted','owned_programs_deleted','owned_vao_deleted')), 'owned large predicate resources survived close')
    validate_session_release(released, report.get('reuse_graph_requested', False))
    if report.get('strict_raster_requested'):
        reference_release = released.get('release', {}).get('reference_release', {})
        require(isinstance(reference_release, dict) and original.integer(reference_release.get('count'), 3) and
                all(reference_release.get(key) is True for key in ('buffers_deleted','programs_deleted','vaos_deleted')),
                'independent reference GL resources were not all observed deleted')
    if report.get('gpu_evidence_requested'):
        retirement=released.get('release',{}).get('probe_retirement',{})
        require(isinstance(retirement,dict) and retirement.get('valid') is True and
                retirement.get('admission_blocked') is False and
                type(retirement.get('pending_bytes')) is int and retirement['pending_bytes']==0 and
                type(retirement.get('pending_objects')) is int and retirement['pending_objects']==0,
                'GPU evidence retirement still owns deferred names or budget')
    report['release'] = dict(state=released, retirement=retirement)
    if report.get('strict_raster_requested'):
        report['strict_raster_complete'] = report.get('reference_draw_fault_tested') is True and all(
            checks.get(name, {}).get('strict_raster', {}).get('complete') is True for name in ('alt_low','alt_high'))
    if report.get('gpu_evidence_requested'):
        report['gpu_evidence_complete'] = all(checks.get(name, {}).get('strict_raster', {}).get('gpu_evidence_complete') is True
                                               for name in ('alt_low','alt_high'))
    raster_grade=dict(strict_raster_required=report.get('strict_raster_requested',False),
                      strict_raster_complete=report.get('strict_raster_complete',False))
    report.update(timing_targets(checks, performance, findings=report.get('findings', ()), **raster_grade))
    report['correctness_qualified'] = ctrl_qualified and alt_qualified and not report.get('findings') and \
        (not raster_grade['strict_raster_required'] or raster_grade['strict_raster_complete'])
    report['functional_passed'] = functional_evidence_complete(checks, performance, ctrl_qualified, alt_qualified,
                                                              findings=report.get('findings', ()), **raster_grade)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--application', type=Path, required=True)
    parser.add_argument('--project', type=Path, default=original.PROJECT)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--coexist-with-pid', type=int)
    parser.add_argument('--reuse-graph', action='store_true', help='explicit test-only owning regional graph session')
    parser.add_argument('--strict-raster', action='store_true', help='independent production-float raster on both active clip states')
    parser.add_argument('--pipeline-costs', action='store_true', help='default-off upload and worker/publication phase clocks')
    parser.add_argument('--gpu-evidence', action='store_true', help='actual instrumented draw vertex and sample-index observations')
    args = parser.parse_args(argv)
    if args.pipeline_costs and not args.reuse_graph:
        parser.error('--pipeline-costs requires --reuse-graph')
    if args.gpu_evidence and not (args.pipeline_costs and args.strict_raster and args.reuse_graph):
        parser.error('--gpu-evidence requires --pipeline-costs --strict-raster --reuse-graph')
    if args.coexist_with_pid is not None and not 0 < args.coexist_with_pid <= 0xffffffff:
        parser.error('--coexist-with-pid must be a positive explicit Windows PID')
    output, executable, project = args.output.resolve(), args.application.resolve(), args.project.resolve()
    require(output.is_relative_to(ROOT/'out') and output != ROOT/'out' and not output.exists(), 'fresh workspace output required')
    require(executable.is_file() and executable.with_name('CrealityPrint_Slicer.dll').is_file(), 'test-enabled application/DLL missing')
    require(project.is_file() and project.stat().st_size == 163589588 and sha256(project) == original.ASSET_SHA,
            'original painted3MF bytes differ')
    output.mkdir(parents=True); shaders = output/'shaders'; shaders.mkdir()
    shutil.copyfile(HERE/'resident_contour.vs', shaders/'resident_contour.vs')
    references = output/'reference'; references.mkdir()
    for name, digest in original.REFERENCE_HASHES.items():
        path = original.REFERENCE/name
        require(path.is_file() and sha256(path) == digest, 'independent original reference changed: '+name)
        shutil.copyfile(path, references/name)
    reference = dict(complete=True, members_path=str(references/'members.jsonl'), boundary_path=str(references/'boundary.jsonl'))
    members = original.read_reference(Path(reference['members_path']))
    sources = source_manifest(ROOT); inputs = {str(ROOT/name):digest for name,digest in sources.items()}
    inputs.update({str(path.resolve()):sha256(path) for path in
        [executable,project,*executable.parent.glob('*.dll'),*shaders.iterdir(),*references.iterdir()]})
    report = dict(schema=SCHEMA, status='failed', acceptance_complete=False, performance_qualified=False,
        gui_fps_tested=False, gui_tested=False, gpu_outline_tested=False, functional_passed=False,
        correctness_qualified=False, original_large_model_timing_qualified=False, started_utc=utc_now(), case={},
        scope='original8,461,756facet immutable Page predicates; bounded independent closed-region production selector',
        source_manifest_sha256=manifest_digest(sources), executable_sha256=sha256(executable), asset_sha256=original.ASSET_SHA,
        coexisting_gui_requested_pid=args.coexist_with_pid, coexisting_gui_frozen=None,
        reuse_graph_requested=args.reuse_graph, strict_raster_requested=args.strict_raster,
        pipeline_costs_requested=args.pipeline_costs, gpu_evidence_requested=args.gpu_evidence)
    report.update(diagnostic_qualification(args.coexist_with_pid is not None))
    app = None; coexistence = None
    try:
        if args.coexist_with_pid is not None:
            coexistence = read_process_metadata(args.coexist_with_pid); report['coexisting_gui_frozen'] = coexistence
            inputs[coexistence['executable']] = coexistence['executable_sha256']
        write_json(output/'execution-freeze.json', dict(source_files=sources, bindings=inputs, coexisting_gui=coexistence))
        with gpu_exclusive():
            report['external_instance_before_gui'] = verify_gui_policy(coexistence)
            try:
                app = OriginalPredicateApplication.__new__(OriginalPredicateApplication)
                app.__init__(executable, output/'app', report['case'])
                loaded = app.request('trigger_load_project2', dict(file=str(project), discard_preset_changes=True), timeout=180)
                require(loaded['payload']['status'] == 'loaded', 'actual original3MF import failed')
                expected_token = EXPECTED_REUSE.set(args.reuse_graph)
                pipeline_token = EXPECTED_PIPELINE.set((args.pipeline_costs,args.gpu_evidence))
                try: exercise(app, shaders, reference, members, output, report)
                finally:
                    EXPECTED_REUSE.reset(expected_token)
                    EXPECTED_PIPELINE.reset(pipeline_token)
                if coexistence is not None:
                    report['external_instance_after_gui_work'] = read_process_metadata(coexistence['pid'])
                    require(report['external_instance_after_gui_work'] == coexistence, 'authorized external PID identity changed')
                report.update(status=('passed_stage_only' if report['targets_met'] else 'functional_passed_targets_missed')
                    if report['functional_passed'] else 'incomplete_reference_or_visibility', gui_tested=True, gpu_outline_tested=True)
            finally:
                if app is not None: app.close()
            report['external_instance_after_gui_close'] = verify_gui_policy(coexistence)
        safety = report['case']['process_safety']
        require(safety.get('samples', 0) > 0 and not any(safety.get(key) for key in
            ('memory_guard_failure','query_errors','sampler_errors')), 'owned process memory safety evidence failed')
        require(report['case'].get('exit_code') == 0 and not report['case'].get('cleanup_error'), 'owned GUI did not close naturally')
        if args.pipeline_costs:
            rows=collect_protocol(app.directory/'protocol.jsonl',expected_capture=args.gpu_evidence)
            analysis=summarize_pipeline(rows)
            analysis.update(records=rows,source_manifest_sha256=report['source_manifest_sha256'],
                            asset_sha256=report['asset_sha256'],painting_identity=report.get('read_only_paint_baseline'),
                            observer_effects='CPU clocks and JSON observations may change scheduling; use off/on controls')
            analysis_path=output/'pipeline-analysis.json';write_json(analysis_path,analysis)
            report.update(pipeline_evidence_complete=True,pipeline_analysis_path=str(analysis_path))
    except Exception as error:
        report.update(status='failed', error=str(error))
        revoke_qualification(report)
        if hasattr(error, 'observation'): report['gui_policy_failure'] = error.observation
    finally:
        try:
            report['external_instance_final'] = verify_gui_policy(coexistence)
            report['inputs_unchanged'] = all(Path(path).is_file() and sha256(Path(path)) == digest for path,digest in inputs.items())
            report['source_manifest_unchanged'] = source_manifest(ROOT) == sources
            if not report['inputs_unchanged'] or not report['source_manifest_unchanged']:
                report.update(status='failed', error='large diagnostic inputs changed during execution')
                revoke_qualification(report)
            report['artifact_hashes'] = {str(path):sha256(path) for path in output.rglob('*') if path.is_file() and
                not path.is_symlink() and 'data' not in path.relative_to(output).parts and path.name != 'report.json'}
        except Exception as error:
            report.update(status='failed', input_error=str(error))
            revoke_qualification(report)
            if hasattr(error, 'observation'): report['gui_policy_failure'] = error.observation
        report['finished_utc'] = utc_now(); write_json(output/'report.json', report)
    print(json.dumps(dict(status=report['status'], error=report.get('error'), report=str(output/'report.json'))))
    return 0 if report['status'] == 'passed_stage_only' else 1


if __name__ == '__main__': raise SystemExit(main())
