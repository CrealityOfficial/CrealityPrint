"""CPU layout checks and caller-scheduled hardware SSBO subrange regressions."""
import struct
import unittest

try:
    from hierarchy.component_cache_arena_gpu import aligned_slots, packed_summary, ComponentCacheArenaGpu
except ImportError:
    aligned_slots = packed_summary = ComponentCacheArenaGpu = None


class CacheArenaLayoutTests(unittest.TestCase):
    def setUp(self):
        self.assertTrue(callable(aligned_slots), 'aligned cache arena fixture is missing')

    def test_offsets_are_nonzero_aligned_and_leave_guard_gaps(self):
        self.assertEqual(aligned_slots([52, 72], 256, 2048), [(256, 52), (768, 72)])
        self.assertEqual(aligned_slots([32, 52], 4, 128), [(4, 32), (40, 52)])

    def test_alignment_and_arena_end_are_checked_before_allocation(self):
        for args in (([32], 0, 128), ([31], 4, 128), ([32], 3, 128), ([52, 72], 256, 800)):
            with self.subTest(args=args), self.assertRaises(ValueError):
                aligned_slots(*args)

    def test_exact_export_header_and_canonical_rows(self):
        rows = [((100, 3, 0, 1), 0), ((100, 2, 0, 1), 2)]
        payload = packed_summary(100, 1, 4, rows, 17)
        self.assertEqual(len(payload), 72)
        self.assertEqual(struct.unpack('<8I', payload[:32]), (2, 100, 1, 4, 2, 4, 0, 17))
        self.assertEqual(list(struct.iter_unpack('<5I', payload[32:])), [(100, 3, 0, 1, 0), (100, 2, 0, 1, 2)])
        with self.assertRaises(ValueError):
            packed_summary(100, 1, 4, list(reversed(rows)), 17)


def run_gpu_regressions(gl):
    """The caller owns GPU serialization and context creation/teardown."""
    kernel = ComponentCacheArenaGpu(gl)
    class HardwareArenaTests(unittest.TestCase):
        def test_real_range_binding_fenced_reuse_and_canaries(self):
            before = dict(gl.buffer_sizes)
            with self.assertRaises(ValueError):
                kernel.run(budget=8*1024*1024)
            self.assertEqual(gl.buffer_sizes, before)
            result = kernel.run()
            self.assertTrue(result['gpu_tested'])
            self.assertEqual(result['arena_bytes'], 8*1024*1024)
            self.assertEqual(result['first_groups'], [0, 0xffffffff])
            self.assertEqual(result['second_groups'], [1])
            self.assertEqual(result['replacement_groups'], [2])
            self.assertEqual(result['stale_source_error'], 2)
            self.assertEqual(result['stale_range_error'], 32)
            self.assertEqual(result['truncated_range_error'], 32)
            self.assertEqual(result['misaligned_error'], 0x0501)
            self.assertEqual(result['empty_groups'], [0xffffffff])
            self.assertTrue(result['canaries_unchanged'])
            self.assertTrue(result['visited_unchanged'])
            self.assertTrue(result['binding_restored'])
            self.assertEqual(result['bytes_after'], result['bytes_before'])
            self.assertFalse(result['acceptance_complete'])
    return unittest.TextTestRunner(verbosity=2).run(
        unittest.defaultTestLoader.loadTestsFromTestCase(HardwareArenaTests))


if __name__ == '__main__':
    unittest.main()
