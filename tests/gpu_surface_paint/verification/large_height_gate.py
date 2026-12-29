"""Real production 8M STL -> Height 8 mm -> exit -> complete ordinary Scene.

Each stroke count owns a fresh production GUI process and repository-only profile.
Actual pre-swap color/depth evidence is captured outside the measured exit interval.
This stage does not certify complete GUI FPS or physical GPU memory residency.
"""
from __future__ import annotations

import argparse
from array import array
from contextlib import contextmanager, nullcontext
import ctypes
from datetime import datetime
import json
import math
import os
from pathlib import Path
import re
import sys
import threading
import time

from gate_support import active_gui_processes, gpu_exclusive, read_json, sha256, utc_now, write_json
from gui_gate import Application, identity, require, require_gpu_stroke
from thumbnail_save_evidence import actual_gpu_thumbnail_save, audit_gpu_thumbnail_save

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
ASSET_ID = 'test_orient_3_stl_8461756_v1'
FACETS = 8_461_756
STROKE_COUNTS = (1, 2, 3, 4)
VIEWS = ('front', 'right', 'iso_front_right')
COLORS = ('#00FF00', '#0080FF', '#FF0080', '#FF8000')
# Density-matched real UI coordinates derived from the pinned source and the
# retained user's root-count evidence. These are not an exact replay of the
# user's original camera or unknown click coordinates. The accepted production
# samples, disjoint 8 mm bands and old-trigger physical scale remain mandatory.
HEIGHT_Y_FRACTIONS = {1: (.742,), 2: (.742, .704), 3: (.742, .704, .81),
                      4: (.742, .704, .81, .611)}
ENGINEERING_LIMITS = {'version': 1, 'exit_elapsed_ms': 30_000.,
                      'exit_sampled_private_growth_bytes': 4 << 30,
                      'owned_process_private_safety_bytes': 24 << 30}
CHECKS = ('pinned_original_stl_no_simplification', 'real_height_slider_8',
          'actual_gpu_strokes_and_disjoint_bands', 'actual_toolbar_exit_complete_scene',
          'all_source_geometry_depth_preserved', 'no_legacy_triangle_expansion',
          'actual_reentry_semantic_parity', 'actual_plater_height_undo_redo',
          'actual_grouped_session_undo_redo',
          'actual_production_3mf_save', 'actual_gpu_thumbnail_save_offscreen_complete', 'owned_process_cpu_memory_samples',
          'actual_gl_buffer_lifetime_balance')


class IncompleteEvidence(RuntimeError):
    pass


class ProductPaintFailure(RuntimeError):
    pass


def validate_asset(path, manifest):
    asset = next(row for row in read_json(manifest)['assets'] if row['id'] == ASSET_ID)
    path = Path(path).resolve()
    if not path.is_file():
        raise IncompleteEvidence('Pinned original STL is missing')
    require(path.stat().st_size == asset['bytes'] and sha256(path) == asset['sha256'],
            'Original STL bytes differ from the pinned external asset')
    return {'id': ASSET_ID, 'path': str(path), 'bytes': asset['bytes'], 'sha256': asset['sha256'],
            'source_facets': FACETS, 'simplification': False}


def summarize_memory(rows, pid, start, end, interval=.05):
    require(all(row.get('native_pid') == pid for row in rows), 'CPU memory samples belong to another process')
    require(all(math.isfinite(row['monotonic_s']) and row['resident_bytes'] >= 0 and row['private_bytes'] >= 0
                for row in rows), 'Invalid CPU memory sample')
    inside = [row for row in rows if start <= row['monotonic_s'] <= end]
    predecessor = [row for row in rows if row['monotonic_s'] <= start]
    require(inside, 'No owned-process memory sample overlaps the actual measured phase')
    initial = max(predecessor, key=lambda row: row['monotonic_s']) if predecessor else inside[0]
    return {'native_pid': pid, 'sample_count': len(inside), 'requested_interval_ms': interval*1000.,
            'start_monotonic_s': start, 'end_monotonic_s': end,
            'resident_before_bytes': initial['resident_bytes'], 'private_before_bytes': initial['private_bytes'],
            'sampled_peak_resident_bytes': max(row['resident_bytes'] for row in inside),
            'sampled_peak_private_bytes': max(row['private_bytes'] for row in inside),
            'lifetime_peak_resident_bytes': max(row['lifetime_peak_resident_bytes'] for row in inside),
            'lifetime_peak_commit_bytes': max(row['lifetime_peak_commit_bytes'] for row in inside),
            'sampled_private_growth_bytes': max(0, max(row['private_bytes'] for row in inside)-initial['private_bytes']),
            'physical_vram_measured': False}


MEMORY_STREAM_SCHEMA = 'owned_process_memory_ordered_stream_v2'
MEMORY_VALUE_FIELDS = ('resident_bytes', 'private_bytes',
                       'lifetime_peak_resident_bytes', 'lifetime_peak_commit_bytes')


def parse_memory_stream(records, pid):
    """Rebuild sealed phase ranges from the actual append stream, not a summary."""
    require(type(pid) is int and pid > 0, 'Invalid CPU memory owner')
    samples, phases, active = [], {}, None
    previous_time = -math.inf
    common = {'schema', 'record_type', 'record_ordinal', 'native_pid', 'monotonic_s', 'utc'}
    for ordinal, row in enumerate(records, 1):
        require(row.get('schema') == MEMORY_STREAM_SCHEMA, 'Unknown owned-process memory stream schema')
        require(type(row.get('record_ordinal')) is int and row['record_ordinal'] == ordinal,
                'Owned-process memory record ordinals are not contiguous')
        require(type(row.get('native_pid')) is int and row['native_pid'] == pid,
                'CPU memory records belong to another process')
        stamp = row.get('monotonic_s')
        require(type(stamp) in (int, float) and math.isfinite(stamp) and stamp >= previous_time,
                'CPU memory record timestamps are invalid or reversed')
        previous_time = stamp
        require(isinstance(row.get('utc'), str), 'CPU memory record UTC timestamp is missing')
        try:
            utc = datetime.fromisoformat(row['utc'].replace('Z', '+00:00'))
        except ValueError as error:
            raise RuntimeError('Invalid CPU memory record UTC timestamp') from error
        require(utc.utcoffset() is not None and utc.utcoffset().total_seconds() == 0,
                'CPU memory record timestamp is not UTC')
        kind = row.get('record_type')
        require(ordinal == 1 or records[ordinal-2].get('record_type') != 'phase_start' or kind == 'sample',
                'CPU memory phase start lacks its mandatory initial sample')
        if kind == 'sample':
            require(set(row) == common | {'sample_ordinal'} | set(MEMORY_VALUE_FIELDS),
                    'Invalid owned-process memory sample fields')
            require(type(row.get('sample_ordinal')) is int and row['sample_ordinal'] == len(samples)+1,
                    'Owned-process memory sample ordinals are not contiguous')
            require(all(type(row.get(field)) is int and row[field] >= 0 for field in MEMORY_VALUE_FIELDS),
                    'Invalid CPU memory sample')
            samples.append(row)
        else:
            require(kind in ('phase_start', 'phase_end') and
                    set(row) == common | {'phase_id', 'sample_through_ordinal'},
                    'Unknown owned-process memory record type or fence fields')
            name = row.get('phase_id')
            require(isinstance(name, str) and name, 'CPU memory phase fence has no identity')
            require(type(row.get('sample_through_ordinal')) is int and
                    row['sample_through_ordinal'] == len(samples),
                    'CPU memory phase fence does not seal the actual preceding samples')
            if kind == 'phase_start':
                require(active is None and name not in phases, 'CPU memory phase fences overlap or repeat')
                phases[name] = {'start': row}; active = name
            else:
                require(active == name and name in phases and 'end' not in phases[name],
                        'CPU memory phase end has no matching unique start')
                require(row['sample_through_ordinal']-phases[name]['start']['sample_through_ordinal'] >= 2 and
                        ordinal > 1 and records[ordinal-2].get('record_type') == 'sample',
                        'No owned-process memory sample overlaps the actual measured phase')
                phases[name]['end'] = row; active = None
    require(records and samples and active is None and phases and
            all('end' in value for value in phases.values()), 'CPU memory stream has missing samples or phase fences')
    return {'schema': MEMORY_STREAM_SCHEMA, 'samples': samples, 'phases': phases,
            'record_count': len(records)}


def summarize_fenced_memory(rows, pid, fences, interval=.05):
    start, end = fences['start'], fences['end']
    require(start['record_type'] == 'phase_start' and end['record_type'] == 'phase_end' and
            start['phase_id'] == end['phase_id'] and start['native_pid'] == end['native_pid'] == pid and
            start['record_ordinal'] < end['record_ordinal'] and start['monotonic_s'] <= end['monotonic_s'],
            'Invalid owned-process memory phase fence pair')
    inside = [row for row in rows if start['sample_through_ordinal'] < row['sample_ordinal'] <= end['sample_through_ordinal']]
    require(inside and len(inside) == end['sample_through_ordinal']-start['sample_through_ordinal'] and
            all(row['native_pid'] == pid and start['record_ordinal'] < row['record_ordinal'] < end['record_ordinal'] and
                start['monotonic_s'] <= row['monotonic_s'] <= end['monotonic_s'] for row in inside),
            'CPU memory phase does not contain its exact sealed sample interval')
    initial = inside[0]
    return {'schema': MEMORY_STREAM_SCHEMA, 'native_pid': pid, 'sample_count': len(inside),
            'requested_interval_ms': interval*1000.,
            'start_monotonic_s': start['monotonic_s'], 'end_monotonic_s': end['monotonic_s'],
            'phase_start_fence': start, 'phase_end_fence': end,
            'resident_before_bytes': initial['resident_bytes'], 'private_before_bytes': initial['private_bytes'],
            'sampled_peak_resident_bytes': max(row['resident_bytes'] for row in inside),
            'sampled_peak_private_bytes': max(row['private_bytes'] for row in inside),
            'lifetime_peak_resident_bytes': max(row['lifetime_peak_resident_bytes'] for row in inside),
            'lifetime_peak_commit_bytes': max(row['lifetime_peak_commit_bytes'] for row in inside),
            'sampled_private_growth_bytes': max(0, max(row['private_bytes'] for row in inside)-initial['private_bytes']),
            'physical_vram_measured': False}


def audit_phase_memory(records, pid, evidence, phases):
    stream = parse_memory_stream(records, pid)
    require(evidence.get('query_errors') == [] and evidence.get('sampler_errors') == [],
            'Owned-process sampling has query/background errors or missing error inventory')
    require(evidence.get('schema') == MEMORY_STREAM_SCHEMA and
            evidence.get('records') == stream['record_count'] and
            evidence.get('samples') == len(stream['samples']) and
            evidence.get('phase_fences') == 2*len(stream['phases']),
            'Owned-process raw record/sample/fence counts differ from persisted evidence')
    require(set(stream['phases']) == set(phases), 'Raw CPU memory phase inventory differs from actual business phases')
    for name, item in phases.items():
        values = summarize_fenced_memory(stream['samples'], pid, stream['phases'][name])
        require(values == item['memory'], 'Stage peak differs from the actual sealed owned-process samples')
        require(item.get('readback_in_measurement') is False and
                item.get('started_utc') == values['phase_start_fence']['utc'] and
                item.get('finished_utc') == values['phase_end_fence']['utc'] and
                item.get('elapsed_ms') == (values['end_monotonic_s']-values['start_monotonic_s'])*1000.,
                'Stage memory/readback evidence has invalid sealed timing')
    return stream


class ProcessSampler:
    """Serialize physical queries and raw phase fences for the owned Popen only."""
    def __init__(self, process, destination, interval=.05):
        self.process, self.destination, self.interval = process, Path(destination), interval
        self.rows, self.errors, self.sampler_errors, self.fences = [], [], [], {}
        self.record_count, self.active_phase = 0, None
        self.stop_event = threading.Event()
        self.lock = threading.Lock()
        self.thread = self.sample_once = None
        self.memory_guard_failure = None

    def _append_locked(self, kind, **values):
        row = dict(schema=MEMORY_STREAM_SCHEMA, record_type=kind, record_ordinal=self.record_count+1,
                   native_pid=self.process.pid, monotonic_s=time.monotonic(), utc=utc_now(), **values)
        self.stream.write(json.dumps(row, separators=(',', ':')) + '\n'); self.stream.flush()
        self.record_count += 1
        return row

    def _sample_locked(self, query_values):
        if self.process.poll() is not None:
            return None
        # Query, observation timestamp and append cannot straddle a fence.
        values = query_values()
        if values is None:
            return None
        row = self._append_locked('sample', sample_ordinal=len(self.rows)+1, **values)
        self.rows.append(row)
        if row['private_bytes'] > ENGINEERING_LIMITS['owned_process_private_safety_bytes']:
            self.memory_guard_failure = dict(row, reason='owned_process_private_safety_limit',
                limit_bytes=ENGINEERING_LIMITS['owned_process_private_safety_bytes'])
        return row

    def _enforce_guard(self, row):
        if row and row['private_bytes'] > ENGINEERING_LIMITS['owned_process_private_safety_bytes']:
            # The exact child handle belongs to this driver; no process discovery.
            self.process.terminate()

    def _sample_once(self, query_values):
        with self.lock:
            row = self._sample_locked(query_values)
        self._enforce_guard(row)
        return row

    def _query_failed_locked(self, error_code):
        # A final background query can race the already normal child exit.
        # No active or mandatory phase may use that exception to hide a query failure.
        if self.active_phase is None and self.process.poll() is not None:
            return
        self.errors.append(error_code)

    def start(self):
        require(os.name == 'nt', 'The production GUI memory sampler currently requires Windows')
        from ctypes import wintypes
        class Counters(ctypes.Structure):
            _fields_ = [('cb', wintypes.DWORD), ('PageFaultCount', wintypes.DWORD)] + [
                (name, ctypes.c_size_t) for name in ('PeakWorkingSetSize', 'WorkingSetSize',
                'QuotaPeakPagedPoolUsage', 'QuotaPagedPoolUsage', 'QuotaPeakNonPagedPoolUsage',
                'QuotaNonPagedPoolUsage', 'PagefileUsage', 'PeakPagefileUsage', 'PrivateUsage')]
        query = ctypes.WinDLL('psapi', use_last_error=True).GetProcessMemoryInfo
        query.argtypes = (wintypes.HANDLE, ctypes.POINTER(Counters), wintypes.DWORD)
        query.restype = wintypes.BOOL
        self.stream = self.destination.open('x', encoding='utf-8')
        def query_values():
            value = Counters(); value.cb = ctypes.sizeof(value)
            if not query(int(self.process._handle), ctypes.byref(value), value.cb):
                self._query_failed_locked(ctypes.get_last_error())
                return None
            return {'resident_bytes': int(value.WorkingSetSize), 'private_bytes': int(value.PrivateUsage),
                    'lifetime_peak_resident_bytes': int(value.PeakWorkingSetSize),
                    'lifetime_peak_commit_bytes': int(value.PeakPagefileUsage)}
        self.query_values = query_values
        self.sample_once = lambda: self._sample_once(query_values)
        self.thread = threading.Thread(target=self._run, name='owned-gui-memory', daemon=True)
        self.thread.start()

    def _run(self):
        try:
            while not self.stop_event.is_set() and self.process.poll() is None:
                self.sample_once()
                self.stop_event.wait(self.interval)
        except Exception as error:
            with self.lock:
                self.sampler_errors.append({'type': type(error).__name__, 'message': str(error),
                    'native_pid': self.process.pid, 'utc': utc_now(), 'last_record_ordinal': self.record_count})
            self.stop_event.set()

    def begin_phase(self, name):
        with self.lock:
            require(self.active_phase is None and name not in self.fences, 'CPU memory phase fences overlap or repeat')
            value = self._append_locked('phase_start', phase_id=name, sample_through_ordinal=len(self.rows))
            self.fences[name] = {'start': value}; self.active_phase = name
            row = self._sample_locked(self.query_values)
            require(row is not None, 'Mandatory phase-start owned-process memory query failed')
        self._enforce_guard(row)
        require(not self.memory_guard_failure, 'Owned-process private memory safety limit failed')
        return value

    def end_phase(self, name):
        with self.lock:
            require(self.active_phase == name, 'CPU memory phase end has no matching unique start')
            row = self._sample_locked(self.query_values)
            require(row is not None, 'Mandatory phase-end owned-process memory query failed')
            value = self._append_locked('phase_end', phase_id=name, sample_through_ordinal=len(self.rows))
            self.fences[name]['end'] = value; self.active_phase = None
            result = summarize_fenced_memory(self.rows, self.process.pid, self.fences[name], self.interval)
        self._enforce_guard(row)
        require(not self.memory_guard_failure, 'Owned-process private memory safety limit failed')
        return result

    def close(self):
        self.stop_event.set()
        if self.thread:
            self.thread.join(timeout=5)
            require(not self.thread.is_alive(), 'Owned-process sampler did not finish')
        if getattr(self, 'stream', None):
            self.stream.close()
        return {'schema': MEMORY_STREAM_SCHEMA, 'path': str(self.destination), 'sha256': sha256(self.destination),
                'records': self.record_count, 'samples': len(self.rows), 'phase_fences': sum(len(value) for value in self.fences.values()),
                'query_errors': self.errors, 'sampler_errors': self.sampler_errors,
                'memory_guard_failure': self.memory_guard_failure,
                'method': 'GetProcessMemoryInfo of owned Popen handle; physical query and ordered sample/phase-fence commits share one lock; 50 ms samples can miss transient private peaks; OS lifetime high-water values are not phase peaks'}


class HeightApplication(Application):
    def op(self, name, **arguments):
        if name not in ('state', 'render', 'mouse'):
            self.report['last_business_action'] = dict(arguments, op=name)
        self.sequence += 1
        value = dict(arguments, op=name, native_pid=self.process.pid, request_id=f'r{self.sequence:05d}')
        payload = self.request('gpu_paint_test', value, timeout=600)['payload']
        self.last_request_id = value['request_id']
        state = payload.get('state')
        if isinstance(state, dict):
            self.last_observed_state = state
            if state.get('painter', {}).get('failed'):
                failure = {'native_pid': self.process.pid, 'request_id': value['request_id'], 'state': state}
                if not self.report.get('product_failure'):
                    self.report['product_failure'] = failure
                    write_json(self.directory/'failure-state.json', failure)
                if not self.closing:
                    raise ProductPaintFailure('Actual Height painter entered a failed state; pending input is retained')
        return payload

    def settled(self, **arguments):
        arguments.setdefault('timeout', 600)
        if self.closing:
            # A retained failed operation cannot settle by waiting. Cleanup must
            # explicitly undo it through Plater before normal toolbar exit.
            state = self.state()
            require(not state.get('painter', {}).get('failed'), 'Failed Height operation remains after actual Undo cleanup')
        return super().settled(**arguments)

    def close(self):
        self.closing = True
        if self.process is not None and self.process.poll() is None and self.channel is not None:
            try:
                state = self.state()
                actions = []
                self.report['failed_case_cleanup'] = actions
                # Undo is the real production pending-stroke recovery path. It
                # operates only on this isolated test's model and history.
                for _ in range(4):
                    if not state.get('painter', {}).get('failed'):
                        break
                    self.op('undo')
                    actions.append({'action': 'actual_plater_undo', 'request_id': self.last_request_id})
                    deadline = time.monotonic()+30
                    while time.monotonic() < deadline:
                        self.op('render'); state = self.state()
                        if not state.get('painter', {}).get('failed'):
                            break
                        time.sleep(.05)
                require(not state.get('painter', {}).get('failed'), 'Actual Undo did not clear the retained failed operation')
            except Exception as error:
                self.report['failed_case_cleanup_error'] = str(error)
        return super().close()

    def click(self, item):
        # The first actual click can focus a newly opened ImGui window without
        # selecting its item. Observe the real result before using its controls.
        # Bounded retries repeat wx input only; they never set product tool state.
        for attempt in range(3):
            state = super().click(item)
            rect = state.get('ui', {}).get('rects', {}).get(item, {})
            if rect.get('selected') is True:
                return state
            self.report.setdefault('ui_selection_retries', []).append({
                'item': item, 'attempt': attempt+1, 'observed_ui_frame': state.get('ui', {}).get('frame'),
                'cursor_type': state.get('painter', {}).get('cursor_type'), 'observed_item': rect})
        raise RuntimeError('Actual wx paint UI did not select its item after three clicks: '+item)

    def height_max(self):
        self.click('tool.height')
        for event in ('move', 'left_down', 'left_up'):
            self.op('ui', id='height.range', event=event, x_fraction=1., y_fraction=.5)
            self.op('render')
        state = self.settled(paint=True)
        require(abs(state['painter']['cursor_height'] - 8.) < 1e-6,
                'The real production Height slider did not reach 8 mm')
        require(state['ui']['rects']['tool.height']['selected'], 'The real Height tool is not selected')
        return state

    def height_stroke(self, y_fraction, target_state):
        state = self.settled(paint=True)
        points = state['selection_projected_corners']
        require(len(points) == 8, 'Actual selected source projection is required')
        xs, ys = zip(*points)
        canvas = state['canvas']
        x = round((min(xs)+(max(xs)-min(xs))*.65)*canvas['client_width']/canvas['render_width'])
        y = round((min(ys)+(max(ys)-min(ys))*y_fraction)*canvas['client_height']/canvas['render_height'])
        self.op('mouse', event='move', x=x, y=y); self.op('render')
        input_evidence = None
        if getattr(self, 'accepted_height_evidence', False):
            from accepted_height_case import scan_profile_barrier
            pre_down = self.state(i1_metadata=True)
            input_evidence = dict(pre_down_request_id=self.last_request_id,
                pre_down_state=pre_down, point=[x, y],
                before_down_profile_barrier=scan_profile_barrier(self.directory/'paint.profile.log', self.process.pid))
        down_request = f'r{self.sequence+1:05d}'
        try:
            down = self.op('mouse', event='left_down', x=x, y=y)
            proof = down['state']['painter'].get('accepted_height_input')
            band = accepted_height_band(proof, target_state)
            self.op('render')
        finally:
            # A bad receipt still gets a real MouseUp, so the test never leaves
            # a held wx button or substitutes a drag over different world Z.
            self.op('mouse', event='left_up', x=x, y=y)
            up_request = self.last_request_id
        self.settled(paint=True)
        painted = self.state(); committed_request = self.last_request_id
        require_gpu_stroke(painted)
        require(painted['painter']['last_stroke']['stroke_id'] == band['stroke_id'],
                'Accepted Height session does not match the actual committed stroke')
        receipt = {'down_request_id': down_request, 'up_request_id': up_request,
                   'committed_request_id': committed_request, 'accepted_input': proof,
                   'band': band, 'page_identity': identity(painted),
                   'real_stroke': painted['painter']['last_stroke']}
        if input_evidence is not None:
            input_evidence['after_committed_profile_barrier'] = scan_profile_barrier(
                self.directory/'paint.profile.log', self.process.pid)
            receipt['i1_input_evidence'] = input_evidence
        return painted, receipt


@contextmanager
def phase(app, sampler, case, name):
    before = app.state()
    start = sampler.begin_phase(name)
    item = {'id': name, 'started_utc': start['utc'], 'host_before': before['host_memory']}
    case['phases'].append(item)
    primary_error = None
    try:
        yield item
    except BaseException as error:
        primary_error = error
        raise
    finally:
        try:
            memory = sampler.end_phase(name)
            item.update(elapsed_ms=(memory['end_monotonic_s']-memory['start_monotonic_s'])*1000.,
                        finished_utc=memory['phase_end_fence']['utc'], memory=memory, readback_in_measurement=False)
        except Exception as error:
            item['memory_evidence_error'] = {'type': type(error).__name__, 'message': str(error)}
            if primary_error is None:
                raise
        finally:
            # Failed final sampling remains incomplete; it must not replace the
            # first actual business failure or pretend that its fence completed.
            item['host_after'] = (getattr(app, 'last_observed_state', None) or before)['host_memory']


def capture(app, directory, name, view):
    app.op('view', direction=view, fit='selection')
    app.settled(paint=False, cut=False, logical_closed=True)
    value = app.op('snapshot', prefix=str(directory / name))
    result = value['snapshot']
    state = value['state']
    require(result.get('schema') == 'actual_gui_preswap_rgba8_depth_f32_v1', 'Missing actual pre-swap frame witness')
    require(result['frame_serial'] == state['scene']['presented_frame_serial'],
            'Captured frame was not the complete ordinary Scene frame actually presented')
    result.update(camera=state['camera'], scene=state['scene'], view=view,
                  rgba_sha256=sha256(result['rgba_path']), depth_sha256=sha256(result['depth_path']))
    return result


def frame_data(snapshot):
    count = snapshot['width'] * snapshot['height']
    color = Path(snapshot['rgba_path']).read_bytes()
    depth = array('f'); depth.frombytes(Path(snapshot['depth_path']).read_bytes())
    if sys.byteorder != 'little':
        depth.byteswap()
    require(len(color) == count*4 and len(depth) == count and all(math.isfinite(z) and 0. <= z <= 1. for z in depth),
            'Actual Scene frame files have invalid sizes or nonfinite depth')
    require(sha256(snapshot['rgba_path']) == snapshot['rgba_sha256'] and
            sha256(snapshot['depth_path']) == snapshot['depth_sha256'], 'Scene frame bytes changed')
    return color, depth


def geometry_parity(before, after, *, depth_epsilon=1e-5, missing_fraction_limit=1e-4):
    cameras = (before['camera'], after['camera'])
    same_projection = all(len(cameras[0].get(key, [])) == len(cameras[1].get(key, [])) == 16 and
        all(math.isclose(a, b, rel_tol=1e-12, abs_tol=1e-12)
            for a, b in zip(cameras[0][key], cameras[1][key])) for key in ('view', 'projection'))
    # Repeating the same production view/fit can round-trip its matrices by a
    # few double ULPs. Permit only numerical roundoff, never another camera or
    # viewport; the raw depth and missing-source thresholds remain unchanged.
    require(same_projection and cameras[0]['viewport'] == cameras[1]['viewport'] and before['width'] == after['width'] and
            before['height'] == after['height'] and before['view'] == after['view'],
            'Source coverage comparison must use the exact same camera and viewport')
    color, source_z = frame_data(before)
    _, painted_z = frame_data(after)
    # Original STL is green in this isolated profile. Gray bed/grid, white
    # selection outline, 2D UI and notification pixels are excluded by chroma
    # and real foreground depth. The resulting mask is frozen before painting.
    source = [i for i, z in enumerate(source_z) if z < 1. and
              color[i*4+1] > color[i*4] + 20 and color[i*4+1] > color[i*4+2] + 20]
    require(len(source) >= max(256, len(source_z)//2000), 'Original model did not establish a substantial independent depth mask')
    missing = [i for i in source if painted_z[i] > source_z[i] + depth_epsilon]
    result = {'view': before['view'], 'source_mask_pixels': len(source), 'missing_source_pixels': len(missing),
              'missing_source_fraction': len(missing)/len(source), 'depth_epsilon': depth_epsilon,
              'missing_fraction_limit': missing_fraction_limit,
              'readback_in_performance_measurement': False,
              'before': before, 'after': after}
    require(result['missing_source_fraction'] <= missing_fraction_limit,
            f"Painted ordinary Scene lost original source depth in {len(missing)}/{len(source)} model pixels")
    return result


def accepted_height_band(proof, target_state):
    require(isinstance(proof, dict) and proof.get('schema') == 'active_gpu_height_replay_v1' and
            proof.get('active') is True and proof.get('metric_valid') is True and
            proof.get('replay_hash_valid') is True and type(proof.get('replay_input_hash')) is int and
            0 < proof['replay_input_hash'] < 2**64 and type(proof.get('stroke_id')) is int and proof['stroke_id'] > 0,
            'Actual accepted Height session/hash/metric proof is missing')
    require(proof.get('sample_count') == 1 and len(proof.get('samples', [])) == 1,
            'A single-point Height gesture must have exactly one accepted replay sample')
    matrix = proof.get('local_to_world_linear', [])
    sample = proof['samples'][0]; point = sample.get('p0', [])
    require(len(matrix) == 9 and len(point) == 3 and all(math.isfinite(v) for v in matrix+point),
            'Accepted Height frozen transform or local point is invalid')
    require(sample.get('cursor_type') == 3 and sample.get('target_state') == target_state and
            abs(sample.get('height_mm', 0)-8.) < 1e-6,
            'Actual accepted replay is not the selected 8 mm Height color')
    lower = sum(matrix[6+i]*point[i] for i in range(3))
    require(math.isfinite(sample.get('lower_affine_z', math.nan)) and
            math.isfinite(sample.get('upper_affine_z', math.nan)) and
            abs(sample['lower_affine_z']-lower) < 1e-6 and
            abs(sample['upper_affine_z']-(lower+8.)) < 1e-6,
            'Accepted Height band differs from the frozen production affine Z calculation')
    return {'stroke_id': proof['stroke_id'], 'replay_input_hash': proof['replay_input_hash'],
            'target_state': target_state, 'lower_affine_z': lower, 'upper_affine_z': lower+8., 'height_mm': 8.}


def validate_bands(bands, count):
    require(len(bands) == count and len({band['stroke_id'] for band in bands}) == count,
            'The production sessions did not accept exactly the required number of Height strokes')
    ordered = sorted(bands, key=lambda band: band['lower_affine_z'])
    require(all(math.isfinite(band['lower_affine_z']) and math.isfinite(band['upper_affine_z']) and
                abs(band['upper_affine_z']-band['lower_affine_z']-8.) < 1e-6 for band in bands),
            'Actual accepted Height stroke is not one bounded 8 mm band')
    require(all(after['lower_affine_z'] > before['upper_affine_z'] + .05
                for before, after in zip(ordered, ordered[1:])),
            'Actual accepted Height bands overlap; repeated recoloring cannot reproduce boundary growth')


def native_records(path, pid):
    records = []
    for line in Path(path).read_text(encoding='utf-8', errors='replace').splitlines():
        value = dict(re.findall(r'\b([A-Za-z_][A-Za-z_0-9]*)=([^\s]+)', line))
        if value.get('pid') == str(pid):
            records.append(value)
    return records


def compact_diagnostics(profile, pid):
    rows = native_records(profile, pid)
    compiler_records = []
    for row in rows:
        if row.get('phase') == 'gpu_paint_compact_group_reuse':
            compiler_records.append({'profile_seq': int(row['seq']),
                'working_revision': int(row['working_revision']), 'result': row.get('result'),
                'physical_groups': int(row['physical_groups']), 'shared_groups': int(row['shared_groups']),
                'reused_groups': int(row.get('reused_groups', 0))})
    builds = []
    for row in rows:
        if row.get('phase') != 'gpu_paint_root_display' or 'compact_build_planned_groups' not in row:
            continue
        reuse = [item for item in rows if item.get('phase') == 'gpu_paint_compact_group_reuse' and
                 item.get('working_revision') == row.get('working_revision') and int(item['seq']) < int(row['seq'])]
        value = {'profile_seq': int(row['seq']), 'working_revision': int(row['working_revision']),
                 'planned_physical_groups': int(row['compact_build_planned_groups']),
                 'actual_shared_groups': int(row['compact_build_actual_groups']),
                 'result': row.get('result'), 'failure_reason': row.get('compact_build_failure_reason')}
        if reuse:
            value.update(reuse_profile_seq=int(reuse[-1]['seq']),
                         compiler_physical_groups=int(reuse[-1]['physical_groups']),
                         compiler_shared_groups=int(reuse[-1]['shared_groups']))
        builds.append(value)
    maximum = max([row['planned_physical_groups'] for row in builds] +
                  [row['physical_groups'] for row in compiler_records] + [0])
    return {'old_physical_group_threshold': 67_108_864, 'builds': builds,
            'compiler_records': compiler_records, 'native_pid': pid, 'profile_sha256': sha256(profile),
            'maximum_planned_physical_groups': maximum,
            'crossed_old_physical_group_threshold': maximum > 67_108_864,
            'source': 'actual_native_root_display_and_compact_group_reuse_profile'}


def protocol_index(path, pid):
    requests, responses, positions, rows = {}, {}, {}, []
    for line in Path(path).read_text(encoding='utf-8').splitlines():
        record = json.loads(line); value = record.get('value', {}); payload = value.get('payload')
        rows.append(record)
        if record.get('kind') == 'request' and value.get('command') == 'gpu_paint_test':
            require(isinstance(payload, dict) and payload.get('native_pid') == pid,
                    'Raw Height request belongs to another process')
            request_id = payload.get('request_id')
            require(request_id and request_id not in requests, 'Duplicate raw Height request ID')
            requests[request_id] = payload; positions[request_id] = len(rows)-1
        elif record.get('kind') == 'response' and value.get('command') == 'cmd_respone' and isinstance(payload, dict):
            body = payload.get('payload')
            if not isinstance(body, dict) or 'request_id' not in body:
                continue
            request_id = body['request_id']
            require(body.get('native_pid') == pid and request_id in requests and request_id not in responses,
                    'Raw Height response ownership/order is invalid')
            if payload.get('code') == 0:
                # Natural quit acknowledges its process/request but has no
                # state snapshot. Every response that does contain state must
                # retain process identity; bound stroke replies require it below.
                if 'state' in body:
                    require(isinstance(body['state'], dict) and body['state'].get('native_pid') == pid,
                            'Raw observed Height state belongs to another process')
                responses[request_id] = body
    return requests, responses, positions, rows


def audit_height_inputs(protocol, profile, pid, receipts, count, *, native_seq_through=None):
    require(len(receipts) == count, 'Missing raw accepted Height input receipts')
    requests, responses, positions, rows = protocol_index(protocol, pid)
    native = native_records(profile, pid)
    if native_seq_through is not None:
        require(type(native_seq_through) is int and native_seq_through >= 0,
                'Height native session bound is invalid')
        native = [row for row in native if int(row['seq']) <= native_seq_through]
    bands = []
    for ordinal, receipt in enumerate(receipts):
        down_id, up_id, commit_id = (receipt[key] for key in (
            'down_request_id', 'up_request_id', 'committed_request_id'))
        require(all(key in requests and key in responses for key in (down_id, up_id, commit_id)),
                'Height receipt is not backed by actual request/response records')
        require(all(isinstance(responses[key].get('state'), dict) and
                    responses[key]['state'].get('native_pid') == pid for key in (down_id, up_id, commit_id)),
                'Bound Height down/up/commit replies require actual process-bound state')
        down, up, commit = (requests[key] for key in (down_id, up_id, commit_id))
        require(down.get('op') == 'mouse' and down.get('event') == 'left_down' and
                up.get('op') == 'mouse' and up.get('event') == 'left_up' and
                down.get('x') == up.get('x') and down.get('y') == up.get('y') and
                positions[down_id] < positions[up_id] < positions[commit_id] and commit.get('op') == 'state',
                'Height receipt is not one real single-point wx down/up and subsequent commit observation')
        for row in rows[positions[down_id]+1:positions[up_id]]:
            value = row.get('value', {}); payload = value.get('payload', {})
            require(not (row.get('kind') == 'request' and value.get('command') == 'gpu_paint_test' and
                         payload.get('op') == 'mouse'), 'Height gesture contains intervening mouse movement or drag')
        proof = responses[down_id]['state']['painter'].get('accepted_height_input')
        band = accepted_height_band(proof, (ordinal % 3)+2)
        require(proof == receipt.get('accepted_input') and band == receipt.get('band'),
                'Height receipt summary differs from the actual accepted session reply')
        state = responses[commit_id]['state']; require_gpu_stroke(state)
        stroke = state['painter']['last_stroke']
        require(stroke.get('stroke_id') == band['stroke_id'] and stroke == receipt.get('real_stroke') and
                identity(state) == receipt.get('page_identity'),
                'Accepted Height stroke is not bound to the actual GPU commit route and Page identity')
        evidence = [row for row in native if row.get('stroke_id') == str(band['stroke_id'])]
        intents = [row for row in evidence if row.get('phase') == 'gpu_paint_stroke_intent']
        batches = [row for row in evidence if row.get('phase') == 'gpu_paint_height_batches']
        require(len(intents) == 1 and intents[0].get('height_range') == '1' and
                intents[0].get('operation') == 'paint' and intents[0].get('target_state') == str(band['target_state']),
                'Raw native stroke intent does not prove the selected Height color')
        require(len(batches) == 1 and batches[0].get('accepted_input_count') == '1' and
                int(batches[0].get('roots', 0)) > 0 and int(batches[0].get('batches', 0)) > 0,
                'Raw native Height batches do not prove one accepted nonempty input')
        bands.append(band)
    validate_bands(bands, count)
    return bands


def typed_leaving_snapshot_metadata(before, after):
    """Read actual MainStack metadata; cursor values are never allocation clocks."""
    histories = []
    for value in (before, after):
        history = value.get('application_history', {})
        require(history.get('schema') == 'main_stack_snapshot_metadata_v1' and
                history.get('stack_kind') == 'main' and type(history.get('stack_identity')) is int and
                history['stack_identity'] > 0 and history.get('active_snapshot_time') == value['snapshot_time'],
                'Leaving snapshot lacks actual current MainStack identity/cursor metadata')
        snapshots = history.get('snapshots')
        total, begin = history.get('snapshot_count'), history.get('tail_begin_index')
        require(type(total) is int and type(begin) is int and history.get('tail_limit') == 8 and
                isinstance(snapshots, list) and 0 < len(snapshots) <= 8 and total >= len(snapshots) and
                begin == total-len(snapshots) and [item.get('index') for item in snapshots] == list(range(begin, total)),
                'Actual MainStack metadata has an invalid bounded inventory')
        times = [item.get('timestamp') for item in snapshots]
        require(all(type(time) is int and time >= 0 for time in times) and
                all(left < right for left, right in zip(times, times[1:])) and
                all(type(item.get('snapshot_type')) is int and type(item.get('model_id')) is int and
                    type(item.get('is_topmost')) is bool and type(item.get('topmost_captured')) is bool for item in snapshots) and
                sum(item['is_topmost'] for item in snapshots) == 1 and snapshots[-1]['is_topmost'] and
                snapshots[-1]['timestamp'] == history['active_snapshot_time'],
                'Actual MainStack metadata is reversed, incomplete or not its current topmost')
        histories.append(history)
    initial, final = histories
    require(initial['stack_identity'] == final['stack_identity'] and before['project_id'] == after['project_id'],
            'Leaving snapshot switched its MainStack identity or project scope')
    require(after.get('gizmo_name') == 'none' and after.get('gizmo_on') is False and
            after.get('painter_on') is False and after.get('project_page_state') == 0,
            'Typed LeavingGizmo proof requires actual logical close and published Model')
    # A real Leaving snapshot plus its one new uncaptured current state are the
    # only new metadata. No numerical baseline +1/+2 assumption admits a run.
    added = [item for item in final['snapshots'] if item['timestamp'] >= before['snapshot_time']]
    require(len(added) == 2, 'LeavingGizmo metadata contains an unexplained or multiple snapshot advance')
    leaving, topmost = added
    require(leaving['snapshot_type'] == 6 and not leaving['is_topmost'] and
            leaving['model_id'] == before['project_id'] and leaving['timestamp'] >= before['snapshot_time'] and
            topmost['snapshot_type'] == 6 and topmost['is_topmost'] and not topmost['topmost_captured'] and
            topmost['model_id'] == 0 and topmost['timestamp'] == leaving['timestamp']+1 == after['snapshot_time'],
            'Actual MainStack has no exact LeavingGizmoWithAction and uncaptured successor')
    ids = [value['volumes'][0]['paint_annotations']['paint'].get('annotation_object_id') for value in (before, after)]
    require(all(type(identity) is int and identity > 0 for identity in ids) and ids[0] == ids[1],
            'Leaving snapshot lacks exact source/published paint annotation object identity')
    return {'schema': 'actual_main_stack_single_leaving_with_allocator_cursor_v1',
            'stack_identity': final['stack_identity'], 'baseline_snapshot_time': before['snapshot_time'],
            'stored_snapshot_time': leaving['timestamp'], 'observed_snapshot_time': after['snapshot_time'],
            'annotation_object_id': ids[0], 'leaving_metadata': leaving, 'topmost_metadata': topmost}


def native_exit_receipt(protocol, profile, pid, binding, *, expected_source_facets=FACETS):
    """Production exit completion, independent of expensive test observations.

    The native conversion ready event occurs only after actual Scene presentation
    and Model publication. No measured command/observation cost is subtracted.
    Both ends and all obligations are re-read from the same process' raw log.
    """
    require(type(expected_source_facets) is int and 0 < expected_source_facets <= 0xffffffff,
            'Expected source facets must be a positive uint32 integer')
    requests, responses, positions, protocol_rows = protocol_index(protocol, pid)
    baseline_id, exit_id, observed_id = (binding[key] for key in (
        'baseline_request_id', 'exit_request_id', 'observed_request_id'))
    require(all(key in requests and key in responses and isinstance(responses[key].get('state'), dict)
                for key in (baseline_id, exit_id, observed_id)), 'Native exit lacks actual baseline/exit/observed state replies')
    require(requests[baseline_id].get('op') == 'state' and requests[exit_id].get('op') == 'gizmo' and
            requests[exit_id].get('target') == 'none' and requests[observed_id].get('op') == 'state' and
            positions[baseline_id] < positions[exit_id] <= positions[observed_id],
            'Native exit is not bound to the actual toolbar request and surrounding observations')
    ordinal = sum(request.get('op') == 'gizmo' and request.get('target') == 'none' and
                  positions[key] <= positions[exit_id] for key, request in requests.items())
    require(binding.get('exit_ordinal') == ordinal and ordinal > 0, 'Native exit ordinal differs from the actual toolbar protocol')
    before, after = (responses[key]['state'] for key in (baseline_id, observed_id))
    require(before.get('painter_on') is True and before.get('paint_on') is True and
            after.get('painter_on') is False and after.get('paint_on') is False and
            after.get('project_page_state') in (0, 2), 'Native exit did not finish painting and Model publication')
    require(len(before.get('volumes', [])) == len(after.get('volumes', [])) == 1 and
            len(before.get('painter', {}).get('meshes', [])) == 1, 'Native exit baseline must identify one actual source volume')
    volume, observed = before['volumes'][0], after['volumes'][0]
    mesh = before['painter']['meshes'][0]
    project, obj, vol, revision = before['project_id'], volume['object_id'], volume['volume_id'], mesh['committed_revision']
    timestamp = volume['paint_annotations']['paint']['annotation_timestamp']
    snapshot = before['snapshot_time']
    require(mesh['volume_id'] == vol and observed['volume_id'] == vol and observed['object_id'] == obj and
            after['project_id'] == project and
            volume.get('source_facets') == observed.get('source_facets') == mesh.get('source_facets') == expected_source_facets and
            observed.get('annotation_empty') is False and observed['annotation_bitstream_bits'] > 0 and
            observed['paint_annotations']['paint']['annotation_timestamp'] > timestamp,
            'Native exit Model publication does not match the frozen source baseline')
    require(volume.get('annotation_token_valid') is True and volume.get('registry_annotation_token_valid') is True and
            type(volume.get('annotation_token')) is int and volume['annotation_token'] > 0 and
            volume['annotation_token'] == volume.get('registry_annotation_token') and
            mesh.get('model_annotation_timestamp') == timestamp,
            'Native exit source annotation token/timestamp is not bound to the current MMU target')
    rows = native_records(profile, pid)
    starts = [row for row in rows if row.get('phase') == 'gpu_paint_conversion' and
              row.get('result') == 'started' and row.get('entering') == '0']
    require(len(starts) >= ordinal, 'Missing actual native exit start event')
    start = starts[ordinal-1]
    require(start.get('object_id') == str(obj) and int(start['seq']) > binding['native_after_seq'],
            'Native exit start belongs to a different object or precedes its current baseline')
    later_starts = [int(row['seq']) for row in rows if row.get('phase') == 'gpu_paint_conversion' and
                    row.get('result') == 'started' and int(row['seq']) > int(start['seq'])]
    boundary = min(later_starts, default=2**64)
    window = [row for row in rows if int(start['seq']) <= int(row['seq']) < boundary]
    ready = [row for row in window if row.get('phase') == 'gpu_paint_conversion' and
             row.get('result') == 'ready' and row.get('entering') == '0']
    require(len(ready) == 1 and ready[0].get('object_id') == str(obj), 'Missing, duplicate or mismatched native exit ready event')
    ready = ready[0]
    require(int(ready['ts_us']) > int(start['ts_us']) and int(ready['seq']) > int(start['seq']),
            'Native exit timestamps or sequence are reversed')
    window = [row for row in window if int(row['seq']) <= int(ready['seq'])]
    def one(phase, result, **fields):
        found = [row for row in window if row.get('phase') == phase and row.get('result') == result and
                 all(row.get(key) == str(value) for key, value in fields.items())]
        require(len(found) == 1, 'Missing, duplicate or mismatched native exit obligation: '+phase+'/'+result)
        return found[0]
    accepted = [row for row in rows if row.get('phase') == 'gpu_paint_page_project_coordinator' and
                row.get('result') == 'accepted' and binding['native_after_seq'] < int(row['seq']) < int(ready['seq']) and
                all(row.get(key) == str(value) for key, value in {'project_id': project, 'object_id': obj,
                    'volume_id': vol, 'commit_revision': revision, 'source_snapshot_time': snapshot,
                    'current_snapshot_time': snapshot, 'authority_retained': 1, 'model_mutated': 0}.items())]
    require(len(accepted) == 1, 'Native exit lacks its exact same-close accepted handoff and current baseline')
    accepted = accepted[0]
    waiting = one('gpu_paint_conversion', 'waiting_scene', entering=0, object_id=obj,
                  after_present_count=before['scene']['present_count'])
    scenes = [row for row in window if row.get('phase') == 'gpu_paint_scene_presentation' and
              row.get('result') == 'complete' and row.get('presented') == '1' and
              row.get('page_frame_complete') == '1' and row.get('frame_pending') == '0' and
              row.get('frame_serial') == row.get('presented_frame_serial') and
              int(row.get('present_count', 0)) > before['scene']['present_count']]
    require(scenes, 'Native exit has no actual complete Scene frame after its baseline')
    scene = scenes[0]
    prepares = [row for row in rows if binding['native_after_seq'] < int(row['seq']) < int(scene['seq']) and
                row.get('phase') == 'gpu_paint_page_project_coordinator' and
                row.get('result') == 'prepare_only_advanced' and all(row.get(key) == str(value) for key, value in {
                    'project_id': project, 'object_id': obj, 'volume_id': vol, 'commit_revision': revision,
                    'source_snapshot_time': snapshot, 'source_annotation_timestamp': timestamp,
                    'model_mutated': 0, 'page_actions_dispatched': 0}.items()) and
                (row.get('private_worker_started') == '1' or row.get('candidate_ready') == '1' or
                 (accepted.get('preparation_retiring') == '1' and accepted.get('prepared_reused') == '0' and
                  row.get('private_worker_started') == row.get('candidate_ready') == '0'))]
    require(prepares,
            'Native exit lacks current-baseline private prepare-only advancement before Scene ACK')
    queued_retirement = prepares[0].get('private_worker_started') == prepares[0].get('candidate_ready') == '0'
    retirement_proof = {}
    if queued_retirement:
        pending = [row for row in rows if int(accepted['seq']) < int(row['seq']) < int(prepares[0]['seq']) and
            row.get('phase') == 'gpu_paint_page_project_coordinator' and row.get('result') == 'preparation_retirement_pending' and
            all(row.get(key) == str(value) for key, value in {'project_id': project, 'volume_id': vol,
                'projection_started': 0, 'compatibility_started': 0, 'cold_history_retiring': 0,
                'weak_retirement_barrier': 1, 'authority_retained': 1}.items())]
        require(len(pending) == 1, 'Queued private prepare lacks its exact retained-authority retirement barrier')
        cancelled = [row for row in rows if binding['native_after_seq'] < int(row['seq']) < int(accepted['seq']) and
            row.get('phase') == 'gpu_paint_page_prepare' and row.get('result') == 'cancelled' and
            all(row.get(key) == str(value) for key, value in {'reason': 'scene_handoff_superseded',
                'commit_revision': revision, 'mesh_idx': mesh['index'], 'worker_started': 1, 'captured': 1,
                'candidate_ready': 0, 'model_mutated': 0, 'history_mutated': 0}.items()) and
            row.get('tid') == accepted.get('tid')]
        require(len(cancelled) == 1, 'Queued private prepare lacks exact superseded worker cancellation evidence')
        retired = [row for row in rows if int(cancelled[0]['seq']) < int(row['seq']) < int(accepted['seq']) and
            row.get('phase') == 'gpu_paint_page_prepare_memory' and row.get('boundary') == 'gui_owners_retired' and
            row.get('volume_id') == str(vol) and row.get('commit_revision') == str(revision) and
            row.get('detached_worker_may_still_own_allocations') == '1']
        old_starts = [row for row in rows if int(row['seq']) < int(cancelled[0]['seq']) and
            row.get('phase') == 'gpu_paint_page_prepare' and row.get('result') == 'final_output_started' and
            row.get('volume_id') == str(vol) and row.get('commit_revision') == str(revision) and
            row.get('worker_thread_starts') == '1' and row.get('maximum_candidates') == '1' and
            row.get('gui_drives_next_slice') == '0' and row.get('full_store_retained') == '0']
        require(len(retired) == 1 and old_starts,
                'Queued private prepare lacks its actual prior worker start/GUI retirement chain')
        retirement_proof = {'retirement_pending': pending[0], 'retired_worker_cancelled': cancelled[0],
            'gui_owners_retired': retired[0], 'prior_private_worker_started': max(old_starts, key=lambda row: int(row['seq']))}
    reused = accepted.get('prepared_reused') == '1'
    inherited = reused or accepted.get('preparation_retiring') == '1'
    if reused:
        require(any(row.get('candidate_ready') == '1' for row in prepares),
                'Reused private preparation requires this handoff current-baseline ready candidate proof')
    history = [row for row in rows if int(row['seq']) < int(ready['seq']) and
               (inherited or int(row['seq']) > binding['native_after_seq']) and
               row.get('volume_id') == str(vol) and row.get('commit_revision') == str(revision)]
    # Idle preparation can supply the exact prepared candidate before toolbar
    # exit. It is admitted only by this close's accepted prepared_reused marker,
    # current source snapshot/timestamp proof, and actual historical producer.
    producer_candidates = [row for row in history if
        (row.get('phase') == 'gpu_paint_page_final_materialization' and row.get('result') == 'started') or
        (inherited and row.get('phase') == 'gpu_paint_page_prepare' and row.get('result') == 'final_output_started')]
    require(producer_candidates, 'Missing actual current-value private producer start evidence')
    producer = max(producer_candidates, key=lambda row: int(row['seq']))
    require((int(producer['seq']) < int(scene['seq'])) if not queued_retirement else
            (producer.get('phase') == 'gpu_paint_page_final_materialization' and
             int(producer['seq']) > int(prepares[0]['seq']) and
             int(producer['seq']) > binding['native_after_seq']),
            'Native exit must prepare privately before Scene ACK or prove its queued retirement barrier')
    produced = [row for row in history if int(row['seq']) > int(producer['seq']) and
                ((row.get('phase') == 'gpu_paint_page_final_materialization' and row.get('result') == 'ready' and
                  row.get('full_store_materialized_nodes') == row.get('legacy_plan_materialized_nodes') == '0') or
                 (reused and row.get('phase') == 'gpu_paint_page_prepare' and row.get('result') == 'ready' and
                  row.get('preparation_mode') == 'page_final_packed' and row.get('full_store_retained') == '0' and
                  row.get('model_mutated') == row.get('history_mutated') == '0'))]
    require(len(produced) == 1, 'Missing, duplicate or mismatched actual private producer ready evidence')
    producer_ready = produced[0]
    providers = [row for row in history if int(producer['seq']) < int(row['seq']) <= int(producer_ready['seq']) and
                 row.get('phase') == 'gpu_paint_page_final_provider' and row.get('result') == 'ready' and
                 row.get('stage') == 'complete' and row.get('full_store_materialized_nodes') == '0' and
                 row.get('legacy_plan_materialized_nodes') == '0']
    require(len(providers) == 1, 'Missing or mismatched actual private PageFinal provider ready evidence')
    provider_ready = providers[0]
    model = one('gpu_paint_page_project_coordinator', 'model_published', project_id=project,
                volume_id=vol, target=0, commit_revision=revision, source_snapshot_time=snapshot,
                current_snapshot_time=snapshot, legacy_annotation_published=1, page_authority_unchanged=1,
                annotation_timestamp=observed['paint_annotations']['paint']['annotation_timestamp'])
    published = one('gpu_paint_hierarchy_compatibility_project_coordinator', 'published', project_id=project,
                    object_id=obj, volume_id=vol, commit_revision=revision, source_snapshot_time=snapshot,
                    current_snapshot_time=snapshot, live_annotation_timestamp=timestamp, compatibility_status='published',
                    publication_stage='complete', stale_reason='none', gui_thread=1, legacy_annotation_published=1,
                    entry_released=1, cpu_full_materialization=0)
    require((queued_retirement or int(producer['seq']) < int(scene['seq'])) and
            int(scene['seq']) < int(model['seq']) <=
            int(published['seq']) < int(ready['seq']) and int(waiting['seq']) < int(scene['seq']) and
            int(producer['seq']) < int(provider_ready['seq']) <= int(producer_ready['seq']) < int(model['seq']),
            'Native exit must prepare privately before Scene ACK and publish Model only after complete Scene')
    selected = {'accepted': accepted, 'started': start, 'waiting_scene': waiting, 'prepare_only_advanced': prepares[0], 'producer_started': producer,
                'first_complete_scene': scene, 'provider_ready': provider_ready,
                'producer_ready': producer_ready, 'model_published': model,
                'compatibility_published': published, 'ready': ready}
    selected.update(retirement_proof)
    ordered = sorted(selected.values(), key=lambda row: int(row['seq']))
    require(all(int(a['ts_us']) <= int(b['ts_us']) for a, b in zip(ordered, ordered[1:])),
            'Native exit producer timestamps contradict actual obligation order')
    require(ready.get('scene_presented') == '1' and
            int(ready['scene_present_count']) >= int(scene['present_count']) and
            int(ready['presented_frame_serial']) >= int(scene['presented_frame_serial']) and
            after['scene']['present_count'] >= int(ready['scene_present_count']) and
            after['scene']['presented_frame_serial'] >= int(ready['presented_frame_serial']),
            'Native exit ready is not backed by the actual presented Scene and subsequent observed state')
    observed_snapshot = after['snapshot_time']
    require(type(observed_snapshot) is int and observed_snapshot >= snapshot,
            'Post-publication observation has an unexplained or multiple snapshot advance')
    leaving_metadata = typed_leaving_snapshot_metadata(before, after) if observed_snapshot != snapshot else None
    observation_ids = [key for key in sorted(requests, key=positions.get)
                       if positions[exit_id] <= positions[key] <= positions[observed_id]]
    for row in protocol_rows[positions[exit_id]+1:positions[observed_id]+1]:
        if row.get('kind') != 'request':
            continue
        value = row.get('value', {}); operation = value.get('payload', {})
        require(value.get('command') == 'gpu_paint_test' and isinstance(operation, dict) and
                operation.get('op') in ('state', 'render'),
                'A mutating request intervened between actual exit and its final observation')
    require(all(key == exit_id or requests[key].get('op') in ('state', 'render') for key in observation_ids),
            'A mutating request intervened between actual exit and its final observation')
    # GLGizmosManager deliberately takes LeavingGizmoWithAction only after the
    # Page publication callback. Its single new history snapshot can complete
    # between two passive observations; it does not change the publication's
    # source/current snapshot guard, which remains exact above.
    content_keys = ('object_id', 'volume_id', 'source_facets', 'annotation_hash_schema', 'annotation_hash',
                    'annotation_token_valid', 'annotation_token', 'annotation_empty', 'annotation_bitstream_bits',
                    'annotation_mapping_count', 'annotation_used_state_bits', 'registry_annotation_target',
                    'registry_annotation_token_valid', 'registry_annotation_token', 'paint_annotations')
    def content(value):
        require(all(key in value for key in content_keys), 'Raw publication content/token proof is incomplete')
        return {key: value[key] for key in content_keys}
    previous_snapshot = snapshot
    publication_observations = []
    for key in observation_ids:
        state = responses.get(key, {}).get('state')
        if not isinstance(state, dict):
            continue
        current_snapshot = state.get('snapshot_time')
        require(type(current_snapshot) is int and current_snapshot in (snapshot, observed_snapshot) and previous_snapshot <= current_snapshot,
                'Raw exit observations contain a reversed or multiple snapshot advance')
        previous_snapshot = current_snapshot
        if observed_snapshot == snapshot:
            continue
        values = state.get('volumes', [])
        published_value = len(values) == 1 and values[0].get('paint_annotations', {}).get('paint', {}).get(
            'annotation_timestamp') == observed['paint_annotations']['paint']['annotation_timestamp']
        if current_snapshot == observed_snapshot or published_value:
            require(published_value and state.get('project_id') == project and
                    state.get('project_page_state') in (0, 2) and state.get('paint_on') is False and
                    content(values[0]) == content(observed),
                    'LeavingGizmo snapshot changed published content/token/volume or preceded publication')
            publication_observations.append(key)
    leaving = None
    if observed_snapshot != snapshot:
        stored = [row for row in rows if int(ready['seq']) < int(row['seq']) < boundary and
                  row.get('phase') == 'gpu_paint_application_undo_storage' and row.get('result') == 'stored' and
                  all(row.get(key) == str(value) for key, value in {
                      'format': 'packed_bits_v1', 'snapshot_time': leaving_metadata['stored_snapshot_time'],
                      'object_id': leaving_metadata['annotation_object_id'],
                      'annotation_timestamp': observed['paint_annotations']['paint']['annotation_timestamp'],
                      'bit_count': observed['annotation_bitstream_bits'],
                      'mapping_count': observed['annotation_mapping_count'],
                      'used_state_count': observed['annotation_used_state_bits'],
                      'full_payload_staging_copies': 0}.items()) and int(row['ts_us']) > int(ready['ts_us'])]
        target_writes = [row for row in rows if int(ready['seq']) < int(row['seq']) < boundary and
            row.get('phase') == 'gpu_paint_application_undo_storage' and row.get('result') == 'stored' and
            row.get('object_id') == str(leaving_metadata['annotation_object_id']) and
            int(row.get('snapshot_time', -1)) >= snapshot]
        require(len(target_writes) == 1 and len(stored) == 1 and target_writes[0] == stored[0] and publication_observations,
                'Single LeavingGizmo snapshot advance lacks its exact post-ready packed Undo event')
        leaving = {'schema': 'post_publication_typed_single_leaving_snapshot_v2',
                   'main_stack_proof': leaving_metadata, 'source_snapshot_time': snapshot,
                   'observed_snapshot_time': observed_snapshot, 'packed_undo_event': stored[0],
                   'publication_observation_request_ids': publication_observations,
                   'read_only_request_count': len(observation_ids)-1,
                   'published_content': content(observed)}
    origin = min((accepted, start), key=lambda row: int(row['ts_us']))
    return {'schema': 'production_exit_scene_and_model_ready_v1', 'native_pid': pid, 'exit_ordinal': ordinal,
            'project_id': project, 'object_id': obj, 'volume_id': vol, 'commit_revision': revision,
            'source_snapshot_time': snapshot, 'baseline_annotation_timestamp': timestamp,
            'observed_snapshot_time': observed_snapshot, 'leaving_snapshot': leaving,
            'source_annotation_token': volume['annotation_token'], 'prepared_reused': reused,
            'private_preparation_inherited': inherited, 'retirement_barrier_queued': queued_retirement,
            'private_producer_started_before_first_scene': int(producer['seq']) < int(scene['seq']),
            'published_annotation_timestamp': observed['paint_annotations']['paint']['annotation_timestamp'],
            'elapsed_ms': (int(ready['ts_us'])-int(origin['ts_us']))/1000.,
            'conversion_elapsed_ms': (int(ready['ts_us'])-int(start['ts_us']))/1000.,
            'handoff_before_conversion_ms': max(0, int(start['ts_us'])-int(accepted['ts_us']))/1000.,
            'first_complete_scene_ms': (int(scene['ts_us'])-int(origin['ts_us']))/1000.,
            'observed_annotation_bitstream_bits': observed['annotation_bitstream_bits'],
            'readback_in_performance_measurement': False, 'evidence_rows': selected}


def source_state(state):
    require(len(state['volumes']) == 1 and state['volumes'][0]['source_facets'] == FACETS,
            'The production importer did not retain all 8,461,756 original STL facets')
    values = state['scene_volumes']
    require(len(values) == 1 and values[0]['model_indices'] == FACETS*3,
            'Ordinary Scene source draw geometry is incomplete or simplified')
    return values[0]


def verify_exit_limits(item):
    receipt = item.get('production_exit', {})
    require(receipt.get('schema') == 'production_exit_scene_and_model_ready_v1' and
            math.isfinite(receipt.get('elapsed_ms', math.nan)) and receipt['elapsed_ms'] > 0,
            'Production exit timing requires actual native Scene and Model completion evidence')
    require(receipt['elapsed_ms'] <= ENGINEERING_LIMITS['exit_elapsed_ms'],
            'Actual production exit-to-complete-Scene-and-Model time exceeds the reviewed 30 s engineering limit')
    require(item['memory']['sampled_private_growth_bytes'] <=
            ENGINEERING_LIMITS['exit_sampled_private_growth_bytes'],
            'Actual exit private memory growth exceeds the reviewed 4 GiB engineering limit')


def audit_exit_phase(protocol, profile, pid, item):
    actual = native_exit_receipt(protocol, profile, pid, item['exit_binding'])
    require(actual == item.get('production_exit'), 'Production exit timing/obligations differ from raw native evidence')
    require(item.get('external_observed_elapsed_ms') == item['elapsed_ms'],
            'External command/observation elapsed telemetry differs from the complete sampling window')
    verify_exit_limits(item)
    return actual


def audit_height_history(protocol, profile, pid, binding, stroke_receipts, exit_binding):
    """Distinguish live stroke history from the deliberately reduced session."""
    require(binding.get('schema') == 'actual_height_live_and_grouped_history_v1',
            'Missing live-stroke and reduced-session history binding')
    requests, responses, positions, protocol_rows = protocol_index(protocol, pid)
    native = native_records(profile, pid)
    def state(request_id):
        require(request_id in requests and request_id in responses and
                requests[request_id].get('op') == 'state' and
                isinstance(responses[request_id].get('state'), dict),
                'History evidence requires actual read-only state replies')
        value = responses[request_id]['state']
        require(value.get('native_pid') == pid and value.get('paint_on') is True and
                value.get('painter', {}).get('busy') is False and
                value.get('painter', {}).get('failed') is False and
                value.get('painter', {}).get('history_pending') is False,
                'History identity was not settled in the actual painter')
        return value
    initial_id = binding['initial_request_id']; initial = state(initial_id)
    require(initial['volumes'] and all(v['annotation_empty'] for v in initial['volumes']),
            'Original Height history baseline must be exactly unpainted')
    require(stroke_receipts, 'History requires the actual committed stroke receipts')
    committed = [state(row['committed_request_id']) for row in stroke_receipts]
    hashes = [identity(row) for row in committed]
    require(positions[initial_id] < positions[stroke_receipts[0]['down_request_id']],
            'Initial Page identity was not frozen before the first Height stroke')
    scope = lambda value: (value['project_id'], [(v['object_id'], v['volume_id'], v['source_facets'])
                                               for v in value['volumes']])
    annotation = lambda value: [{key: v[key] for key in ('annotation_hash', 'annotation_token',
        'annotation_bitstream_bits', 'annotation_mapping_count', 'annotation_used_state_bits')}
        for v in value['volumes']]
    require(all(scope(value) == scope(initial) for value in committed),
            'Committed Height history changed its original source geometry scope')
    def round_trip(kind, expected_undo):
        item = binding[kind]
        ids = [item[key] for key in ('before_request_id', 'undo_request_id', 'undone_request_id',
                                    'redo_request_id', 'redone_request_id')]
        require(all(key in requests and key in responses for key in ids) and
                all(a < b for a, b in zip([positions[key] for key in ids], [positions[key] for key in ids][1:])),
                'Actual Undo/Redo history requests are absent, duplicated or reordered')
        before, undone, redone = (state(key) for key in (ids[0], ids[2], ids[4]))
        require(requests[ids[1]].get('op') == 'undo' and requests[ids[3]].get('op') == 'redo',
                'History round trip must invoke the actual Plater Undo then Redo')
        for row in protocol_rows[positions[ids[0]]:positions[ids[-1]]+1]:
            if row.get('kind') != 'request': continue
            value = row.get('value', {}); payload = value.get('payload', {})
            require(value.get('command') == 'gpu_paint_test' and
                    (payload.get('op') in ('state', 'render') or
                     payload.get('request_id') in (ids[1], ids[3])),
                    'A different mutating action intervened in the actual history round trip')
        require(all(scope(value) == scope(initial) for value in (before, undone, redone)),
                'History changed the source project/object/volume geometry scope')
        require(identity(before) == hashes[-1] and identity(undone) == expected_undo and
                identity(redone) == hashes[-1],
                'Actual history restored the wrong live-stroke or grouped-session Page value')
        snapshots = [value['snapshot_time'] for value in (before, undone, redone)]
        require(snapshots[1] < snapshots[0] and snapshots[2] > snapshots[1] and
                undone.get('can_redo') is True and redone.get('can_undo') is True,
                'Actual Undo/Redo did not navigate the application snapshot cursor')
        if kind == 'grouped_session':
            require(snapshots[1] == initial['snapshot_time'] and
                    annotation(undone) == annotation(initial) and annotation(redone) == annotation(before),
                    'Reduced-session Undo/Redo changed its exact original or published annotation')
        else:
            require(snapshots[1] == (committed[-2] if len(committed) > 1 else initial)['snapshot_time'],
                    'Live-stroke Undo did not return to the exact preceding snapshot')
        first, last = item['native_after_seq'], item['native_through_seq']
        require(type(first) is int and type(last) is int and 0 <= first < last,
                'Native history sequence window is invalid')
        rows = [row for row in native if first < int(row['seq']) <= last]
        navigation = [row for row in rows if row.get('phase') == 'gpu_paint_application_history_navigation'
                      and row.get('result') == 'requested']
        require(len(navigation) == 2, 'Actual Plater history navigation receipts are missing or duplicated')
        proofs = []
        for ordinal, (direction, source, target) in enumerate((('undo', snapshots[0], snapshots[1]),
                                                              ('redo', snapshots[1], snapshots[2]))):
            row = navigation[ordinal]
            require(row.get('direction') == direction and row.get('source_snapshot_time') == str(source)
                    and row.get('target_snapshot_time') == str(target),
                    'Native application history target disagrees with the actual raw cursor')
            entering, leaving = int(row['entering_boundaries']), int(row['leaving_boundaries'])
            require((entering >= 1 and leaving >= 1) if kind == 'grouped_session' else
                    (entering == 0 and leaving == 0),
                    'Native history crossed the wrong live-stroke or reduced-session boundaries')
            if direction == 'undo':
                require(row.get('target_snapshot_type') == '1',
                        'Undo must select the real GizmoAction predecessor snapshot')
            end = int(navigation[ordinal+1]['seq']) if ordinal+1 < len(navigation) else last+1
            complete = [candidate for candidate in rows if int(row['seq']) < int(candidate['seq']) < end and
                candidate.get('phase') == 'gpu_paint_application_history_timing' and
                candidate.get('boundary') == 'application_restore_complete' and
                candidate.get('direction') == direction and candidate.get('source_snapshot_time') == str(source) and
                candidate.get('target_snapshot_time') == str(target)]
            require(len(complete) == 1 and int(complete[0]['ts_us']) >= int(row['ts_us']),
                    'Actual history target did not finish its native application restore')
            proofs.append({'direction': direction, 'source_snapshot_time': source, 'target_snapshot_time': target,
                           'requested_seq': int(row['seq']), 'completed_seq': int(complete[0]['seq']),
                           'entering_boundaries': entering, 'leaving_boundaries': leaving,
                           'target_snapshot_type': int(row['target_snapshot_type'])})
        return {'before_identity': identity(before), 'undone_identity': identity(undone),
                'redone_identity': identity(redone), 'navigation': proofs}
    live = round_trip('live_stroke', hashes[-2] if len(hashes) > 1 else identity(initial))
    grouped = round_trip('grouped_session', identity(initial))
    require(positions[binding['live_stroke']['redone_request_id']] <
            positions[exit_binding['baseline_request_id']] < positions[exit_binding['observed_request_id']] <
            positions[binding['grouped_session']['before_request_id']],
            'Live-stroke and grouped-session history did not bracket the actual toolbar exit')
    return {'schema': binding['schema'], 'native_pid': pid, 'initial_page_identity': identity(initial),
            'final_page_identity': hashes[-1], 'live_stroke': live, 'grouped_session': grouped}


def actual_history_round_trip(app, directory, expected_undo, expected_final):
    evidence = getattr(app, 'accepted_height_evidence', False)
    before = app.state(i1_metadata=True) if evidence else app.state()
    before_id = app.last_request_id
    require(identity(before) == expected_final, 'Actual history round trip did not start from the final Height value')
    rows = native_records(directory/'paint.profile.log', app.process.pid)
    binding = {'before_request_id': before_id,
               'native_after_seq': max((int(row['seq']) for row in rows), default=0)}
    app.op('undo'); binding['undo_request_id'] = app.last_request_id
    undone = app.settled(paint=True)
    if evidence: undone = app.state(i1_metadata=True)
    binding['undone_request_id'] = app.last_request_id
    require(identity(undone) == expected_undo, 'Actual Plater Undo restored the wrong exact history value')
    app.op('redo'); binding['redo_request_id'] = app.last_request_id
    redone = app.settled(paint=True)
    if evidence: redone = app.state(i1_metadata=True)
    binding['redone_request_id'] = app.last_request_id
    require(identity(redone) == expected_final, 'Actual Plater Redo did not restore the exact final Height value')
    rows = native_records(directory/'paint.profile.log', app.process.pid)
    binding['native_through_seq'] = max((int(row['seq']) for row in rows), default=0)
    return binding


def run_case(application, directory, case, stl, count):
    app = sampler = None
    case.update(id=f'gpu_height8_{count}_stroke_exit', stroke_count=count, status='failed', phases=[],
                requires_gpu_lifetime_evidence=True)
    try:
        app = HeightApplication(application, directory, case, filament_colors=COLORS)
        sampler = ProcessSampler(app.process, directory / 'process-memory.jsonl'); sampler.start()
        with phase(app, sampler, case, 'import_original_stl'):
            reply = app.request('trigger_load_project2', {'file': str(stl), 'discard_preset_changes': True}, timeout=600)
            require(reply['payload']['status'] == 'loaded', 'Actual STL import did not finish')
            app.op('select_all'); app.op('render'); app.settled(paint=False)
        initial = app.state(); source_state(initial)
        require(initial['volumes'][0]['annotation_empty'], 'Original STL unexpectedly contains painting')
        references = {view: capture(app, directory, 'before-'+view, view) for view in VIEWS}
        with phase(app, sampler, case, 'enter_height_painter'):
            app.enter(); app.height_max()
            initial_height = app.state()
            case['history_binding'] = {'schema': 'actual_height_live_and_grouped_history_v1',
                                       'initial_request_id': app.last_request_id}
        history = []; receipts = []
        for ordinal in range(count):
            with phase(app, sampler, case, f'height8_stroke_{ordinal+1}') as item:
                app.click('palette.' + str((ordinal % 3)+2))
                # A Height pen click is one real accepted world-Z band. A screen
                # horizontal drag on this detailed surface spans different Z
                # values and can legitimately hit the protected 4M root cap.
                screen_fraction = HEIGHT_Y_FRACTIONS[count][ordinal]
                painted, receipt = app.height_stroke(screen_fraction, (ordinal % 3)+2)
                receipt['ui_y_fraction'] = screen_fraction
                require_gpu_stroke(painted)
                current = identity(painted)
                require(not history or current != history[-1], 'Height stroke did not change the actual committed Page')
                history.append(current)
                receipts.append(receipt)
                item.update(page_identity=current, real_stroke=painted['painter']['last_stroke'])
        bands = [receipt['band'] for receipt in receipts]
        validate_bands(bands, count); case['accepted_height_bands'] = bands
        case['height_input_receipts'] = receipts
        case['fixture'] = {'schema': 'density_matched_real_ui_height8_v1',
                           'y_fractions': list(HEIGHT_Y_FRACTIONS[count]),
                           'exact_original_user_coordinate_replay': False}
        # Closing deliberately reduces consecutive GizmoAction snapshots.
        # Verify the individual last stroke while that live interval still exists.
        with phase(app, sampler, case, 'actual_live_height_undo_redo_before_exit'):
            case['history_binding']['live_stroke'] = actual_history_round_trip(
                app, directory, history[-2] if count > 1 else identity(initial_height), history[-1])
        with phase(app, sampler, case, 'exit_to_complete_ordinary_scene') as item:
            baseline = app.state(); baseline_request = app.last_request_id
            previous_present = baseline['scene']['present_count']
            native_before = native_records(directory/'paint.profile.log', app.process.pid)
            item['exit_binding'] = {'baseline_request_id': baseline_request,
                'native_after_seq': max((int(row['seq']) for row in native_before), default=0),
                'exit_ordinal': 1+sum(row.get('phase') == 'gpu_paint_conversion' and
                                     row.get('result') == 'started' and row.get('entering') == '0'
                                     for row in native_before),
                'exit_request_id': f'r{app.sequence+1:05d}'}
            app.op('gizmo', target='none')
            exited = app.settled(paint=False, cut=False, logical_closed=True)
            item['exit_binding']['observed_request_id'] = app.last_request_id
            require(exited['scene']['present_count'] > previous_present,
                    'Exit did not present a complete new ordinary Scene frame')
            source = source_state(exited)
            require(source['legacy_model_count'] == 0 and source['legacy_indices'] == 0,
                    'Large Height exit expanded legacy color triangles instead of preserving the native scene')
            require(not exited['volumes'][0]['annotation_empty'], 'Exit lost actual model paint annotations')
            item['scene_receipt'] = exited['scene']
        item['external_observed_elapsed_ms'] = item['elapsed_ms']
        item['production_exit'] = native_exit_receipt(directory/'protocol.jsonl', directory/'paint.profile.log',
                                                      app.process.pid, item['exit_binding'])
        verify_exit_limits(item)
        case['geometry'] = []
        for view in VIEWS:
            after = capture(app, directory, 'after-'+view, view)
            case['geometry'].append(geometry_parity(references[view], after))
        annotation_hash = exited['volumes'][0]['annotation_hash']
        with phase(app, sampler, case, 'reentry_and_actual_height_undo_redo'):
            reentered = app.enter()
            require(identity(reentered) == history[-1], 'Height Page semantics changed after actual reentry')
            # Reopening starts at B0 of the reduced prior session; one global
            # Undo restores its exact pre-session value, not its penultimate pen.
            case['history_binding']['grouped_session'] = actual_history_round_trip(
                app, directory, identity(initial_height), history[-1])
            case['history_receipt'] = audit_height_history(directory/'protocol.jsonl',
                directory/'paint.profile.log', app.process.pid, case['history_binding'], receipts,
                item['exit_binding'])
            app.op('gizmo', target='none'); closed = app.settled(paint=False, logical_closed=True)
            require(closed['volumes'][0]['annotation_hash'] == annotation_hash,
                    'Repeated exit after Undo/Redo changed durable painting')
        saved = directory / 'height-saved.3mf'
        with phase(app, sampler, case, 'save_actual_painted_3mf') as save_phase:
            case['save_thumbnail_receipt'] = actual_gpu_thumbnail_save(app, directory, saved)
            save_phase['save_binding'] = case['save_thumbnail_receipt']['request_binding']
        case.update(status='passed', checks=list(CHECKS), page_identity=history[-1],
                    source_facets=FACETS, saved_project=str(saved), saved_sha256=sha256(saved),
                    durable_annotation_hash=annotation_hash)
    except Exception as error:
        case.update(status='failed', error={'type': type(error).__name__, 'message': str(error)})
    finally:
        if app:
            try:
                app.close()
            except Exception as error:
                case.update(status='failed', close_error=str(error))
        if sampler:
            case['process_memory_evidence'] = sampler.close()
            if sampler.memory_guard_failure:
                case.update(status='failed', memory_guard_failure=sampler.memory_guard_failure)
            if sampler.errors or sampler.sampler_errors:
                case.update(status='failed', memory_evidence_failure={
                    'query_errors': sampler.errors, 'sampler_errors': sampler.sampler_errors})
                case.setdefault('error', {'type': 'IncompleteEvidence',
                    'message': 'Owned-process memory sampling reported a query/background failure'})
        if app:
            protocol, profile = directory/'protocol.jsonl', directory/'paint.profile.log'
            if protocol.is_file():
                case['protocol_sha256'] = sha256(protocol)
            if profile.is_file():
                case['compact_projection_diagnostics'] = compact_diagnostics(profile, app.process.pid)
            if case.get('status') == 'passed':
                try:
                    require(not case.get('product_failure'), 'Actual product failure occurred before cleanup')
                    derived = audit_height_inputs(protocol, profile, app.process.pid,
                                                  case.get('height_input_receipts', []), count)
                    require(derived == case['accepted_height_bands'], 'Raw accepted Height bands differ')
                except Exception as error:
                    case.update(status='failed', evidence_error=str(error))
        write_json(directory / 'case-report.json', case)


def audit_report(report, source_digest, executable_digest):
    issues = []
    def check(value, text):
        if not value: issues.append(text)
    check(report.get('source_manifest_sha256') == source_digest, 'Large Height source digest differs')
    check(report.get('engineering_limits') == ENGINEERING_LIMITS, 'Reviewed Height engineering limits differ')
    check(report.get('asset', {}).get('source_facets') == FACETS and report.get('asset', {}).get('simplification') is False,
          'Pinned unsimplified original STL evidence is missing')
    cases = report.get('cases', [])
    check(isinstance(cases, list) and all(isinstance(case, dict) for case in cases), 'Malformed large Height inventory')
    if not isinstance(cases, list) or not all(isinstance(case, dict) for case in cases):
        return {'status': 'failed', 'issues': issues}
    check(sorted(case.get('stroke_count', 0) for case in cases) == list(STROKE_COUNTS),
          'Required independent 1/2/3/4-stroke processes are incomplete or duplicated')
    pids = []
    for case in cases:
        label = str(case.get('id'))
        check(case.get('status') == 'passed', label+': did not pass')
        check(case.get('checks') == list(CHECKS), label+': required business proofs are missing')
        check(case.get('executable_sha256') == executable_digest, label+': executable identity differs')
        pid = case.get('native_pid'); pids.append(pid)
        check(type(pid) is int and pid > 0 and case.get('exit_code') == 0 and not case.get('cleanup_error'),
              label+': missing natural owned process exit')
        check(not case.get('first_paint_warning') and not case.get('product_failure'), label+': painting warning/failure occurred')
        ledger = case.get('gl_buffer_lifetimes', {})
        check(ledger.get('verification_passed') is True and ledger.get('processes') == [pid],
              label+': actual GL allocation lifetime evidence is missing')
        check(len(case.get('geometry', [])) == len(VIEWS) and
              {row.get('view') for row in case.get('geometry', [])} == set(VIEWS),
              label+': complete source geometry camera coverage is missing')
        memory = case.get('process_memory_evidence', {})
        check(memory.get('samples', 0) > 0 and not memory.get('memory_guard_failure')
              and not case.get('memory_guard_failure'),
              label+': owned process memory evidence is missing')
        try:
            validate_bands(case.get('accepted_height_bands', []), case['stroke_count'])
            directory = Path(case['artifact_directory'])
            require(sha256(directory/'protocol.jsonl') == case['protocol_sha256'], 'Actual GUI protocol changed')
            derived = audit_height_inputs(directory/'protocol.jsonl', directory/'paint.profile.log', pid,
                                          case.get('height_input_receipts', []), case['stroke_count'])
            require(derived == case['accepted_height_bands'], 'Height bands differ from raw accepted input')
            require(case.get('fixture') == {'schema': 'density_matched_real_ui_height8_v1',
                'y_fractions': list(HEIGHT_Y_FRACTIONS[case['stroke_count']]),
                'exact_original_user_coordinate_replay': False} and
                [row.get('ui_y_fraction') for row in case['height_input_receipts']] ==
                list(HEIGHT_Y_FRACTIONS[case['stroke_count']]), 'Height density fixture differs from its registered real UI coordinates')
            diagnostics = compact_diagnostics(directory/'paint.profile.log', pid)
            require(diagnostics == case.get('compact_projection_diagnostics'), 'Compact projection summary differs from actual profile')
            if case['stroke_count'] >= 3:
                require(diagnostics['crossed_old_physical_group_threshold'],
                        'Actual 3/4-stroke fixture did not cover the old 67,108,864 physical-group trigger scale')
            phases = {item['id']: item for item in case['phases']}
            expected = {'import_original_stl', 'enter_height_painter', 'actual_live_height_undo_redo_before_exit',
                        'exit_to_complete_ordinary_scene',
                        'reentry_and_actual_height_undo_redo', 'save_actual_painted_3mf'} | {
                            f'height8_stroke_{ordinal+1}' for ordinal in range(case['stroke_count'])}
            require(len(phases) == len(case['phases']) and set(phases) == expected,
                    'Independent stage inventory is missing or duplicated')
            exit_phase = phases['exit_to_complete_ordinary_scene']
            audit_exit_phase(directory/'protocol.jsonl', directory/'paint.profile.log', pid, exit_phase)
            history = audit_height_history(directory/'protocol.jsonl', directory/'paint.profile.log', pid,
                case.get('history_binding', {}), case['height_input_receipts'], exit_phase['exit_binding'])
            require(history == case.get('history_receipt'), 'Actual live/grouped history summary differs from raw evidence')
            saved_receipt = audit_gpu_thumbnail_save(directory/'protocol.jsonl', directory/'paint.profile.log', pid,
                phases['save_actual_painted_3mf']['save_binding'], case['saved_project'])
            require(saved_receipt == case.get('save_thumbnail_receipt'),
                    'Actual GPU thumbnail save summary differs from raw complete save evidence')
            records = [json.loads(line) for line in Path(memory['path']).read_text(encoding='utf-8').splitlines()]
            audit_phase_memory(records, pid, memory, phases)
            for geometry in case['geometry']:
                verified = geometry_parity(geometry['before'], geometry['after'])
                require(all(geometry.get(key) == verified[key] for key in (
                    'source_mask_pixels', 'missing_source_pixels', 'missing_source_fraction',
                    'depth_epsilon', 'missing_fraction_limit')), 'Source coverage summary differs from raw frame files')
            require(sha256(memory['path']) == memory['sha256'], 'Owned-process CPU memory samples changed')
            require(sha256(case['saved_project']) == case['saved_sha256'], 'Actual saved Height project changed')
            require(sha256(Path(case['artifact_directory'])/'paint.profile.log') == case['profile_sha256'],
                    'Actual native paint profile changed')
        except Exception as error:
            issues.append(label+': '+str(error))
    check(len(set(pids)) == len(pids), 'Large Height scenarios reused a GUI process')
    return {'status': 'passed' if not issues else 'failed', 'issues': issues}


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--application', required=True)
    parser.add_argument('--stl', default=os.environ.get('GPU_PAINT_VERIFY_ASSET_8M_STL'))
    parser.add_argument('--asset-manifest', default=str(HERE/'assets_manifest.json'))
    parser.add_argument('--source-digest', required=True)
    parser.add_argument('--output', required=True)
    parser.add_argument('--strokes', type=int, choices=STROKE_COUNTS, nargs='+', default=list(STROKE_COUNTS))
    parser.add_argument('--parent-gate-lock', action='store_true', help='The calling run_gate already holds its global GPU mutex')
    args = parser.parse_args(argv)
    output = Path(args.output).resolve()
    if output.exists(): parser.error('Large Height acceptance requires a new output directory')
    output.mkdir(parents=True)
    report = {'schema_version': 1, 'scenario': 'actual_gui_original_8m_height8_exit_v1',
              'source_manifest_sha256': args.source_digest, 'status': 'incomplete',
              'acceptance_complete': False, 'stage_complete': False, 'started_utc': utc_now(), 'cases': [],
              'engineering_limits': ENGINEERING_LIMITS,
              'coverage_notes': ['The 30 s exit gate uses same-process native conversion started-to-ready timestamps, with actual complete Scene ACK and current-baseline Model publication independently proven. External observation elapsed remains separate; memory covers the complete longer command/observation window.',
                  'CPU RSS/private samples, paint Host accounting and instrumented GL requested bytes are separate; physical VRAM residency is not measured.',
                  'Pre-swap readback and oracle verification occur outside the measured exit interval.',
                  'This stage never substitutes for the complete full gate and its approved performance baselines.',
                  'Stage timings are reported for review; this scenario does not silently approve a new latency or memory baseline.']}
    try:
        if not args.stl:
            raise IncompleteEvidence('Set GPU_PAINT_VERIFY_ASSET_8M_STL or provide --stl')
        if os.name != 'nt':
            raise IncompleteEvidence('Real production GUI and CPU memory sampling require Windows')
        report['asset'] = validate_asset(args.stl, args.asset_manifest)
        report['asset_manifest_sha256'] = sha256(args.asset_manifest)
        application = Path(args.application).resolve()
        report['executable_sha256'] = sha256(application)
        selected = sorted(set(args.strokes))
        require(len(selected) == len(args.strokes), 'Duplicate stroke-count scenarios are not allowed')
        report['selected_stroke_counts'] = selected
        with nullcontext() if args.parent_gate_lock else gpu_exclusive():
            if active_gui_processes():
                raise IncompleteEvidence('Existing user GUI prevents isolated large Height verification; none was terminated')
            for count in selected:
                case = {}
                report['cases'].append(case)
                run_case(application, output/f'h{count}', case, Path(report['asset']['path']), count)
        report['audit'] = audit_report(report, args.source_digest, report['executable_sha256'])
        report['stage_complete'] = report['audit']['status'] == 'passed'
        report['status'] = 'passed' if report['stage_complete'] else (
            'failed' if any(case.get('status') == 'failed' for case in report['cases']) else 'incomplete')
    except IncompleteEvidence as error:
        report.update(status='incomplete', error={'type': type(error).__name__, 'message': str(error)})
    except Exception as error:
        report.update(status='failed', error={'type': type(error).__name__, 'message': str(error)})
    report['finished_utc'] = utc_now()
    write_json(output/'large-height-report.json', report)
    print(json.dumps({'status': report['status'], 'stage_complete': report['stage_complete'],
                      'acceptance_complete': False, 'report': str(output/'large-height-report.json')}))
    return 0 if report['status'] == 'passed' else 2 if report['status'] == 'incomplete' else 1


if __name__ == '__main__':
    raise SystemExit(main())
