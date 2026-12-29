import unittest

try:
    from hierarchy.complete_group_replay_gpu import pack_blob
except ImportError:
    pack_blob = None


class CompleteGroupBlobTests(unittest.TestCase):
    def test_control_rejects_invalid_seed_dimensions_before_gpu_work(self):
        from hierarchy.complete_group_replay_gpu import CompleteGroupReplayGpu
        kernel = CompleteGroupReplayGpu.__new__(CompleteGroupReplayGpu)
        kernel.gl = None
        for control in (b'', bytes(8), bytes(13), bytes(524292), 12):
            with self.subTest(control_bytes=len(control) if isinstance(control, bytes) else control):
                with self.assertRaisesRegex(ValueError, 'control dimensions'):
                    kernel.run(tasks=[], seeds=[], directory=[], pool=b'', arena=b'',
                               offsets={}, control=control)

    def test_all_groups_and_internal_members_are_serialized(self):
        self.assertTrue(callable(pack_blob), 'complete-group replay fixture missing')
        import struct
        blob = pack_blob(100, 1, 4, 17,
            [(0, 2, 1, 0), (2, 1, 0, 1)],
            [((100, 0, 0, 0), 0), ((100, 3, 0, 1), 0), ((100, 2, 0, 1), 2)],
            [((200, 0, 0, 0), 0)], [((1,2,3,4,5,6,7,8), 2)])
        words = struct.unpack('<%dI' % (len(blob)//4), blob)
        self.assertEqual(words[:20], (3,100,1,4,2,3,1,1,4,0,17,0,24,32,47,52,61,1,0,24))
        self.assertEqual(words[24:32], (0,2,1,0,2,1,0,1))
        self.assertEqual(words[32:37], (100,0,0,0,0))


if __name__ == '__main__':
    unittest.main()


def run_gpu_regressions(gl):
    """Run serially in the caller-owned hardware context."""
    import ctypes as C
    import struct
    from hierarchy.complete_group_replay_gpu import CompleteGroupReplayGpu, pack_blob
    from hierarchy.component_cache_arena_gpu import _proc

    class HardwareReplayTests(unittest.TestCase):
        def test_complete_cache_reuse_and_transactional_rejections(self):
            kernel = CompleteGroupReplayGpu(gl)
            key0, key1, key2, keyb = (100,0,0,0), (100,3,0,1), (100,2,0,1), (200,0,0,0)
            a = pack_blob(100, 1, 4, 17, [(0,2,1,0),(2,1,0,1)],
                          [(key0,0),(key1,0),(key2,2)], [(keyb,0)], [((1,2,3,4,5,6,7,8),2)])
            b = pack_blob(200, 1, 2, 29, [(1,1,1,0)], [(keyb,1)], [(key2,1)], [])
            pool = a+b
            directory = [100,1,0,len(a)//4,4,544,1,17,
                         200,1,len(a)//4,len(b)//4,2,545,1,29]
            offsets = dict(member_word_offset=32, member_capacity=32,
                           frontier_word_offset=160, frontier_capacity=32,
                           boundary_word_offset=288, boundary_capacity=32,
                           visited_word_offset=544, visited_word_count=32)
            initial = [0]*576
            initial[0] = 1; initial[32:36] = [999,0,0,0]
            arena = struct.pack('<576I', *initial)
            def run(tasks, seeds, current=arena, dirs=directory, cache=pool, **kwargs):
                return kernel.run(tasks=tasks, seeds=seeds, directory=dirs, pool=cache,
                                  arena=current, offsets=offsets, **kwargs)
            def control(result):
                return struct.unpack('<131072I', result['control'])
            def data(result):
                return struct.unpack('<576I', result['arena'])
            first = run([0,0,2,4,0,0,17,1, 1,2,1,4,0,0,29,2], [key0,key1,keyb])
            self.assertEqual(control(first)[:2], (2,0))
            self.assertEqual(first['pool'], pool)
            words = data(first)
            self.assertEqual((words[0],words[2],words[3],words[4]), (4,2,0,2))
            self.assertEqual({tuple(words[i:i+4]) for i in range(32,48,4)}, { (999,0,0,0), key0,key1,keyb })
            self.assertEqual({tuple(words[i:i+4]) for i in range(160,168,4)}, {keyb,key2})
            self.assertEqual((words[544],words[545]), (1,2))
            # The bridge returned to a different, previously unvisited group in A.
            second = run([0,0,2,4,0,0,17,3], [key2,key2], current=first['arena'])
            self.assertEqual(control(second)[:2], (2,0))
            words = data(second)
            self.assertEqual((words[0],words[2],words[3],words[4]), (5,2,1,3))
            self.assertEqual(tuple(words[48:52]), key2)
            self.assertEqual(tuple(words[288:296]), (1,2,3,4,5,6,7,8))
            self.assertEqual(words[544], 5)
            for tasks, seeds, expected in [
                ([0,0,1,4,0,0,18,0],[key2],2),
                ([0,0,1,3,0,0,17,0],[key2],1),
                ([0,0,1,4,0,0,17,0],[(100,1,0,1)],8),
                ([0,0,1,4,0,0,17,0,0,1,1,4,0,0,17,1],[key2,key0],4),
            ]:
                result = run(tasks,seeds,current=first['arena'])
                self.assertEqual(control(result)[1] & expected, expected)
                self.assertEqual(result['arena'], first['arena'])
            low = dict(offsets); low['member_capacity'] = 4
            result = kernel.run(tasks=[0,0,1,4,0,0,17,0],seeds=[key2],directory=directory,
                                pool=pool,arena=first['arena'],offsets=low)
            self.assertEqual(control(result)[1] & 16,16)
            self.assertEqual(result['arena'], first['arena'])
            malformed = bytearray(pool); struct.pack_into('<I',malformed,12*4,0xffffffff)
            result = run([0,0,1,4,0,0,17,0],[key2],current=first['arena'],cache=bytes(malformed))
            self.assertEqual(control(result)[1] & 32,32)
            self.assertEqual(result['arena'], first['arena'])
            mismatched = bytearray(pool)
            struct.pack_into('<I', mismatched, (24+1)*4, 1)
            struct.pack_into('<I', mismatched, (28+1)*4, 2)
            result = run([0,0,2,4,0,0,17,0],[key0,key2],current=arena,cache=bytes(mismatched))
            self.assertEqual(control(result)[1] & 32,32)
            self.assertEqual(result['arena'], arena)
            def corrupt_cursor(gl, handles):
                sub = _proc(gl, 'BufferSubData', None, [C.c_uint,C.c_ssize_t,C.c_ssize_t,C.c_void_p])
                gl.BindBuffer(0x90D2,handles[4]); value=C.c_uint(99)
                sub(0x90D2,(32+8)*4,4,C.byref(value))
            bad = run([0,0,1,4,0,0,17,0],[key2],current=first['arena'],before_finish=corrupt_cursor)
            self.assertEqual(control(bad)[:2], (0,64))
            self.assertLessEqual(first['owned_peak_bytes'],32*1024*1024)
    suite = unittest.defaultTestLoader.loadTestsFromTestCase(HardwareReplayTests)
    suite.addTests(_stats_mask_suite(gl))
    return unittest.TextTestRunner(verbosity=2).run(suite)


def _stats_mask_suite(gl):
    import struct
    from hierarchy.complete_group_replay_gpu import CompleteGroupReplayGpu, pack_blob

    class HardwareStatsMaskTests(unittest.TestCase):
        def setUp(self):
            self.kernel = CompleteGroupReplayGpu(gl)
            self.key0, self.key2, self.keyb = (100,0,0,0), (100,2,0,1), (200,0,0,0)
            a = pack_blob(100, 1, 4, 17, [(0,1,1,0),(2,1,0,1)],
                          [(self.key0,0),(self.key2,2)], [(self.keyb,0)],
                          [((1,2,3,4,5,6,7,8),2)])
            b = pack_blob(200, 1, 2, 29, [(1,1,1,0)], [(self.keyb,1)], [(self.key2,1)], [])
            self.pool = a+b
            self.directory = [100,1,0,len(a)//4,4,544,1,17,
                              200,1,len(a)//4,len(b)//4,2,545,1,29]
            self.offsets = dict(member_word_offset=32, member_capacity=32,
                                frontier_word_offset=160, frontier_capacity=32,
                                boundary_word_offset=288, boundary_capacity=32,
                                visited_word_offset=544, visited_word_count=32)
            self.arena = bytes(576*4)
            self.tasks = [0,0,1,4,0,0,17,1, 1,1,1,4,0,0,29,2]

        def run_batch(self, tasks=None, seeds=None, **kwargs):
            args = dict(tasks=self.tasks if tasks is None else tasks,
                        seeds=[self.key0,self.keyb] if seeds is None else seeds,
                        directory=self.directory, pool=self.pool,
                        arena=self.arena, offsets=self.offsets)
            args.update(kwargs)
            return self.kernel.run(**args)

        def words(self, result):
            return struct.unpack('<%dI' % (len(result['control'])//4), result['control'])

        def assert_mask(self, result, expected):
            words = self.words(result)
            self.assertEqual(words[:2], (2,0))
            self.assertEqual(words[8], expected)
            for i in range(words[2]):
                self.assertEqual(bool(words[8] & (1 << i)), words[32+1056*i+4]>0)

        def test_two_new_tasks_publish_mask_three(self):
            self.assert_mask(self.run_batch(), 3)

        def test_bridge_to_unvisited_group_publishes_mask_one(self):
            first = self.run_batch()
            second = self.run_batch(tasks=[0,0,2,4,0,0,17,3],
                                    seeds=[self.key2,self.key2], arena=first['arena'])
            self.assert_mask(second, 1)
            self.assertEqual(struct.unpack_from('<I', second['arena'], 544*4)[0], 5)

        def test_mixed_visited_and_new_tasks_publish_only_new_bit(self):
            first = self.run_batch()
            mixed = self.run_batch(seeds=[self.key2,self.keyb], arena=first['arena'])
            self.assert_mask(mixed, 1)

        def test_all_visited_reused_dirty_control_clears_mask(self):
            first = self.run_batch()
            dirty = bytearray(first['control'])
            struct.pack_into('<I', dirty, 8*4, 0xffff)
            again = self.run_batch(arena=first['arena'], control=dirty)
            self.assert_mask(again, 0)
            self.assertEqual(again['arena'], first['arena'])

        def test_highest_bit_uses_sixteen_distinct_directory_entries(self):
            tasks, directory, blobs, seeds = [], [], [], []
            initial = bytearray(self.arena)
            pool_words = 0
            for i in range(16):
                key = (100+i,0,0,0)
                blob = pack_blob(100+i, 1, 1, 17+i, [(0,1,0,0)], [(key,0)], [], [])
                directory.extend([100+i,1,pool_words,len(blob)//4,1,544+i,1,17+i])
                tasks.extend([i,i,1,4,0,0,17+i,0])
                seeds.append(key); blobs.append(blob); pool_words += len(blob)//4
                if i<15:
                    struct.pack_into('<I', initial, (544+i)*4, 1)
            result = self.run_batch(tasks=tasks, seeds=seeds, directory=directory,
                                    pool=b''.join(blobs), arena=bytes(initial))
            self.assert_mask(result, 0x8000)

        def test_rejected_prefix_clears_reused_mask_and_retains_arena(self):
            first = self.run_batch()
            dirty = bytearray(first['control'])
            struct.pack_into('<I', dirty, 8*4, 0xffff)
            result = self.run_batch(tasks=[0,0,1,4,0,0,17,0, 1,1,1,4,0,0,30,0],
                                    seeds=[self.key2,self.keyb],
                                    arena=first['arena'], control=dirty)
            self.assertEqual(self.words(result)[:2], (0,2))
            self.assertEqual(self.words(result)[8], 0)
            self.assertEqual(result['arena'], first['arena'])

        def test_short_control_rejects_without_out_of_bounds_or_arena_change(self):
            result = self.run_batch(control=bytes(12))
            self.assertEqual(len(result['control']), 12)
            self.assertEqual(self.words(result), (0,16,2))
            self.assertEqual(result['arena'], self.arena)

        def test_fixture_restores_prior_ssbo_range_after_rejection(self):
            import ctypes as C
            from hierarchy.complete_group_replay_gpu import SSBO
            def binding():
                name, offset, size = C.c_int(), C.c_int64(), C.c_int64()
                self.kernel.get_indexed(0x90D3, 7, C.byref(name))
                self.kernel.get_indexed64(0x90D4, 7, C.byref(offset))
                self.kernel.get_indexed64(0x90D5, 7, C.byref(size))
                return name.value, offset.value, size.value
            previous = binding()
            generic, alignment = C.c_int(), C.c_int()
            gl.GetIntegerv(0x90D3, C.byref(generic))
            gl.GetIntegerv(0x90DF, C.byref(alignment))
            handle = gl.buffer(7, bytes(alignment.value+64))
            try:
                self.kernel.bind_range(SSBO, 7, handle, alignment.value, 32)
                expected = (handle, alignment.value, 32)
                self.assertEqual(binding(), expected)
                self.run_batch(control=bytes(12))
                self.assertEqual(binding(), expected)
                restored = C.c_int(); gl.GetIntegerv(0x90D3, C.byref(restored))
                self.assertEqual(restored.value, handle)
            finally:
                if previous[0] and previous[2]:
                    self.kernel.bind_range(SSBO, 7, *previous)
                else:
                    gl.BindBufferBase(SSBO, 7, previous[0])
                gl.BindBuffer(SSBO, generic.value)
                gl.delete_buffers([handle])

    return unittest.defaultTestLoader.loadTestsFromTestCase(HardwareStatsMaskTests)


def run_stats_mask_regressions(gl):
    """Run the mask RED/GREEN cases explicitly in the caller-owned GPU context."""
    return unittest.TextTestRunner(verbosity=2).run(_stats_mask_suite(gl))
