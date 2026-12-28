"""Small physical-contact regressions; actual GPU execution is caller-owned."""
import unittest
from pathlib import Path

import reference as ref

MODULE = Path(__file__).with_name('component_contacts.py')


class ContactModuleExists(unittest.TestCase):
    def test_physical_contact_module_is_available(self):
        self.assertTrue(MODULE.exists(), 'physical-contact shader assembler is missing')

    def test_geometry_and_source_helpers_are_exact_production_function_text(self):
        from hierarchy.component_contacts import HELPERS, function_text, shader_source
        source = MODULE.with_name('block_source.cs').read_text()
        shader = shader_source()
        for helper in HELPERS:
            self.assertIn(function_text(source, helper), shader)
        self.assertNotIn('// SHARED_BLOCK_SOURCE_HELPERS', shader)


class ContactContract(unittest.TestCase):
    @staticmethod
    def backend(*args, **kwargs):
        from hierarchy.component_contacts_gpu import reference
        return reference(*args, **kwargs)

    def query(self, trees, selected=((0, 0, 0, 0),), **kwargs):
        fixture = ref.fixture(trees)
        fixture['topology'] = [[peer, flags] if peer < len(trees) else [ref.INVALID, 0]
                               for peer, flags in fixture['topology']]
        return self.backend(fixture, selected, **kwargs)

    def expect(self, result, frontier=(), boundary=()):
        self.assertTrue(result['complete'], result)
        self.assertEqual(result['errors'], 0)
        self.assertEqual(sorted(result['frontier']), sorted(frontier))
        self.assertEqual(sorted(result['boundary']), sorted(boundary))

    def rejected(self, result, error):
        self.assertFalse(result['complete'])
        self.assertEqual(result['errors'], error)
        self.assertEqual(result['frontier'], [])
        self.assertEqual(result['boundary'], [])

    def test_open_mesh_edges_emit_nothing(self):
        self.expect(self.query([4]))

    def test_same_material_across_block_seam_is_frontier_not_outline(self):
        self.expect(self.query([4, 4]), frontier=[(1, 0, 0, 0)])

    def test_internal_same_material_selected_sides_emit_nothing(self):
        self.expect(self.query([4, 4], selected=((0, 0, 0, 0), (1, 0, 0, 0)), count=2))

    def test_other_material_preserves_selected_root_and_cell_edge(self):
        self.expect(self.query([4, 5]), boundary=[(0, 0, 0, 0, 1, 0, 1 << 31, 1)])

    def test_reversed_source_edge_coarse_fine_exact_half_intervals(self):
        # Root 0 edge 1 maps reversed onto root 1 edge 0.
        self.expect(self.query([4, [5, 4, 4, 4]]),
                    frontier=[(1, 1, 0, 1)],
                    boundary=[(0, 0, 0, 0, 1, 1 << 30, 1 << 31, 1)])

    def test_forward_source_edge_has_opposite_half_to_reversed_edge(self):
        fixture = ref.fixture([4, [5, 4, 4, 4]])
        fixture['indices'][1] = (1, 2, 3)
        fixture['topology'][1], fixture['topology'][3] = [1, 0], [0, 1]
        self.expect(self.backend(fixture, ((0, 0, 0, 0),)),
                    frontier=[(1, 1, 0, 1)],
                    boundary=[(0, 0, 0, 0, 1, 0, 1 << 30, 1)])

    def test_rotated_child_internal_material_contacts(self):
        self.expect(self.query([[5, 4, 4, 4]], selected=((0, 3, 0, 1), (0, 2, 0, 1), (0, 1, 0, 1))),
                    boundary=[(0, 3, 0, 1, 2, 0, 1 << 31, 0)])

    def test_fine_selected_edge_parameters_are_cell_relative(self):
        self.expect(self.query([[4, 4, 5, 4], 5], selected=((0, 1, 0, 1),)),
                    boundary=[(0, 1, 0, 1, 1, 0, 1 << 31, 1)])

    def test_coincident_unlinked_surface_does_not_gain_contact(self):
        fixture = ref.fixture([4, 5, 5])
        fixture['indices'][2] = fixture['indices'][0]
        self.expect(self.backend(fixture, ((0, 0, 0, 0),)),
                    boundary=[(0, 0, 0, 0, 1, 0, 1 << 31, 1)])

    def test_coincident_independent_boundaries_keep_both_surface_identities(self):
        fixture = ref.fixture([4, 5, 4, 5])
        fixture['vertices'].extend(fixture['vertices'][:4])
        fixture['indices'][2] = (7, 8, 9)
        fixture['indices'].append((9, 8, 10))
        fixture['topology'].extend([[ref.INVALID, 0] for _ in range(3)])
        fixture['topology'][7], fixture['topology'][9] = [3, 4], [2, 5]
        self.expect(self.backend(fixture, ((0, 0, 0, 0), (2, 0, 0, 0)), count=4),
                    boundary=[(0, 0, 0, 0, 1, 0, 1 << 31, 1),
                              (2, 0, 0, 0, 1, 0, 1 << 31, 3)])

    def test_already_claimed_group_emits_nothing(self):
        self.expect(self.query([4, 5], selected=()))

    def test_other_material_nodes_use_unlabeled_parent_sentinel(self):
        self.expect(self.query([4, 5], count=2),
                    boundary=[(0, 0, 0, 0, 1, 0, 1 << 31, 1)])

    def test_missing_mixed_source_fails_closed(self):
        self.rejected(self.query([4, 5], missing_source=1), 0x10000)

    def test_frontier_overflow_suppresses_all_output(self):
        self.rejected(self.query([4, 4], frontier_capacity=0), 0x80000)

    def test_boundary_overflow_suppresses_all_output(self):
        self.rejected(self.query([4, 5], boundary_capacity=0), 0x80000)

    def test_work_cap_rejects(self):
        self.rejected(self.query([4, 5], work_capacity=0), 0x20000)

    def test_active_clip_is_explicitly_unsupported(self):
        self.rejected(self.query([4, 5], clip_active=True), 0x100000)

    def test_invalid_target_edge_is_not_an_open_edge(self):
        fixture = ref.fixture([4, 5])
        fixture['topology'][1][1] = 3
        self.rejected(self.backend(fixture, ((0, 0, 0, 0),)), 0x40000)


def run_gpu_regressions(gl):
    """No context creation here: root schedules actual GPU tests serially."""
    from hierarchy.component_contacts_gpu import ComponentContactsGpu
    kernel = ComponentContactsGpu(gl)
    class GpuContract(ContactContract):
        backend = staticmethod(kernel.run)
    return unittest.TextTestRunner(verbosity=2).run(
        unittest.defaultTestLoader.loadTestsFromTestCase(GpuContract))


if __name__ == '__main__':
    unittest.main()
