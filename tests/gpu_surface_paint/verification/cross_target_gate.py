"""Owned 8M MMU Height/brush -> Fuzzy brush -> ordinary Scene regression.

Only production wx actions and read-only observations are used. This standalone
stage never certifies full acceptance, GUI FPS or physical GPU memory residency.
"""
import argparse
from contextlib import nullcontext
import json
import math
import os
from pathlib import Path
import time

from gate_support import active_gui_processes, gpu_exclusive, sha256, utc_now, write_json
from evidence import Findings
from ledger import inspect_ledger, compare_declared
from gui_gate import (Application, identity, non_mmu_page_identity, paint_annotations,
                      require, require_gpu_stroke, require_unchanged_channels)
from large_height_gate import (COLORS, ENGINEERING_LIMITS, HEIGHT_Y_FRACTIONS,
    VIEWS, HeightApplication, IncompleteEvidence, ProcessSampler, audit_height_inputs,
    audit_phase_memory, capture, frame_data, geometry_parity, native_exit_receipt,
    native_records, phase, protocol_index, source_state, validate_asset, validate_bands,
    verify_exit_limits)
from thumbnail_save_evidence import actual_gpu_thumbnail_save, audit_gpu_thumbnail_save

HERE = Path(__file__).resolve().parent
SCENARIO = 'actual_gui_original_8m_mmu_height_brush_fuzzy_exit_v1'
# Reuse the pinned Height fixture's first two known surface hits. Application's
# real wx drag starts at the Height sampler's x=.65 point, then ends at x=.70.
DRAG_LANES = tuple((y-.35)/.15 for y in HEIGHT_Y_FRACTIONS[3][:2])
PHASES = ('import', 'enter_mmu', 'height_1', 'height_2', 'height_3',
          'mmu_drag_1', 'mmu_drag_2', 'exit_mmu', 'enter_fuzzy',
          'fuzzy_drag_1', 'fuzzy_drag_2', 'exit_fuzzy', 'reenter_fuzzy', 'save')
LIMITS = dict(ENGINEERING_LIMITS, retained_private_growth_bytes=4 << 30)
COVERAGE_LIMITS = [
    'Fixed real UI coordinates do not claim an exact replay of unknown user coordinates.',
    'Large cross-target 3MF cold reopen is not certified; actual save and thumbnail evidence are required.',
    'The first empty Fuzzy stroke uses raw empty annotation plus actual highlight/depth change, not an invented initial Page hash.',
    'Sampled private memory is not instantaneous Windows Job commit or physical VRAM residency.',
    'This standalone stage does not certify full acceptance, complete GUI FPS or other hardware/drivers.']


def color_parity(source, mmu, final):
    """Frozen original-source mask and real MMU frame, independent of owners."""
    geometry_parity(source, mmu)
    geometry_parity(source, final)
    original, depths = frame_data(source)
    expected, _ = frame_data(mmu)
    observed, _ = frame_data(final)
    mask = [p for p, z in enumerate(depths) if z < 1. and
            original[p*4+1] > original[p*4]+20 and original[p*4+1] > original[p*4+2]+20]
    changed = sum(expected[p*4:p*4+3] != observed[p*4:p*4+3] for p in mask)
    require(changed == 0, 'Ordinary Scene lost MMU color in '+str(changed)+' source pixels')
    return {'view': source['view'], 'model_pixels': len(mask), 'changed_pixels': changed,
            'source': source, 'mmu': mmu, 'final': final}


def visible_fuzzy_change(source, before, after):
    # Hiding the bed legitimately changes Fuzzy's Z clipping range. The frozen
    # ordinary Scene supplies XY coverage only, never comparable normalized Z.
    def same_values(a, b, indices):
        return len(a) == len(b) == 16 and all(
            math.isclose(a[i], b[i], rel_tol=1e-12, abs_tol=1e-12) for i in indices)
    xy_rows = (*range(8), *range(12, 16))
    for frame in (before, after):
        require(all(source[k] == frame[k] for k in ('width', 'height', 'view')) and
                source['camera']['viewport'] == frame['camera']['viewport'] and
                same_values(source['camera']['view'], frame['camera']['view'], range(16)) and
                same_values(source['camera']['projection'], frame['camera']['projection'], xy_rows),
                'Frozen source XY mask requires the same view, XY projection, viewport and dimensions')
    require(all(same_values(before['camera'][k], after['camera'][k], range(16)) for k in ('view', 'projection')) and
            before['camera']['viewport'] == after['camera']['viewport'],
            'Fuzzy camera changed between the first-stroke raw frames')
    original, depths = frame_data(source)
    old, old_z = frame_data(before); new, new_z = frame_data(after)
    mask = [p for p, z in enumerate(depths) if z < 1. and
            original[p*4+1] > original[p*4]+20 and original[p*4+1] > original[p*4+2]+20]
    require(len(mask) >= max(256, len(depths)//2000), 'Original source has no substantial independent XY mask')
    depth_changed = sum(abs(old_z[p]-new_z[p]) > 1e-5 for p in mask)
    require(depth_changed/len(mask) <= 1e-4, 'Same-camera Fuzzy depth changed beyond the original geometry thresholds')
    green = lambda pixels, p: pixels[p*4+1] > pixels[p*4]+20 and pixels[p*4+1] > pixels[p*4+2]+20
    changed = sum(old[p*4:p*4+3] != new[p*4:p*4+3] for p in mask)
    highlights = sum(green(new, p) and not green(old, p) for p in mask)
    require(changed > 0 and highlights > 0, 'First real stroke produced no visible Fuzzy highlight change')
    return {'changed_pixels': changed, 'new_highlight_pixels': highlights, 'model_pixels': len(mask),
            'depth_changed_pixels': depth_changed, 'depth_changed_fraction': depth_changed/len(mask),
            'depth_epsilon': 1e-5, 'depth_changed_fraction_limit': 1e-4}


def _semantic(state, target):
    # Never compare a structural Store hash with a PageSemantic hash.
    meshes = state.get('painter', {}).get('meshes', [])
    if not meshes or not all(m.get('residency_semantic_valid') for m in meshes):
        raise IncompleteEvidence('Missing actual PageSemantic V2 baseline for '+target)
    require(state.get('painter_kind') == target, 'Semantic witness belongs to another painter')
    return non_mmu_page_identity(state) if target == 'fuzzy' else identity(state)


def _same_channels(actual, declared):
    # Annotation witness rows are tuples in memory and arrays after JSON IO.
    return json.dumps(actual, sort_keys=True) == json.dumps(declared, sort_keys=True)


def audit_retained_lineage(case, responses, phases):
    before_exit = responses[phases['exit_fuzzy']['exit_binding']['baseline_request_id']]['state']
    require(_semantic(before_exit, 'fuzzy') == case['fuzzy_identity'],
            'Fuzzy summary differs from the raw pre-exit Page')
    before_save = responses[case['save_receipt']['request_binding']['before_request_id']]['state']
    require(_same_channels(paint_annotations(before_save), case['final_annotations']),
            'Published channels differ from the raw pre-save annotations')


def _native_fuzzy_exit(protocol, profile, pid, binding):
    requests, responses, positions, _ = protocol_index(protocol, pid)
    before_id, exit_id, after_id = (binding[k] for k in
        ('baseline_request_id', 'exit_request_id', 'observed_request_id'))
    before, after = (responses[k]['state'] for k in (before_id, after_id))
    require(requests[before_id]['op'] == requests[after_id]['op'] == 'state' and
            requests[exit_id]['op'] == 'gizmo' and requests[exit_id]['target'] == 'none' and
            positions[before_id] < positions[exit_id] < positions[after_id], 'Fuzzy exit request binding differs')
    require(before['painter_kind'] == 'fuzzy' and before['painter_on'] and
            not after['painter_on'] and after['gizmo_name'] == 'none' and after['project_page_state'] == 0,
            'Fuzzy toolbar exit did not finish its real manager lifecycle')
    require(all(requests[k]['op'] in ('state', 'render') for k in requests
                if positions[exit_id] < positions[k] < positions[after_id]), 'Mutation intervened in Fuzzy exit')
    source_state(after)
    old, new = paint_annotations(before), paint_annotations(after)
    require_unchanged_channels(old, new, 'fuzzy')
    require(all(not row[2] for row in new['fuzzy']) and new['fuzzy'] != old['fuzzy'],
            'Fuzzy exit lost its actual published annotation')
    rows = [r for r in native_records(profile, pid)
            if binding['native_after_seq'] < int(r['seq']) <= binding['native_through_seq']]
    starts = [r for r in rows if r.get('phase') == 'gpu_paint_conversion' and
              r.get('result') == 'started' and r.get('entering') == '0']
    ready = [r for r in rows if r.get('phase') == 'gpu_paint_conversion' and
             r.get('result') == 'ready' and r.get('entering') == '0']
    require(len(starts) == len(ready) == 1, 'Missing or duplicate native Fuzzy exit timestamps')
    start, end = starts[0], ready[0]
    require(start['object_id'] == end['object_id'] == str(before['volumes'][0]['object_id']) and
            int(start['seq']) < int(end['seq']) and end.get('scene_presented') == '1' and
            after['scene']['present_count'] >= int(end['scene_present_count']) > before['scene']['present_count'] and
            after['scene']['presented_frame_serial'] >= int(end['presented_frame_serial']),
            'Native Fuzzy completion lacks its current complete Scene presentation')
    return {'schema': 'production_exit_scene_and_model_ready_v1', 'native_pid': pid,
            'target': 'fuzzy', 'elapsed_ms': (int(end['ts_us'])-int(start['ts_us']))/1000.,
            'started': start, 'ready': end}


def exit_scene_ready(before, observed, rows, binding):
    """An Off/idle gizmo is not an ordinary Scene presentation receipt."""
    starts = [r for r in rows if r.get('phase') == 'gpu_paint_conversion' and
              r.get('result') == 'started' and r.get('entering') == '0']
    ordinal = binding['exit_ordinal']
    if len(starts) != ordinal or ordinal < 1:
        return False
    start = starts[ordinal-1]
    obj = str(before['volumes'][0]['object_id'])
    if int(start['seq']) <= binding['native_after_seq'] or start.get('object_id') != obj:
        return False
    later = [int(r['seq']) for r in rows if r.get('phase') == 'gpu_paint_conversion' and
             r.get('result') == 'started' and int(r['seq']) > int(start['seq'])]
    boundary = min(later, default=2**64)
    ready = [r for r in rows if r.get('phase') == 'gpu_paint_conversion' and
             r.get('result') == 'ready' and r.get('entering') == '0' and
             int(start['seq']) < int(r['seq']) < boundary]
    if len(ready) != 1:
        return False
    end = ready[0]
    return (end.get('object_id') == obj and int(end['ts_us']) > int(start['ts_us']) and
            end.get('scene_presented') == '1' and
            observed['scene']['present_count'] >= int(end['scene_present_count']) > before['scene']['present_count'] and
            observed['scene']['presented_frame_serial'] >= int(end['presented_frame_serial']))


def retained_growth(phases, stream):
    """Exact fenced samples, not process lifetime high water or a reset baseline."""
    def final_sample(name):
        ordinal = phases[name]['memory']['phase_end_fence']['sample_through_ordinal']
        return next(row for row in stream['samples'] if row['sample_ordinal'] == ordinal)
    baseline, final = final_sample('exit_mmu'), final_sample('exit_fuzzy')
    growth = max(0, final['private_bytes']-baseline['private_bytes'])
    require(growth <= LIMITS['retained_private_growth_bytes'],
            'Retained cross-target private memory grew beyond the 4 GiB budget')
    return {'baseline_sample': baseline, 'final_sample': final, 'growth_bytes': growth,
            'limit_bytes': LIMITS['retained_private_growth_bytes']}


def audit_gl_ledger(profile, pid, declared):
    findings = Findings()
    actual = inspect_ledger(Path(profile), findings, SCENARIO)
    compare_declared(declared, actual, findings, SCENARIO, 'Cross-target GL lifetimes')
    require(actual['verification_passed'] and actual['processes'] == [pid] and
            findings.failed == findings.incomplete == 0, 'Raw GL lifetime evidence differs: '+str(findings.items))
    return actual


def audit_frame_view(frame, view, requests, positions):
    point = positions[frame['request_id']]
    previous = [key for key, request in requests.items() if request['op'] == 'view' and positions[key] < point]
    require(frame['view'] == view and previous, 'Frame view metadata has no actual view request')
    request = requests[max(previous, key=positions.get)]
    require(request.get('direction') == view and request.get('fit') == 'selection',
            'Frame view does not match the preceding actual view request')


def audit_first_fuzzy_frames(case, requests, responses, positions):
    first = case['first_fuzzy_frames']
    before_id, after_id = (first[k]['request_id'] for k in ('before', 'after'))
    before, after = (responses[k]['state'] for k in (before_id, after_id))
    require(all(s.get('painter_on') is True and s.get('painter_kind') == 'fuzzy' for s in (before, after)),
            'First-stroke snapshots must both observe the active Fuzzy painter')
    drag, second = case['drags'][2:4]
    entries = [key for key, request in requests.items() if request['op'] == 'gizmo' and
               positions[key] < positions[before_id]]
    require(entries, 'First Fuzzy snapshot has no real toolbar entry')
    entry = max(entries, key=positions.get)
    require(requests[entry]['target'] == 'fuzzy' and positions[entry] < positions[before_id] <
            positions[drag['before_request_id']] < positions[drag['after_request_id']] <
            positions[after_id] < positions[second['before_request_id']],
            'First Fuzzy frames do not surround exactly the first stroke in its current session')
    require(all(row[2] for row in paint_annotations(before)['fuzzy']), 'First Fuzzy frame lacks a raw empty target')
    require(_semantic(after, 'fuzzy') == _semantic(responses[drag['after_request_id']]['state'], 'fuzzy'),
            'First Fuzzy frame is not the committed first-stroke Page')
    for key, request in requests.items():
        point = positions[key]
        if not positions[before_id] < point < positions[after_id]: continue
        if request['op'] in ('state', 'render'): continue
        require(request['op'] == 'mouse', 'A different action intervened between first Fuzzy frames')
        stroke_input = positions[drag['before_request_id']] < point < positions[drag['after_request_id']]
        hide_cursor = (point > positions[drag['after_request_id']] and request.get('event') == 'move' and
                       request.get('x') == request.get('y') == 1 and
                       not any(request.get(k) for k in ('left', 'right', 'middle')))
        require(stroke_input or hide_cursor, 'Unrelated mouse input intervened between first Fuzzy frames')
    for snapshot_id in (before_id, after_id):
        mouse = [key for key, request in requests.items() if request['op'] == 'mouse' and positions[key] < positions[snapshot_id]]
        last = requests[max(mouse, key=positions.get)]
        require(last.get('event') == 'move' and last.get('x') == last.get('y') == 1 and
                not any(last.get(k) for k in ('left', 'right', 'middle')), 'Fuzzy snapshot did not hide the hover brush')


def drag_points(state, lane):
    points = state['selection_projected_corners']
    require(len(points) == 8, 'A real selected source projection is required for the drag')
    xs, ys = zip(*points); canvas = state['canvas']
    sx = canvas['client_width']/canvas['render_width']
    sy = canvas['client_height']/canvas['render_height']
    return (round((min(xs)+(max(xs)-min(xs))*.65)*sx),
            round((min(xs)+(max(xs)-min(xs))*.70)*sx),
            round((min(ys)+(max(ys)-min(ys))*(.35+lane*.15))*sy))


def _sphere(app, target):
    Application.click(app, 'tool.sphere', painter=target)
    app.op('ui', id='cursor.radius', event='move', x_fraction=1.); app.op('render')
    try:
        app.op('ui', id='cursor.radius', event='left_down', x_fraction=1.); app.op('render')
    finally:
        app.op('ui', id='cursor.radius', event='left_up', x_fraction=1.); app.op('render')
    state = app.settled(painter=target)
    require(state['ui']['rects']['tool.sphere']['selected'] and
            abs(state['painter']['cursor_radius']-8.) < 1e-6, 'Real Sphere brush did not reach radius 8 mm')


def _drag(app, target, lane, *, first_fuzzy=False):
    before = app.state(); before_id = app.last_request_id
    previous = None if first_fuzzy else _semantic(before, target)
    if first_fuzzy:
        require(target == 'fuzzy' and all(row[2] for row in paint_annotations(before)['fuzzy']),
                'First Fuzzy stroke did not start from its raw empty annotation')
    require(before['ui']['rects']['tool.sphere']['selected'] and
            abs(before['painter']['cursor_radius']-8.) < 1e-6, 'Drag lacks the real Sphere radius 8 setting')
    start, end, y = drag_points(before, lane)
    app.op('mouse', event='move', x=start, y=y); app.op('render')
    down_id = f'r{app.sequence+1:05d}'
    try:
        down = app.op('mouse', event='left_down', x=start, y=y)['state']['painter']
        if 'capturing_buttons' not in down:
            raise IncompleteEvidence('Down lacks its raw held-button observation')
        require(down['capturing_buttons'] != 0, 'Real Sphere Down did not capture the held button at the known surface hit')
        app.op('render')
        for step in range(1, 7):
            app.op('mouse', event='drag', x=round(start+(end-start)*step/6), y=y, left=True)
            app.op('render')
    finally:
        app.op('mouse', event='left_up', x=end, y=y)
    app.settled(painter=target)
    after = app.state()
    require(after['painter']['last_stroke']['stroke_id'] != before['painter']['last_stroke']['stroke_id'],
            'Real Sphere drag did not create a new stroke; an older GPU profile cannot certify it')
    require_gpu_stroke(after)
    current = _semantic(after, target)
    if not first_fuzzy:
        require(current != previous, 'Real Sphere drag did not change committed Page semantics')
    return {'target': target, 'lane': lane, 'before_request_id': before_id,
            'down_request_id': down_id, 'after_request_id': app.last_request_id, 'first_fuzzy': first_fuzzy}


def _exit(app, sampler, case, target):
    with phase(app, sampler, case, 'exit_'+target) as item:
        before = app.state(); before_id = app.last_request_id
        rows = native_records(app.directory/'paint.profile.log', app.process.pid)
        binding = {'baseline_request_id': before_id,
                   'native_after_seq': max((int(r['seq']) for r in rows), default=0),
                   'exit_ordinal': 1+sum(r.get('phase') == 'gpu_paint_conversion' and
                       r.get('result') == 'started' and r.get('entering') == '0' for r in rows),
                   'exit_request_id': f'r{app.sequence+1:05d}'}
        deadline = time.monotonic()+ENGINEERING_LIMITS['exit_elapsed_ms']/1000.
        app.op('gizmo', target='none')
        while True:
            state = app.settled(paint=False, cut=False, painter=False, logical_closed=True,
                                timeout=max(.05, deadline-time.monotonic()))
            rows = native_records(app.directory/'paint.profile.log', app.process.pid)
            if exit_scene_ready(before, state, rows, binding):
                # Seal a fresh complete observation after the native ready has
                # actually been seen, not an earlier Off/idle response.
                state = app.state()
                rows = native_records(app.directory/'paint.profile.log', app.process.pid)
                if exit_scene_ready(before, state, rows, binding):
                    break
            require(time.monotonic() < deadline,
                    'Actual exit did not present its complete ordinary Scene and native ready within 30 s')
            time.sleep(.05)
        binding['observed_request_id'] = app.last_request_id
        binding['native_through_seq'] = max(int(r['seq']) for r in rows)
        source = source_state(state)
        require(source['legacy_model_count'] == source['legacy_indices'] == 0,
                'Cross-target exit expanded legacy MMU triangles')
        item['exit_binding'] = binding
    reader = native_exit_receipt if target == 'mmu' else _native_fuzzy_exit
    item['production_exit'] = reader(app.directory/'protocol.jsonl', app.directory/'paint.profile.log',
                                     app.process.pid, binding)
    verify_exit_limits(item)
    return state


def _captures(app, directory, prefix):
    app.op('mouse', event='move', x=1, y=1)
    app.op('render')
    frames = {}
    for view in VIEWS:
        frames[view] = capture(app, directory, prefix+'-'+view, view)
        frames[view]['request_id'] = app.last_request_id
    return frames


def _fuzzy_frame(app, directory, name):
    app.op('mouse', event='move', x=1, y=1)
    app.op('render')
    app.settled(painter='fuzzy')
    raw = app.op('snapshot', prefix=str(directory/name))
    frame = raw['snapshot']
    frame.update(camera=raw['state']['camera'], scene=raw['state']['scene'], view='front',
                 request_id=app.last_request_id, rgba_sha256=sha256(frame['rgba_path']),
                 depth_sha256=sha256(frame['depth_path']))
    return frame


def run_case(application, directory, case, asset):
    app = sampler = None
    case.update(id=SCENARIO, status='incomplete', phases=[], requires_gpu_lifetime_evidence=True)
    try:
        app = HeightApplication.__new__(HeightApplication)
        app.__init__(application, directory, case, filament_colors=COLORS)
        sampler = ProcessSampler(app.process, directory/'process-memory.jsonl'); sampler.start()
        with phase(app, sampler, case, 'import'):
            loaded = app.request('trigger_load_project2', {'file': str(asset), 'discard_preset_changes': True}, timeout=600)
            require(loaded['payload']['status'] == 'loaded', 'Pinned original STL did not load')
            app.op('select_all'); app.op('render'); app.settled(paint=False)
        initial = app.state(); source_state(initial)
        require(all(row[2] for values in paint_annotations(initial).values() for row in values),
                'Original STL unexpectedly contains paint annotations')
        case['frames'] = {'source': _captures(app, directory, 'source')}
        with phase(app, sampler, case, 'enter_mmu'):
            app.enter(); app.height_max()
        case['height_inputs'] = []
        for n, y in enumerate(HEIGHT_Y_FRACTIONS[3], 1):
            with phase(app, sampler, case, 'height_'+str(n)):
                app.click('palette.'+str(n+1))
                _, receipt = app.height_stroke(y, n+1)
                case['height_inputs'].append(receipt)
        _sphere(app, 'paint')
        case['drags'] = []
        for n in range(2):
            with phase(app, sampler, case, 'mmu_drag_'+str(n+1)):
                case['drags'].append(_drag(app, 'paint', DRAG_LANES[n]))
        case['mmu_identity'] = _semantic(app.state(), 'paint')
        mmu = _exit(app, sampler, case, 'mmu')
        case['mmu_annotations'] = paint_annotations(mmu)
        case['frames']['mmu'] = _captures(app, directory, 'mmu')
        with phase(app, sampler, case, 'enter_fuzzy'):
            app.enter('fuzzy'); _sphere(app, 'fuzzy')
        case['first_fuzzy_frames'] = {'before': _fuzzy_frame(app, directory, 'fuzzy-before')}
        for n in range(2):
            with phase(app, sampler, case, 'fuzzy_drag_'+str(n+1)):
                case['drags'].append(_drag(app, 'fuzzy', DRAG_LANES[n], first_fuzzy=n == 0))
                require_unchanged_channels(case['mmu_annotations'], paint_annotations(app.state()), 'fuzzy')
            if n == 0:
                case['first_fuzzy_frames']['after'] = _fuzzy_frame(app, directory, 'fuzzy-after')
                case['first_fuzzy_change'] = visible_fuzzy_change(case['frames']['source']['front'],
                    case['first_fuzzy_frames']['before'], case['first_fuzzy_frames']['after'])
        case['fuzzy_identity'] = _semantic(app.state(), 'fuzzy')
        final = _exit(app, sampler, case, 'fuzzy')
        case['final_annotations'] = paint_annotations(final)
        require_unchanged_channels(case['mmu_annotations'], case['final_annotations'], 'fuzzy')
        case['frames']['final'] = _captures(app, directory, 'final')
        case['color'] = [color_parity(case['frames']['source'][v], case['frames']['mmu'][v],
                                     case['frames']['final'][v]) for v in VIEWS]
        with phase(app, sampler, case, 'reenter_fuzzy'):
            reentered = app.enter('fuzzy')
            require(_semantic(reentered, 'fuzzy') == case['fuzzy_identity'], 'Fuzzy reentry changed Page semantics')
            require(paint_annotations(reentered) == case['final_annotations'], 'Fuzzy reentry changed annotation contents')
            case['reentry_request_id'] = app.last_request_id
            app.op('gizmo', target='none'); closed = app.settled(painter=False, logical_closed=True)
            require(paint_annotations(closed) == case['final_annotations'], 'Second Fuzzy close changed annotations')
        with phase(app, sampler, case, 'save'):
            case['saved_project'] = str(directory/'cross-target-saved.3mf')
            case['save_receipt'] = actual_gpu_thumbnail_save(app, directory, Path(case['saved_project']))
        case['status'] = 'passed'
    except IncompleteEvidence as error:
        case.update(status='incomplete', error=str(error))
    except Exception as error:
        case.update(status='failed', error=str(error))
    finally:
        if app:
            try: app.close()
            except Exception as error: case.update(status='failed', cleanup_error=str(error))
        if sampler:
            case['process_memory_evidence'] = sampler.close()
            if sampler.memory_guard_failure or sampler.errors or sampler.sampler_errors:
                case.update(status='failed', memory_guard_failure=sampler.memory_guard_failure,
                            memory_errors=sampler.errors+sampler.sampler_errors)
            if case['status'] == 'passed':
                try:
                    evidence = case['process_memory_evidence']
                    phases = {p['id']: p for p in case['phases']}
                    stream = audit_phase_memory([json.loads(line) for line in
                        Path(evidence['path']).read_text(encoding='utf-8').splitlines()], app.process.pid, evidence, phases)
                    case['retained_memory'] = retained_growth(phases, stream)
                except Exception as error: case.update(status='failed', memory_evidence_error=str(error))
        if app:
            for name in ('protocol.jsonl', 'paint.profile.log'):
                if (directory/name).is_file(): case[name+'_sha256'] = sha256(directory/name)
        write_json(directory/'case-report.json', case)


def audit_report(report, source_digest, executable_digest):
    """Re-read raw GUI, native, memory, frames and saved archive evidence."""
    issues = []; status = 'incomplete'
    try:
        case = report.get('case')
        if not case: raise IncompleteEvidence('Missing owned cross-target business case and raw evidence')
        require(report['scenario'] == SCENARIO and report['source_manifest_sha256'] == source_digest and
                report['executable_sha256'] == executable_digest and report['engineering_limits'] == LIMITS,
                'Cross-target source, executable, scenario or engineering limits differ')
        require(sha256(report['asset_manifest']) == report['asset_manifest_sha256'] and
                validate_asset(report['asset']['path'], report['asset_manifest']) == report['asset'],
                'Pinned original asset or manifest bytes differ')
        require(case['status'] != 'failed', 'Actual cross-target business case failed: '+str(case.get('error')))
        if case['status'] != 'passed': raise IncompleteEvidence(str(case.get('error', 'Business sequence did not complete')))
        require(case['native_pid'] > 0 and case['executable_sha256'] == executable_digest and
                case['exit_code'] == 0 and not case.get('cleanup_error') and
                not case.get('first_paint_warning') and not case.get('product_failure'), 'Owned process did not finish naturally')
        pid, directory = case['native_pid'], Path(case['artifact_directory'])
        require(directory.resolve() == (Path(report['output'])/'cross').resolve(), 'Case artifacts escape this stage')
        protocol, profile = directory/'protocol.jsonl', directory/'paint.profile.log'
        for name in ('protocol.jsonl', 'paint.profile.log'):
            require(sha256(directory/name) == case[name+'_sha256'], 'Raw cross-target artifact changed: '+name)
        require(case['profile_sha256'] == case['paint.profile.log_sha256'], 'Declared profile SHA differs from the actual ledger source')
        requests, responses, positions, rows = protocol_index(protocol, pid)
        imports = [r.get('value', {}).get('payload', {}).get('file') for r in rows
                   if r.get('kind') == 'request' and r.get('value', {}).get('command') == 'trigger_load_project2']
        require(len(imports) == 1 and Path(imports[0]).resolve() == Path(report['asset']['path']).resolve(),
                'Raw production import does not use the pinned original STL')
        phases = {p['id']: p for p in case['phases']}
        require(len(phases) == len(case['phases']) and set(phases) == set(PHASES), 'Business phase inventory differs')
        memory = case['process_memory_evidence']
        require(Path(memory['path']).resolve().parent == directory.resolve() and
                Path(case['saved_project']).resolve().parent == directory.resolve(), 'Memory/save artifacts escape this case')
        require(not memory.get('memory_guard_failure') and sha256(memory['path']) == memory['sha256'], 'Raw memory evidence differs')
        stream = audit_phase_memory([json.loads(line) for line in Path(memory['path']).read_text(encoding='utf-8').splitlines()],
                                    pid, memory, phases)
        require(retained_growth(phases, stream) == case['retained_memory'], 'Raw retained-memory samples differ from summary')
        audit_gl_ledger(profile, pid, case['gl_buffer_lifetimes'])
        mmu_exit = phases['exit_mmu']
        mmu_receipt = native_exit_receipt(protocol, profile, pid, mmu_exit['exit_binding'])
        require(mmu_receipt == mmu_exit['production_exit'], 'Native MMU exit receipt differs')
        bands = audit_height_inputs(protocol, profile, pid, case['height_inputs'], 3,
            native_seq_through=mmu_exit['exit_binding']['native_after_seq']); validate_bands(bands, 3)
        require([r['target'] for r in case['drags']] == ['paint', 'paint', 'fuzzy', 'fuzzy'], 'Required drag sequence differs')
        require([r['lane'] for r in case['drags']] == list(DRAG_LANES)*2, 'Pinned known-surface drag coordinates differ')
        require([d['first_fuzzy'] for d in case['drags']] == [False, False, True, False], 'First Fuzzy oracle inventory differs')
        for drag in case['drags']:
            lo, hi = drag['before_request_id'], drag['after_request_id']
            before, after = responses[lo]['state'], responses[hi]['state']
            mouse = [r for key, r in requests.items() if positions[lo] < positions[key] < positions[hi] and r['op'] == 'mouse']
            require([r['event'] for r in mouse] == ['move', 'left_down']+['drag']*6+['left_up'], 'Drag is not the real wx stroke sequence')
            start, end, y = drag_points(before, drag['lane'])
            require([(r['x'], r['y']) for r in mouse] == [(start, y), (start, y)]+
                    [(round(start+(end-start)*step/6), y) for step in range(1, 7)]+[(end, y)] and
                    all(r.get('left') is True for r in mouse[2:-1]), 'Raw drag missed the pinned known-surface path')
            down_id = drag['down_request_id']
            require(requests[down_id] == mouse[1] and responses[down_id]['state']['painter']['capturing_buttons'] != 0,
                    'Raw Sphere Down did not capture its held button')
            require(before['ui']['rects']['tool.sphere']['selected'] and
                    abs(before['painter']['cursor_radius']-8.) < 1e-6, 'Raw drag lacks actual Sphere radius 8')
            require_gpu_stroke(after)
            require(after['painter']['last_stroke']['stroke_id'] != before['painter']['last_stroke']['stroke_id'],
                    'Raw Sphere evidence reuses an older GPU stroke profile')
            current = _semantic(after, drag['target'])
            if drag['first_fuzzy']:
                require(all(row[2] for row in paint_annotations(before)['fuzzy']), 'Raw first Fuzzy annotation was not empty')
            else:
                require(current != _semantic(before, drag['target']), 'Raw drag did not change Page semantics')
        for target, reader in (('mmu', native_exit_receipt), ('fuzzy', _native_fuzzy_exit)):
            item = phases['exit_'+target]
            actual = mmu_receipt if target == 'mmu' else reader(protocol, profile, pid, item['exit_binding'])
            require(actual == item['production_exit'], 'Native exit receipt differs')
            verify_exit_limits(item)
            state = responses[item['exit_binding']['observed_request_id']]['state']
            source = source_state(state)
            require(source['legacy_model_count'] == source['legacy_indices'] == 0, 'Exit expanded legacy triangles')
        mmu_id = phases['exit_mmu']['exit_binding']['observed_request_id']
        final_id = phases['exit_fuzzy']['exit_binding']['observed_request_id']
        gizmos = [r['target'] for r in requests.values() if r['op'] == 'gizmo']
        require(gizmos == ['paint', 'none', 'fuzzy', 'none', 'fuzzy', 'none'], 'Required same-process cross-target lifecycle differs')
        require(not any(r['op'] in ('undo', 'redo', 'save') for key, r in requests.items()
                        if positions[key] < positions[final_id]), 'History/save changed the reported reproduction sequence')
        order = [r['down_request_id'] for r in case['height_inputs']] + [d['before_request_id'] for d in case['drags']]
        require([positions[k] for k in order] == sorted(positions[k] for k in order) and
                positions[case['drags'][1]['after_request_id']] < positions[mmu_id] <
                positions[case['drags'][2]['before_request_id']] < positions[final_id], 'Height/drag/exit order differs')
        mmu, final = paint_annotations(responses[mmu_id]['state']), paint_annotations(responses[final_id]['state'])
        require(_same_channels(mmu, case['mmu_annotations']) and _same_channels(final, case['final_annotations']),
                'Published channel witnesses differ from raw states')
        require_unchanged_channels(mmu, final, 'fuzzy')
        require(all(not row[2] for row in mmu['paint']) and all(not row[2] for row in final['fuzzy']), 'A required painted channel is empty')
        reentered = responses[case['reentry_request_id']]['state']
        require(_semantic(reentered, 'fuzzy') == case['fuzzy_identity'] and paint_annotations(reentered) == final,
                'Raw Fuzzy reentry changed painted content')
        audit_retained_lineage(case, responses, phases)
        frames = []
        for kind in ('source', 'mmu', 'final'):
            require(set(case['frames'][kind]) == set(VIEWS), 'Missing mandatory raw Scene views')
            require(len({f['request_id'] for f in case['frames'][kind].values()}) == len(VIEWS),
                    'Required ordinary Scene views reuse a snapshot')
            for view, frame in case['frames'][kind].items():
                audit_frame_view(frame, view, requests, positions)
                require(responses[frame['request_id']]['state']['ui']['input']['mouse_pos'] == {'x': 1., 'y': 1.},
                        'Ordinary Scene snapshot did not retain the real pointer-away preparation')
            frames.extend(case['frames'][kind].values())
        require(set(case['first_fuzzy_frames']) == {'before', 'after'}, 'First Fuzzy raw frames are missing')
        frames.extend(case['first_fuzzy_frames'].values())
        for frame in frames:
            require(all(Path(frame[k]).resolve().parent == directory.resolve() for k in ('rgba_path', 'depth_path')),
                    'Raw frame path escapes this case')
            raw = responses[frame['request_id']]
            require(requests[frame['request_id']]['op'] == 'snapshot' and
                    all(frame[k] == v for k, v in raw['snapshot'].items()) and
                    frame['camera'] == raw['state']['camera'] and frame['scene'] == raw['state']['scene'],
                    'Frame is not bound to the actual production pre-swap snapshot')
        require(max(positions[f['request_id']] for f in case['frames']['source'].values()) <
                positions[case['height_inputs'][0]['down_request_id']] and
                all(positions[mmu_id] < positions[f['request_id']] < positions[case['drags'][2]['before_request_id']]
                    for f in case['frames']['mmu'].values()) and
                all(positions[final_id] < positions[f['request_id']] < positions[case['reentry_request_id']]
                    for f in case['frames']['final'].values()), 'Reference Scene frames do not surround the actual target transitions')
        first = case['first_fuzzy_frames']
        for frame in first.values(): audit_frame_view(frame, 'front', requests, positions)
        audit_first_fuzzy_frames(case, requests, responses, positions)
        require(visible_fuzzy_change(case['frames']['source']['front'], first['before'], first['after']) ==
                case['first_fuzzy_change'], 'First Fuzzy highlight summary differs from raw pixels')
        derived = [color_parity(case['frames']['source'][v], case['frames']['mmu'][v], case['frames']['final'][v]) for v in VIEWS]
        require(derived == case['color'], 'Raw color/depth evidence differs from its summary')
        receipt = case['save_receipt']
        require(audit_gpu_thumbnail_save(protocol, profile, pid, receipt['request_binding'], case['saved_project']) == receipt,
                'Actual saved 3MF/thumbnail proof differs')
        status = 'passed'
    except (IncompleteEvidence, FileNotFoundError, KeyError) as error:
        issues.append(str(error))
    except Exception as error:
        status = 'failed'; issues.append(str(error))
    return {'status': status, 'stage_complete': status == 'passed', 'issues': issues}


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--application', required=True)
    parser.add_argument('--asset', required=True)
    parser.add_argument('--asset-manifest', default=str(HERE/'assets_manifest.json'))
    parser.add_argument('--output', required=True)
    parser.add_argument('--source-digest', required=True)
    parser.add_argument('--parent-gate-lock', action='store_true')
    args = parser.parse_args(argv)
    directory = Path(args.output).resolve()
    if directory.exists(): parser.error('Cross-target evidence requires a new output directory')
    directory.mkdir(parents=True)
    report = {'schema_version': 1, 'scenario': SCENARIO, 'status': 'incomplete', 'stage_complete': False,
              'acceptance_complete': False, 'source_manifest_sha256': args.source_digest,
              'engineering_limits': LIMITS, 'coverage_limits': COVERAGE_LIMITS, 'started_utc': utc_now(),
              'output': str(directory), 'asset_manifest': str(Path(args.asset_manifest).resolve())}
    try:
        if os.name != 'nt': raise IncompleteEvidence('Actual cross-target GUI requires Windows')
        report['asset'] = validate_asset(args.asset, args.asset_manifest)
        report['asset_manifest_sha256'] = sha256(args.asset_manifest)
        report['executable_sha256'] = sha256(args.application)
        with nullcontext() if args.parent_gate_lock else gpu_exclusive():
            if active_gui_processes(): raise IncompleteEvidence('Existing user GUI prevents isolation; none was terminated')
            report['case'] = {}
            run_case(Path(args.application).resolve(), directory/'cross', report['case'], Path(args.asset).resolve())
        report['audit'] = audit_report(report, args.source_digest, report['executable_sha256'])
        report['independent_audit'] = report['audit']
        report.update(status=report['audit']['status'], stage_complete=report['audit']['stage_complete'])
    except IncompleteEvidence as error: report.update(status='incomplete', error=str(error))
    except Exception as error: report.update(status='failed', error=str(error))
    report['finished_utc'] = utc_now()
    report['input_binding'] = {'status': 'passed' if report.get('asset') and report.get('executable_sha256') else 'incomplete',
        'issues': [] if report.get('asset') and report.get('executable_sha256') else ['Missing bound asset/executable'],
        'source_manifest_sha256': args.source_digest, 'asset_sha256': report.get('asset', {}).get('sha256'),
        'executable_sha256': report.get('executable_sha256')}
    write_json(directory/'cross-target-report.json', report)
    return 0 if report['status'] == 'passed' else 2 if report['status'] == 'incomplete' else 1


if __name__ == '__main__':
    raise SystemExit(main())
