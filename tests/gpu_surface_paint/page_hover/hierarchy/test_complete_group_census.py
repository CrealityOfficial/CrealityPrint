"""Complete-block census contracts; GPU context and execution belong to caller."""
from pathlib import Path
import unittest
import reference as ref


class CensusContract(unittest.TestCase):
    @staticmethod
    def backend(*args, **kwargs):
        from hierarchy.complete_group_census_gpu import reference
        return reference(*args, **kwargs)

    def setUp(self):
        self.assertTrue(Path(__file__).with_name('complete_group_census_gpu.py').exists(),
                        'complete-group census is not implemented')

    def query(self, trees, **kwargs):
        fixture = ref.fixture(trees)
        fixture['topology'] = [[p, f] if p < len(trees) else [ref.INVALID, 0]
                               for p, f in fixture['topology']]
        return self.backend(fixture, **kwargs)

    def expect(self, result, counts, groups):
        self.assertTrue(result['complete'], result)
        self.assertEqual(result['header'][:6], counts)
        self.assertEqual(result['groups'], groups)

    def test_unreached_islands_count_without_any_selected_seed(self):
        for selected in ((), ((0, 0, 0, 1),)):
            self.expect(self.query([[4, 5, 4, 5]], selected=selected),
                        (2, 0, 0, 2, 2, 0), {1: (1, 0, 1, 0), 3: (1, 0, 1, 0)})

    def test_open_root_and_nonmaterial_nodes(self):
        self.expect(self.query([4]), (1, 0, 0, 0, 1, 0), {0: (1, 0, 0, 0)})
        self.expect(self.query([5]), (0, 0, 0, 0, 0, 0), {})

    def test_external_material_frontier_and_terminal(self):
        self.expect(self.query([4, 4]), (1, 0, 1, 0, 1, 1), {0: (1, 1, 0, 1)})

    def test_internal_groups_merge_and_have_no_frontier(self):
        self.expect(self.query([4, 4], count=2), (2, 0, 0, 0, 1, 0), {0: (2, 0, 0, 0)})

    def test_coarse_fine_reversed_edge_counts_physical_multiplicity(self):
        self.expect(self.query([4, [5, 4, 4, 4]]),
                    (1, 0, 1, 1, 1, 1), {0: (1, 1, 1, 1)})
        self.expect(self.query([4, [4, 4, 5, 4]]),
                    (1, 0, 2, 0, 1, 1), {0: (1, 2, 0, 1)})

    def test_fine_cells_keep_each_contact_in_complete_group(self):
        self.expect(self.query([[5, 4, 4, 4], 5]),
                    (3, 0, 0, 3, 1, 2), {0: (3, 0, 3, 2)})

    def test_missing_source_work_output_and_request_errors_fail_closed(self):
        for kwargs, error in (({'missing_source': 1}, 0x10000),
                              ({'work_capacity': 0}, 0x20000),
                              ({'frontier_capacity': 0}, 0x80000),
                              ({'frontier_capacity': (1 << 20)+1}, 0x80000),
                              ({'output_words': 32}, 0x80000),
                              ({'clip_active': True}, 0x100000),
                              ({'request_mode': 1}, 0x100000),
                              ({'source_identity': 1, 'request_source_identity': 2}, 0x10000)):
            with self.subTest(kwargs=kwargs):
                result = self.query([4, 4], **kwargs)
                self.assertFalse(result['complete'])
                self.assertEqual(result['errors'], error)
                self.assertEqual(result['groups'], {})
        result = self.query([4, 5], boundary_capacity=0)
        self.assertFalse(result['complete'])
        self.assertEqual(result['errors'], 0x80000)


class SharedHelpers(unittest.TestCase):
    def test_exact_production_geometry_and_physical_contact_traversal(self):
        path = Path(__file__).with_name('complete_group_census.py')
        self.assertTrue(path.exists(), 'complete census assembler missing')
        from hierarchy.complete_group_census import shader_source
        from hierarchy.component_contacts import HELPERS, function_text
        shader = shader_source()
        for file, names in (('block_source.cs', HELPERS),
                            ('component_contacts.cs', ('checked_token', 'resolve', 'valid_key',
                                                       'source_cell', 'physical_contacts'))):
            source = path.with_name(file).read_text()
            for name in names:
                self.assertIn(function_text(source, name), shader)


def run_gpu_regressions(gl):
    from hierarchy.complete_group_census_gpu import CompleteGroupCensusGpu
    kernel = CompleteGroupCensusGpu(gl)
    class GpuContract(CensusContract):
        backend = staticmethod(kernel.run)
    return unittest.TextTestRunner(verbosity=2).run(
        unittest.defaultTestLoader.loadTestsFromTestCase(GpuContract))


if __name__ == '__main__':
    unittest.main()
