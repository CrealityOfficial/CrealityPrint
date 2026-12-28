"""Owned real-application single-Page CPU selection and visible contour diagnostic."""
from __future__ import annotations

import argparse
from array import array
import json
import math
from pathlib import Path
import shutil
import sys
import time

from gui_assertions import capture, visible_contour, unchanged_paint, hover_state, assert_hidden
from production_gui import HoverApplication, ASSET_SHA
from gate_support import (gpu_exclusive, manifest_digest,
                          sha256, source_manifest, utc_now, write_json)
from gui_gate import Application, require

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
sys.path.insert(0, str(HERE/'hierarchy'))
from run_native_component import (GuiPolicyError, compare_records, diagnostic_qualification,
                                  read_process_metadata, verify_gui_policy)

SCHEMA = 'gpu_fill_cpu_page_gui_v1'
PROJECT = Path('D:/tmp2/test-gpu-paint-3mf/test-840M-model-large-area-paint-new-save-8.3mf')
REFERENCE = ROOT/'out/cpu-sparse-original-final-02/reference'
REFERENCE_HASHES = {
    'members.jsonl': 'c41141468347eaa4f019c528a83a77a607b602481d4d9f5787e8dc6bb094d37f',
    'boundary.jsonl': '27ffe7424ff208ebb02cf9cc4caaf9a062d39ab439fb8666a919271d282b075c'}
TIMINGS = ('cpu_selection_ms', 'source_prepare_ms', 'seed_ms', 'source_wait_ms', 'bootstrap_setup_ms',
           'contour_upload_ms', 'request_to_ready_ms', 'request_to_first_draw_ms')


class CpuPageApplication(HoverApplication):
    def op(self, name, **arguments):
        # The explicit engine has its own options; do not inherit legacy GPU knobs.
        return Application.op(self, name, **arguments)


def integer(value, minimum=0):
    return type(value) is int and value >= minimum


def seed_in_reference(seed, members):
    require(isinstance(seed, (list, tuple)) and len(seed) == 4 and
            all(integer(word) and word <= 0xffffffff for word in seed) and seed[3] <= 31,
            'invalid actual seed key')
    path = seed[1] | (seed[2] << 32)
    require(path < (1 << (2*seed[3])) if seed[3] else path == 0, 'seed path exceeds level')
    for ancestor_path, level in members.get(seed[0], ()):
        if level <= seed[3] and path & ((1 << (2*level))-1) == ancestor_path:
            return True
    return False


def read_reference(path):
    members = {}
    count = 0
    with path.open('r', encoding='ascii') as stream:
        for line in stream:
            key = json.loads(line)
            require(len(key) == 4 and all(integer(word) for word in key), 'invalid fixed oracle key')
            members.setdefault(key[0], []).append((key[1] | (key[2] << 32), key[3]))
            count += 1
    require(count == 137147 and len(members) == 53858, 'fixed complete oracle inventory differs')
    return members


def sampled_roots(members):
    roots = sorted(members)
    require(roots, 'empty independent seed source')
    stride = max(1, math.ceil(len(roots)/1023))
    return sorted(set([1141818] + roots[::stride]))[:1024]


def choose_projected_seed(points, image, depth):
    """Choose a visible independent oracle centroid before any Page query."""
    width, height = image.size
    z = array('f'); z.frombytes(depth)
    require(len(z) == width*height, 'actual depth dimensions differ')
    pixels = image.convert('RGB').load()
    candidates = []
    for point in points:
        require(isinstance(point, dict) and integer(point.get('root')) and
                all(type(point.get(key)) in (int, float) and math.isfinite(point[key])
                    for key in ('x', 'y', 'depth')), 'invalid projected source point')
        x, y = round(point['x']), round(point['y'])
        if not (max(600, width//3) <= x < width-20 and 75 <= y < height-70):
            continue
        if not 0 <= point['depth'] < .999999:
            continue
        actual = z[(height-1-y)*width+x]
        if not math.isfinite(actual) or abs(actual-point['depth']) > 0.00005:
            continue
        interior = True
        for dy in (-1, 0, 1):
            for dx in (-1, 0, 1):
                r, g, b = pixels[x+dx, y+dy]
                interior &= r > 20 and r > g*1.2 and g > b*1.3
        if interior:
            candidates.append((point['root'], y, x, point))
    require(candidates, 'no independently projected visible orange oracle seed')
    _, y, x, point = min(candidates, key=lambda row: row[:3])
    return dict(x=x, y=y, root=point['root'], projected_depth=point['depth'])


def validate_ready(state):
    require(isinstance(state, dict) and state.get('engine') == 'cpu_page' and
            state.get('armed') is True and state.get('ready') is True and state.get('state') == 'ready',
            'CPU Page GUI result is incomplete')
    require(integer(state.get('request'), 1) and state.get('current_request') == state['request'] and
            type(state.get('current_request')) is int and state.get('source_current') is True,
            'CPU Page GUI result is stale')
    require(integer(state.get('selected'), 1) and state.get('processed') == state['selected'] and
            integer(state.get('edges'), 1) and state.get('drawn_edges') == state['edges'] and
            type(state.get('drawn_edges')) is int and integer(state.get('draws'), 1) and
            state.get('gpu_errors') == 0 and type(state.get('gpu_errors')) is int,
            'CPU Page GUI did not draw a complete successful result')
    require(state.get('seed_state') == 4 and type(state.get('seed_state')) is int and
            state.get('unsupported_clip') is False, 'GUI seed/material/clip scope differs')
    for key in ('borrowed_position_buffer', 'borrowed_index_buffer', 'gpu_outline_buffer'):
        require(integer(state.get(key), 1), 'GUI result has no production GL resource: '+key)
    for key in ('page_archive_borrowed', 'shared_topology'):
        require(state.get(key) is True, 'GUI result did not borrow production resource: '+key)
    for key in TIMINGS:
        require(type(state.get(key)) in (int, float) and math.isfinite(state[key]) and state[key] >= 0,
                'invalid GUI timing: '+key)
    require(state['cpu_selection_ms'] > 0 and state['request_to_first_draw_ms'] >= state['request_to_ready_ms'],
            'GUI timing order differs')
    for key in ('host_peak_bytes', 'source_content_peak_bytes', 'configured_source_content_bytes'):
        require(integer(state.get(key)), 'invalid GUI memory counter: '+key)
    require(state['host_peak_bytes'] <= 128*1024*1024 and
            state['source_content_peak_bytes'] <= state['configured_source_content_bytes'] <= 16*1024*1024,
            'GUI query exceeded unchanged memory limits')
    require(not state.get('error'), 'ready GUI result retained an error')
    return state


def validate_painter_presentation(observed, expected_target, native_pid):
    """Check the existing Painter SwapBuffers receipt, without granting N1 qualification."""
    require(isinstance(observed, dict) and observed.get('schema') == 'n1_scalar_frame_v2',
            'actual Painter presentation receipt is missing')
    frame = observed.get('frame', {})
    numbers = {}
    for key in ('before_frame_serial', 'body_frame_serial', 'pre_swap_frame_serial', 'after_frame_serial',
                'swap_frame_serial', 'before_present_count', 'after_present_count',
                'before_presented_frame_serial', 'after_presented_frame_serial'):
        value = frame.get(key)
        require(type(value) is str and len(value) == 16 and all(c in '0123456789abcdef' for c in value),
                'invalid actual Painter frame counter: '+key)
        numbers[key] = int(value, 16)
    actual = numbers['body_frame_serial']
    require(frame.get('scope') == 'painter_swap_only' and actual > 0 and
            numbers['before_frame_serial']+1 == actual and all(numbers[key] == actual for key in
            ('pre_swap_frame_serial', 'after_frame_serial', 'swap_frame_serial')) and
            frame.get('swap_attempted') is True and frame.get('swap_succeeded') is True and
            frame.get('scene_frame_active') is False and frame.get('native_success_conjunction') is True and
            numbers['before_present_count'] == numbers['after_present_count'] and
            numbers['before_presented_frame_serial'] == numbers['after_presented_frame_serial'],
            'Painter body/pre-swap/actual swap differ or Scene counters were substituted')
    body = observed.get('body', {})
    require(body.get('consumer') == 'painter' and type(body.get('occurrences')) is int and body['occurrences'] == 1 and
            body.get('pending') is False and body.get('wireframe') is False,
            'Painter swap has a foreign, duplicate, pending or wireframe body')
    binding = observed.get('binding', {})
    require(binding.get('consumer') == 'painter' and integer(binding.get('native_pid'), 1) and
            binding['native_pid'] == native_pid and binding.get('target') == expected_target,
            'Painter presentation belongs to another consumer, process or target')
    claims = observed.get('claims', {})
    require(claims.get('scalar_only') is True and claims.get('images_allocated') is False and
            all(claims.get(key) is False for key in ('N1_verified', 'I1_verified', 'scale_verified', 'acceptance_complete')),
            'Painter presentation scalar changed its qualification scope')
    # Keep unavailable producer qualification and all native claims intact.
    return observed


class DrawReceiptWindowMiss(RuntimeError):
    pass


def activity_frame(reply, native_pid):
    activity = reply.get('activity', {})
    require(activity.get('schema') == 'gpu_paint_input_activity_v1' and
            integer(activity.get('native_pid'), 1) and activity['native_pid'] == native_pid and
            integer(activity.get('scene', {}).get('frame_serial')),
            'ROI witness lacks the actual process/global-frame observation')
    return activity['scene']['frame_serial']


def validate_roi_painter_witness(before_reply, snapshot_reply, after_reply, expected_target, native_pid, initial):
    observed = snapshot_reply.get('snapshot', {}).get('n1_observation', {})
    validate_painter_presentation(observed, expected_target, native_pid)
    before = validate_ready(before_reply.get('page_hover'))
    after = validate_ready(after_reply.get('page_hover'))
    validate_ready(initial)
    identity = ('request', 'current_request', 'seed_key', 'physical_seed', 'seed_state',
                'selected', 'processed', 'edges', 'drawn_edges', 'source_commit_revision',
                'source_mesh_revision', 'source_provenance', 'borrowed_position_buffer',
                'borrowed_index_buffer', 'gpu_outline_buffer', 'page_archive_borrowed', 'shared_topology')
    require(all(key in initial and key in before and key in after and
                initial[key] == before[key] == after[key] for key in identity),
            'ROI request, source, seed or complete cardinality changed across Painter swap')
    require(before['selected'] == 137147 and before['edges'] == 56345,
            'Painter swap witness has a partial fixed ROI')
    b_frame, s_frame, a_frame = (activity_frame(reply, native_pid) for reply in
                                (before_reply, snapshot_reply, after_reply))
    native_before = int(observed['frame']['before_frame_serial'], 16)
    native_swap = int(observed['frame']['swap_frame_serial'], 16)
    require(b_frame <= native_before and s_frame >= native_swap and a_frame >= s_frame,
            'ROI witness frame observations are stale or out of order')
    require(after['draws'] > before['draws'], 'ROI did not draw across actual Painter swap')
    rows = after.get('draw_receipts')
    require(isinstance(rows, list) and 1 <= len(rows) <= 8,
            'ROI witness lacks the bounded native draw receipt ring')
    expected = {key: after[key] for key in ('request', 'source_mesh_revision', 'source_commit_revision',
                'borrowed_position_buffer', 'borrowed_index_buffer', 'seed_key', 'selected', 'edges', 'drawn_edges')}
    expected['contour_buffer'] = after['gpu_outline_buffer']
    numeric = ('frame_serial', 'request', 'draws', 'contour_buffer', 'source_mesh_revision',
               'source_commit_revision', 'borrowed_position_buffer', 'borrowed_index_buffer',
               'selected', 'edges', 'drawn_edges')
    for row in rows:
        require(isinstance(row, dict) and all(integer(row.get(key)) for key in numeric) and
                1 <= row['frame_serial'] <= a_frame and 1 <= row['draws'] <= after['draws'] and
                isinstance(row.get('seed_key'), list) and len(row['seed_key']) == 4 and
                all(integer(word) and word <= 0xffffffff for word in row['seed_key']),
                'malformed or future native ROI draw receipt')
    exact = [row for row in rows if row['frame_serial'] == native_swap]
    if not exact and len(rows) == 8 and all(row['frame_serial'] > native_swap and
            all(row.get(key) == value for key, value in expected.items()) for row in rows):
        raise DrawReceiptWindowMiss('the fixed8-entry draw ring advanced beyond the actual swap frame')
    require(len(exact) == 1, 'ROI swap needs exactly one native draw receipt for its frame')
    row = exact[0]
    require(all(row.get(key) == value for key, value in expected.items()) and
            before['draws'] < row['draws'] <= after['draws'],
            'exact swap draw receipt has a stale request, source, seed, contour, cardinality or ordinal')
    return observed, after


def observe_roi_painter_swap(app, expected_target, initial, attempts):
    # Retry only a bounded ring-window miss, never a new ROI query or a failed semantic check.
    for index in range(3):
        row = dict(attempt=index+1); attempts.append(row)
        row['before'] = app.op('page_hover', action='state', observation='activity')
        row['snapshot'] = app.op('snapshot', n1_observation=True, n1_consumer='painter',
                                 expected_target=expected_target, observation='activity')
        row['after'] = app.op('page_hover', action='state', observation='activity')
        try:
            observed, after = validate_roi_painter_witness(row['before'], row['snapshot'], row['after'],
                                                          expected_target, app.process.pid, initial)
            row['exact_roi_swap_witness'] = True
            return observed, after
        except DrawReceiptWindowMiss as error:
            row.update(exact_roi_swap_witness=False, error=str(error))
            if index == 2:
                raise RuntimeError('three bounded Painter observations missed the exact draw receipt window') from error
        except Exception as error:
            row.update(exact_roi_swap_witness=False, error=str(error)); raise


def wait_ready(app, timeout=35):
    deadline = time.monotonic()+timeout
    while time.monotonic() < deadline:
        app.op('render', observation='activity')
        state = hover_state(app)
        require(state.get('armed') and state.get('state') != 'rejected',
                'CPU Page GUI hover rejected: '+str(state))
        if state.get('ready') and state.get('draws', 0) > 0:
            return state
        time.sleep(.01)
    raise RuntimeError('CPU Page GUI finite query deadline exceeded')


def check_export(exported, query, directory, reference):
    require(exported.get('complete') is True and exported.get('request') == query['request'] and
            exported.get('material') == 4 and exported.get('seed_key') == query['seed_key'] and
            exported.get('gpu_payload_audited') is True,
            'export lacks exact current query or complete GPU payload audit')
    require(exported.get('member_count') == query['selected'] and
            exported.get('boundary_count') == query['edges'] and
            exported.get('contour_gpu_bytes') == query['edges']*32 <= 32*1024*1024,
            'export/drawn contour cardinality differs')
    result = compare_records(exported, reference, directory)
    require(result == dict(all_records_equal=True, member_count=137147, normalized_boundary_count=47870),
            'complete GUI result differs from fixed oracle')
    return result


def project_seed(app, members, image, depth, output):
    roots = sampled_roots(members)
    points = []
    # Native legacy socket requests are bounded to1800 bytes.
    for begin in range(0, len(roots), 128):
        batch = roots[begin:begin+128]
        value = app.op('page_hover', action='project_roots', roots=batch,
                       observation='activity')['page_hover']
        require(value.get('source_current') is True and isinstance(value.get('points'), list),
                'pure projection has no current GUI source')
        require(all(point.get('root') in batch for point in value['points']),
                'projection returned an unrequested source root')
        points.extend(value['points'])
    write_json(output/'projected-oracle-points.json', points)
    return choose_projected_seed(points, image, depth)


def to_client(pixel, activity, image):
    canvas = activity['canvas']; width, height = image.size
    require(canvas['render_width'] == width and canvas['render_height'] == height,
            'snapshot and mouse coordinate spaces differ')
    return (min(canvas['client_width']-1, round(pixel['x']*canvas['client_width']/width)),
            min(canvas['client_height']-1, round(pixel['y']*canvas['client_height']/height)))


def check_clip_zero_recovery(app, x, y, image, depth, prefix, members):
    app.op('mouse', event='move', x=x, y=y, observation='activity')
    recovered = validate_ready(wait_ready(app))
    require(recovered['selected'] == 137147 and recovered['edges'] == 56345 and
            seed_in_reference(recovered['seed_key'], members),
            'zero clipping did not recover the original complete ROI')
    shot, recovered_image, recovered_depth = capture(app, prefix)
    pixels = visible_contour(image, recovered_image, depth, recovered_depth, 'orange')
    return dict(query=recovered, snapshot=shot, pixels=pixels)


def exercise(app, shaders, reference, members, output, report):
    app.op('select_all'); app.op('view', direction='right', fit='selection')
    settled = app.settled(paint=False, timeout=180)
    require(len(settled['volumes']) == 1 and settled['volumes'][0]['source_facets'] == 8461756 and
            not settled['volumes'][0]['annotation_empty'], 'original painted geometry differs')
    app.enter(); app.op('view', direction='front', fit='selection')
    armed = app.op('page_hover', action='arm', engine='cpu_page', directory=str(shaders))['page_hover']
    require(armed.get('armed') and armed.get('engine') == 'cpu_page', 'CPU Page test engine did not arm')
    deadline = time.monotonic()+180
    while not app.state()['ui']['rects'].get('tool.fill', {}).get('enabled'):
        require(time.monotonic() < deadline, 'actual fill tool did not become ready')
        app.op('render'); time.sleep(.1)
    app.click('tool.fill'); app.click('fill.same_color')
    before = app.state(); write_json(output/'before.json', before)
    before_shot, image, depth = capture(app, output/'before')
    pixel = project_seed(app, members, image, depth, output)
    activity = app.op('state', observation='activity')['activity']
    x, y = to_client(pixel, activity, image)
    report['seed_pixel'] = dict(pixel, client_x=x, client_y=y)
    profile = app.directory/'paint.profile.log'; profile_begin = profile.stat().st_size
    started = time.monotonic()
    app.op('mouse', event='move', x=x, y=y, observation='activity')
    query = validate_ready(wait_ready(app))
    require(seed_in_reference(query['seed_key'], members), 'actual raycast leaf is outside independent oracle')
    report['query'] = query
    expected_target = before['scene_volumes'][0]['n1_target']
    attempts = report['presentation_attempts'] = []
    presented, drawn = observe_roi_painter_swap(app, expected_target, query, attempts)
    present_ms = (time.monotonic()-started)*1000
    query = drawn
    report['query'] = query
    report['timing'] = dict(mouse_to_present_observation_ms=present_ms,
        native_request_to_first_draw_ms=query['request_to_first_draw_ms'],
        snapshot_readback_included=False, oracle_export_included=False,
        within_3s_observed=None if report.get('nonexclusive_diagnostic') else present_ms <= 3000,
        timing_qualification='shared_gpu_diagnostic_only' if report.get('nonexclusive_diagnostic')
                             else 'exclusive_single_observation', gui_fps_tested=False)
    after_shot, after_image, after_depth = capture(app, output/'after')
    report['pixels'] = visible_contour(image, after_image, depth, after_depth, 'orange')
    report['frames'] = dict(before=before_shot, after=after_shot,
                           presentation_scope='painter_swap_only', presentation_receipt=presented)
    unchanged_paint(before, app.state())
    directory = output/'exports'
    exported = app.op('page_hover', action='export', directory=str(directory),
                      request=query['request'], observation='activity')['page_hover']
    report['record_comparison'] = check_export(exported, query, directory, reference)
    report['export'] = exported
    with profile.open('rb') as stream:
        stream.seek(profile_begin)
        legacy = [line for line in stream.read().decode('utf-8', errors='replace').splitlines()
                  if 'phase=gpu_paint_hierarchy_legacy_selector_preflight' in line]
    require(not legacy, 'hover entered the legacy CPU selector preflight')
    report['legacy_selector_preflight_calls'] = 0
    checks = report['lifecycle'] = {}
    width, height = activity['canvas']['client_width'], activity['canvas']['client_height']
    app.op('mouse', event='move', x=width-2, y=height-2, observation='activity')
    checks['leave'] = assert_hidden(app, image, depth, output/'leave')
    app.op('mouse', event='move', x=x, y=y, observation='activity')
    pending = hover_state(app)
    require(pending.get('state') == 'pending', 'cancellation did not observe an actual pending worker')
    app.op('mouse', event='move', x=width-2, y=height-2, observation='activity')
    checks['superseded'] = assert_hidden(app, image, depth, output/'superseded')
    require(checks['superseded']['state']['request'] > pending['request'], 'supersession request did not advance')
    app.op('mouse', event='move', x=x, y=y, observation='activity'); wait_ready(app)
    app.click('tool.circle')
    checks['tool_change'] = assert_hidden(app, image, depth, output/'tool-circle')
    app.click('tool.fill'); app.click('fill.same_color')
    app.op('mouse', event='move', x=width-2, y=height-2, observation='activity')
    for event in ('move', 'left_down', 'left_up'):
        app.op('ui', id='fill.clip', event=event, x_fraction=.5, observation='activity')
        app.op('render', observation='activity')
    require(app.state()['ui']['rects']['fill.clip']['selected'], 'real clipping slider stayed inactive')
    clip_shot, clip_image, clip_depth = capture(app, output/'clip-before')
    require(clip_depth != depth, 'clipping did not change real model depth')
    app.op('mouse', event='move', x=x, y=y, observation='activity'); app.op('render', observation='activity')
    checks['active_clip_hidden'] = assert_hidden(app, clip_image, clip_depth, output/'clip-after')
    checks['active_clip_snapshot'] = clip_shot
    for event in ('move', 'left_down', 'left_up'):
        app.op('ui', id='fill.clip', event=event, x_fraction=0., observation='activity')
        app.op('render', observation='activity')
    require(not app.state()['ui']['rects']['fill.clip']['selected'], 'real clipping slider did not return to zero')
    app.op('mouse', event='move', x=width-2, y=height-2, observation='activity')
    checks['clip_return'] = assert_hidden(app, image, depth, output/'clip-return')
    unchanged_paint(before, app.state())
    checks['clip_zero_recovery'] = check_clip_zero_recovery(app, x, y, image, depth,
                                                           output/'clip-zero-recovered', members)
    unchanged_paint(before, app.state())
    from history_case import exercise as history_exercise
    checks['history'] = history_exercise(app, x, y, 4, 2)
    restored = app.state()
    require([(v['volume_id'], v['paint_annotations'], v['annotation_token']) for v in restored['volumes']] ==
            [(v['volume_id'], v['paint_annotations'], v['annotation_token']) for v in before['volumes']],
            'real history did not restore original durable painting')
    require(all(selector['paint_state_deferred'] and selector['source_geometry_deferred'] and
                selector['fill_host_bytes'] == 0 for selector in restored['painter']['selectors']),
            'real history materialized a legacy CPU selector')
    app.op('mouse', event='move', x=x, y=y, observation='activity')
    app.op('gizmo', target='none', observation='activity')
    app.settled(paint=False, logical_closed=True, timeout=120)
    released = hover_state(app)
    require(released.get('armed') is False, 'gizmo close retained the CPU Page experiment')
    deadline = time.monotonic()+30
    while True:
        retirement = app.op('page_hover', action='collect_block_retirement', observation='activity')['page_hover']
        if retirement['block_retirement']['pending_batches'] == 0:
            break
        require(time.monotonic() < deadline, 'owned contour GPU retirement did not finish')
        time.sleep(.01)
    released = hover_state(app)
    receipt = released.get('release', {})
    require(all(receipt.get(key) is True for key in
                ('owned_buffers_deleted', 'owned_programs_deleted', 'owned_vao_deleted')),
            'owned contour resources survived gizmo close and completed retirement')
    checks['gizmo_close'] = dict(release=released, retirement=retirement)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--application', type=Path, required=True)
    parser.add_argument('--project', type=Path, default=PROJECT)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--coexist-with-pid', type=int,
                        help='nonexclusive diagnostic beside the explicitly authorized frozen other-project instance')
    args = parser.parse_args(argv)
    if args.coexist_with_pid is not None and not 0 < args.coexist_with_pid <= 0xffffffff:
        parser.error('--coexist-with-pid must be a positive explicit Windows PID')
    output = args.output.resolve(); executable = args.application.resolve(); project = args.project.resolve()
    require(output.is_relative_to(ROOT/'out') and output != ROOT/'out' and not output.exists(),
            'GUI output must be a fresh directory within workspace out')
    require(executable.is_file() and executable.with_name('CrealityPrint_Slicer.dll').is_file(),
            'build the application and test-enabled DLL first')
    require(project.is_file() and project.stat().st_size == 163589588 and sha256(project) == ASSET_SHA,
            'original painted 3MF bytes differ')
    output.mkdir(parents=True); shaders = output/'shaders'; shaders.mkdir()
    shutil.copyfile(HERE/'resident_contour.vs', shaders/'resident_contour.vs')
    references = output/'reference'; references.mkdir()
    for name, digest in REFERENCE_HASHES.items():
        original = REFERENCE/name
        require(original.is_file() and sha256(original) == digest, 'independent reference changed: '+name)
        shutil.copyfile(original, references/name)
    reference = dict(complete=True, members_path=str(references/'members.jsonl'),
                     boundary_path=str(references/'boundary.jsonl'))
    members = read_reference(Path(reference['members_path']))
    sources = source_manifest(ROOT)
    inputs = {str(ROOT/name): digest for name, digest in sources.items()}
    paths = [executable, project, *executable.parent.glob('*.dll'), *shaders.iterdir(), *references.iterdir()]
    inputs.update({str(path.resolve()): sha256(path) for path in paths})
    report = dict(schema=SCHEMA, status='failed', acceptance_complete=False,
        performance_qualified=False, gui_fps_tested=False, gui_tested=False, gpu_outline_tested=False,
        started_utc=utc_now(), source_manifest_sha256=manifest_digest(sources),
        executable_sha256=sha256(executable), asset_sha256=ASSET_SHA,
        scope='same_color/no_clip; unsupported clip hides the previous contour', case={},
        coexisting_gui_requested_pid=args.coexist_with_pid, coexisting_gui_frozen=None)
    report.update(diagnostic_qualification(args.coexist_with_pid is not None))
    app = None
    coexistence = None
    try:
        if args.coexist_with_pid is not None:
            coexistence = read_process_metadata(args.coexist_with_pid)
            report['coexisting_gui_frozen'] = coexistence
            inputs[coexistence['executable']] = coexistence['executable_sha256']
        write_json(output/'execution-freeze.json', dict(source_files=sources, bindings=inputs,
                                                       coexisting_gui=coexistence))
        with gpu_exclusive():
            report['external_instance_before_gui'] = verify_gui_policy(coexistence)
            try:
                app = CpuPageApplication.__new__(CpuPageApplication)
                app.__init__(executable, output/'app', report['case'])
                loaded = app.request('trigger_load_project2', dict(file=str(project), discard_preset_changes=True), timeout=180)
                require(loaded['payload']['status'] == 'loaded', 'actual 3MF import failed')
                exercise(app, shaders, reference, members, output, report)
                if coexistence is not None:
                    # The shared policy helper expects only external GUIs, so
                    # while our owned GUI is alive check the frozen identity directly.
                    report['external_instance_after_gui_work'] = read_process_metadata(coexistence['pid'])
                    require(report['external_instance_after_gui_work'] == coexistence,
                            'authorized external process changed identity or PID was reused')
                report.update(status='passed_stage_only', gui_tested=True, gpu_outline_tested=True)
            finally:
                if app is not None:
                    app.close()
            report['external_instance_after_gui_close'] = verify_gui_policy(coexistence)
        safety = report['case']['process_safety']
        require(safety.get('samples', 0) > 0 and not any(safety.get(key) for key in
            ('memory_guard_failure', 'query_errors', 'sampler_errors')), 'owned process memory safety evidence failed')
        require(report['case'].get('exit_code') == 0 and not report['case'].get('cleanup_error'),
                'owned GUI did not close naturally')
    except Exception as error:
        report.update(status='failed', error=str(error))
        if isinstance(error, GuiPolicyError): report['gui_policy_failure'] = error.observation
    finally:
        try:
            report['external_instance_final'] = verify_gui_policy(coexistence)
            report['inputs_unchanged'] = all(Path(path).is_file() and sha256(Path(path)) == digest
                                             for path, digest in inputs.items())
            report['source_manifest_unchanged'] = source_manifest(ROOT) == sources
            if not report['inputs_unchanged'] or not report['source_manifest_unchanged']:
                report.update(status='failed', error='GUI diagnostic inputs changed during execution')
            report['artifact_hashes'] = {str(path): sha256(path) for path in output.rglob('*')
                if path.is_file() and not path.is_symlink() and 'data' not in path.relative_to(output).parts and path.name != 'report.json'}
        except Exception as error:
            report.update(status='failed', input_error=str(error))
            if isinstance(error, GuiPolicyError): report['gui_policy_failure'] = error.observation
        report['finished_utc'] = utc_now(); write_json(output/'report.json', report)
    print(json.dumps(dict(status=report['status'], error=report.get('error'), report=str(output/'report.json'))))
    return 0 if report['status'] == 'passed_stage_only' else 1


if __name__ == '__main__':
    raise SystemExit(main())
