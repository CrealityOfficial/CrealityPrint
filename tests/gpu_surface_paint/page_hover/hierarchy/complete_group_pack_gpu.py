"""V3 fixture oracle and actual GPU packing of a borrowed complete census."""
import ctypes as C
import struct

from hierarchy.complete_group_pack import shader_source
from hierarchy.component_contacts_gpu import (
    BAD, SOURCE_ERROR, WORK_ERROR, TOPOLOGY_ERROR, CAPACITY_ERROR, GRAPH_ERROR, _fixture_bound)

D = 1 << 31


def _late_validation_shader(source):
    """Fixture-only bounded schedule: a second workgroup arrives after publication."""
    marker = '    if(arena[9]!=1u || arena[8]!=0u || cache[18]!=0u)return;'
    block = 'layout(std430,binding=2) buffer CacheSlice'
    if source.count(marker) != 1 or source.count(block) != 1:
        raise ValueError('late-validator instrumentation site changed')
    hook = '''
    if(phase==2u && gl_WorkGroupID.x>0u) {
        bool published=false;
        for(uint spin=0u;spin<4096u;++spin) {
            if(atomicAdd(cache[17],0u)==1u){published=true;break;}
        }
        if(!published){atomicOr(arena[10],2u);return;}
        memoryBarrierBuffer();atomicOr(arena[10],1u);
    }
'''
    return source.replace(block, 'layout(std430,binding=2) coherent buffer CacheSlice').replace(marker, marker+hook)


def _rejected(error, retained=b'', blob=b'', header=()):
    return dict(complete=False, errors=error, retained=retained, blob=blob,
                header=tuple(header), groups=[], members=[], frontiers=[], boundaries=[])


def unpack_cache(blob, *, retained=b''):
    """Decode a complete fixture blob; never return records from an invalid slot."""
    if len(blob) < 96 or len(blob) % 4:
        return _rejected(CAPACITY_ERROR, retained, blob)
    h = struct.unpack_from('<24I', blob)
    g, m, f, b = h[4:8]
    offsets = (24, 24+4*g, 24+4*g+5*m, 24+4*g+5*m+5*f)
    total = offsets[3]+9*b
    if (h[0] != 3 or h[3] > 32768 or g > m or m > h[3] or
            f > 1 << 20 or b > 1 << 20 or h[8:10] != (4, 0) or h[11] != 0 or
            h[12:16] != offsets or h[16] != total or h[19] != 24 or
            h[20:24] != (0, 0, 0, 0) or total*4 != len(blob)):
        return _rejected(GRAPH_ERROR, retained, blob, h)
    if h[17] != 1 or h[18]:
        return _rejected(h[18] or GRAPH_ERROR, retained, blob, h)
    result = dict(complete=True, errors=0, header=h, blob=blob, retained=retained)
    for name, offset, count, stride in zip(('groups', 'members', 'frontiers', 'boundaries'),
                                          offsets, (g, m, f, b), (4, 5, 5, 9)):
        result[name] = list(struct.iter_unpack('<'+'I'*stride,
            blob[offset*4:(offset+count*stride)*4]))
    return result


def _cells31(fixture):
    """Integer world-space leaf oracle, supporting every legal path bit."""
    import reference as ref
    from hierarchy.canonical import canonicalize
    canonical = canonicalize(fixture)
    cells = []
    def visit(root, node, path, depth, tri):
        if node[1] & 7 != 1:
            page = canonical['pages'][node[2]]
            children = ref.children(tri)
            for child in (3, 2, 1, 0):
                visit(root, page[child*4:child*4+4], path | child << (depth*2),
                      depth+1, children[child])
            return
        vertices = [canonical['vertices'][i] for i in canonical['indices'][root]]
        world = [tuple(vertices[0][k]*(D-p[0]-p[1])+vertices[1][k]*p[0]+vertices[2][k]*p[1]
                       for k in range(3)) for p in tri]
        cells.append(dict(key=(root, path & BAD, path >> 32, depth), state=node[0],
                          bary=tri, world=world))
    for root, node in enumerate(canonical['roots']):
        visit(root, node, 0, 0, ((0, 0), (D, 0), (0, D)))
    return cells


def reference(fixture, *, begin=0, count=1, source_identity=0, request_source_identity=0,
              output_words=None, retained=b'', source_changed=False, census_mismatch=False,
              work_capacity=200000, tamper_phase1=False):
    """Independent all-pairs world-edge oracle; never consumes GPU census or labels."""
    import reference as ref
    _fixture_bound(fixture)
    if source_identity != request_source_identity or source_changed:
        return _rejected(SOURCE_ERROR, retained)
    if census_mismatch:
        return _rejected(GRAPH_ERROR, retained)
    if not 0 <= work_capacity <= 200000:
        return _rejected(WORK_ERROR, retained)
    cells = _cells31(fixture)
    local = [c for c in cells if begin <= c['key'][0] < begin+count]
    index = {c['key']: i for i, c in enumerate(local)}
    parents = {i: i for i, c in enumerate(local) if c['state'] == 4}
    def root(i):
        while parents[i] != i:
            i = parents[i]
        return i
    frontier, boundary = [], []
    for i in parents:
        cell = local[i]
        for edge in range(3):
            p, q = cell['bary'][edge], cell['bary'][(edge+1) % 3]
            re = (0 if p[1] == q[1] == 0 else 1 if sum(p) == sum(q) == D else
                  2 if p[0] == q[0] == 0 else None)
            target = cell['key'][0]
            if re is not None:
                target, flags = fixture['topology'][cell['key'][0]*3+re]
                if target == BAD:
                    continue
                if target >= len(fixture['roots']):
                    return _rejected(SOURCE_ERROR, retained)
                if flags > 7 or flags & 3 == 3 or target == cell['key'][0]:
                    return _rejected(TOPOLOGY_ERROR, retained)
                face, other = fixture['indices'][cell['key'][0]], fixture['indices'][target]
                start = (face[re], face[(re+1) % 3])
                end = (other[flags & 3], other[((flags & 3)+1) % 3])
                if end != (start[::-1] if flags & 4 else start):
                    return _rejected(TOPOLOGY_ERROR, retained)
            if work_capacity == 0:
                return _rejected(WORK_ERROR, retained)
            a, b = cell['world'][edge], cell['world'][(edge+1) % 3]
            identity, axis, lo, hi = ref.edge_key(a, b)
            covered = 0
            for other in cells:
                if other is cell or other['key'][0] != target:
                    continue
                for oe in range(3):
                    x, y = other['world'][oe], other['world'][(oe+1) % 3]
                    oid, _, ol, oh = ref.edge_key(x, y)
                    l, h = max(lo, ol), min(hi, oh)
                    if oid != identity or h <= l:
                        continue
                    covered += h-l
                    if other['state'] == 4:
                        j = index.get(other['key'])
                        if j is None:
                            frontier.append((i, other['key']))
                        else:
                            u, v = root(i), root(j)
                            parents[max(u, v)] = min(u, v)
                    else:
                        denominator = b[axis]-a[axis]
                        numerators = ((l-a[axis])*D, (h-a[axis])*D)
                        if any(n % denominator for n in numerators):
                            raise AssertionError('nonintegral fixture edge interval')
                        low, high = sorted(n // denominator for n in numerators)
                        boundary.append((i, (*cell['key'], edge, low, high, target)))
            if covered != hi-lo:
                return _rejected(TOPOLOGY_ERROR, retained)
    members = [(*local[i]['key'], root(i)) for i in parents]
    fronts = [(*key, root(i)) for i, key in frontier]
    bounds = [(*row, root(i)) for i, row in boundary]
    groups = {}
    for row in members:
        groups.setdefault(row[-1], [0, 0, 0])[0] += 1
    for row in fronts:
        groups[row[-1]][1] += 1
    for row in bounds:
        groups[row[-1]][2] += 1
    directory = [(gid, *counts) for gid, counts in sorted(groups.items())]
    g, m, f, b = map(len, (directory, members, fronts, bounds))
    if tamper_phase1 and g:
        return _rejected(GRAPH_ERROR, retained)
    offsets = (24, 24+4*g, 24+4*g+5*m, 24+4*g+5*m+5*f)
    words = offsets[3]+9*b
    if output_words is not None and output_words < words:
        return _rejected(CAPACITY_ERROR, retained)
    header = (3, begin, count, len(local), g, m, f, b, 4, 0, source_identity, 0,
              *offsets, words, 1, 0, 24, 0, 0, 0, 0)
    values = [*header, *(v for rows in (directory, members, fronts, bounds) for row in rows for v in row)]
    return unpack_cache(struct.pack('<'+'I'*len(values), *values), retained=retained)


class CompleteGroupPackGpu:
    """Build graph/labels once, census once, then pack the same borrowed source."""
    def __init__(self, gl):
        from hierarchy.complete_group_census_gpu import CompleteGroupCensusGpu
        self.gl = gl
        self.census = CompleteGroupCensusGpu(gl)
        self.program = gl.program([(0x91B9, shader_source())])
        self.late_validation_program = None
        self.bind_range = C.WINFUNCTYPE(None, C.c_uint, C.c_uint, C.c_uint, C.c_ssize_t, C.c_ssize_t)(
            gl.gl.wglGetProcAddress(b'glBindBufferRange'))
        self.put = C.WINFUNCTYPE(None, C.c_uint, C.c_ssize_t, C.c_ssize_t, C.c_void_p)(
            gl.gl.wglGetProcAddress(b'glBufferSubData'))

    def run(self, fixture, *, begin=0, count=1, source_identity=0, request_source_identity=0,
            output_words=None, retained=b'', source_changed=False, census_mismatch=False,
            work_capacity=200000, budget=32*1024*1024, tamper_phase1=False,
            late_validation_probe=False):
        result = self.census.run(fixture, begin=begin, count=count, budget=budget,
            borrow_callback=lambda context: self.pack_borrowed(context,
                source_identity=source_identity, request_source_identity=request_source_identity,
                output_words=output_words, retained=retained, source_changed=source_changed,
                census_mismatch=census_mismatch, work_capacity=work_capacity, budget=budget,
                tamper_phase1=tamper_phase1, late_validation_probe=late_validation_probe))
        if not result['complete']:
            return _rejected(result['errors'], retained)
        return result['borrow_result']

    def pack_borrowed(self, context, *, source_identity=0, request_source_identity=0,
                      output_words=None, retained=b'', source_changed=False, census_mismatch=False,
                      work_capacity=200000, budget=32*1024*1024, tamper_phase1=False,
                      late_validation_probe=False):
        """Borrowed inputs remain caller-owned. Returned blob is fixture readback only."""
        gl = self.gl
        if late_validation_probe and self.late_validation_program is None:
            self.late_validation_program = gl.program([(0x91B9, _late_validation_shader(shader_source()))])
        program = self.late_validation_program if late_validation_probe else self.program
        h = context['header']
        raw_words = 24+4*h[4]+5*h[0]+5*h[2]+9*h[3]
        output_words = raw_words if output_words is None else output_words
        if output_words < 1:
            raise ValueError('positive range-bound cache slice required')
        alignment = C.c_int();gl.GetIntegerv(0x90DF, C.byref(alignment))
        if alignment.value <= 0:
            raise RuntimeError('invalid SSBO binding alignment')
        prefix_size = ((max(1, len(retained))+alignment.value-1)//alignment.value)*alignment.value
        prefix = retained.ljust(prefix_size, b'\x6b')
        suffix = b'\xd3'*64
        payload = prefix+b'\xa5'*(output_words*4)+suffix
        peak = sum(gl.buffer_sizes.values())+gl.texture_bytes+len(payload)
        if peak > budget:
            raise ValueError('combined census and pack GPU budget')
        handles, sizes = context['handles'], context['sizes']
        output = gl.buffer(2, payload)
        try:
            for binding, handle in handles.items():
                if binding != 2:
                    gl.BindBufferBase(0x90D2, binding, handle)
            self.bind_range(0x90D2, 2, output, prefix_size, output_words*4)
            if census_mismatch:
                gl.BindBuffer(0x90D2, handles[1])
                self.put(0x90D2, 8, 4, C.create_string_buffer(struct.pack('<I', h[2]+1)))
            if source_changed:
                gl.BindBuffer(0x90D2, context['texture_buffers'][0])
                self.put(0x90D2, context['source_uniforms']['root_begin'], 1, C.create_string_buffer(b'\x05'))
            snapshots = {binding: gl.read(handles[binding], sizes[binding]) for binding in (0, 3, 4, 5, 6, 7)}
            gl.UseProgram(program)
            for name, unit in context['texture_units'].items():
                gl.Uniform1i(gl.GetUniformLocation(program, name.encode()), unit)
            uniforms = dict(context['source_uniforms'], node_count=context['node_count'], seed_count=0,
                material=4, request_mode=0, clip_active=0, work_capacity=work_capacity,
                source_identity=source_identity, request_source_identity=request_source_identity,
                source_clip_tag=0, request_clip_tag=0)
            for name, value in uniforms.items():
                gl.Uniform1ui(gl.GetUniformLocation(program, name.encode()), value)
            phase_complete = []
            for phase in range(3):
                gl.Uniform1ui(gl.GetUniformLocation(program, b'phase'), phase)
                groups = max(1, (context['node_count']+63)//64) if phase == 1 else 1
                gl.DispatchCompute(2 if phase == 2 and late_validation_probe else groups, 1, 1)
                gl.MemoryBarrier(0x2200);gl.Finish()
                raw = gl.read(output, len(payload))[prefix_size:prefix_size+output_words*4]
                phase_complete.append(struct.unpack_from('<I', raw, 68)[0] if output_words > 17 else 0)
                if phase == 1 and tamper_phase1 and h[4]:
                    gid = struct.unpack_from('<I', raw, 96)[0]
                    offset = (32+gid*4+1)*4
                    scratch = gl.read(handles[1], context['census_words']*4)
                    value = struct.unpack_from('<I', scratch, offset)[0]
                    gl.BindBuffer(0x90D2, handles[1])
                    self.put(0x90D2, offset, 4, C.create_string_buffer(struct.pack('<I', value+1)))
            if phase_complete[:2] != [0, 0]:
                raise AssertionError('cache published before checked finalization')
            final = gl.read(output, len(payload))
            if final[:prefix_size] != prefix or final[-len(suffix):] != suffix:
                raise AssertionError('pack modified prior cache slice or allocation canary')
            for binding, snapshot in snapshots.items():
                if gl.read(handles[binding], sizes[binding]) != snapshot:
                    raise AssertionError(f'pack modified read-only source binding {binding}')
            scratch = struct.unpack('<32I', gl.read(handles[1], 128))
            if scratch[8]:
                header = struct.unpack('<'+'I'*min(output_words, 24), raw[:min(output_words, 24)*4])
                result = _rejected(scratch[8], final[:len(retained)], raw, header)
            else:
                result = unpack_cache(raw[:raw_words*4], retained=final[:len(retained)])
            result.update(gpu_tested=True, acceptance_complete=False, component_complete=False,
                          owned_peak_bytes=peak, phase_complete=phase_complete,
                          late_validation_observed=bool(scratch[10] & 1),
                          late_validation_timeout=bool(scratch[10] & 2))
            return result
        finally:
            gl.Finish()
            gl.delete_buffers([output])
