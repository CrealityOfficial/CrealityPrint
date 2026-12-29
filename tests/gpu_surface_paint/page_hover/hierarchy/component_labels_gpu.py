"""Same-color fine components, claims and real port-cache regression harness.

Shaders are serial correctness primitives except member extraction. They never
qualify angle/weighted queries or GUI latency. Source keys must already have the
production LSB-path / 3,2,1,0 DFS ordering; node IDs remain stable across revisits.
The owner binds source identity to the immutable cache/visited slice metadata;
cache header word7 binds its immutable source generation in addition to host
validation of the full source/request identity.

Caller owns an exclusive hardware GL context. No context is opened here. All
owned and pre-existing buffers/textures and retained bytes are admitted together
before allocation. Native integration must also charge fenced retirement.
"""
from collections import deque
from pathlib import Path
import struct

BAD = 0xffffffff
MAX_NODES, MAX_EDGES, MAX_SEEDS = 32768, 98304, 65536
CONTROL_BYTES = 16*32768
LIMIT = 32*1024*1024


def canonical_order(key):
    """Root ascending; path children descending from the LSB pair first."""
    root, lo, hi, depth = key
    path = lo | hi << 32
    return root, tuple(-((path >> (2*i)) & 3) for i in range(depth))


def _valid_key(key):
    return len(key) == 4 and all(isinstance(x, int) and 0 <= x <= BAD for x in key) \
        and key[3] <= 31 and (key[1] | key[2] << 32) >> (2*key[3]) == 0


def _valid_keys(keys):
    if not all(_valid_key(k) for k in keys):
        return False
    for a, b in zip(keys, keys[1:]):
        if canonical_order(a) >= canonical_order(b):
            return False
        if a[0] == b[0] and a[3] < b[3] and \
                ((a[1] | a[2] << 32) == ((b[1] | b[2] << 32) & ((1 << (2*a[3]))-1))):
            return False
    return True


def _reject(error, visited=()):
    return dict(complete=False, errors=error, labels=[], seed_groups=[], members=[],
                port_rows=[], claimed_groups=0, visited=set(visited), needs_expansion=[],
                expanded_seed_rows=0, unvisited_seed_rows=0, missing_seed_rows=0)


def _request_error(material, mode, clip_active, source_clip_tag, request_clip_tag,
                   source_identity, request_source_identity):
    if source_identity != request_source_identity or source_clip_tag != request_clip_tag:
        return 2
    if mode != 0 or clip_active or source_clip_tag:
        return 1
    return 32 if not 0 <= material <= 64 else 0


def reference(keys, states, edges, ports, seeds, *, material=4, visited=(),
              member_capacity=None, port_capacity=None, mode=0, clip_active=False,
              source_clip_tag=0, request_clip_tag=0, source_identity=0,
              request_source_identity=0):
    """Small-fixture independent BFS oracle; the GPU candidate never calls it."""
    n = len(keys)
    visited = set(visited)
    error = _request_error(material, mode, clip_active, source_clip_tag, request_clip_tag,
                           source_identity, request_source_identity)
    if n > MAX_NODES or len(edges) > MAX_EDGES or len(seeds) > MAX_SEEDS:
        return _reject(64, visited)
    if error:
        return _reject(error, visited)
    if len(states) != n or any(not 0 <= s <= 64 for s in states) or not _valid_keys(keys) \
            or any(not 0 <= p < n for p in ports) or any(not 0 <= g < n for g in visited):
        return _reject(32, visited)
    adjacency = [[] for _ in keys]
    for edge in edges:
        if len(edge) != 2 or any(not 0 <= i < n for i in edge):
            return _reject(32, visited)
        a, b = edge
        if states[a] == material and states[b] == material:
            adjacency[a].append(b)
            adjacency[b].append(a)
    labels = [BAD]*n
    for i in range(n):
        if states[i] != material or labels[i] != BAD:
            continue
        pending = deque([i])
        labels[i] = i
        while pending:
            for j in adjacency[pending.popleft()]:
                if labels[j] == BAD:
                    labels[j] = i
                    pending.append(j)
    index = {k: i for i, k in enumerate(keys)}
    groups = []
    for seed in seeds:
        if seed not in index:
            return _reject(4, visited)
        group = labels[index[seed]]
        if group == BAD:
            return _reject(8, visited)
        groups.append(group)
    chosen = set(groups)-visited
    members = [k for k, g in zip(keys, labels) if g in chosen]
    rows = [(keys[i], labels[i]) for i in sorted(set(ports)) if labels[i] != BAD]
    if len(members) > (n if member_capacity is None else member_capacity) or \
            len(rows) > (n if port_capacity is None else port_capacity):
        return _reject(16, visited)
    return dict(complete=True, errors=0, labels=labels, seed_groups=groups, members=members,
                port_rows=rows, claimed_groups=len(chosen), visited=visited | chosen)


def _range(keys, begin=None, count=None):
    start = min((k[0] for k in keys), default=0) if begin is None else begin
    size = max((k[0] for k in keys), default=start)-start+1 if count is None else count
    return start, size


def probe_reference(rows, seeds, visited, *, node_count=None, range_begin=None,
                    range_count=None, material=4, mode=0, clip_active=False,
                    source_clip_tag=0, request_clip_tag=0, source_identity=0,
                    request_source_identity=0, cache_source_identity=None):
    """Cache lookup oracle; counts distinguish unvisited groups from absent rows."""
    visited = set(visited)
    error = _request_error(material, mode, clip_active, source_clip_tag, request_clip_tag,
                           source_identity, request_source_identity)
    n = max((g for _, g in rows), default=-1)+1 if node_count is None else node_count
    begin, count = _range([k for k, _ in rows], range_begin, range_count)
    if cache_source_identity is not None and cache_source_identity != source_identity:
        return _reject(2, visited)
    if error:
        return _reject(error, visited)
    if n > MAX_NODES or len(seeds) > MAX_SEEDS or len(rows) > n or \
            not _valid_keys([k for k, _ in rows]) or \
            any(not 0 <= g < n or not begin <= k[0] < begin+count for k, g in rows) or \
            any(not 0 <= g < n for g in visited):
        return _reject(32, visited)
    lookup = dict(rows)
    groups = [lookup.get(k, BAD) if lookup.get(k, BAD) in visited else BAD for k in seeds]
    return dict(complete=True, errors=0, seed_groups=groups,
                needs_expansion=[i for i, g in enumerate(groups) if g == BAD], visited=visited,
                expanded_seed_rows=sum(g != BAD for g in groups),
                unvisited_seed_rows=sum(k in lookup and lookup[k] not in visited for k in seeds),
                missing_seed_rows=sum(k not in lookup for k in seeds))


class ComponentLabelsGpu:
    """Actual GPU harness; returned canonical members are sorted for comparison.

    Arena member appends are unordered on the GPU. Cache rows are GPU compacted
    in strict canonical order, and compared in their raw order without sorting.
    Every rejected invocation verifies that persistent visited bits are retained.
    """
    def __init__(self, gl):
        self.gl = gl
        self.programs = {name: gl.program([(0x91B9, Path(__file__).with_name(name+'.cs').read_text())])
                         for name in ('component_labels', 'component_claim', 'component_port_pack',
                                      'component_cache_probe')}

    def _dispatch(self, name, uniforms, groups=1):
        gl = self.gl
        program = self.programs[name]
        gl.UseProgram(program)
        for key, value in uniforms.items():
            gl.Uniform1ui(gl.GetUniformLocation(program, key.encode()), value)
        gl.DispatchCompute(max(1, groups), 1, 1)
        gl.MemoryBarrier(0x2200)
        gl.Finish()
        gl.check()

    def _allocate(self, payloads, budget, retained):
        if not 0 < budget <= LIMIT or retained < 0:
            raise ValueError('component GPU budget')
        sizes = {binding: max(16, len(data)) for binding, data in payloads.items()}
        peak = sum(sizes.values())+sum(self.gl.buffer_sizes.values())+self.gl.texture_bytes+retained
        if peak > budget:
            raise ValueError('combined component GPU budget')
        handles = {}
        try:
            for binding, data in payloads.items():
                # Arena handle8 is storage bookkeeping, never an SSBO binding8 requirement.
                handles[binding] = self.gl.buffer(1 if binding == 8 else binding,
                                                 data or bytes(sizes[binding]))
        except BaseException:
            self.gl.delete_buffers(list(handles.values()))
            raise
        return handles, sizes, peak

    def _control(self, handle):
        return struct.unpack('<8I', self.gl.read(handle, 32))

    def run(self, keys, states, edges, ports, seeds, *, material=4, visited=(),
            member_capacity=None, port_capacity=None, mode=0, clip_active=False,
            source_clip_tag=0, request_clip_tag=0, source_identity=0,
            request_source_identity=0, budget=LIMIT, retained_untracked_bytes=0):
        n, s = len(keys), len(seeds)
        visited = set(visited)
        if n > MAX_NODES or len(edges) > MAX_EDGES or s > MAX_SEEDS:
            return _reject(64, visited)
        # Structural checks protect packing; shader checks keys, graph, seeds and predicates.
        if len(states) != n or any(not 0 <= p < n for p in ports) or any(not 0 <= g < n for g in visited):
            return _reject(32, visited)
        mc = n if member_capacity is None else member_capacity
        pc = n if port_capacity is None else port_capacity
        if not 0 <= mc <= 262144 or not 0 <= pc <= MAX_NODES:
            return _reject(16, visited)
        member_offset, visited_offset = 32, 32+mc*4
        visited_words = max(1, (n+31)//32)
        arena = [0]*(visited_offset+visited_words)
        arena[member_offset:visited_offset] = [0xdeadbeef]*(visited_offset-member_offset)
        for g in visited:
            arena[visited_offset+g//32] |= 1 << (g % 32)
        original_bits = arena[visited_offset:]
        terminal = set(ports)
        source_status = struct.pack('<4I', n, len(edges), 0, 0)
        payloads = {
            0: b''.join(struct.pack('<8I', 0, 0, 0, 0, int(i in terminal), 0, 0, st) for i, st in enumerate(states)),
            1: b''.join(struct.pack('<4I', a, b, 0x3f800000, 0) for a, b in edges),
            2: b''.join(struct.pack('<4I', *k) for k in seeds),
            3: bytes(max(16, 4*n)), 4: bytes(CONTROL_BYTES), 5: source_status,
            6: b''.join(struct.pack('<4I', *k) for k in keys), 7: bytes(32+20*pc),
            8: struct.pack('<%dI' % len(arena), *arena)}
        handles, sizes, peak = self._allocate(payloads, budget, retained_untracked_bytes)
        gl = self.gl
        try:
            gl.BindBufferBase(0x90D2, 1, handles[1])
            common = dict(node_count=n, seed_count=s, material=material, mode=mode,
                          clip_active=int(clip_active), source_clip_tag=source_clip_tag,
                          request_clip_tag=request_clip_tag, source_identity=source_identity,
                          request_source_identity=request_source_identity)
            self._dispatch('component_labels', dict(common, edge_count=len(edges)))
            begin, count = _range(keys)
            if self._control(handles[4])[0]:
                self._dispatch('component_port_pack', dict(common, range_begin=begin, range_count=count, port_capacity=pc))
            if self._control(handles[4])[0]:
                gl.BindBufferBase(0x90D2, 1, handles[8])
                claim = dict(node_count=n, seed_count=s, member_word_offset=member_offset,
                             member_capacity=mc, visited_word_offset=visited_offset,
                             visited_word_count=visited_words)
                self._dispatch('component_claim', dict(claim, phase=0))
                self._dispatch('component_claim', dict(claim, phase=1), (n+63)//64)
            status = self._control(handles[4])
            if gl.read(handles[5], 16) != source_status:
                raise AssertionError('component kernels overwrote fine source status')
            words = list(struct.unpack('<%dI' % len(arena), gl.read(handles[8], len(arena)*4)))
            if not status[0] or status[1] or words[1]:
                if words[visited_offset:] != original_bits or words[0] != 0 or \
                        words[member_offset:visited_offset] != arena[member_offset:visited_offset]:
                    raise AssertionError('rejected query modified persistent selection')
                result = _reject(status[1] or words[1], visited)
            else:
                labels = list(struct.unpack('<%dI' % n, gl.read(handles[3], 4*n))) if n else []
                controls = struct.unpack('<%dI' % (8+s), gl.read(handles[4], (8+s)*4))
                members = [tuple(words[member_offset+4*i:member_offset+4*i+4]) for i in range(words[0])]
                if len(members) != len(set(members)):
                    raise AssertionError('duplicate component member append')
                raw = list(struct.iter_unpack('<5I', gl.read(handles[7], 32+20*status[5])[32:]))
                rows = [(tuple(row[:4]), row[4]) for row in raw]
                if not _valid_keys([k for k, _ in rows]):
                    raise AssertionError('GPU port cache is not canonical and unique')
                now = {i for i in range(n) if words[visited_offset+i//32] & (1 << (i % 32))}
                result = dict(complete=True, errors=0, labels=labels, seed_groups=list(controls[8:]),
                              members=sorted(members, key=canonical_order), port_rows=rows,
                              visited=now, claimed_groups=words[4])
            result.update(owned_peak_bytes=peak, gpu_tested=True, status=status,
                          component_complete=False, acceptance_complete=False)
            return result
        finally:
            gl.delete_buffers(list(handles.values()))

    def probe(self, rows, seeds, visited, *, node_count=None, range_begin=None,
              range_count=None, material=4, mode=0, clip_active=False,
              source_clip_tag=0, request_clip_tag=0, source_identity=0,
              request_source_identity=0, cache_source_identity=None,
              budget=LIMIT, retained_untracked_bytes=0):
        visited = set(visited)
        n = max((g for _, g in rows), default=-1)+1 if node_count is None else node_count
        s = len(seeds)
        if n > MAX_NODES or s > MAX_SEEDS or n < 0 or any(not 0 <= g < n for g in visited):
            return _reject(32, visited)
        begin, count = _range([k for k, _ in rows], range_begin, range_count)
        words = [0]*(32+max(1, (n+31)//32))
        for g in visited:
            words[32+g//32] |= 1 << (g % 32)
        raw_arena = struct.pack('<%dI' % len(words), *words)
        generation = source_identity if cache_source_identity is None else cache_source_identity
        header = struct.pack('<8I', 2, begin, count, n, len(rows), material, mode, generation)
        # Poison reserved counters to exercise a reused LocalControl header.
        control_payload = struct.pack('<8I', 0, 0, 0, 0, 0, 0, 0xdeadbeef, 0xdeadbeef)
        control_payload += struct.pack('<I', 0xdeadbeef)*s
        control_payload += bytes(CONTROL_BYTES-len(control_payload))
        payloads = {1: raw_arena, 2: b''.join(struct.pack('<4I', *k) for k in seeds),
                    4: control_payload,
                    7: header+b''.join(struct.pack('<5I', *k, g) for k, g in rows)}
        handles, _, peak = self._allocate(payloads, budget, retained_untracked_bytes)
        try:
            self._dispatch('component_cache_probe', dict(node_count=n, seed_count=s,
                           range_begin=begin, range_count=count, material=material, mode=mode,
                           clip_active=int(clip_active), source_clip_tag=source_clip_tag,
                           request_clip_tag=request_clip_tag, source_identity=source_identity,
                           request_source_identity=request_source_identity, visited_word_offset=32,
                           visited_word_count=len(words)-32))
            status = self._control(handles[4])
            if self.gl.read(handles[1], len(raw_arena)) != raw_arena:
                raise AssertionError('cache probe claimed or modified arena')
            if not status[0]:
                if self.gl.read(handles[4], 32+4*s)[32:] != control_payload[32:32+4*s]:
                    raise AssertionError('rejected cache probe modified candidate seed output')
                result = _reject(status[1], visited)
            else:
                controls = struct.unpack('<%dI' % (8+s), self.gl.read(handles[4], (8+s)*4))
                groups = list(controls[8:])
                result = dict(complete=True, errors=0, seed_groups=groups,
                              needs_expansion=[i for i, g in enumerate(groups) if g == BAD], visited=visited,
                              expanded_seed_rows=s-status[6]-status[7],
                              unvisited_seed_rows=status[6], missing_seed_rows=status[7])
            result.update(owned_peak_bytes=peak, gpu_tested=True, status=status,
                          component_complete=False, acceptance_complete=False)
            return result
        finally:
            self.gl.delete_buffers(list(handles.values()))
