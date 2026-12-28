"""Caller-owned hardware regression for one aligned 8 MiB port-cache buffer.

Payloads are exact version-2 port exports. The real cache-probe shader receives
only an SSBO range, so its cache[0] and cache.length() must be range-relative.
This fixture does not implement the native allocator or create a GL context.
"""
import ctypes as C
from pathlib import Path
import struct
import time

from hierarchy.component_labels_gpu import _valid_keys

ARENA_BYTES = 8*1024*1024
LIMIT = 32*1024*1024
SSBO, COPY_READ, COPY_WRITE = 0x90D2, 0x8F36, 0x8F37
BAD = 0xffffffff


def aligned_slots(sizes, alignment, capacity=ARENA_BYTES):
    """Place small fixture slots between poison gaps; never a production allocator."""
    if type(alignment) is not int or alignment <= 0 or alignment % 4 or capacity <= 0:
        raise ValueError('cache alignment/capacity')
    offset, output = alignment, []
    for size in sizes:
        if type(size) is not int or size < 32 or size % 4 or offset+size+alignment > capacity:
            raise ValueError('cache payload exceeds aligned arena')
        output.append((offset, size))
        offset = ((offset+size+alignment-1)//alignment+1)*alignment
    return output


def packed_summary(begin, count, nodes, rows, source_generation):
    if not 0 <= begin <= BAD or not 1 <= count <= BAD-begin or not 0 <= nodes <= 32768 or \
            not 0 <= source_generation <= BAD or len(rows) > nodes or \
            not _valid_keys([key for key, _ in rows]) or \
            any(not begin <= key[0] < begin+count or not 0 <= group < nodes for key, group in rows):
        raise ValueError('invalid port summary fixture')
    return struct.pack('<8I', 2, begin, count, nodes, len(rows), 4, 0, source_generation)+b''.join(
        struct.pack('<5I', *key, group) for key, group in rows)


def _proc(gl, name, result, arguments):
    address = gl.gl.wglGetProcAddress(('gl'+name).encode())
    if address in (None, 1, 2, 3, C.c_void_p(-1).value):
        function = getattr(gl.gl, 'gl'+name)
        function.restype, function.argtypes = result, arguments
        return function
    return C.WINFUNCTYPE(result, *arguments)(address)


class ComponentCacheArenaGpu:
    def __init__(self, gl):
        self.gl = gl
        self.program = gl.program([(0x91B9, Path(__file__).with_name('component_cache_probe.cs').read_text())])
        self.bind_range = _proc(gl, 'BindBufferRange', None, [C.c_uint, C.c_uint, C.c_uint, C.c_ssize_t, C.c_ssize_t])
        self.get_indexed = _proc(gl, 'GetIntegeri_v', None, [C.c_uint, C.c_uint, C.c_void_p])
        self.get_indexed64 = _proc(gl, 'GetInteger64i_v', None, [C.c_uint, C.c_uint, C.c_void_p])
        self.subdata = _proc(gl, 'BufferSubData', None, [C.c_uint, C.c_ssize_t, C.c_ssize_t, C.c_void_p])
        self.copy = _proc(gl, 'CopyBufferSubData', None, [C.c_uint, C.c_uint, C.c_ssize_t, C.c_ssize_t, C.c_ssize_t])
        self.fence = _proc(gl, 'FenceSync', C.c_void_p, [C.c_uint, C.c_uint])
        self.client_wait = _proc(gl, 'ClientWaitSync', C.c_uint, [C.c_void_p, C.c_uint, C.c_uint64])
        self.delete_sync = _proc(gl, 'DeleteSync', None, [C.c_void_p])
        self.flush = _proc(gl, 'Flush', None, [])

    def _binding(self, index):
        name, offset, size = C.c_int(), C.c_int64(), C.c_int64()
        self.get_indexed(0x90D3, index, C.byref(name))
        self.get_indexed64(0x90D4, index, C.byref(offset))
        self.get_indexed64(0x90D5, index, C.byref(size))
        return name.value, offset.value, size.value

    def _restore(self, index, binding):
        name, offset, size = binding
        if name and size:
            self.bind_range(SSBO, index, name, offset, size)
        else:
            self.gl.BindBufferBase(SSBO, index, name)

    def _wait(self):
        fence = self.fence(0x9117, 0)
        if not fence:
            raise RuntimeError('cache fixture fence allocation')
        try:
            self.flush()
            deadline = time.monotonic()+10
            while True:
                status = self.client_wait(fence, 1, 1000000)
                if status in (0x911A, 0x911C):
                    break
                if status != 0x911B or time.monotonic() >= deadline:
                    raise RuntimeError('cache fixture fence wait failed or timed out')
            self.gl.check()
        finally:
            self.delete_sync(fence)

    def run(self, *, budget=LIMIT, retained_untracked_bytes=0):
        gl = self.gl
        if not 0 < budget <= LIMIT or retained_untracked_bytes < 0:
            raise ValueError('cache fixture budget')
        alignment = C.c_int();gl.GetIntegerv(0x90DF, C.byref(alignment))
        first = packed_summary(100, 1, 4, [((100, 3, 0, 1), 0), ((100, 2, 0, 1), 2)], 17)
        second = packed_summary(200, 1, 2, [((200, 0, 0, 0), 1)], 29)
        replacement = packed_summary(300, 1, 3, [((300, 0, 0, 0), 2)], 41)
        empty = packed_summary(300, 1, 3, [], 41)
        slots = aligned_slots([len(first), len(second), 32], alignment.value)
        sizes = {7: ARENA_BYTES, 0: 128, 1: 256, 2: 64, 4: 256}
        bytes_before = sum(gl.buffer_sizes.values())
        peak = sum(sizes.values())+bytes_before+gl.texture_bytes+retained_untracked_bytes
        if peak > budget:
            raise ValueError('combined cache fixture GPU budget')
        saved = {index: self._binding(index) for index in sizes}
        generic = {}
        for target, query in ((SSBO, 0x90D3), (COPY_READ, 0x8F36), (COPY_WRITE, 0x8F37)):
            value = C.c_int();gl.GetIntegerv(query, C.byref(value));generic[target] = value.value
        handles = {}
        expected = bytearray(b'\xa5')*ARENA_BYTES
        visited = [0]*64
        visited[32], visited[33], visited[34] = 1, 2, 4
        visited_bytes = struct.pack('<64I', *visited)
        result = dict(gpu_tested=True, acceptance_complete=False, arena_bytes=ARENA_BYTES,
                      owned_peak_bytes=peak, bytes_before=bytes_before, alignment=alignment.value,
                      offsets=[offset for offset, _ in slots])
        try:
            for binding, size in sizes.items():
                payload = expected if binding == 7 else visited_bytes if binding == 1 else bytes(size)
                handles[binding] = gl.buffer(binding, bytes(payload))
            # A nonzero pre-existing range proves restoration includes START and SIZE.
            self.bind_range(SSBO, 7, handles[7], slots[2][0], 32)
            previous_range = self._binding(7)
            if previous_range != (handles[7], slots[2][0], 32):
                raise AssertionError('driver subrange binding differs')
            gl.check()
            self.bind_range(SSBO, 7, handles[7], slots[0][0]+1, 32)
            result['misaligned_error'] = gl.GetError()
            if result['misaligned_error'] != 0x0501 or self._binding(7) != previous_range:
                raise AssertionError('misaligned range did not reject and preserve the previous binding')

            def put(offset, payload):
                gl.BindBuffer(SSBO, handles[0])
                self.subdata(SSBO, 0, len(payload), C.create_string_buffer(payload))
                gl.BindBuffer(COPY_READ, handles[0]);gl.BindBuffer(COPY_WRITE, handles[7])
                self.copy(COPY_READ, COPY_WRITE, 0, offset, len(payload))
                self._wait()  # Reuse is permitted only after the last probe/copy retired.
                expected[offset:offset+len(payload)] = payload

            def check_storage():
                if gl.read(handles[7], ARENA_BYTES) != expected:
                    raise AssertionError('GPU copy overwrote another slot or poison canary')
                if gl.read(handles[1], 256) != visited_bytes:
                    raise AssertionError('cache probe changed persistent visited bits')

            def probe(slot, seeds, begin, nodes, generation, visited_offset):
                payload = b''.join(struct.pack('<4I', *key) for key in seeds)
                gl.BindBuffer(SSBO, handles[2]);self.subdata(SSBO, 0, len(payload), C.create_string_buffer(payload))
                gl.BindBuffer(SSBO, handles[4]);self.subdata(SSBO, 0, 256, C.create_string_buffer(bytes(256)))
                before = self._binding(7)
                try:
                    self.bind_range(SSBO, 7, handles[7], slot[0], slot[1])
                    gl.UseProgram(self.program)
                    uniforms = dict(seed_count=len(seeds), node_count=nodes, range_begin=begin, range_count=1,
                        material=4, mode=0, clip_active=0, source_identity=generation,
                        request_source_identity=generation, source_clip_tag=0, request_clip_tag=0,
                        visited_word_offset=visited_offset, visited_word_count=1)
                    for name, value in uniforms.items():
                        gl.Uniform1ui(gl.GetUniformLocation(self.program, name.encode()), value)
                    gl.DispatchCompute(1, 1, 1);gl.MemoryBarrier(0x2200);self._wait()
                    control = struct.unpack('<'+str(8+len(seeds))+'I', gl.read(handles[4], (8+len(seeds))*4))
                    if bool(control[0]) != (control[1] == 0):
                        raise AssertionError('invalid cache probe completion/error pair')
                    return list(control[8:]), control[1]
                finally:
                    self._restore(7, before)
                    if self._binding(7) != before:
                        raise AssertionError('subrange restoration lost offset or size')

            put(slots[0][0], first);put(slots[1][0], second)
            result['first_groups'], error = probe(slots[0], [(100, 3, 0, 1), (100, 2, 0, 1)], 100, 4, 17, 32)
            if error:raise AssertionError(('first cache probe', error))
            result['second_groups'], error = probe(slots[1], [(200, 0, 0, 0)], 200, 2, 29, 33)
            if error:raise AssertionError(('second cache probe', error))
            check_storage()
            # Evict only slot0. Slot1 and all persistent visited words survive.
            put(slots[0][0], replacement)
            reused = (slots[0][0], len(replacement))
            result['replacement_groups'], error = probe(reused, [(300, 0, 0, 0)], 300, 3, 41, 34)
            if error:raise AssertionError(('replacement cache probe', error))
            _, result['stale_source_error'] = probe(reused, [(100, 3, 0, 1)], 100, 4, 17, 32)
            _, result['stale_range_error'] = probe(reused, [(100, 3, 0, 1)], 100, 3, 41, 34)
            _, result['truncated_range_error'] = probe((reused[0], 32), [(300, 0, 0, 0)], 300, 3, 41, 34)
            check_storage()
            put(slots[0][0], empty)
            result['empty_groups'], error = probe((reused[0], 32), [(300, 0, 0, 0)], 300, 3, 41, 34)
            if error:raise AssertionError(('empty cache probe', error))
            check_storage()
            result.update(canaries_unchanged=True, visited_unchanged=True,
                          binding_restored=self._binding(7) == previous_range)
        finally:
            gl.Finish()
            for index, binding in saved.items():
                self._restore(index, binding)
            for target, handle in generic.items():
                gl.BindBuffer(target, handle)
            gl.delete_buffers(list(handles.values()))
        result['bytes_after'] = sum(gl.buffer_sizes.values())
        gl.check()
        return result
