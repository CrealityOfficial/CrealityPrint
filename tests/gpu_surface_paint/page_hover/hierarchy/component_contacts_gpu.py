"""Small independent integer oracle and caller-owned GPU contact fixture harness.

Only fixtures use CPU canonical geometry. Native large-model queries borrow the
production source textures and fine graph directly; they use no code here.
"""
import ctypes as C
from pathlib import Path
import struct

from hierarchy.component_contacts import shader_source

SOURCE_ERROR, WORK_ERROR, TOPOLOGY_ERROR = 0x10000, 0x20000, 0x40000
CAPACITY_ERROR, REQUEST_ERROR, GRAPH_ERROR = 0x80000, 0x100000, 0x200000
D = 1 << 31
BAD = 0xffffffff


def _rejected(error):
    return dict(complete=False, errors=error, frontier=[], boundary=[])


def _fixture_bound(fixture):
    if not 1 <= len(fixture['roots']) <= 1024 or len(fixture['pages']) > 4096:
        raise ValueError('contact harness is only for small CPU oracle fixtures')


def reference(fixture, selected, *, begin=0, count=1, material=4, clip_active=False,
              request_mode=0, frontier_capacity=256, boundary_capacity=256,
              work_capacity=200000, missing_source=None):
    """All-pairs exact world-edge oracle, independent of shader subtree traversal."""
    import reference as ref
    from hierarchy.canonical import canonicalize
    _fixture_bound(fixture)
    if clip_active or request_mode or material != 4:
        return _rejected(REQUEST_ERROR)
    cells = ref.leaves(canonicalize(fixture))
    chosen = set(selected)
    by_key = {(r, path & BAD, path >> 32, depth): c
              for c in cells for r, path, depth in [c['key']]}
    if any(key not in by_key or not begin <= key[0] < begin+count or
           by_key[key]['state'] != material for key in chosen):
        return _rejected(GRAPH_ERROR)
    frontier, boundary = [], []
    for key in selected:
        cell = by_key[key]
        if key[0] == missing_source:
            return _rejected(SOURCE_ERROR)
        for edge in range(3):
            a, b = cell['world'][edge], cell['world'][(edge+1) % 3]
            identity, axis, lo, hi = ref.edge_key(a, b)
            p, q = cell['bary'][edge], cell['bary'][(edge+1) % 3]
            root_edge = (0 if p[1] == q[1] == 0 else
                         1 if sum(p) == sum(q) == ref.D else
                         2 if p[0] == q[0] == 0 else None)
            target = key[0]
            if root_edge is not None:
                target, flags = fixture['topology'][key[0]*3+root_edge]
                if target == BAD:
                    continue
                target_edge = flags & 3
                if flags > 7 or target_edge == 3 or target == key[0]:
                    return _rejected(TOPOLOGY_ERROR)
                if not 0 <= target < len(fixture['roots']):
                    return _rejected(SOURCE_ERROR)
                origin_face, target_face = fixture['indices'][key[0]], fixture['indices'][target]
                origin_vertices = (origin_face[root_edge], origin_face[(root_edge+1) % 3])
                target_vertices = (target_face[target_edge], target_face[(target_edge+1) % 3])
                if target_vertices != (origin_vertices[::-1] if flags & 4 else origin_vertices):
                    return _rejected(TOPOLOGY_ERROR)
            if target == missing_source:
                return _rejected(SOURCE_ERROR)
            if work_capacity == 0 or work_capacity > 200000:
                return _rejected(WORK_ERROR)
            covered = 0
            for other in cells:
                if other is cell or other['key'][0] != target:
                    continue
                for other_edge in range(3):
                    x, y = other['world'][other_edge], other['world'][(other_edge+1) % 3]
                    oid, _, ol, oh = ref.edge_key(x, y)
                    if oid != identity:
                        continue
                    l, h = max(lo, ol), min(hi, oh)
                    if l >= h:
                        continue
                    covered += h-l
                    r, path, depth = other['key']
                    if other['state'] == material:
                        if not begin <= r < begin+count:
                            frontier.append((r, path & BAD, path >> 32, depth))
                    else:
                        numerators = ((l-a[axis])*D, (h-a[axis])*D)
                        denominator = b[axis]-a[axis]
                        if any(value % denominator for value in numerators):
                            raise AssertionError('fixture interval is not exactly representable')
                        t0, t1 = sorted(value // denominator for value in numerators)
                        boundary.append((*key, edge, t0, t1, r))
            if covered != hi-lo:
                return _rejected(TOPOLOGY_ERROR)
    if len(frontier) > frontier_capacity or len(boundary) > boundary_capacity:
        return _rejected(CAPACITY_ERROR)
    return dict(complete=True, errors=0, frontier=sorted(frontier), boundary=sorted(boundary))


class ComponentContactsGpu:
    """Actual production source enumeration then contact kernel; no GL ownership."""
    def __init__(self, gl):
        self.gl = gl
        self.program = gl.program([(0x91B9, shader_source())])
        self.source_program = gl.program([(0x91B9, Path(__file__).with_name('block_source.cs').read_text())])

    def run(self, fixture, selected, *, begin=0, count=1, material=4, clip_active=False,
            request_mode=0, frontier_capacity=256, boundary_capacity=256,
            work_capacity=200000, missing_source=None, budget=32*1024*1024,
            retained_untracked_bytes=0):
        from hierarchy.gpu import GpuCanonical
        _fixture_bound(fixture)
        if not 0 <= begin < len(fixture['roots']) or not 1 <= count <= len(fixture['roots'])-begin:
            raise ValueError('fixture source range')
        if not 0 <= frontier_capacity <= 65536 or not 0 <= boundary_capacity <= 131072:
            raise ValueError('fixture output capacities')
        if not 0 < budget <= 32*1024*1024 or retained_untracked_bytes < 0:
            raise ValueError('fixture GPU budget')
        gl = self.gl
        def token(record):
            return record[0] if record[1] & 7 == 1 else 0x80000000 | record[2]
        groups = [[token(page[c*4:c*4+4]) for c in range(4)] for page in fixture['pages']]
        canonical, _ = GpuCanonical(gl).run(groups, budget=budget-retained_untracked_bytes)
        root_tokens = [token(r) for r in fixture['roots']]
        label_bytes = bytearray(v if v <= 64 else 255 for v in root_tokens)
        if missing_source is not None:
            label_bytes[missing_source] = 255
        mixed = b''.join(struct.pack('<2I', root, value) for root, value in enumerate(root_tokens)
                         if value > 64 and root != missing_source)
        group_bytes = b''.join(struct.pack('<4I', *g) for g in groups)
        raw = [bytes(label_bytes), mixed, group_bytes, b'',
               b''.join(struct.pack('<I', value) for value in canonical)]
        topology = []
        for root in range(begin, begin+count):
            row = [BAD, BAD, BAD, 0, 0, 0, 0, 0]
            for edge in range(3):
                peer, flags = fixture['topology'][root*3+edge]
                if peer != BAD:
                    row[edge] = (peer << 3) | flags
            topology.append(row)
        # Counting pages bounds the fixture allocation without deriving candidate leaves.
        ncap = min(32768, count+3*len(fixture['pages']))
        ecap = ncap*3
        frontier_offset = 48
        boundary_offset = frontier_offset+frontier_capacity*4
        arena_words = boundary_offset+boundary_capacity*8
        sizes = {0: max(16, ncap*32), 1: max(16, ecap*16), 3: max(16, ncap*4),
                 4: max(16, (9+ncap)*4), 5: 32, 6: max(16, ncap*16), 7: count*32}
        peak = (sum(sizes.values())+arena_words*4+sum(max(16, len(data)) for data in raw)+
                sum(gl.buffer_sizes.values())+gl.texture_bytes+retained_untracked_bytes)
        if peak > budget:
            raise ValueError('combined contact GPU budget')
        buffers, textures, handles = [], [], {}
        active = C.WINFUNCTYPE(None, C.c_uint)(gl.gl.wglGetProcAddress(b'glActiveTexture'))
        tex_buffer = C.WINFUNCTYPE(None, C.c_uint, C.c_uint, C.c_uint)(gl.gl.wglGetProcAddress(b'glTexBuffer'))
        try:
            for binding, size in sizes.items():
                data = (b''.join(struct.pack('<8I', *row) for row in topology)
                        if binding == 7 else bytes(size))
                handles[binding] = gl.buffer(binding, data)
                buffers.append(handles[binding])
            initial = [0]*arena_words
            initial[0], initial[4] = 7, 11
            initial[32:frontier_offset] = [0xdeadbeef]*(frontier_offset-32)
            arena_handle = gl.buffer(1, struct.pack('<'+'I'*arena_words, *initial));buffers.append(arena_handle)
            for unit, (data, fmt) in enumerate(zip(raw, (0x8232, 0x823C, 0x8236, 0x8236, 0x8236))):
                handle = gl.buffer(0, data);buffers.append(handle)
                texture = C.c_uint();gl.GenTextures(1, C.byref(texture));textures.append(texture.value)
                active(0x84C0+unit);gl.BindTexture(0x8C2A, texture.value)
                tex_buffer(0x8C2A, fmt, handle)
            for binding, handle in handles.items():
                gl.BindBufferBase(0x90D2, binding, handle)
            source_uniforms = dict(mixed_count=len(mixed)//8, group_count=len(groups),
                                   split_words=len(group_bytes)//4, root_begin=begin, root_count=count)
            def use(program, uniforms):
                gl.UseProgram(program)
                for unit, name in enumerate(('labels', 'mixed_roots', 'group_head', 'group_tail', 'canonical')):
                    gl.Uniform1i(gl.GetUniformLocation(program, name.encode()), unit)
                for name, value in dict(source_uniforms, **uniforms).items():
                    gl.Uniform1ui(gl.GetUniformLocation(program, name.encode()), value)
            use(self.source_program, dict(node_capacity=ncap, edge_capacity=ecap))
            # The source graph remains unpruned. Phase 3 is unnecessary for contact fixtures.
            for phase in range(3):
                gl.Uniform1ui(gl.GetUniformLocation(self.source_program, b'phase'), phase)
                gl.DispatchCompute(max(1, (count+63)//64), 1, 1);gl.MemoryBarrier(0x2000)
            gl.MemoryBarrier(0x2200);gl.Finish()
            status = struct.unpack('<8I', gl.read(handles[5], 32))
            n = min(status[0], ncap)
            keys = list(struct.iter_unpack('<4I', gl.read(handles[6], n*16)))
            # Only this tiny test fixture supplies claim flags on the host.
            selected = set(selected)
            if not status[2] and not selected.issubset(set(keys)):
                return _rejected(GRAPH_ERROR)
            control = [1, 0, n, 0, 1, 0, 0, 0, 0]+[int(key in selected) for key in keys]
            def replace(binding, values):
                payload = struct.pack('<'+'I'*len(values), *values)
                gl.BindBuffer(0x90D2, handles[binding])
                gl.BufferData(0x90D2, sizes[binding], C.create_string_buffer(payload.ljust(sizes[binding], b'\0')), 0x88E8)
            source_nodes = list(struct.iter_unpack('<8I', gl.read(handles[0], n*32)))
            replace(3, [i if node[7] == material else BAD for i, node in enumerate(source_nodes)])
            replace(4, control)
            gl.BindBufferBase(0x90D2, 1, arena_handle)
            use(self.program, dict(node_count=n, seed_count=1, material=material,
                clip_active=int(clip_active), request_mode=request_mode, work_capacity=work_capacity,
                frontier_word_offset=frontier_offset, frontier_capacity=frontier_capacity,
                boundary_word_offset=boundary_offset, boundary_capacity=boundary_capacity))
            gl.DispatchCompute(max(1, (n+63)//64), 1, 1);gl.MemoryBarrier(0x2200);gl.Finish()
            header = struct.unpack('<32I', gl.read(arena_handle, 128))
            preserved = struct.unpack('<'+'I'*frontier_offset, gl.read(arena_handle, frontier_offset*4))
            if header[0] != 7 or header[4] != 11 or list(preserved[32:]) != initial[32:frontier_offset]:
                raise AssertionError('contacts overwrote retained arena members or claim state')
            if header[1]:
                result = _rejected(header[1])
            else:
                if header[2] > frontier_capacity or header[3] > boundary_capacity:
                    raise AssertionError('contact output overflow was not rejected')
                output = gl.read(arena_handle, arena_words*4)
                frontier = list(struct.iter_unpack('<4I', output[frontier_offset*4:(frontier_offset+header[2]*4)*4]))
                boundary = list(struct.iter_unpack('<8I', output[boundary_offset*4:(boundary_offset+header[3]*8)*4]))
                result = dict(complete=True, errors=0, frontier=sorted(frontier), boundary=sorted(boundary))
            if gl.read(handles[5], 32) != struct.pack('<8I', *status):
                raise AssertionError('contacts overwrote source status')
            result.update(gpu_tested=True, acceptance_complete=False, component_complete=False,
                          owned_peak_bytes=peak, source_keys=keys, header=header)
            return result
        finally:
            gl.Finish()
            if textures:
                gl.DeleteTextures(len(textures), (C.c_uint*len(textures))(*textures))
            gl.delete_buffers(buffers)
