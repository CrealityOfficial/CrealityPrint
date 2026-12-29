"""Bounded serial local primitive; not a complete or interactive hover query.

Fine keys must be unique canonical cells from the source builder. Edge words are
(local_a, local_b, production_float_weight_bits), before forest pruning. Ports
are candidates only. Native integration may borrow buffers 0/1/6 and allocate
only 12*N+32 extra bytes (including the 32-byte status). All simultaneously live
builder, cache, contour and retiring allocations still need combined admission.
"""
from collections import deque
import math
from pathlib import Path
import struct

MAX_NODES, MAX_EDGES = 32768, 98304
CLIP_UNSUPPORTED, STALE_CLIP, MISSING_SEED = 1, 2, 4
MATERIAL_MISMATCH, CAPACITY, INVALID_GRAPH, WORK_LIMIT = 8, 16, 32, 64
SAME_COLOR = 0xbf800000  # exactly float(-1)


def _float(word):
    return struct.unpack('<f', struct.pack('<I', word))[0]


def _rejected(error):
    return dict(complete=False, errors=error, selected=[], ports=[])


def reference(keys, states, edges, ports, seed, *, material=2,
              threshold_bits=SAME_COLOR, selected_capacity=None, port_capacity=None,
              clip_active=False, source_clip_tag=0, request_clip_tag=0):
    """Independent small-fixture BFS oracle, never called by the GPU candidate."""
    n = len(keys)
    if n > MAX_NODES or len(edges) > MAX_EDGES:
        return _rejected(WORK_LIMIT)
    if source_clip_tag != request_clip_tag:
        return _rejected(STALE_CLIP)
    if clip_active or source_clip_tag:
        return _rejected(CLIP_UNSUPPORTED)
    threshold = _float(threshold_bits)
    if not math.isfinite(threshold) or len(states) != n or material > 64 or \
            any(s < 0 or s > 64 for s in states) or any(p < 0 or p >= n for p in ports):
        return _rejected(INVALID_GRAPH)
    if any(len(k) != 4 or not 0 <= k[3] <= 31 for k in keys) or len(set(keys)) != n:
        return _rejected(INVALID_GRAPH)
    hits = [i for i, key in enumerate(keys) if key == seed]
    if not hits:
        return _rejected(MISSING_SEED)
    origin = hits[0]
    if states[origin] != material:
        return _rejected(MATERIAL_MISMATCH)
    adjacency = [[] for _ in keys]
    for a, b, word in edges:
        weight = _float(word)
        if not 0 <= a < n or not 0 <= b < n or not math.isfinite(weight) or not 0 <= weight <= 1:
            return _rejected(INVALID_GRAPH)
        if states[a] == material and states[b] == material and weight >= threshold:
            adjacency[a].append(b)
            adjacency[b].append(a)
    chosen, pending = {origin}, deque([origin])
    while pending:
        for other in adjacency[pending.popleft()]:
            if other not in chosen:
                chosen.add(other)
                pending.append(other)
    reached = chosen.intersection(ports)
    if len(chosen) > (n if selected_capacity is None else selected_capacity) or \
            len(reached) > (n if port_capacity is None else port_capacity):
        return _rejected(CAPACITY)
    return dict(complete=True, errors=0, selected=sorted(chosen), ports=sorted(reached))


class ComponentGpu:
    """Actual shader harness. Caller owns GL context and serial GPU scheduling."""
    def __init__(self, gl):
        self.gl = gl
        self.program = gl.program([(0x91B9, Path(__file__).with_name('component_expand.cs').read_text())])

    def run(self, keys, states, edges, ports, seed, *, material=2,
            threshold_bits=SAME_COLOR, selected_capacity=None, port_capacity=None,
            clip_active=False, source_clip_tag=0, request_clip_tag=0,
            budget=32*1024*1024, retained_untracked_bytes=0):
        n = len(keys)
        if n > MAX_NODES or len(edges) > MAX_EDGES:
            return _rejected(WORK_LIMIT)
        if len(states) != n or len(set(keys)) != n or any(p < 0 or p >= n for p in ports):
            return _rejected(INVALID_GRAPH)
        if not 0 < budget <= 32*1024*1024 or retained_untracked_bytes < 0:
            raise ValueError('local component budget')
        # Reserve the complete incremental footprint before constructing/uploading it.
        sizes = {0: max(16, n*32), 1: max(16, len(edges)*16), 2: max(16, n*8),
                 3: max(16, n*4), 5: 32, 6: max(16, n*16)}
        gl = self.gl
        peak = sum(sizes.values()) + sum(gl.buffer_sizes.values()) + gl.texture_bytes + retained_untracked_bytes
        if peak > budget:
            raise ValueError('combined local component GPU budget')
        terminal = set(ports)
        payloads = {
            0: b''.join(struct.pack('<8I', 0, 0, 0, 0, int(i in terminal), 0, 0, state)
                        for i, state in enumerate(states)),
            1: b''.join(struct.pack('<4I', a, b, weight, 0) for a, b, weight in edges),
            # Sentinel proves rejected dispatches leave the caller's candidate output untouched.
            2: struct.pack('<I', 0xdeadbeef)*(sizes[2]//4),
            3: bytes(sizes[3]), 5: bytes(32),
            6: b''.join(struct.pack('<4I', *key) for key in keys)}
        handles = {}
        try:
            for binding, payload in payloads.items():
                handles[binding] = gl.buffer(binding, payload or bytes(sizes[binding]))
            gl.UseProgram(self.program)
            uniforms = dict(node_count=n, edge_count=len(edges), material=material,
                            threshold_bits=threshold_bits, clip_active=int(clip_active),
                            source_clip_tag=source_clip_tag, request_clip_tag=request_clip_tag,
                            selected_capacity=n if selected_capacity is None else selected_capacity,
                            port_capacity=n if port_capacity is None else port_capacity)
            uniforms.update(zip(('seed_root', 'seed_lo', 'seed_hi', 'seed_depth'), seed))
            for name, value in uniforms.items():
                gl.Uniform1ui(gl.GetUniformLocation(self.program, name.encode()), value)
            gl.DispatchCompute(1, 1, 1)
            gl.MemoryBarrier(0x2200)
            gl.Finish()
            status = struct.unpack('<8I', gl.read(handles[5], 32))
            output = gl.read(handles[2], sizes[2])
            if not status[0]:
                if output != payloads[2]:
                    raise AssertionError('rejected local query changed candidate output')
                result = _rejected(status[1])
            else:
                rows = list(struct.iter_unpack('<2I', output[:n*8]))
                if status[1] or any(a > 1 or b > a for a, b in rows):
                    raise AssertionError('invalid complete local query output')
                result = dict(complete=True, errors=0,
                              selected=[i for i, (a, _) in enumerate(rows) if a],
                              ports=[i for i, (_, b) in enumerate(rows) if b])
                if status[2:4] != (len(result['selected']), len(result['ports'])):
                    raise AssertionError('local query counts differ from full output')
            result.update(owned_peak_bytes=peak, status=status, gpu_tested=True,
                          component_complete=False, acceptance_complete=False)
            return result
        finally:
            gl.delete_buffers(list(handles.values()))
