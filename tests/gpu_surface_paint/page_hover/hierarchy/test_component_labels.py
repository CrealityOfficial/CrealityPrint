"""CPU contract and serial, caller-owned GPU regressions for local components."""
import unittest

try:
    from hierarchy.component_labels_gpu import reference, probe_reference, ComponentLabelsGpu
except ModuleNotFoundError:
    reference = probe_reference = ComponentLabelsGpu = None


class LabelsContract(unittest.TestCase):
    backend = staticmethod(lambda *a, **kw: reference(*a, **kw))
    probe_backend = staticmethod(lambda *a, **kw: probe_reference(*a, **kw))

    def setUp(self):
        self.assertTrue(callable(reference), 'component labels are not implemented')

    def query(self, edges=(), seeds=(0,), states=(4, 4, 4, 4), ports=(1, 3), **kw):
        self.assertIsNotNone(reference, 'component label primitive must exist')
        keys = [(10+i, 0, 0, 0) for i in range(len(states))]
        return self.backend(keys, states, edges, ports, [keys[i] for i in seeds], **kw)

    def test_internal_island_is_appended_without_a_terminal(self):
        r = self.query(edges=((1, 2), (2, 3)))
        self.assertTrue(r['complete'])
        self.assertEqual(r['labels'], [0, 1, 1, 1])
        self.assertEqual(r['members'], [(10, 0, 0, 0)])
        self.assertEqual(r['port_rows'], [((11, 0, 0, 0), 1), ((13, 0, 0, 0), 1)])

    def test_two_entries_duplicate_seeds_and_alternate_paths_append_once(self):
        r = self.query(((2, 1), (0, 2), (1, 0)), seeds=(1, 2, 1, 0))
        self.assertEqual(r['labels'], [0, 0, 0, 3])
        self.assertEqual(r['seed_groups'], [0, 0, 0, 0])
        self.assertEqual(r['claimed_groups'], 1)
        self.assertEqual(r['members'], [(10, 0, 0, 0), (11, 0, 0, 0), (12, 0, 0, 0)])

    def test_wrong_material_cannot_bridge_components(self):
        r = self.query(((0, 1), (1, 2)), states=(4, 3, 4, 4))
        self.assertEqual(r['labels'], [0, 0xffffffff, 2, 3])
        self.assertEqual(r['members'], [(10, 0, 0, 0)])
        self.assertEqual(r['port_rows'], [((13, 0, 0, 0), 3)])

    def test_shuffled_edges_keep_minimum_node_ids(self):
        for edges in (((3, 2), (1, 3), (0, 1)), ((1, 0), (3, 1), (2, 3))):
            self.assertEqual(self.query(edges)['labels'], [0, 0, 0, 0])

    def test_canonical_lsb_dfs_order_is_not_numeric_path_order(self):
        keys = [(8, 15, 0, 2), (8, 3, 0, 2), (8, 2, 0, 1), (9, 0, 0, 0)]
        r = self.backend(keys, [4]*4, [(0, 1), (1, 2)], (0, 1, 2), [keys[0]])
        self.assertTrue(r['complete'])
        self.assertEqual(r['members'], keys[:3])
        self.assertEqual(r['port_rows'], list(zip(keys[:3], [0, 0, 0])))

    def test_revisit_after_cache_eviction_keeps_visited_slice(self):
        r = self.query(((0, 1),), seeds=(0, 2), visited={0})
        self.assertEqual(r['members'], [(12, 0, 0, 0)])
        self.assertEqual(r['visited'], {0, 2})
        self.assertEqual(r['claimed_groups'], 1)

    def test_real_port_summary_miss_revisit_and_eviction_lifecycle(self):
        first = self.query(((0, 1),))
        self.assertEqual(first['visited'], {0})
        probe = self.probe_backend(first['port_rows'],
                                  [(11, 0, 0, 0), (12, 0, 0, 0), (13, 0, 0, 0)],
                                  first['visited'], node_count=4)
        self.assertEqual(probe['seed_groups'], [0, 0xffffffff, 0xffffffff])
        self.assertEqual(probe['visited'], {0})
        expanded = self.query(((0, 1),), seeds=(2, 3), visited=probe['visited'])
        self.assertEqual(expanded['members'], [(12, 0, 0, 0), (13, 0, 0, 0)])
        # Evict all port rows; the source-bound visited slice survives fine reconstruction.
        revisited = self.query(((0, 1),), seeds=(1, 2, 3), visited=expanded['visited'])
        self.assertEqual(revisited['members'], [])
        self.assertEqual(revisited['claimed_groups'], 0)

    def test_more_than_one_workgroup_width_of_duplicate_entries_claims_once(self):
        r = self.query(((0, 1),), seeds=(1,)*129)
        self.assertEqual(r['claimed_groups'], 1)
        self.assertEqual(r['members'], [(10, 0, 0, 0), (11, 0, 0, 0)])

    def test_capacity_or_identity_rejection_preserves_prior_selection(self):
        for kw in ({'member_capacity': 1}, {'port_capacity': 0},
                   {'source_identity': 5, 'request_source_identity': 6},
                   {'clip_active': True}, {'mode': 1}):
            r = self.query(((0, 1),), visited={3}, **kw)
            self.assertFalse(r['complete'], kw)
            self.assertEqual(r['members'], [])
            self.assertEqual(r['visited'], {3})

    def test_invalid_keys_edges_missing_seed_and_wrong_material_reject(self):
        for keys, states, edges, seeds in (
            ([(0, 0, 0, 0)]*2, [4, 4], [], [(0, 0, 0, 0)]),
            ([(0, 0, 0, 0)], [4], [(0, 1)], [(0, 0, 0, 0)]),
            ([(0, 0, 0, 0)], [4], [], [(99, 0, 0, 0)]),
            ([(0, 0, 0, 0)], [3], [], [(0, 0, 0, 0)]),
            ([(0, 4, 0, 1)], [4], [], [(0, 4, 0, 1)]),
        ):
            self.assertFalse(self.backend(keys, states, edges, [], seeds)['complete'])


class ProbeContract(unittest.TestCase):
    backend = staticmethod(lambda *a, **kw: probe_reference(*a, **kw))

    def setUp(self):
        self.assertTrue(callable(probe_reference), 'component cache probe is not implemented')

    def test_probe_only_suppresses_already_expanded_groups(self):
        self.assertIsNotNone(probe_reference)
        rows = [((8, 15, 0, 2), 0), ((8, 3, 0, 2), 0), ((8, 2, 0, 1), 2)]
        seeds = [rows[0][0], rows[1][0], rows[2][0], (99, 0, 0, 0)]
        r = self.backend(rows, seeds, {0}, node_count=3, range_begin=8, range_count=1)
        self.assertTrue(r['complete'])
        self.assertEqual(r['seed_groups'], [0, 0, 0xffffffff, 0xffffffff])
        self.assertEqual(r['needs_expansion'], [2, 3])
        self.assertEqual(r['visited'], {0})

    def test_probe_counts_expanded_new_groups_and_missing_rows(self):
        rows = [((8, 3, 0, 1), 0), ((8, 2, 0, 1), 1), ((8, 1, 0, 1), 2)]
        seeds = [row[0] for row in rows] + [(9, 0, 0, 0)]
        result = self.backend(rows, seeds, {0}, node_count=3, range_begin=8, range_count=1)
        self.assertTrue(result['complete'])
        self.assertEqual(result['seed_groups'], [0, 0xffffffff, 0xffffffff, 0xffffffff])
        self.assertEqual(result['needs_expansion'], [1, 2, 3])
        self.assertEqual(result.get('expanded_seed_rows'), 1)
        self.assertEqual(result.get('unvisited_seed_rows'), 2)
        self.assertEqual(result.get('missing_seed_rows'), 1)
        self.assertEqual(result['visited'], {0})
        if result.get('gpu_tested'):
            self.assertEqual(result['status'][6:8], (2, 1))

    def test_rejected_probe_preserves_outputs_and_clears_diagnostic_counts(self):
        rows = [((8, 3, 0, 1), 0), ((8, 2, 0, 1), 1)]
        result = self.backend(rows, [rows[0][0], rows[1][0]], {0}, node_count=2,
                              source_identity=1, request_source_identity=2)
        self.assertFalse(result['complete'])
        self.assertEqual(result['errors'], 2)
        self.assertEqual(result['seed_groups'], [])
        self.assertEqual(result['needs_expansion'], [])
        self.assertEqual(result['visited'], {0})
        self.assertEqual(result.get('expanded_seed_rows'), 0)
        self.assertEqual(result.get('unvisited_seed_rows'), 0)
        self.assertEqual(result.get('missing_seed_rows'), 0)
        if result.get('gpu_tested'):
            self.assertEqual(result['status'][6:8], (0, 0))

    def test_source_mismatch_clip_mode_bad_group_and_unsorted_cache_reject(self):
        rows = [((8, 3, 0, 1), 0), ((8, 2, 0, 1), 1)]
        for kw in ({'source_identity': 1, 'request_source_identity': 2}, {'mode': 1},
                   {'clip_active': True}, {'node_count': 1}, {'cache_source_identity': 9}):
            self.assertFalse(self.backend(rows, [rows[0][0]], set(), **kw)['complete'])
        self.assertFalse(self.backend(rows[::-1], [], set())['complete'])


def run_gpu_regressions(gl):
    kernel = ComponentLabelsGpu(gl)
    class GpuLabels(LabelsContract):
        backend = staticmethod(kernel.run)
        probe_backend = staticmethod(kernel.probe)
    class GpuProbe(ProbeContract):
        backend = staticmethod(kernel.probe)
    suite = unittest.TestSuite([unittest.defaultTestLoader.loadTestsFromTestCase(c)
                               for c in (GpuLabels, GpuProbe)])
    return unittest.TextTestRunner(verbosity=2).run(suite)


if __name__ == '__main__':
    unittest.main()
