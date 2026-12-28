"""Local graph contract; CPU tests do not certify the GPU or original project.

Call run_gpu_regressions(gl) on an exclusively owned desktop context to run the
same behavioral cases against component_expand.cs. No context is opened here.
"""
import struct
import unittest

from hierarchy.component_gpu import reference, ComponentGpu


def bits(value):
    return struct.unpack('<I', struct.pack('<f', value))[0]


class ComponentContract(unittest.TestCase):
    backend = staticmethod(reference)

    def query(self, edges=(), states=(2, 2, 2, 2), ports=(1, 3), seed=0, **kwargs):
        keys = [(10+i, 0, 0, 0) for i in range(len(states))]
        result = self.backend(keys, states, [(a, b, bits(w)) for a, b, w in edges],
                              ports, (10+seed, 0, 0, 0), **kwargs)
        return result

    def expect(self, result, selected, ports):
        self.assertTrue(result['complete'])
        self.assertEqual(result['errors'], 0)
        self.assertEqual(result['selected'], selected)
        self.assertEqual(result['ports'], ports)

    def rejected(self, result, error):
        self.assertFalse(result['complete'])
        self.assertEqual(result['errors'], error)
        self.assertEqual(result['selected'], [])
        self.assertEqual(result['ports'], [])

    def test_disconnected_internal_island_enters_without_port(self):
        self.expect(self.query(((1, 2, 1), (2, 3, 1))), [0], [])

    def test_alternate_angle_path_selects_both_blocked_edge_sides(self):
        self.expect(self.query(((0, 1, .2), (0, 2, .9), (2, 1, .9)),
                               threshold_bits=bits(.8)), [0, 1, 2], [1])

    def test_wrong_color_does_not_connect_or_leak_to_matching_color(self):
        self.expect(self.query(((0, 1, 1), (1, 2, 1)), states=(2, 3, 2, 2)), [0], [])

    def test_same_color_negative_threshold_crosses_zero_weight(self):
        self.expect(self.query(((0, 1, 0),)), [0, 1], [1])

    def test_threshold_uses_supplied_float_bits_inclusively(self):
        self.expect(self.query(((0, 1, .8), (1, 2, .7)), threshold_bits=bits(.8)), [0, 1], [1])

    def test_port_is_candidate_only_and_does_not_connect_other_ports(self):
        self.expect(self.query(ports=(0, 3)), [0], [0])

    def test_missing_seed_and_seed_material_mismatch_reject(self):
        self.rejected(self.query(seed=99), 4)
        self.rejected(self.query(material=3), 8)

    def test_capacity_rejection_never_publishes_partial_selection(self):
        self.rejected(self.query(((0, 1, 1),), selected_capacity=1), 16)
        self.rejected(self.query(((0, 1, 1),), port_capacity=0), 16)

    def test_clipping_is_explicitly_unsupported_and_stale_clip_rejected(self):
        self.rejected(self.query(clip_active=True), 1)
        self.rejected(self.query(source_clip_tag=1, request_clip_tag=2), 2)
        self.rejected(self.query(source_clip_tag=1, request_clip_tag=1), 1)

    def test_graph_order_and_reversed_edges_preserve_canonical_members(self):
        keys = [(20, 0, 0, 0), (30, 0, 0, 0), (10, 0, 0, 0)]
        result = self.backend(keys, [2]*3, [(1, 0, bits(1)), (0, 2, bits(1))],
                              [1], keys[2])
        self.expect(result, [0, 1, 2], [1])

    def test_invalid_weight_and_endpoint_fail_closed(self):
        self.rejected(self.query(((0, 1, float('nan')),)), 32)
        self.rejected(self.query(((0, 10, 1),)), 32)

    def test_nonfinite_threshold_never_selects_the_whole_graph(self):
        self.rejected(self.query(((0, 1, 1),), threshold_bits=bits(float('nan'))), 32)
        self.rejected(self.query(threshold_bits=bits(float('inf'))), 32)

    def test_oversized_counts_are_work_limit_rejections(self):
        self.rejected(self.query(states=(2,)*32769, ports=()), 64)
        self.rejected(self.query(edges=((0, 1, 1),)*98305), 64)


def run_gpu_regressions(gl):
    """Caller owns desktop exclusivity and context lifetime; returns TestResult."""
    kernel = ComponentGpu(gl)
    class GpuContract(ComponentContract):
        backend = staticmethod(kernel.run)
    return unittest.TextTestRunner(verbosity=2).run(
        unittest.defaultTestLoader.loadTestsFromTestCase(GpuContract))


if __name__ == '__main__':
    unittest.main()
