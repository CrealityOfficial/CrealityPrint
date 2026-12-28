"""Original-model regression through the default production Page Fill route.

No Page-hover arm/rearm command is allowed. Full Page observations occur outside
live timing; native queue receipts report actual read/upload work per Fill.
"""
from __future__ import annotations

import argparse
from array import array
import json
import math
from pathlib import Path
import re
import sys
import time
import traceback

from PIL import Image, ImageFilter

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
sys.path.insert(0, str(HERE.parent/'verification'))
import cpu_page_gui as original
from cpu_page_fill_batch_gui import page_value
from cpu_page_large_parent_gui import ProfileEvidence, WORK_COUNTERS, click_item, paint, hide_and_capture
from cpu_page_lifecycle_gui import enter_tool, deferred_selectors
from cpu_page_predicate_gui import send_wheel
from gate_support import changed_inputs, gpu_exclusive, manifest_digest, sha256, source_manifest, utc_now, write_json
from gui_assertions import capture, visible_contour, white_delta
from gui_gate import Application, require, verify_notifications
from large_height_gate import ProcessSampler
from page_fill_live_observation import LiveFillObservation
from run_native_component import read_process_metadata, verify_gui_policy
sys.path.insert(0, str(HERE.parent/'legacy_approx'))
from run_cabbage_gpu import shader_manifest, runtime_binary_manifest
sys.path.insert(0, str(HERE/'hierarchy'))
from cpu_page_reference_raster import compare_reference_raster
from cpu_page_gpu_probe import validate_gpu_probe


class ProductionApplication(Application):
    def __init__(self, *args, **kwargs):
        self.sampler = None
        self.deadline = time.monotonic()+600
        super().__init__(*args, **kwargs)

    def request(self, command, value, *, timeout=60, allow_error=False):
        if self.process is not None and self.sampler is None:
            self.sampler = ProcessSampler(self.process, self.directory/'process-memory.jsonl')
            self.sampler.start()
        if not self.closing:
            require(self.sampler is None or not self.sampler.memory_guard_failure, 'owned process RAM guard failed')
            remaining = self.deadline-time.monotonic()
            require(remaining > 0, 'finite production GUI deadline exceeded')
            timeout = min(timeout, remaining)
        return super().request(command, value, timeout=timeout, allow_error=allow_error)

    def op(self, name, **arguments):
        require(name != 'page_hover', 'production regression cannot arm or call the test Page-hover route')
        return super().op(name, **arguments)

    def close(self):
        try:
            super().close()
        finally:
            if self.sampler is not None:
                safety = self.report['process_safety'] = self.sampler.close()
                require(safety['samples'] > 0 and not safety['query_errors'] and
                        not safety['sampler_errors'] and not safety['memory_guard_failure'],
                        'Owned-process memory sampling is incomplete or its safety guard failed')


def bind_runtime_shaders(executable, source_directory):
    runtime = shader_manifest(executable.parent/'resources/shaders')
    require(runtime == shader_manifest(source_directory), 'runtime/source shaders differ')
    return runtime


def observation(app):
    response = app.op('page_fill', observation='activity')
    value = response.get('page_fill')
    require(isinstance(value, dict) and value.get('production') is True,
            'read-only production Page Fill observation unavailable')
    require(type(value.get('attached')) is bool and value.get('state') in ('inactive', 'pending', 'ready', 'rejected'),
            'invalid production hover state')
    return value


def validate_ready(value, *, newer_than=None):
    require(value.get('production') is True and value.get('attached') is True and
            value.get('state') == 'ready' and not value.get('error'),
            'production hover is not ready: '+str(value))
    for key in ('request', 'selected', 'edges', 'draws', 'mesh_revision', 'commit_revision'):
        require(type(value.get(key)) is int and value[key] > 0, 'missing actual production hover witness: '+key)
    require(type(value.get('facet')) is int and 0 <= value['facet'] < 8461756 and value.get('mesh') == 0,
            'production hover seed is not on the original mesh')
    require(type(value.get('cache_bytes')) is int and 0 <= value['cache_bytes'] <= 32*1024*1024 and
            type(value.get('host_peak_bytes')) is int and 0 < value['host_peak_bytes'] <= 128*1024*1024,
            'production hover exceeded cache/Host cap')
    require(type(value.get('first_draw_ms')) in (int, float) and math.isfinite(value['first_draw_ms']) and
            value['first_draw_ms'] > 0, 'production first actual contour draw is unmeasured')
    if newer_than is not None:
        require(value['request'] > newer_than['request'] and
                value['parameter_generation'] > newer_than['parameter_generation'],
                'parameter change republished the old production request')
    return value


def contour_retired(value):
    require(value.get('attached') is True and value.get('state') == 'inactive' and not value.get('error'),
            'cancelled production contour is not inactive: '+str(value))
    size, pending = value.get('contour_bytes'), value.get('contour_retirement_pending')
    require(type(size) is int and 0 <= size <= 128*1024*1024 and type(pending) is bool,
            'actual contour retirement allocation witness unavailable')
    require(pending or size == 0, 'inactive contour still retains an untracked GPU allocation')
    return not pending


def wait_contour_retired(app):
    deadline = min(app.deadline, time.monotonic()+35)
    while time.monotonic() < deadline:
        app.op('render', observation='activity')
        value = observation(app)
        if contour_retired(value):
            return value
    raise RuntimeError('cancelled contour did not retire before new GPU admission')


def ready(app, point, *, newer_than=None):
    x, y = point
    app.op('mouse', event='move', x=x, y=y, owned=True, observation='activity')
    deadline = min(app.deadline, time.monotonic()+35)
    while time.monotonic() < deadline:
        response = app.op('render', observation='activity')
        verify_notifications(response['activity'])
        require(not response['activity']['painter']['failed'], 'production hover paused the paint queue')
        value = observation(app)
        require(value['state'] != 'rejected', 'production hover rejected: '+str(value))
        if value['state'] == 'ready':
            return validate_ready(value, newer_than=newer_than)
        time.sleep(.02)
    raise RuntimeError('production hover did not produce a complete drawable result')


def visible_orange_seed(image, depth, *, interior_radius=2):
    """Select from actual color/depth, independently of the Page query result."""
    width, height = image.size
    values = array('f'); values.frombytes(depth)
    require(len(values) == width*height, 'snapshot depth dimensions differ')
    rgb = image.convert('RGB')
    pixels = rgb.load()
    footprint = None
    if interior_radius > 2:
        data = rgb.tobytes()
        material = bytes(255 if data[i] > 25 and data[i] > data[i+1]*1.2 and
                         data[i+1] > data[i+2]*1.3 else 0 for i in range(0, len(data), 3))
        footprint = Image.frombytes('L', image.size, material).filter(
            ImageFilter.MinFilter(interior_radius*2+1)).load()
    candidates = []
    for y in range(90, height-80, 3):
        for x in range(max(620, width//3), width-55, 3):
            z = values[(height-1-y)*width+x]
            if not math.isfinite(z) or not 0 <= z < .999999:
                continue
            if footprint is not None and not footprint[x, y]:
                continue
            interior = True
            for dy in (-2, 0, 2):
                for dx in (-2, 0, 2):
                    r, g, b = pixels[x+dx, y+dy]
                    interior &= r > 25 and r > g*1.2 and g > b*1.3
            if interior:
                candidates.append((abs(y-height*.5)+abs(x-width*.64), x, y, z))
    require(candidates, 'no visible interior orange source pixel in the original model')
    _, x, y, z = min(candidates)
    return dict(x=x, y=y, depth=z, evidence='actual orange interior + finite foreground depth')


def production_profile(path, pid):
    ready_rows, rejected, test_rows = {}, [], []
    for line in Path(path).read_text(encoding='utf-8', errors='replace').splitlines():
        fields = dict(re.findall(r'\b(\w+)=([^\s]+)', line))
        if fields.get('pid') != str(pid):
            continue
        if fields.get('phase') == 'gpu_paint_page_fill':
            if fields.get('result') == 'ready':
                queue = int(fields['queue_id'])
                require(queue not in ready_rows, 'duplicate production Fill resolver completion')
                require(fields.get('clock') == 'steady_us' and int(fields.get('seq', 0)) > 0 and
                        int(fields.get('ts_us', 0)) > 0, 'production Fill receipt has no native clock/sequence')
                require(fields.get('selector_materialized') == '0' and int(fields.get('queries', 0)) > 0 and
                        int(fields.get('input_samples', 0)) > 0 and int(fields.get('selected', 0)) > 0 and
                        0 < int(fields.get('host_peak_bytes', 0)) <= 128*1024*1024,
                        'production Fill has no actual bounded query witness')
                ready_rows[queue] = fields
            elif fields.get('result') == 'rejected':
                rejected.append(line)
        elif fields.get('phase') == 'gpu_paint_test_page_fill':
            test_rows.append(line)
    return dict(ready=ready_rows, rejected=rejected, experimental_fill=test_rows)


def committed_resolver_receipt(path, pid, metrics, selected):
    resolved = production_profile(path, pid)
    require(not resolved['rejected'] and not resolved['experimental_fill'], 'Fill used a rejected or experimental route')
    require(metrics['queue_id'] in resolved['ready'], 'actual queue did not use production Page Fill resolver')
    receipt = resolved['ready'][metrics['queue_id']]
    require(int(receipt['selected']) == selected['selected'], 'committed Fill differs from the hovered component size')
    require(metrics['sealed_seq'] < int(receipt['seq']) < metrics['committed_seq'],
            'production resolver receipt is outside its real queue commit window')
    return receipt


def fill(app, live, profile, report, output, label, point, source, selected):
    profile.pump(); previous = set(profile.fill_ids)
    began = time.monotonic(); start_id = f'r{app.sequence+1:05d}'
    x, y = point
    try:
        live.op(app, 'mouse', event='left_down', x=x, y=y, owned=True)
        live.op(app, 'render')
    finally:
        live.op(app, 'mouse', event='left_up', x=x, y=y, owned=True)
    after = live.wait_settled(app, report, label, began=began, start_request_id=start_id)
    require(page_value(after) != source, 'real production Fill changed no complete Page data')
    deferred_selectors(after)
    profile.pump(); metrics = profile.fill_metrics(profile.fill_ids-previous)
    receipt = committed_resolver_receipt(profile.path, profile.native_pid, metrics, selected)
    fence = report['live_ready_fences'][label]
    ready_tail = profile.tail_metrics(metrics, fence['native_observed_us'])
    shot = hide_and_capture(app, output/label)
    captured = app.op('state', observation='activity')['activity']
    capture_tail = profile.tail_metrics(metrics, captured['observed_us'], start_us=fence['native_observed_us'])
    report.setdefault('fills', {})[label] = dict(
        resolver_receipt=receipt, selected=selected, native_commit=metrics, live_timing=fence,
        commit_to_ready=ready_tail, ready_to_first_capture=capture_tail,
        total_page_work={key:sum(window[key] for window in (metrics, ready_tail, capture_tail)) for key in WORK_COUNTERS},
        complete_page=page_value(after), snapshot=shot[0],
        reuse_evidence=metrics['frame_counts'], performance_qualified=False)
    return after


def changed_model_depth(before, after, size):
    width, height = size
    a, b = array('f'), array('f'); a.frombytes(before); b.frombytes(after)
    require(len(a) == len(b) == width*height, 'snapshot depth dimensions differ')
    return sum(1 for y in range(height) for x in range(600, width)
               if math.isfinite(a[y*width+x]) and 0 <= a[y*width+x] < .999999 and
               math.isfinite(b[y*width+x]) and 0 <= b[y*width+x] <= 1 and
               abs(a[y*width+x]-b[y*width+x]) > 1e-7)


def seed_depth_changed(before, after, size, pixel):
    width, height = size; x, y = pixel
    a, b = array('f'), array('f'); a.frombytes(before); b.frombytes(after)
    require(len(a) == len(b) == width*height and 0 <= x < width and 0 <= y < height,
            'seed depth dimensions differ')
    old, new = a[(height-1-y)*width+x], b[(height-1-y)*width+x]
    return math.isfinite(old) and 0 <= old < .999999 and math.isfinite(new) and 0 <= new <= 1 and abs(old-new) > 1e-7


def strict_contour_observation(report, name, before, after, before_depth, after_depth):
    """Preserve a strict red result while allowing unrelated interactions to run."""
    try:
        return visible_contour(before, after, before_depth, after_depth, 'orange')
    except AssertionError as error:
        if not str(error).startswith('white contour outside seeded visible material: '):
            raise
        # The same threshold and 3-pixel neighborhood as the assertion. This
        # inventories evidence; it never broadens the accepted neighborhood.
        delta = white_delta(before, after, before_depth)
        rgb = before.convert('RGB')
        highlighted = after.convert('RGB')
        channels = [channel.tobytes() for channel in rgb.split()]
        material = bytes(255 if r > 20 and r > g*1.2 and g > b*1.3 else 0 for r,g,b in zip(*channels))
        vicinity = Image.frombytes('L', before.size, material).filter(ImageFilter.MaxFilter(7)).tobytes()
        width, height = before.size
        depths = array('f'); depths.frombytes(before_depth)
        bad = [dict(x=i%width, y=i//width, before_rgb=list(rgb.getpixel((i%width,i//width))),
                    after_rgb=list(highlighted.getpixel((i%width,i//width))),
                    depth=depths[(height-1-i//width)*width+i%width])
               for i,value in enumerate(delta.tobytes()) if value and not vicinity[i]]
        require(0 < len(bad) <= 4096, 'strict pixel diagnostic inventory exceeds its bound')
        result = dict(name=name, strict_pixel_visibility_failure=str(error),
                      pixel_visibility_qualified=False, new_white_pixels=delta.histogram()[255],
                      wrong_material_pixels=len(bad), suspect_pixels=bad)
        report.setdefault('strict_pixel_visibility_failures', []).append(result)
        return result


def diagnosis_roi(suspects, size):
    width, height = size
    require(suspects and all(0 <= p['x'] < width and 0 <= p['y'] < height for p in suspects),
            'diagnosis pixels outside snapshot')
    left, right = max(0,min(p['x'] for p in suspects)-8), min(width,max(p['x'] for p in suspects)+9)
    top, bottom = max(0,min(p['y'] for p in suspects)-8), min(height,max(p['y'] for p in suspects)+9)
    require(right-left <= 128 and bottom-top <= 128, 'diagnosis suspect ROI exceeds bounded sample area')
    return [left, height-bottom, right-left, bottom-top]


def compare_sampling_control(diagnosis):
    """Sampling on/off must not alter the actual Painter-layer color or depth."""
    off, on = diagnosis['samples_off'], diagnosis['samples_on']
    require(off.get('complete') is True and on.get('complete') is True and off['identity'] == on['identity'],
            'sampling control is incomplete or changed request/source/camera')
    evidence = []
    for name in ('base_rgba', 'actual_rgba', 'base_depth', 'actual_depth'):
        a, b = Path(off['files'][name]), Path(on['files'][name])
        require(a != b and a.is_file() and b.is_file() and a.stat().st_size == b.stat().st_size,
                'sampling control artifact unavailable or aliased')
        with a.open('rb') as left, b.open('rb') as right:
            while True:
                data = left.read(65536)
                require(data == right.read(65536), 'sample capture changed actual Painter '+name)
                if not data:
                    break
        evidence.append(dict(aspect=name, off=str(a), on=str(b), sha256=sha256(a), bytes=a.stat().st_size))
    return dict(complete=True, actual_color_depth_equal=True, artifacts=evidence,
                scope='sample capture off/on; both diagnostic runs substitute a separate reference frame',
                candidate_performance_evidence=False, independent_membership=False)


def diagnose_current_draw(app, report, output, selected, finding, image_size):
    """No new selection: observe this exact production request, then detach."""
    result = report['draw_diagnosis'] = dict(complete=False, correctness_qualified=False,
        candidate_performance_evidence=False, independent_membership=False,
        strict_pixel_visibility_failure=finding['strict_pixel_visibility_failure'])
    before_page = page_value(app.state())
    try:
        roi = diagnosis_roi(finding['suspect_pixels'], image_size)
        app.op('page_fill_probe', action='attach', production_request=selected['request'],
               output=str(output/'production-draw-diagnosis'), roi_gl=roi, observation='activity')
        deadline = min(app.deadline, time.monotonic()+120)
        while True:
            app.op('render', observation='activity')
            receipt = app.op('page_fill_probe', action='state', observation='activity')['page_fill_probe']
            result['native'] = receipt
            if receipt.get('state') in ('complete', 'failed'):
                break
            require(time.monotonic() < deadline, 'production draw diagnosis exceeded finite deadline')
        require(receipt.get('complete') is True, 'production draw diagnosis incomplete: '+str(receipt.get('error')))
        identity = receipt['identity']
        for key, source in (('request','request'), ('parameter_generation','parameter_generation'),
                            ('source_mesh_revision','mesh_revision'), ('source_commit_revision','commit_revision'),
                            ('selected','selected'), ('edges','edges'), ('facet','facet')):
            require(identity[key] == selected[source], 'diagnostic identity differs from failed hover: '+key)
        result['sampling_control'] = compare_sampling_control(receipt)
        # Preserve independent endpoints/raster disagreement as data, without
        # preventing the raw GPU/sample inventory or the later Ctrl/Alt checks.
        result['reference_comparisons'] = {}
        for name in ('samples_off', 'samples_on'):
            try:
                result['reference_comparisons'][name] = compare_reference_raster(receipt[name], identity)
            except (ValueError, RuntimeError) as error:
                result['reference_comparisons'][name] = dict(complete=False, error=str(error))
        on = receipt['samples_on']
        result['gpu_samples'] = validate_gpu_probe(on['gpu_probe'], identity,
            on['oracle_manifest_path'], (output/'production-draw-sample-analysis').resolve())
        result['complete'] = True
    except Exception as error:
        result['error'] = str(error)
    finally:
        result['release'] = app.op('page_fill_probe', action='release', observation='activity')['page_fill_probe']
    require(page_value(app.state()) == before_page, 'draw diagnosis modified the complete authoritative Page')
    current = validate_ready(observation(app))
    require(all(current[key] == selected[key] for key in ('request','parameter_generation','commit_revision',
                'mesh_revision','facet','selected','edges')), 'draw diagnosis changed or replaced the production request')
    result['same_request_and_page_retained'] = True


def require_qualified_pixels(report):
    require(not report.get('strict_pixel_visibility_failures'),
            'strict pixel visibility remains unqualified; diagnostic geometry is not an independent membership oracle')


def wheel_checks(app, report, output):
    before_page = page_value(app.state())
    click_item(app, 'fill.edge_detection')
    # The earlier 0.1 mm brush intentionally leaves a subpixel component at the
    # original Fill seed. Give this visual scenario its own current-color seed.
    _, unhighlighted, unhighlighted_depth = hide_and_capture(app, output/'wheel-before-hover')
    wait_contour_retired(app)
    pixel = visible_orange_seed(unhighlighted, unhighlighted_depth, interior_radius=8)
    activity = app.op('state', observation='activity')['activity']
    point = original.to_client(pixel, activity, unhighlighted)
    report['wheel_seed'] = dict(pixel=pixel, client=point, material='orange', interior_radius_pixels=8)
    before = ready(app, point)
    _, image, depth = capture(app, output/'wheel-before-ctrl')
    before_visible = strict_contour_observation(report, 'before_ctrl', unhighlighted, image, unhighlighted_depth, depth)
    if before_visible.get('strict_pixel_visibility_failure'):
        diagnose_current_draw(app, report, output, before, before_visible, image.size)
    event = send_wheel(app, *point, 120, control=True)
    after = ready(app, point, newer_than=before)
    _, image, depth = capture(app, output/'wheel-after-ctrl')
    after_visible = strict_contour_observation(report, 'after_ctrl', unhighlighted, image, unhighlighted_depth, depth)
    _, zero_image, zero_depth = hide_and_capture(app, output/'clip-zero')
    hidden_retirement = wait_contour_retired(app)
    # Wheel input does not move the canvas raycast position back from the
    # screenshot's background point; restore a real hover before scrolling.
    alt_baseline = ready(app, point)
    events, probes = [], []
    result = report['wheel_interaction'] = dict(ctrl_dispatch=event, before=before, after=after,
        hidden_contour_retired=hidden_retirement, alt_baseline=alt_baseline,
        before_ctrl_visible_contour=before_visible, after_ctrl_visible_contour=after_visible,
        alt_dispatches=events, clip_probes=probes)
    previous = alt_baseline
    # Ratios start at the bounding sphere, not the nearest model surface.
    # Retain a finite 50-notch limit and require observed foreground depth.
    for _ in range(10):
        for _ in range(5):
            events.append(send_wheel(app, *point, 120, alt=True))
            app.op('render', observation='activity')
        deadline = min(app.deadline, time.monotonic()+35)
        while True:
            clipped = observation(app)
            require(clipped['state'] != 'rejected' and not clipped.get('error'),
                    'active clip rejected the production route')
            if clipped['state'] != 'pending':
                break
            require(time.monotonic() < deadline, 'active clip query did not settle')
            app.op('render', observation='activity')
            time.sleep(.02)
        require(events[-1]['parameters']['clip_ratio'] > 0, 'active clip value did not advance')
        if clipped['state'] == 'ready':
            require(clipped['request'] > previous['request'] and
                    clipped['parameter_generation'] > previous['parameter_generation'],
                    'active clip did not invalidate the production hover request')
            validate_ready(clipped)
        else:
            require(clipped['state'] == 'inactive' and clipped['mesh'] == -1 and
                    clipped['selected'] == clipped['edges'] == 0,
                    'clipped-away seed retained a stale region')
            clipped = wait_contour_retired(app)
        shot, _, clip_depth = capture(app, output/f'clip-step-{len(events):02d}')
        changed_pixels = changed_model_depth(zero_depth, clip_depth, zero_image.size)
        if clipped['state'] == 'inactive':
            pixel = report['wheel_seed']['pixel']
            require(seed_depth_changed(zero_depth, clip_depth, zero_image.size, (pixel['x'], pixel['y'])),
                    'clipped-away seed has no actual changed seed-depth evidence')
        require(page_value(app.state()) == before_page, 'read-only clip probe changed the complete Page')
        probes.append(dict(clip_ratio=events[-1]['parameters']['clip_ratio'], hover=clipped,
            snapshot=shot, changed_model_depth_pixels=changed_pixels, read_only_page_equal=True,
            seed_changed=clipped.get('facet') != alt_baseline.get('facet')))
        previous = clipped
        if changed_pixels >= 30:
            break
    require(changed_pixels >= 30, 'active Alt clipping did not change actual model depth within 50 notches')
    for _ in range(len(events)):
        restored = send_wheel(app, *point, -120, alt=True)
        app.op('render', observation='activity')
    require(abs(restored['parameters']['clip_ratio']) <= 1e-6, 'zero clipping was not restored by reverse wheel input')
    recovered = ready(app, point, newer_than=clipped)
    _, recovered_image, recovered_depth = capture(app, output/'clip-zero-recovered-hover')
    recovery_contour = strict_contour_observation(report, 'zero_clip_recovered', zero_image, recovered_image, zero_depth, recovered_depth)
    require(recovered['facet'] == alt_baseline['facet'] and recovered['mesh'] == alt_baseline['mesh'] and
            recovered['selected'] == alt_baseline['selected'] and recovered['edges'] == alt_baseline['edges'],
            'zero clipping did not restore the original seed/membership/boundary counts')
    click_item(app, 'fill.same_color')
    same_color = ready(app, point)
    require(page_value(app.state()) == before_page, 'read-only angle/clip interaction changed the complete Page')
    deferred_selectors(app.state())
    result.update(clipped=clipped, zero_clip_recovered=recovered,
        zero_recovery_visible_contour=recovery_contour, same_color_recovered=same_color,
        actual_depth_changed=True, read_only_page_equal=True,
        scope='real angle/clip step, request invalidation, actual clipped depth and zero recovery; not an independent clipped-membership oracle')


def exercise(app, output, report, *, interactions=True):
    live = LiveFillObservation('activity', verify_notifications=verify_notifications)
    app.op('select_all')
    loaded = app.settled(paint=False, timeout=180)
    require(len(loaded['volumes']) == 1 and loaded['volumes'][0]['source_facets'] == 8461756 and
            not loaded['volumes'][0]['annotation_empty'], 'original painted model differs')
    initial = enter_tool(app); deferred_selectors(initial)
    report['first_entry'] = observation(app)
    click_item(app, 'tool.fill'); click_item(app, 'fill.same_color'); click_item(app, 'palette.2')
    baseline = app.state(); deferred_selectors(baseline)
    _, image, depth = hide_and_capture(app, output/'before-hover')
    pixel = visible_orange_seed(image, depth)
    activity = app.op('state', observation='activity')['activity']
    point = original.to_client(pixel, activity, image)
    report['seed'] = dict(pixel=pixel, client=point)
    selected = ready(app, point)
    _, highlighted, highlighted_depth = capture(app, output/'first-hover')
    report['first_visible_contour'] = visible_contour(image, highlighted, depth, highlighted_depth, 'orange')
    require(page_value(app.state()) == page_value(baseline), 'read-only production hover changed the Page')
    report['first_hover'] = selected
    profile = ProfileEvidence(output/'app/paint.profile.log', app.process.pid)
    filled = fill(app, live, profile, report, output, 'first_fill', point, page_value(baseline), selected)
    live.op(app, 'undo'); undone = live.wait_settled(app, report, 'first_fill_undo')
    require(page_value(undone) == page_value(baseline), 'one Undo did not restore the complete pre-Fill Page')
    live.op(app, 'redo'); redone = live.wait_settled(app, report, 'first_fill_redo')
    require(page_value(redone) == page_value(filled), 'one Redo did not restore the complete post-Fill Page')
    report['first_fill_history'] = dict(undo_complete_page_equal=True, redo_complete_page_equal=True)

    # The same physical hit now lies in the newly painted component. A small
    # actual brush creates a new Page generation before the next default Fill.
    before_brush = ready(app, point)
    require(before_brush.get('contour_bytes', 0) > 0, 'brush transition has no live contour allocation')
    brushed = paint(app, live, report, point, 'version_changing_brush', 3, large=False)
    require(page_value(brushed) != page_value(filled), 'actual brush did not create a new Page')
    click_item(app, 'palette.4'); click_item(app, 'tool.fill'); click_item(app, 'fill.same_color')
    selected_again = ready(app, point)
    require(selected_again['commit_revision'] > selected['commit_revision'], 'hover kept the pre-brush Page version')
    filled_again = fill(app, live, profile, report, output, 'after_brush_fill', point, page_value(brushed), selected_again)
    live.op(app, 'undo'); undone_again = live.wait_settled(app, report, 'after_brush_fill_undo')
    require(page_value(undone_again) == page_value(brushed), 'post-brush Fill Undo did not restore the complete Page')
    live.op(app, 'redo'); redone_again = live.wait_settled(app, report, 'after_brush_fill_redo')
    require(page_value(redone_again) == page_value(filled_again), 'post-brush Fill Redo did not restore the complete Page')
    report['post_brush_history'] = dict(undo_complete_page_equal=True, redo_complete_page_equal=True)

    before_switch = ready(app, point)
    require(before_switch.get('contour_bytes', 0) > 0, 'tool transition has no live contour allocation')
    click_item(app, 'tool.sphere')
    report['tool_switch_retirement'] = dict(before=before_switch, after=wait_contour_retired(app))
    click_item(app, 'tool.fill'); click_item(app, 'fill.same_color')
    report['tool_roundtrip_hover'] = ready(app, point)
    stable = page_value(app.state())
    app.op('gizmo', target='none')
    app.settled(paint=False, logical_closed=True, timeout=180)
    report['after_exit'] = observation(app)
    require(report['after_exit']['state'] == 'inactive', 'exit left a live production hover')
    enter_tool(app)
    click_item(app, 'tool.fill'); click_item(app, 'fill.same_color')
    report['reentry_hover'] = ready(app, point)
    reentered = app.state(); deferred_selectors(reentered)
    require(page_value(reentered) == stable, 'exit/reentry changed complete Page semantics')
    report['lifecycle_complete'] = True
    if interactions:
        wheel_checks(app, report, output)
    else:
        report['wheel_interaction'] = dict(status='not_run', scope='separate interaction phase requested')
    profile.pump()
    require(not profile.paused and not profile.exact, 'default Fill route paused or materialized a complete CPU selector')
    report['profile_evidence'] = dict(paused=profile.paused, exact_selector_prepares=profile.exact,
                                    production=production_profile(profile.path, app.process.pid))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--application', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--same-color-only', action='store_true', help='report wheel phase not run; default covers both')
    parser.add_argument('--coexist-with-pid', type=int)
    args = parser.parse_args()
    output, executable = args.output.resolve(), args.application.resolve()
    require(output.is_relative_to(ROOT/'out') and not output.exists(), 'fresh owned output required')
    require(sha256(original.PROJECT) == original.ASSET_SHA, 'original painted asset changed')
    output.mkdir(parents=True)
    frozen = source_manifest(ROOT)
    shaders = bind_runtime_shaders(executable, ROOT/'resources/shaders')
    binaries = runtime_binary_manifest(executable)
    write_json(output/'source_manifest.json', frozen); write_json(output/'shader_manifest.json', shaders)
    report = dict(schema='production_page_fill_gui_v1', status='failed', acceptance_complete=False,
        performance_qualified=False, started_utc=utc_now(), case={}, source_sha256=manifest_digest(frozen),
        shader_sha256=manifest_digest(shaders), executable_sha256=sha256(executable),
        slicer_sha256=sha256(executable.with_name('CrealityPrint_Slicer.dll')), asset_sha256=original.ASSET_SHA,
        runtime_shaders=shaders, runtime_binaries=binaries,
        default_route=True, arm_commands_allowed=False, same_color_only=args.same_color_only)
    coexist = read_process_metadata(args.coexist_with_pid) if args.coexist_with_pid else None
    app = None
    with gpu_exclusive():
        report['external_before'] = verify_gui_policy(coexist)
        try:
            app = ProductionApplication.__new__(ProductionApplication)
            app.__init__(executable, output/'app', report['case'])
            loaded = app.request('trigger_load_project2', dict(file=str(original.PROJECT), discard_preset_changes=True), timeout=180)
            require(loaded['payload']['status'] == 'loaded', 'original project import failed')
            exercise(app, output, report, interactions=not args.same_color_only)
            report['behavior_complete'] = True
            require_qualified_pixels(report)
            report['status'] = 'passed_targeted_gui'
        except Exception as error:
            report['error'], report['traceback'] = str(error), traceback.format_exc()
        finally:
            write_json(output/'report.json', report)
            if app is not None:
                app.closing = True
                try:
                    if app.process is not None and app.process.poll() is None and app.channel is not None:
                        state = app.state()
                        if state.get('paint_on'):
                            if state['painter']['failed']:
                                app.op('undo'); app.settled(paint=True, timeout=120)
                            app.op('gizmo', target='none'); app.settled(paint=False, logical_closed=True, timeout=180)
                except Exception as error:
                    report['cleanup_error'] = str(error); report['status'] = 'failed'
                finally:
                    try:
                        app.close()
                    except Exception as error:
                        report['close_error'] = str(error); report['status'] = 'failed'
            try:
                report['external_after'] = verify_gui_policy(coexist)
                report['changed_inputs'] = changed_inputs(frozen, source_manifest(ROOT))
                current_shaders = bind_runtime_shaders(executable, ROOT/'resources/shaders')
                runtime_binary_manifest(executable, expected=binaries)
                require(not report['changed_inputs'] and shaders == current_shaders and
                        sha256(executable) == report['executable_sha256'] and
                        sha256(executable.with_name('CrealityPrint_Slicer.dll')) == report['slicer_sha256'],
                        'source/executable/shader changed during production GUI test')
            except Exception as error:
                report['identity_error'] = str(error); report['status'] = 'failed'
            report['finished_utc'] = utc_now(); write_json(output/'report.json', report)
    print(json.dumps({key:report.get(key) for key in ('status', 'error', 'cleanup_error')}))
    return 0 if report['status'] == 'passed_targeted_gui' else 1


if __name__ == '__main__':
    raise SystemExit(main())
