"""Bounded hardware fixture for immutable version-3 complete-group replay."""
import ctypes as C
from pathlib import Path
import struct

from hierarchy.component_cache_arena_gpu import _proc

LIMIT = 32 * 1024 * 1024
SSBO = 0x90D2


def pack_blob(begin, count, nodes, generation, groups, members, frontiers, boundaries):
    g, m, f, b = map(len, (groups, members, frontiers, boundaries))
    mo, fo = 24 + 4*g, 24 + 4*g + 5*m
    bo, end = fo + 5*f, fo + 5*f + 9*b
    words = [3, begin, count, nodes, g, m, f, b, 4, 0, generation, 0,
             24, mo, fo, bo, end, 1, 0, 24, 0, 0, 0, 0]
    for row in groups:
        words.extend(row)
    for rows in (members, frontiers, boundaries):
        for key, group in rows:
            words.extend((*key, group))
    if len(words) != end:
        raise ValueError('incorrect complete-group row width')
    return struct.pack('<%dI' % end, *words)


class CompleteGroupReplayGpu:
    def __init__(self, gl):
        self.gl = gl
        self.program = gl.program([(0x91B9, Path(__file__).with_name('complete_group_replay.cs').read_text())])
        self.get_indexed = _proc(gl, 'GetIntegeri_v', None, [C.c_uint, C.c_uint, C.c_void_p])
        self.get_indexed64 = _proc(gl, 'GetInteger64i_v', None, [C.c_uint, C.c_uint, C.c_void_p])
        self.bind_range = _proc(gl, 'BindBufferRange', None, [C.c_uint, C.c_uint, C.c_uint, C.c_ssize_t, C.c_ssize_t])

    def run(self, *, tasks, seeds, directory, pool, arena, offsets, budget=LIMIT, retained_untracked_bytes=0, before_finish=None, control=None):
        """Run four phases on caller-provided bytes. The caller owns the GL context.

        Tasks/directory are flat uint32 sequences; offsets names match shader uniforms.
        before_finish is a test hook called after emit and before the guard dispatch.
        control accepts bounded seeded/reused bytes; omitted means the full zero buffer.
        """
        gl = self.gl
        if len(tasks)%8 or len(directory)%8 or len(tasks)//8>16 or len(directory)//8>4096 or len(seeds)>32768 or len(pool)%4 or len(arena)%4:
            raise ValueError('replay fixture dimensions')
        if control is None:
            control = bytes(524288)
        elif not isinstance(control, (bytes, bytearray)) or len(control)<12 or len(control)%4 or len(control)>524288:
            raise ValueError('replay fixture control dimensions')
        else:
            control = bytes(control)
        def words(values):
            return struct.pack('<%dI' % len(values), *values)
        payloads = {0: words(tasks), 1: arena, 2: words([x for k in seeds for x in k]),
                    3: words(directory), 4: control, 7: pool}
        peak = sum(max(16, len(x)) for x in payloads.values()) + sum(gl.buffer_sizes.values()) + gl.texture_bytes + retained_untracked_bytes
        if not 0 < budget <= LIMIT or retained_untracked_bytes < 0 or peak > budget:
            raise ValueError('combined replay GPU budget')
        saved = {}
        for index in payloads:
            name, off, size = C.c_int(), C.c_int64(), C.c_int64()
            self.get_indexed(0x90D3, index, C.byref(name)); self.get_indexed64(0x90D4, index, C.byref(off)); self.get_indexed64(0x90D5, index, C.byref(size))
            saved[index] = (name.value, off.value, size.value)
        generic = C.c_int(); gl.GetIntegerv(0x90D3, C.byref(generic))
        previous_program = C.c_int(); gl.GetIntegerv(0x8B8D, C.byref(previous_program))
        handles = {}
        try:
            for index, payload in payloads.items():
                handles[index] = gl.buffer(index, payload)
            gl.UseProgram(self.program)
            uniforms = dict(task_count=len(tasks)//8, directory_count=len(directory)//8, **offsets)
            for name, value in uniforms.items():
                gl.Uniform1ui(gl.GetUniformLocation(self.program, name.encode()), value)
            for phase in range(4):
                if phase == 3 and before_finish:
                    before_finish(gl, handles)
                gl.Uniform1ui(gl.GetUniformLocation(self.program, b'phase'), phase)
                gl.DispatchCompute(max(1, len(tasks)//8) if phase in (0, 2) else 1, 1, 1)
                gl.MemoryBarrier(0x2200)
            gl.Finish(); gl.check()
            return dict(arena=gl.read(handles[1], len(arena)), control=gl.read(handles[4], len(control)),
                        pool=gl.read(handles[7], len(pool)), owned_peak_bytes=peak)
        finally:
            gl.Finish()
            for index, (name, off, size) in saved.items():
                if name and size:
                    self.bind_range(SSBO, index, name, off, size)
                else:
                    gl.BindBufferBase(SSBO, index, name)
            gl.BindBuffer(SSBO, generic.value)
            gl.UseProgram(previous_program.value)
            gl.delete_buffers(list(handles.values()))
