"""Small independent CPU census oracle and caller-owned production GPU harness."""
import ctypes as C
from pathlib import Path
import struct

from hierarchy.complete_group_census import shader_source
from hierarchy.component_contacts_gpu import (reference as contact_reference, _fixture_bound,
    SOURCE_ERROR, WORK_ERROR, TOPOLOGY_ERROR, CAPACITY_ERROR, REQUEST_ERROR, GRAPH_ERROR, BAD)


def _rejected(error):
    return dict(complete=False, errors=error, groups={}, header=(0, error)+(0,)*30)


def reference(fixture, selected=(), *, begin=0, count=1, material=4, clip_active=False,
              request_mode=0, frontier_capacity=1 << 20, boundary_capacity=1 << 20,
              work_capacity=200000, missing_source=None, output_words=None,
              source_identity=0, request_source_identity=0):
    """Integer world-edge all-pairs oracle; no shader traversal or selected group input."""
    import reference as ref
    from hierarchy.canonical import canonicalize
    _fixture_bound(fixture)
    if clip_active or request_mode or material != 4:
        return _rejected(REQUEST_ERROR)
    if source_identity != request_source_identity:
        return _rejected(SOURCE_ERROR)
    if not 0 <= work_capacity <= 200000:
        return _rejected(WORK_ERROR)
    cells = [c for c in ref.leaves(canonicalize(fixture)) if begin <= c['key'][0] < begin+count]
    cells.sort(key=lambda c: (c['key'][0], tuple(-((c['key'][1] >> (2*k)) & 3)
                                                for k in range(c['key'][2]))))
    n = len(cells)
    if n > 32768:
        return _rejected(WORK_ERROR)
    if (not 0 <= frontier_capacity <= 1 << 20 or not 0 <= boundary_capacity <= 1 << 20 or
            output_words is not None and output_words < 32+4*n):
        return _rejected(CAPACITY_ERROR)
    parents = {i: i for i, c in enumerate(cells) if c['state'] == material}
    def root(i):
        while parents[i] != i:
            i = parents[i]
        return i
    def key(c):
        r, path, depth = c['key']
        return r, path & BAD, path >> 32, depth
    def root_edge(c, edge):
        a, b = c['bary'][edge], c['bary'][(edge+1) % 3]
        return (0 if a[1] == b[1] == 0 else 1 if sum(a) == sum(b) == ref.D else
                2 if a[0] == b[0] == 0 else None)
    # Geometry joins are independent of GPU node edges and union-find results.
    for i in parents:
        for j in parents:
            if j <= i:
                continue
            a, b = cells[i], cells[j]
            for edge in range(3):
                re = root_edge(a, edge)
                target = a['key'][0] if re is None else fixture['topology'][a['key'][0]*3+re][0]
                if target != b['key'][0]:
                    continue
                identity, _, lo, hi = ref.edge_key(a['world'][edge], a['world'][(edge+1) % 3])
                for other_edge in range(3):
                    oid, _, ol, oh = ref.edge_key(b['world'][other_edge], b['world'][(other_edge+1) % 3])
                    if identity == oid and max(lo, ol) < min(hi, oh):
                        x, y = root(i), root(j)
                        parents[max(x, y)] = min(x, y)
    groups, totals = {}, [0]*32
    for i in parents:
        c = cells[i]
        contacts = contact_reference(fixture, [key(c)], begin=begin, count=count,
            frontier_capacity=frontier_capacity, boundary_capacity=boundary_capacity,
            work_capacity=work_capacity, missing_source=missing_source)
        if not contacts['complete']:
            return _rejected(contacts['errors'])
        ports = 0
        for edge in range(3):
            re = root_edge(c, edge)
            if re is not None:
                target = fixture['topology'][c['key'][0]*3+re][0]
                if target != BAD and not begin <= target < begin+count:
                    ports = 1
        row = groups.setdefault(root(i), [0, 0, 0, 0])
        for k, amount in enumerate((1, len(contacts['frontier']), len(contacts['boundary']), ports)):
            row[k] += amount
        totals[0] += 1
        totals[2] += len(contacts['frontier'])
        totals[3] += len(contacts['boundary'])
        totals[5] += ports
    if totals[2] > frontier_capacity or totals[3] > boundary_capacity:
        return _rejected(CAPACITY_ERROR)
    totals[4] = len(groups)
    return dict(complete=True, errors=0, header=tuple(totals),
                groups={gid: tuple(row) for gid, row in groups.items()})


class CompleteGroupCensusGpu:
    """Production fine graph, seed-free local labels, then all-group census."""
    def __init__(self, gl):
        self.gl = gl
        self.program = gl.program([(0x91B9, shader_source())])
        self.labels_program = gl.program([(0x91B9, Path(__file__).with_name('component_labels.cs').read_text())])
        self.source_program = gl.program([(0x91B9, Path(__file__).with_name('block_source.cs').read_text())])

    def run(self, fixture, selected=(), *, begin=0, count=1, material=4, clip_active=False,
            request_mode=0, frontier_capacity=1 << 20, boundary_capacity=1 << 20,
            work_capacity=200000, missing_source=None, budget=32*1024*1024,
            retained_untracked_bytes=0, output_words=None, source_identity=0,
            request_source_identity=0, borrow_callback=None):
        from hierarchy.gpu import GpuCanonical
        _fixture_bound(fixture)
        if not 0 <= begin < len(fixture['roots']) or not 1 <= count <= len(fixture['roots'])-begin:
            raise ValueError('fixture source range')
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
        arena_words = 32+4*ncap if output_words is None else output_words
        if arena_words < 32:
            raise ValueError('census requires fixed header')
        sizes = {0: max(16, ncap*32), 1: max(16, ecap*16), 2: 16, 3: max(16, ncap*4),
                 4: max(16, (8+ncap)*4), 5: 32, 6: max(16, ncap*16), 7: count*32}
        peak = (sum(sizes.values())+arena_words*4+sum(max(16, len(data)) for data in raw)+
                sum(gl.buffer_sizes.values())+gl.texture_bytes+retained_untracked_bytes)
        if peak > budget:
            raise ValueError('combined contact GPU budget')
        buffers, textures, handles, texture_buffers = [], [], {}, []
        active = C.WINFUNCTYPE(None, C.c_uint)(gl.gl.wglGetProcAddress(b'glActiveTexture'))
        tex_buffer = C.WINFUNCTYPE(None, C.c_uint, C.c_uint, C.c_uint)(gl.gl.wglGetProcAddress(b'glTexBuffer'))
        try:
            for binding, size in sizes.items():
                data = (b''.join(struct.pack('<8I', *row) for row in topology)
                        if binding == 7 else bytes(size))
                handles[binding] = gl.buffer(binding, data)
                buffers.append(handles[binding])
            initial = [0]*arena_words
            arena_handle = gl.buffer(1, struct.pack('<'+'I'*arena_words, *initial));buffers.append(arena_handle)
            for unit, (data, fmt) in enumerate(zip(raw, (0x8232, 0x823C, 0x8236, 0x8236, 0x8236))):
                handle = gl.buffer(0, data);buffers.append(handle)
                texture_buffers.append(handle)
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
            # Build actual unpruned source graph before labeling all groups.
            for phase in range(3):
                gl.Uniform1ui(gl.GetUniformLocation(self.source_program, b'phase'), phase)
                gl.DispatchCompute(max(1, (count+63)//64), 1, 1);gl.MemoryBarrier(0x2000)
            gl.MemoryBarrier(0x2200);gl.Finish()
            status = struct.unpack('<8I', gl.read(handles[5], 32))
            n = min(status[0], ncap)
            keys = list(struct.iter_unpack('<4I', gl.read(handles[6], n*16)))
            gl.Uniform1ui(gl.GetUniformLocation(self.source_program, b'phase'), 3)
            gl.DispatchCompute(max(1, (n+63)//64), 1, 1);gl.MemoryBarrier(0x2200);gl.Finish()
            status = struct.unpack('<8I', gl.read(handles[5], 32))
            use(self.labels_program, dict(node_count=n, edge_count=min(status[1], ecap),
                seed_count=0, material=4, mode=0, clip_active=0, source_identity=0,
                request_source_identity=0, source_clip_tag=0, request_clip_tag=0))
            gl.DispatchCompute(1, 1, 1);gl.MemoryBarrier(0x2200);gl.Finish()
            # Deliberately perturb claim flags: census must not consult them.
            if selected:
                control = list(struct.unpack('<'+'I'*(8+n), gl.read(handles[4], (8+n)*4)))
                selected = set(selected)
                for i, key in enumerate(keys):
                    control[8+i] = int(key in selected)
                payload = struct.pack('<'+'I'*len(control), *control)
                gl.BindBuffer(0x90D2, handles[4])
                gl.BufferData(0x90D2, sizes[4], C.create_string_buffer(payload.ljust(sizes[4], b'\0')), 0x88E8)
            source_snapshot = {binding: gl.read(handles[binding], sizes[binding])
                               for binding in (0, 3, 4, 5, 6, 7)}
            gl.BindBufferBase(0x90D2, 1, arena_handle)
            use(self.program, dict(node_count=n, seed_count=0, material=material,
                clip_active=int(clip_active), request_mode=request_mode, work_capacity=work_capacity,
                frontier_capacity=frontier_capacity, boundary_capacity=boundary_capacity,
                source_identity=source_identity, request_source_identity=request_source_identity,
                source_clip_tag=0, request_clip_tag=0))
            gl.DispatchCompute(max(1, (n+63)//64), 1, 1);gl.MemoryBarrier(0x2200);gl.Finish()
            header = struct.unpack('<32I', gl.read(arena_handle, 128))
            if header[1]:
                result = _rejected(header[1])
            else:
                output = gl.read(arena_handle, arena_words*4)
                rows = list(struct.iter_unpack('<4I', output[128:128+16*n]))
                result = dict(complete=True, errors=0, groups={i: row for i, row in enumerate(rows) if row[0]})
                if sum(row[0] for row in rows) != header[0] or len(result['groups']) != header[4]:
                    raise AssertionError('census group totals do not match header')
            for binding, snapshot in source_snapshot.items():
                if gl.read(handles[binding], sizes[binding]) != snapshot:
                    raise AssertionError(f'census overwrote read-only binding {binding}')
            result.update(gpu_tested=True, acceptance_complete=False, component_complete=False,
                          owned_peak_bytes=peak, source_keys=keys, header=header)
            if result['complete'] and borrow_callback is not None:
                # Handles are valid only during this explicit borrowed-lifetime callback.
                result['borrow_result'] = borrow_callback(dict(
                    handles={**handles, 1: arena_handle}, sizes={**sizes, 1: arena_words*4},
                    census_handle=arena_handle, census_words=arena_words, node_count=n,
                    source_status=status, source_uniforms=dict(source_uniforms),
                    texture_units=dict(zip(('labels', 'mixed_roots', 'group_head', 'group_tail', 'canonical'), range(5))),
                    texture_handles=tuple(textures), texture_buffers=tuple(texture_buffers),
                    header=header))
            return result
        finally:
            gl.Finish()
            if textures:
                gl.DeleteTextures(len(textures), (C.c_uint*len(textures))(*textures))
            gl.delete_buffers(buffers)
