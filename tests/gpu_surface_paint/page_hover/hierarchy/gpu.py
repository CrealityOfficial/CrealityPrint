"""Owned offscreen GPU stages; input preparation is reported, never hidden."""
from pathlib import Path
import ctypes as C
import struct
import time

HERE = Path(__file__).parent


class GpuQuery:
    def __init__(self, gl):
        self.gl = gl
        self.program = gl.program([(0x91B9, (HERE/'query.cs').read_text(encoding='utf-8'))])
        self.owned = []
        self.uniform_double = C.WINFUNCTYPE(None, C.c_int, C.c_double)(
            gl.gl.wglGetProcAddress(b'glUniform1d'))

    def upload(self, tree, mapping, endpoints, budget=32*1024*1024):
        begin = time.perf_counter()
        n, count, edges = len(tree.parents), len(mapping), len(endpoints)
        sizes = [n*len(tree.jumps)*4, n*16, count*8, edges*8, (count+edges)*4]
        peak = sum(max(16, size) for size in sizes) + sum(self.gl.buffer_sizes.values())
        if peak > budget:
            raise ValueError('GPU query budget including retained index')
        if any(not -1 <= r < len(tree.order) for r in mapping) or any(
                len(e) not in (1, 2) or any(not 0 <= i < count for i in e) for e in endpoints):
            raise ValueError('invalid mapping/edge')
        payloads = [struct.pack('<'+'I'*(n*len(tree.jumps)), *(v for row in tree.jumps for v in row)),
                    b''.join(struct.pack('<IId', *span, weight) for span, weight in zip(tree.intervals, tree.weights)),
                    b''.join(struct.pack('<2I', r if r >= 0 else 0xffffffff,
                                        tree.intervals[r][0] if r >= 0 else 0) for r in mapping),
                    b''.join(struct.pack('<2I', e[0], e[1] if len(e) == 2 else 0xffffffff) for e in endpoints),
                    bytes((count+edges)*4)]
        gl, candidate = self.gl, []
        try:
            for binding, data in enumerate(payloads):
                candidate.append(gl.buffer(binding, data))
        except BaseException:
            gl.delete_buffers(candidate)
            raise
        gl.delete_buffers(self.owned)
        self.owned = candidate
        self.n, self.count, self.edges, self.levels = n, count, edges, len(tree.jumps)
        self.region_count = len(tree.order)
        return dict(upload_ms=(time.perf_counter()-begin)*1000, peak_bytes=peak,
                    resident_bytes=sum(max(16, s) for s in sizes), input_preparation='CPU_region_model')

    def query(self, seed_region, threshold):
        from math import isfinite
        if not self.owned or not 0 <= seed_region < self.region_count or not isfinite(threshold):
            raise ValueError('query seed/threshold')
        gl = self.gl
        begin = time.perf_counter()
        gl.UseProgram(self.program)
        for binding, b in enumerate(self.owned):
            gl.BindBufferBase(0x90D2, binding, b)
        for name, value in [('node_count', self.n), ('cell_count', self.count), ('edge_count', self.edges),
                            ('levels', self.levels), ('seed_region', seed_region), ('phase', 0)]:
            gl.Uniform1ui(gl.GetUniformLocation(self.program, name.encode()), value)
        self.uniform_double(gl.GetUniformLocation(self.program, b'threshold'), threshold)
        gl.DispatchCompute(max(1, (self.count+127)//128), 1, 1)
        gl.MemoryBarrier(0x2000)
        gl.Uniform1ui(gl.GetUniformLocation(self.program, b'phase'), 1)
        gl.DispatchCompute(max(1, (self.edges+127)//128), 1, 1)
        gl.MemoryBarrier(0x2200)
        gl.Finish()
        wall = (time.perf_counter()-begin)*1000
        read_begin = time.perf_counter()
        values = struct.unpack('<'+'I'*(self.count+self.edges), gl.read(self.owned[4], (self.count+self.edges)*4))
        return values[:self.count], values[self.count:], dict(native_wall_ms=wall, dispatches=2,
                    validation_readback_ms=(time.perf_counter()-read_begin)*1000, warm_upload_bytes=0)

    def close(self):
        self.gl.delete_buffers(self.owned)
        self.owned = []


class GpuCanonical:
    def __init__(self, gl):
        self.gl = gl
        started = time.perf_counter()
        self.program = gl.program([(0x91B9, (HERE/'canonical.cs').read_text(encoding='utf-8'))])
        text = (HERE/'canonical.cs').read_text(encoding='utf-8').replace('#version 430', '#version 430\n#define BORROWED_GROUPS')
        self.borrowed_program = gl.program([(0x91B9, text)])
        self.compile_ms = (time.perf_counter()-started)*1000

    def run(self, groups, budget=32*1024*1024, borrowed_split=None):
        count = len(groups)
        if borrowed_split is not None and not 0 <= borrowed_split <= count*4:
            raise ValueError('split range')
        input_sizes = [count*16] if borrowed_split is None else [borrowed_split*4, (count*4-borrowed_split)*4]
        peak = sum(max(16, s) for s in input_sizes+[count*4, count*4, 16]) + sum(self.gl.buffer_sizes.values())
        if peak > budget or count >= 0x80000000:
            raise ValueError('GPU canonical budget')
        if any(len(g) != 4 or any(not 0 <= v <= 0xffffffff for v in g) for g in groups):
            raise ValueError('group record')
        if not count:
            return [], dict(wall_ms=0, peak_bytes=0, rounds=0)
        gl = self.gl
        started = time.perf_counter()
        owned, textures = [], []
        try:
            def buffer(binding, data):
                b = gl.buffer(binding, data)
                owned.append(b)
                return b
            raw = struct.pack('<'+'I'*(count*4), *(v for g in groups for v in g))
            program = self.program
            if borrowed_split is None:
                buffer(0, raw)
            else:
                if not 0 <= borrowed_split <= count*4:
                    raise ValueError('split range')
                program = self.borrowed_program
                tex_buffer = C.WINFUNCTYPE(None, C.c_uint, C.c_uint, C.c_uint)(gl.gl.wglGetProcAddress(b'glTexBuffer'))
                active = C.WINFUNCTYPE(None, C.c_uint)(gl.gl.wglGetProcAddress(b'glActiveTexture'))
                gl.UseProgram(program)
                for unit, data in enumerate((raw[:borrowed_split*4], raw[borrowed_split*4:])):
                    b = buffer(0, data)
                    t = C.c_uint()
                    gl.GenTextures(1, C.byref(t)); textures.append(t.value)
                    active(0x84C0+unit); gl.BindTexture(0x8C2A, t.value)
                    tex_buffer(0x8C2A, 0x8236, b)
                    gl.Uniform1i(gl.GetUniformLocation(program, b'group_head' if unit == 0 else b'group_tail'), unit)
                gl.Uniform1ui(gl.GetUniformLocation(program, b'split_words'), borrowed_split)
            prev = buffer(1, b'\xff'*(count*4))
            nxt = buffer(2, bytes(count*4))
            status = buffer(3, bytes(16))
            gl.UseProgram(program)
            gl.Uniform1ui(gl.GetUniformLocation(program, b'group_count'), count)
            put = C.WINFUNCTYPE(None, C.c_uint, C.c_ssize_t, C.c_ssize_t, C.c_void_p)(
                gl.gl.wglGetProcAddress(b'glBufferSubData'))
            zeros = C.create_string_buffer(bytes(16))
            for step in range(1, 33):
                gl.BindBuffer(0x90D2, status)
                put(0x90D2, 0, 16, zeros)
                gl.BindBufferBase(0x90D2, 1, prev)
                gl.BindBufferBase(0x90D2, 2, nxt)
                gl.DispatchCompute((count+127)//128, 1, 1)
                gl.MemoryBarrier(0x2200)
                pending, errors, _, _ = struct.unpack('<4I', gl.read(status, 16))
                if errors:
                    raise ValueError('invalid compact child/state')
                if pending == 0:
                    values = list(struct.unpack('<'+'I'*count, gl.read(nxt, count*4)))
                    return values, dict(wall_ms=(time.perf_counter()-started)*1000,
                                        peak_bytes=peak, rounds=step, status_readback_bytes=16*step)
                prev, nxt = nxt, prev
            raise ValueError('cycle or unsupported depth')
        finally:
            gl.delete_buffers(owned)
            if textures:
                gl.DeleteTextures(len(textures), (C.c_uint*len(textures))(*textures))
