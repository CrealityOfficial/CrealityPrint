"""V3 complete-group packing contracts, with caller-owned GPU execution."""
from pathlib import Path
import struct
import unittest
import reference as ref

D = 1 << 31


class PackContract(unittest.TestCase):
    @staticmethod
    def backend(*args, **kwargs):
        from hierarchy.complete_group_pack_gpu import reference
        return reference(*args, **kwargs)

    def setUp(self):
        self.assertTrue(Path(__file__).with_name('complete_group_pack_gpu.py').exists(),
                        'complete-group packer is not implemented')

    def query(self, trees, **kwargs):
        fixture = ref.fixture(trees)
        fixture['topology'] = [[p, f] if p < len(trees) else [ref.INVALID, 0]
                               for p, f in fixture['topology']]
        return self.backend(fixture, **kwargs)

    def test_v3_header_and_full_coarse_fine_reversed_records(self):
        r = self.query([4, [5, 4, 4, 4]], source_identity=71, request_source_identity=71)
        self.assertTrue(r['complete'], r)
        self.assertEqual(r['header'], (3, 0, 1, 1, 1, 1, 1, 1, 4, 0, 71, 0,
                                        24, 28, 33, 38, 47, 1, 0, 24, 0, 0, 0, 0))
        self.assertEqual(r['groups'], [(0, 1, 1, 1)])
        self.assertEqual(r['members'], [(0, 0, 0, 0, 0)])
        self.assertEqual(r['frontiers'], [(1, 1, 0, 1, 0)])
        self.assertEqual(r['boundaries'], [(0, 0, 0, 0, 1, D//2, D, 1, 0)])
        self.assertEqual(len(r['blob']), 188)

    def test_unreached_material_islands_both_packed_in_canonical_order(self):
        r = self.query([[4, 5, 4, 5]])
        self.assertTrue(r['complete'], r)
        self.assertEqual(r['groups'], [(1, 1, 0, 1), (3, 1, 0, 1)])
        self.assertEqual(r['members'], [(0, 2, 0, 1, 1), (0, 0, 0, 1, 3)])
        self.assertEqual(sorted(r['boundaries']),
                         [(0, 0, 0, 1, 1, 0, D, 0, 3), (0, 2, 0, 1, 2, 0, D, 0, 1)])

    def test_members_follow_lsb_dfs_instead_of_numeric_path_order(self):
        r = self.query([[4, [4, 5, 4, 4], 5, 4]])
        self.assertTrue(r['complete'], r)
        self.assertEqual([row[:4] for row in r['members']],
                         [(0, 3, 0, 1), (0, 13, 0, 2), (0, 9, 0, 2),
                          (0, 1, 0, 2), (0, 0, 0, 1)])

    def test_depth31_preserves_high_path_word_and_exact_interval(self):
        tree = 4
        for _ in range(31):
            tree = [5, tree, 5, 5]
        r = self.query([tree])
        self.assertTrue(r['complete'], r)
        self.assertEqual(r['header'][3:8], (94, 1, 1, 0, 1))
        self.assertEqual(r['members'], [(0, 0x55555555, 0x15555555, 31, 62)])
        self.assertEqual(r['boundaries'], [(0, 0x55555555, 0x15555555, 31, 2, 0, D, 0, 62)])

    def test_empty_material_block_is_valid_header_only(self):
        r = self.query([5])
        self.assertTrue(r['complete'], r)
        self.assertEqual(r['header'][3:8], (1, 0, 0, 0, 0))
        self.assertEqual(r['header'][12:17], (24, 24, 24, 24, 24))
        self.assertEqual(len(r['blob']), 96)

    def test_every_physical_frontier_and_forward_edge_interval_is_kept(self):
        r = self.query([4, [4, 4, 5, 4]])
        self.assertTrue(r['complete'], r)
        self.assertEqual(sorted(r['frontiers']), [(1, 0, 0, 1, 0), (1, 1, 0, 1, 0)])
        fixture = ref.fixture([4, [5, 4, 4, 4]])
        fixture['indices'][1] = (1, 2, 3)
        fixture['topology'][1], fixture['topology'][3] = [1, 0], [0, 1]
        r = self.backend(fixture)
        self.assertTrue(r['complete'], r)
        self.assertEqual(r['boundaries'], [(0, 0, 0, 0, 1, 0, D//2, 1, 0)])

    def test_finalize_rejects_per_group_count_mismatch_after_emission(self):
        r = self.query([4, 4], tamper_phase1=True)
        self.assertFalse(r['complete'])
        self.assertEqual(r['errors'], 0x200000)
        self.assertEqual(r['frontiers'], [])
        if r.get('gpu_tested'):
            self.assertEqual(r['phase_complete'], [0, 0, 0])

    def test_stale_capacity_truncated_and_source_changes_retain_prior_result(self):
        # A complete, valid older open-root V3 slice, constructed independently.
        retained = struct.pack('<33I', 3, 0, 1, 1, 1, 1, 0, 0, 4, 0, 7, 0,
            24, 28, 33, 33, 33, 1, 0, 24, 0, 0, 0, 0,
            0, 1, 0, 0, 0, 0, 0, 0, 0)
        for kwargs in ({'request_source_identity': 1}, {'output_words': 32},
                       {'output_words': 18}, {'source_changed': True},
                       {'census_mismatch': True}, {'work_capacity': 0}):
            with self.subTest(kwargs=kwargs):
                r = self.query([4, 5], retained=retained, **kwargs)
                self.assertFalse(r['complete'])
                self.assertNotEqual(r['errors'], 0)
                self.assertEqual(r['retained'], retained)
                self.assertEqual(r['groups'], [])
                self.assertEqual(r['members'], [])
                self.assertEqual(r['frontiers'], [])
                self.assertEqual(r['boundaries'], [])


class SharedHelpers(unittest.TestCase):
    def test_pack_reuses_exact_physical_contacts_and_source_helpers(self):
        path = Path(__file__).with_name('complete_group_pack.py')
        self.assertTrue(path.exists(), 'complete-group pack shader assembler missing')
        from hierarchy.complete_group_pack import shader_source
        from hierarchy.component_contacts import HELPERS, function_text
        shader = shader_source()
        for file, names in (('block_source.cs', HELPERS),
                            ('component_contacts.cs', ('checked_token', 'resolve', 'valid_key',
                                                       'source_cell', 'physical_contacts'))):
            source = path.with_name(file).read_text()
            for name in names:
                self.assertIn(function_text(source, name), shader)


def _late_validation_case(kernel):
    class LateValidation(unittest.TestCase):
        def test_phase2_late_workgroup_cannot_reject_published_cache(self):
            result = kernel.run(ref.fixture([4, 5]), late_validation_probe=True)
            self.assertFalse(result['late_validation_timeout'],
                             'inconclusive: bounded observer did not see publication')
            self.assertTrue(result['late_validation_observed'],
                            'inconclusive: late-validator schedule was not exercised')
            self.assertTrue(result['complete'], result)
            self.assertEqual(result['errors'], 0)
    return LateValidation


def run_phase2_late_validation_regression(gl):
    from hierarchy.complete_group_pack_gpu import CompleteGroupPackGpu
    case = _late_validation_case(CompleteGroupPackGpu(gl))
    return unittest.TextTestRunner(verbosity=2).run(
        unittest.defaultTestLoader.loadTestsFromTestCase(case))


def run_gpu_regressions(gl):
    from hierarchy.complete_group_pack_gpu import CompleteGroupPackGpu
    kernel = CompleteGroupPackGpu(gl)
    class GpuContract(PackContract):
        backend = staticmethod(kernel.run)
    return unittest.TextTestRunner(verbosity=2).run(unittest.TestSuite([
        unittest.defaultTestLoader.loadTestsFromTestCase(GpuContract),
        unittest.defaultTestLoader.loadTestsFromTestCase(_late_validation_case(kernel))]))


if __name__ == '__main__':
    unittest.main()
