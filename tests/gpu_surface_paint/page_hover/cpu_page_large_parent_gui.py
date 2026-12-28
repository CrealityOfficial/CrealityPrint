"""Owned original-model regression for parent Page reuse after cumulative edits.

The paint/Fill inputs are real GUI events. A receipt for the current Page, rather
than an enabled option, determines the tested manifest size. Timings use the
existing activity observer; full Page/image evidence is outside that fence.
"""
from __future__ import annotations

import argparse
from array import array
import json
import math
from pathlib import Path
import re
import shutil
import sys
import time
import traceback

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
sys.path.insert(0, str(HERE.parent/'verification'))
import cpu_page_gui as original
from cpu_page_fill_batch_gui import page_value
from cpu_page_fill_click_gui import hover
from cpu_page_lifecycle_gui import arm, enter_tool, deferred_selectors
from gate_support import (changed_inputs, gpu_exclusive, manifest_digest, sha256,
                          source_manifest, utc_now, write_json)
from gui_assertions import capture
from gui_gate import require, verify_notifications
from page_fill_live_observation import LiveFillObservation
from page_fill_upload_metrics import parse_commit_window
from run_native_component import read_process_metadata, verify_gui_policy

STAGES = {'32k': 32768, '65k': 65537, '120k': 120000}
WORK_COUNTERS = ('loaded_blocks', 'uploaded_bytes', 'staged_bytes', 'page_prepare_us', 'block_load_cpu_us')
PROFILE_PHASES = ('gpu_paint_queue', 'gpu_paint_region_queue', 'gpu_paint_paged_store_draw', 'gpu_paint_render_frame')


class ProfileEvidence:
    """Incremental read-only observer of this owned process's native profile."""
    def __init__(self, path, native_pid):
        self.path, self.native_pid = Path(path), native_pid
        self.offset = 0
        self.pending_receipts, self.receipts = {}, {}
        self.fill_ids, self.completed, self.windows = set(), {}, {}
        self.active, self.lines = None, []
        self.paused, self.exact = [], []
        self.timeline = []

    def pump(self):
        if not self.path.exists():
            return
        with self.path.open(encoding='utf-8', errors='replace') as stream:
            stream.seek(self.offset)
            while True:
                before = stream.tell();line = stream.readline()
                if not line or not line.endswith('\n'):
                    self.offset = before
                    break
                fields = dict(re.findall(r'\b(\w+)=([^\s]+)', line))
                if fields.get('pid') != str(self.native_pid):
                    continue
                phase, result = fields.get('phase'), fields.get('result')
                if phase in PROFILE_PHASES:
                    require(fields.get('clock') == 'steady_us', 'native profile clock differs')
                    fields.update(_seq=int(fields['seq']), _time=int(fields['ts_us']))
                    if self.timeline:
                        require(fields['_seq'] > self.timeline[-1]['_seq'] and
                                fields['_time'] >= self.timeline[-1]['_time'], 'unordered native profile')
                    self.timeline.append(fields)
                if phase in ('gpu_paint_fill_exact_prepare', 'gpu_paint_hierarchy_legacy_selector_preflight'):
                    self.exact.append(line.strip())
                if phase == 'gpu_paint_queue' and result == 'paused':
                    self.paused.append(line.strip())
                if phase == 'gpu_paint_canonical_page_receipt' and result == 'prepublication_candidate_ready':
                    self.pending_receipts[int(fields['stroke_id'])] = fields
                if phase == 'gpu_paint_region_queue' and result == 'accepted' and fields.get('operation') == '1':
                    self.fill_ids.add(int(fields['queue_id']))
                if phase == 'gpu_paint_queue' and result == 'sealed' and int(fields['queue_id']) in self.fill_ids:
                    require(self.active is None, 'overlapping Fill transactions in the native evidence')
                    self.active = int(fields['queue_id']);self.lines = []
                if self.active is not None and phase in ('gpu_paint_queue', 'gpu_paint_paged_store_draw', 'gpu_paint_render_frame'):
                    self.lines.append(line)
                if phase == 'gpu_paint_queue' and result == 'committed':
                    stroke = int(fields['stroke_id']);receipt = self.pending_receipts.get(stroke)
                    if receipt is not None:
                        self.receipts[(int(receipt['target_commit_revision']), stroke)] = receipt
                    queue = int(fields['queue_id'])
                    if self.active == queue:
                        self.windows[queue] = ''.join(self.lines)
                        self.completed[queue] = fields
                        self.active, self.lines = None, []

    def manifest(self, state):
        self.pump()
        meshes = state['painter']['meshes']
        require(len(meshes) == 1 and meshes[0].get('residency_semantic_valid') is True,
                'one current canonical Page mesh is required')
        revision = meshes[0]['residency_semantic']['revision']
        key = (int(revision['commit']), int(revision['stroke']))
        require(key in self.receipts, 'current Page has no committed native receipt for its cumulative manifest')
        receipt = self.receipts[key]
        count = int(receipt['changed_root_count'])
        require(count > 0, 'empty cumulative manifest cannot qualify the large-parent case')
        return dict(count=count, revision=revision, receipt=dict(receipt), evidence='current Page revision + committed queue receipt')

    def fill_metrics(self, new_ids):
        self.pump()
        candidates = sorted(self.fill_ids.intersection(new_ids))
        require(len(candidates) == 1 and candidates[0] in self.windows,
                'one completed real Fill gesture is required')
        queue = candidates[0]
        metrics = parse_commit_window(self.windows[queue], queue_id=queue, native_pid=self.native_pid)
        for row in self.timeline:
            if not metrics['sealed_seq'] <= row['_seq'] <= metrics['committed_seq']:
                continue
            if row['phase'] in ('gpu_paint_queue', 'gpu_paint_region_queue'):
                require('queue_id' not in row or int(row['queue_id']) == queue,
                        'commit window crossed another queue')
            elif int(row.get('mesh_idx', -1)) == metrics['mesh_idx']:
                require(int(row.get('stroke_id', metrics['stroke_id'])) in (0, metrics['stroke_id']),
                        'commit window crossed another stroke')
        return metrics

    def tail_metrics(self, commit, end_us, *, start_us=None):
        """Account for display work after publication without crossing input/history.

        Idle draws legitimately use stroke_id=0. They remain in the ledger: zero
        must never be used to discard an expensive first committed presentation.
        """
        self.pump()
        require(commit.get('native_pid') == self.native_pid and
                commit.get('queue_id') in self.completed, 'tail process/queue differs')
        start = commit['committed_us'] if start_us is None else start_us
        require(type(start) is int and type(end_us) is int and
                commit['committed_us'] <= start <= end_us, 'invalid native tail endpoint')
        rows = [row for row in self.timeline if row['_seq'] > commit['committed_seq'] and
                row['_time'] <= end_us and
                (row['_time'] >= start if start_us is None else row['_time'] > start)]
        for row in rows:
            if row['phase'] in ('gpu_paint_queue', 'gpu_paint_region_queue'):
                require(row.get('result') not in ('undo', 'redo'), 'tail crossed a history change')
                require('queue_id' not in row or int(row['queue_id']) == commit['queue_id'],
                        'tail crossed another queue')
            elif int(row.get('mesh_idx', -1)) == commit['mesh_idx']:
                require(int(row.get('stroke_id', commit['stroke_id'])) in (0, commit['stroke_id']),
                        'tail crossed another stroke')
        pages = [row for row in rows if row['phase'] == 'gpu_paint_paged_store_draw' and
                 int(row['mesh_idx']) == commit['mesh_idx']]
        frames = [row for row in rows if row['phase'] == 'gpu_paint_render_frame' and
                  int(row['mesh_idx']) == commit['mesh_idx']]
        totals = {key: sum(int(row[key]) for row in pages) for key in WORK_COUNTERS}
        require(all(value >= 0 for value in totals.values()), 'negative tail work')
        return dict(schema='cpu_page_fill_display_tail_v1', queue_id=commit['queue_id'],
            native_pid=self.native_pid, mesh_idx=commit['mesh_idx'], stroke_id=commit['stroke_id'],
            start_us=start, end_us=end_us, elapsed_us=end_us-start, paged_draw_records=len(pages),
            render_records=len(frames), first_seq=rows[0]['_seq'] if rows else None,
            last_seq=rows[-1]['_seq'] if rows else None,
            zero_stroke_page_records=sum(int(row.get('stroke_id', 0)) == 0 for row in pages),
            frame_counts=dict(parent_origin_reuse_records=sum(int(row.get('parent_page_origin_reuse', 0)) for row in frames),
                skipped_parent_records=sum(int(row.get('cached_canonical_roots_skipped', 0)) for row in frames)),
            **totals, scope='same process/mesh temporal display work; idle stroke zero included; no next queue/history',
            event_causality_proven=False, physical_vram_measured=False, acceptance_complete=False)


def validate_reuse(metrics):
    """Every measured Fill must earn reuse and avoid a complete parent sweep."""
    counts = metrics.get('frame_counts', {})
    require(counts.get('parent_origin_reuse_records', 0) > 0 and
            counts.get('skipped_parent_records', 0) > 0,
            'large cumulative Fill did not actually reuse/skip its parent Page')
    # A one-pixel patch has very few new blocks. These limits reject a 5,900-block
    # parent replay even if another frame happened to log one successful reuse.
    require(type(metrics.get('loaded_blocks')) is int and metrics['loaded_blocks'] <= 256 and
            type(metrics.get('uploaded_bytes')) is int and metrics['uploaded_bytes'] <= 64*1024*1024,
            'large-parent Fill reread/uploaded a broad parent despite a reuse record')
    require(type(metrics.get('elapsed_us')) is int and metrics['elapsed_us'] > 0,
            'missing native sealed-to-committed total timing')
    return metrics


def validate_total_work(*windows):
    totals = {key: sum(window[key] for window in windows) for key in WORK_COUNTERS}
    require(totals['loaded_blocks'] <= 256 and totals['uploaded_bytes'] <= 64*1024*1024,
            'large-parent Fill has a broad parent replay in commit/ready/capture work')
    return dict(**totals, scope='sum of disjoint sealed/commit, commit/ready, ready/first capture windows')


def validate_ab_preparation(candidate, control):
    a, b = candidate['rearm'], control['rearm']
    require(a.get('action') == b.get('action') == 'rearm' and
            a.get('parent_page_reuse') is True and b.get('parent_page_reuse') is False,
            'A/B requires symmetric fresh rearm with opposite parent reuse')
    require({key:value for key,value in a.items() if key != 'parent_page_reuse'} ==
            {key:value for key,value in b.items() if key != 'parent_page_reuse'},
            'A/B rearm settings differ beyond parent reuse')
    source_a, source_b = candidate['source'], control['source']
    require(all(source_a.get(key) and source_a[key] == source_b.get(key)
                for key in ('page', 'revision', 'camera', 'hover')),
            'A/B source Page/revision, camera or exact hovered region differs')
    return dict(same_source_page=source_a['page'] == source_b['page'],
                same_source_revision=source_a['revision'] == source_b['revision'],
                same_camera=source_a['camera'] == source_b['camera'],
                same_hover=source_a['hover'] == source_b['hover'], symmetric_rearm=True)


def validate_repaint(before, after, manifest, threshold):
    old_meshes, new_meshes = before['painter']['meshes'], after['painter']['meshes']
    require(len(old_meshes) == len(new_meshes) == 1, 'repaint requires the original one-mesh Page')
    old = old_meshes[0]['residency_semantic']['revision']
    new = new_meshes[0]['residency_semantic']['revision']
    require(page_value(before) != page_value(after), 'real repaint did not change the complete Page')
    require(new['commit'] > old['commit'] and new['stroke'] > old['stroke'] and
            all(new[key] == old[key] for key in ('mesh', 'domain')),
            'real repaint did not advance paint revision on the same mesh/domain')
    require(manifest.get('revision') == new and type(manifest.get('count')) is int and
            manifest['count'] >= threshold, 'repaint current committed manifest differs or lost the large parent')
    return dict(page_changed=True, before_revision=old, after_revision=new,
                before_page=page_value(before), after_page=page_value(after), manifest=manifest)


def validate_ab_timing(candidate, control):
    native_a, native_b = candidate['metrics']['elapsed_us'], control['metrics']['elapsed_us']
    ready_a, ready_b = candidate['live_timing']['elapsed_ms'], control['live_timing']['elapsed_ms']
    require(type(native_a) is int and type(native_b) is int and 0 < native_a < native_b,
            'A/B candidate native sealed-to-commit time did not improve')
    require(all(type(value) in (int, float) and math.isfinite(value) for value in (ready_a, ready_b)) and
            0 < ready_a < ready_b, 'A/B candidate first checked-ready time did not improve')
    return dict(native_time_saved_us=native_b-native_a, checked_ready_time_saved_ms=ready_b-ready_a,
                native_time_improved=True, checked_ready_time_improved=True,
                timing_scope='observed same-program pair; no approved performance baseline or GUI FPS claim')


def drag_path(point, center):
    dx, dy = center[0]-point[0], center[1]-point[1]
    distance = math.hypot(dx, dy)
    if distance < 1:
        dx, dy, distance = 1, 0, 1
    return [tuple(int(round(value+offset*axis/distance))
                  for value,axis in zip(point, (dx, dy))) for offset in range(0, 101, 10)]


def compare_model_images(reference, candidate):
    _, a, depth_a = reference
    _, b, depth_b = candidate
    require(a.size == b.size and len(depth_a) == len(depth_b), 'A/B image dimensions differ')
    require(depth_a == depth_b, 'A/B complete scene depth differs')
    depth = array('f');depth.frombytes(depth_a)
    rgba_a, rgba_b = a.tobytes(), b.tobytes()
    width, height = a.size
    foreground, differences = 0, 0
    for y in range(height):
        for x in range(width):
            value = depth[(height-1-y)*width+x]
            if math.isfinite(value) and value < .999999:
                foreground += 1
                index = (y*width+x)*4
                differences += rgba_a[index:index+4] != rgba_b[index:index+4]
    require(foreground > 10000 and differences == 0, 'A/B actual model foreground RGBA differs')
    return dict(complete_depth_equal=True, model_foreground_pixels=foreground,
                model_rgba_changed_pixels=differences,
                full_rgba_changed_pixels=sum(rgba_a[i:i+4] != rgba_b[i:i+4]
                                             for i in range(0, len(rgba_a), 4)),
                color_scope='all finite foreground depth pixels; dynamic background/UI is reported separately')


def click_item(app, item):
    """Replay ordinary UI input without scanning all paint annotations per event.

    Callers keep their complete pre/post Page checkpoints. This helper observes
    only live input ownership, notifications, readiness and actual UI rectangles.
    """
    live = LiveFillObservation('activity', verify_notifications=verify_notifications)
    deadline = min(getattr(app, 'deadline', math.inf), time.monotonic()+45)

    def idle(value):
        while True:
            painter = value['painter']
            meshes = painter.get('meshes', [])
            require(not any(mesh.get('lookup_fault_latched') for mesh in meshes),
                    'UI preparation encountered an actual renderer lookup fault')
            if painter['can_begin'] and not painter['busy'] and not any(
                    mesh.get('last_render_provisional') for mesh in meshes):
                return value
            require(time.monotonic() < deadline, 'actual UI preparation did not become idle')
            time.sleep(.01)
            value = live.op(app, 'render')['activity']

    def available(value):
        rect = value.get('ui', {}).get('rects', {}).get(item)
        require(isinstance(rect, dict) and rect.get('visible') is True and rect.get('enabled') is True,
                'current visible enabled UI target required: '+item)

    initial = idle(live.op(app, 'render')['activity'])
    available(initial)
    live.op(app, 'ui', id=item, event='move')
    moved = live.op(app, 'render')['activity']
    available(moved)
    require(moved['ui']['input'].get('canvas_has_focus') is True,
            'Canvas focus was not prepared before the activity UI press')
    require(moved['ui']['input'].get('mouse_down_0') is False,
            'activity UI press started with an already held button')
    try:
        live.op(app, 'ui', id=item, event='left_down')
        pressed = live.op(app, 'render')['activity']
        require(pressed['ui']['input'].get('mouse_down_0') is True,
                'actual activity UI press was lost before release')
    finally:
        live.op(app, 'ui', id=item, event='left_up')
        released = live.op(app, 'render')['activity']
        require(released['ui']['input'].get('mouse_down_0') is False and
                released['ui']['input'].get('canvas_is_mouse_dragging') is False and
                released['ui']['input'].get('canvas_has_capture') is False,
                'activity UI release left a held input/capture')
    return idle(released)


def slider(app, item, fraction):
    for event in ('move', 'left_down', 'left_up'):
        app.op('ui', id=item, event=event, x_fraction=fraction, observation='activity')
        app.op('render', observation='activity')
    return app.op('state', observation='activity')['activity']


def large_points(image, raw_depth, activity, preferred):
    """Use only actually visible, saturated model pixels, never a guessed hit."""
    depth = array('f');depth.frombytes(raw_depth)
    width, height = image.size
    candidates = [preferred]
    for y in range(170, height-100, 35):
        for x in range(max(650, width//3), width-90, 45):
            value = depth[(height-1-y)*width+x]
            r, g, b, _ = image.getpixel((x, y))
            if math.isfinite(value) and value < .99999 and max(r, g, b) > 60 and max(r, g, b)-min(r, g, b) > 30:
                candidates.append(dict(x=x, y=y))
    chosen = []
    # Spread the first strokes rather than repeatedly recoloring one small area.
    while candidates and len(chosen) < 20:
        point = candidates.pop(0) if not chosen else max(candidates, key=lambda p: min(
            (p['x']-q['x'])**2+(p['y']-q['y'])**2 for q in chosen))
        if point in candidates:
            candidates.remove(point)
        if all(math.hypot(point['x']-q['x'], point['y']-q['y']) > 22 for q in chosen):
            chosen.append(point)
    require(len(chosen) >= 6, 'insufficient independent visible model points for cumulative painting')
    return [original.to_client(point, activity, image) for point in chosen]


def paint(app, live, report, point, label, palette, *, large, path=None):
    click_item(app, 'palette.'+str(palette));click_item(app, 'tool.sphere')
    scalar = slider(app, 'cursor.radius', 1. if large else 0.)
    radius = scalar['painter']['cursor_radius']
    require(abs(radius-8.) < 1e-5 if large else 0 < radius <= .2, 'actual sphere slider radius differs')
    x, y = point
    live.op(app, 'mouse', event='move', x=x, y=y, owned=True)
    live.op(app, 'mouse', event='left_down', x=x, y=y, owned=True)
    live.op(app, 'render')
    points = path if path is not None else [(x, y), (x+1, y), (x+2, y), (x+3, y)]
    require(points[0] == point, 'actual stroke path must begin at its visible source point')
    report.setdefault('stroke_paths', {})[label] = points
    for next_x, next_y in points[1:]:
        live.op(app, 'mouse', event='drag', x=next_x, y=next_y, left=True, owned=True)
        live.op(app, 'render')
    live.op(app, 'mouse', event='left_up', x=points[-1][0], y=points[-1][1], owned=True)
    return live.wait_settled(app, report, label)


def hide_and_capture(app, output):
    value = app.op('state', observation='activity')['activity']
    canvas = value['canvas']
    app.op('mouse', event='move', x=canvas['client_width']-2, y=canvas['client_height']-2,
           owned=True, observation='activity')
    app.op('render', observation='activity')
    return capture(app, output)


def rearm_fill(app, shaders, parent_reuse):
    config = dict(action='rearm', engine='cpu_page', predicates=True, reuse=True,
        page_fill=True, parent_page_reuse=parent_reuse, persistent_session=True, directory=str(shaders))
    observed = app.op('page_hover', **config, observation='activity')['page_hover']
    require(observed.get('parent_page_reuse_enabled') is parent_reuse and
            observed.get('page_fill_enabled') is True and observed.get('armed') is True,
            'symmetric A/B rearm options differ from the actual runtime')
    return config


def preparation_source(state, selected):
    keys = ('seed_state', 'seed_key', 'physical_seed', 'selected', 'processed', 'edges', 'drawn_edges',
            'source_commit_revision', 'source_mesh_revision', 'source_provenance')
    require(all(key in selected for key in keys) and selected.get('source_current') is True,
            'missing complete current source query identity')
    camera = state.get('camera', {})
    require(set(camera) == {'view', 'projection', 'viewport'} and
            len(camera['view']) == len(camera['projection']) == 16, 'missing actual camera matrices')
    return dict(page=page_value(state), camera=camera,
        revision=[mesh['residency_semantic']['revision'] for mesh in state['painter']['meshes']],
        hover={key:selected[key] for key in keys})


def fill_trial(app, live, profile, report, label, point, source_page, output, *,
               require_hit=True, rearm_parent=None, shaders=None):
    setup_began = time.monotonic()
    config = rearm_fill(app, shaders, rearm_parent) if rearm_parent is not None else None
    click_item(app, 'palette.4');click_item(app, 'tool.fill');click_item(app, 'fill.same_color')
    selected = hover(app, *point, 3)
    source_state = app.state()
    require(page_value(source_state) == source_page, 'read-only pre-Fill query changed the source Page')
    source_manifest = profile.manifest(source_state)
    prepared = dict(rearm=config, source=preparation_source(source_state, selected))
    profile.pump();previous = set(profile.fill_ids)
    setup_ms = (time.monotonic()-setup_began)*1000
    began = time.monotonic();start_id = f'r{app.sequence+1:05d}'
    x, y = point
    live.op(app, 'mouse', event='left_down', x=x, y=y, owned=True)
    live.op(app, 'render')
    live.op(app, 'mouse', event='left_up', x=x, y=y, owned=True)
    filled = live.wait_settled(app, report, label, began=began, start_request_id=start_id)
    require(page_value(filled) != source_page, 'measured Fill was a no-op')
    profile.pump()
    metrics = profile.fill_metrics(profile.fill_ids-previous)
    live_timing = report['live_ready_fences'][label]
    ready_tail = profile.tail_metrics(metrics, live_timing['native_observed_us'])
    entry = dict(metrics=metrics, selected_cells=selected['selected'], preparation=prepared,
        live_timing=report['live_ready_fences'][label], page=page_value(filled), pre_fill_setup_ms=setup_ms,
        source_manifest=source_manifest, commit_to_ready=ready_tail,
        pre_fill_setup_scope='tool/palette UI, complete hover and full source check; outside commit timing')
    report.setdefault('fills', {})[label] = entry
    # First full semantic checkpoint has completed; account for its side effects
    # and the first contour-free capture before issuing any other business input.
    image = hide_and_capture(app, output)
    capture_end = app.op('state', observation='activity')['activity']
    require(capture_end.get('native_pid') == app.process.pid and
            capture_end['painter']['can_begin'] and not capture_end['painter']['busy'] and
            not capture_end['painter']['failed'], 'first capture lost the settled owning process')
    captured_tail = profile.tail_metrics(metrics, capture_end['observed_us'],
                                         start_us=live_timing['native_observed_us'])
    entry.update(ready_to_first_capture=captured_tail, snapshot=image[0],
        capture_endpoint=dict(native_observed_us=capture_end['observed_us'], request_id=f'r{app.sequence:05d}',
            scope='after first full semantic checkpoint, contour hide and first pre-swap capture; outside live timing'))
    entry['total_page_work'] = {key:sum(window[key] for window in (metrics, ready_tail, captured_tail))
                               for key in WORK_COUNTERS}
    if require_hit:
        validate_reuse(metrics)
        validate_total_work(metrics, ready_tail, captured_tail)
    deferred_selectors(filled)
    return filled, image


def exercise(app, shaders, output, report, threshold, *, red_only=False, ab_compare=False):
    live = LiveFillObservation('activity', verify_notifications=verify_notifications)
    profile = ProfileEvidence(output/'app/paint.profile.log', app.process.pid)
    app.op('select_all');loaded = app.settled(paint=False, timeout=180)
    require(len(loaded['volumes']) == 1 and loaded['volumes'][0]['source_facets'] == 8461756,
            'original 8,461,756-facet fixture differs')
    report['arm_before_entry'] = arm(app, shaders)
    enter_tool(app);deferred_selectors(app.state())
    app.op('mouse', event='move', x=0, y=0, owned=True, observation='activity')
    _, image, depth = capture(app, output/'initial')
    members = original.read_reference(original.REFERENCE/'members.jsonl')
    pixel = original.project_seed(app, members, image, depth, output)
    activity = app.op('state', observation='activity')['activity']
    point = original.to_client(pixel, activity, image)
    points = large_points(image, depth, activity, pixel)
    center = tuple(int(round(sum(location[axis] for location in points)/len(points))) for axis in (0, 1))
    report['paint_points'], report['probe_point'], report['drag_toward_center'] = points, point, center
    report['cumulative_strokes'] = []
    reached = False
    for index, location in enumerate(points):
        before = page_value(app.state())
        painted = paint(app, live, report, location, f'large_stroke_{index+1}', 1+index%2,
                        large=True, path=drag_path(location, center))
        proof = profile.manifest(painted)
        report['cumulative_strokes'].append(dict(point=location, manifest=proof,
            changed=page_value(painted) != before))
        write_json(output/'report.json', report)
        if proof['count'] >= threshold:
            reached = True;break
    require(reached, 'actual cumulative manifest did not reach the requested threshold')
    # Repaint the probe neighborhood with a non-magenta large brush, then add a
    # tiny magenta patch. Fill stays bounded while its *parent* remains large.
    paint(app, live, report, point, 'probe_neighborhood', 1, large=True)
    source = paint(app, live, report, point, 'probe_patch', 3, large=False)
    report['tested_manifest'] = profile.manifest(source)
    require(report['tested_manifest']['count'] >= threshold, 'probe fixture lost the large cumulative parent')
    baseline = page_value(source)
    first, first_image = fill_trial(app, live, profile, report, 'fill_1', point, baseline, output/'fill-1',
        rearm_parent=True if ab_compare else None, shaders=shaders)
    first_page = page_value(first)
    report['fill_1_snapshot'] = first_image[0]
    if red_only:
        return
    live.op(app, 'undo');undone = live.wait_settled(app, report, 'undo_fill_1')
    require(page_value(undone) == baseline, 'one Undo did not restore the entire pre-Fill Page')
    second, reference_image = fill_trial(app, live, profile, report, 'fill_2', point, baseline, output/'fill-2',
        rearm_parent=True if ab_compare else None, shaders=shaders)
    require(page_value(second) == first_page, 'repeated same-source Fill changed the complete result')
    report['fill_2_snapshot'] = reference_image[0]
    live.op(app, 'undo');restored = live.wait_settled(app, report, 'undo_fill_2')
    require(page_value(restored) == baseline, 'second one-step Undo source differs')
    live.op(app, 'redo');redone = live.wait_settled(app, report, 'redo_fill_2')
    require(page_value(redone) == first_page, 'actual Redo did not restore the entire filled Page')
    report['actual_undo_redo_passed'] = True
    if ab_compare:
        live.op(app, 'undo');old_source = live.wait_settled(app, report, 'before_control')
        require(page_value(old_source) == baseline, 'A/B control source differs')
        control, control_image = fill_trial(app, live, profile, report, 'control_without_reuse',
            point, baseline, output/'control', require_hit=False, rearm_parent=False, shaders=shaders)
        require(page_value(control) == first_page, 'A/B control changed complete Page semantics')
        report['control_snapshot'] = control_image[0]
        report['image_comparison'] = compare_model_images(reference_image, control_image)
        candidate_entry = report['fills']['fill_2'];control_entry = report['fills']['control_without_reuse']
        binding = validate_ab_preparation(candidate_entry['preparation'], control_entry['preparation'])
        candidate, old = candidate_entry['metrics'], control_entry['metrics']
        candidate_work, old_work = candidate_entry['total_page_work'], control_entry['total_page_work']
        require(old_work['loaded_blocks'] > candidate_work['loaded_blocks'] and
                old_work['uploaded_bytes'] > candidate_work['uploaded_bytes'],
                'A/B did not reduce actual Page read/upload work through first capture')
        observed_timing = validate_ab_timing(candidate_entry, control_entry)
        report['ab_comparison'] = dict(same_program=True, **binding, **observed_timing,
            candidate=candidate, control=old, performance_baseline_approved=False,
            candidate_total_page_work=candidate_work, control_total_page_work=old_work)
    # Exercise a real newer Page after the symmetric control has finished.
    # Warm one old-value query before repainting so version invalidation has an
    # existing session to supersede. Keep this session through the third Fill.
    report['repaint_candidate_rearm'] = rearm_fill(app, shaders, True)
    report['repaint_old_query'] = hover(app, *point, 4)
    before_repaint = app.state()
    repainted = paint(app, live, report, point, 'probe_repaint_after_fills', 3, large=False)
    report['repaint_version_change'] = validate_repaint(
        before_repaint, repainted, profile.manifest(repainted), threshold)
    repaint_page = page_value(repainted)
    third, third_image = fill_trial(app, live, profile, report, 'fill_3_after_repaint',
                                    point, repaint_page, output/'fill-3-after-repaint')
    third_page = page_value(third)
    report['fill_3_snapshot'] = third_image[0]
    require(report['fills']['fill_3_after_repaint']['source_manifest']['revision'] ==
            report['repaint_version_change']['after_revision'], 'third Fill used a stale pre-repaint Page')
    live.op(app, 'undo');third_undo = live.wait_settled(app, report, 'undo_fill_3_after_repaint')
    require(page_value(third_undo) == repaint_page, 'third Fill single Undo did not restore the entire repainted Page')
    live.op(app, 'redo');third_redo = live.wait_settled(app, report, 'redo_fill_3_after_repaint')
    require(page_value(third_redo) == third_page, 'third Fill single Redo did not restore the entire result')
    report['repaint_fill_actual_undo_redo_passed'] = True
    profile.pump()
    require(not profile.paused and not profile.exact, 'large-parent case paused or materialized a selector')


def run_case(executable, output, threshold, args, coexist):
    output.mkdir()
    shaders = output/'shaders';shaders.mkdir()
    shutil.copy2(HERE/'resident_contour.vs', shaders/'resident_contour.vs')
    frozen = source_manifest(ROOT)
    write_json(output/'source_manifest.json', frozen)
    shader_manifest = {str(p.relative_to(ROOT)): sha256(p)
                       for p in sorted((ROOT/'resources/shaders').rglob('*')) if p.is_file()}
    write_json(output/'shader_manifest.json', shader_manifest)
    report = dict(schema='cpu_page_large_parent_gui_v1', status='failed', acceptance_complete=False,
                  performance_qualified=False, started_utc=utc_now(), case={}, threshold=threshold,
                  red_only=args.red_only, ab_compare=args.ab_compare,
                  source_sha256=manifest_digest(frozen), shader_sha256=manifest_digest(shader_manifest),
                  executable_sha256=sha256(executable), slicer_sha256=sha256(executable.with_name('CrealityPrint_Slicer.dll')),
                  asset_sha256=original.ASSET_SHA)
    write_json(output/'report.json', report)
    app = None
    report['external_before'] = verify_gui_policy(coexist)
    try:
        app = original.CpuPageApplication(executable, output/'app', report['case'])
        loaded = app.request('trigger_load_project2', dict(file=str(original.PROJECT), discard_preset_changes=True), timeout=180)
        require(loaded['payload']['status'] == 'loaded', 'original project did not import')
        exercise(app, shaders, output, report, threshold, red_only=args.red_only, ab_compare=args.ab_compare)
        report['status'] = 'passed_targeted_gui'
    except Exception as error:
        report['error'], report['traceback'] = str(error), traceback.format_exc()
    finally:
        write_json(output/'report.json', report)
        if app is not None:
            try:
                if app.process is not None and app.process.poll() is None and app.channel is not None:
                    state = app.state()
                    if state.get('paint_on'):
                        if state['painter']['failed']:
                            app.op('undo');app.settled(paint=True, timeout=120)
                        app.op('gizmo', target='none');app.settled(paint=False, logical_closed=True, timeout=180)
                app.close()
                profile = ProfileEvidence(output/'app/paint.profile.log', report['case']['native_pid']);profile.pump()
                report['profile_evidence'] = dict(paused=profile.paused, exact_selector_prepares=profile.exact,
                                                completed_fill_count=len(profile.completed))
                require(not profile.paused and not profile.exact, 'actual case paused or entered a legacy selector route')
            except Exception as error:
                report['cleanup_error'] = str(error);report['status'] = 'failed'
        try:
            report['external_after'] = verify_gui_policy(coexist)
            report['changed_inputs'] = changed_inputs(frozen, source_manifest(ROOT))
            require(not report['changed_inputs'] and sha256(executable) == report['executable_sha256'] and
                    sha256(executable.with_name('CrealityPrint_Slicer.dll')) == report['slicer_sha256'],
                    'source/executable changed during case')
        except Exception as error:
            report['identity_error'] = str(error);report['status'] = 'failed'
        report['finished_utc'] = utc_now();write_json(output/'report.json', report)
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--application', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--stage', choices=(*STAGES, 'all'), default='all')
    parser.add_argument('--red-only', action='store_true')
    parser.add_argument('--ab-compare', action='store_true')
    parser.add_argument('--coexist-with-pid', type=int)
    args = parser.parse_args()
    output, executable = args.output.resolve(), args.application.resolve()
    require(output.is_relative_to(ROOT/'out') and not output.exists(), 'fresh owned output required')
    require(sha256(original.PROJECT) == original.ASSET_SHA, 'original painted fixture changed')
    for name, digest in original.REFERENCE_HASHES.items():
        require(sha256(original.REFERENCE/name) == digest, 'independent projection reference changed')
    output.mkdir(parents=True)
    coexist = read_process_metadata(args.coexist_with_pid) if args.coexist_with_pid else None
    stages = ['65k'] if args.red_only else list(STAGES) if args.stage == 'all' else [args.stage]
    report = dict(schema='cpu_page_large_parent_suite_v1', status='failed', acceptance_complete=False,
                  performance_qualified=False, started_utc=utc_now(), cases={})
    write_json(output/'report.json', report)
    with gpu_exclusive():
        for stage in stages:
            case = run_case(executable, output/stage, STAGES[stage], args, coexist)
            report['cases'][stage] = dict(status=case['status'], report=str(output/stage/'report.json'),
                                         error=case.get('error'), cleanup_error=case.get('cleanup_error'))
            write_json(output/'report.json', report)
            if case['status'] != 'passed_targeted_gui':
                break
    if len(report['cases']) == len(stages) and all(v['status'] == 'passed_targeted_gui' for v in report['cases'].values()):
        report['status'] = 'passed_targeted_gui'
    report['finished_utc'] = utc_now();write_json(output/'report.json', report)
    print(json.dumps(report['cases'], ensure_ascii=False))
    return 0 if report['status'] == 'passed_targeted_gui' else 1


if __name__ == '__main__':
    raise SystemExit(main())
