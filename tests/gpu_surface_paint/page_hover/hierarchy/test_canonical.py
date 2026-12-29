import copy
import unittest

import reference as ref
from hierarchy.canonical import canonicalize


class CanonicalTests(unittest.TestCase):
    def test_recursive_uniform_folding_inside_mixed_root(self):
        original = ref.fixture([[[2, 2, 2, 2], 3, 2, 2], 2, 0])
        before = copy.deepcopy(original)
        result = canonicalize(original)
        expected = {(0, 0, 1): 2, (0, 1, 1): 3, (0, 2, 1): 2,
                    (0, 3, 1): 2, (1, 0, 0): 2, (2, 0, 0): 0}
        self.assertEqual({c['key']: c['state'] for c in ref.leaves(result)}, expected)
        self.assertEqual(original, before)

    def test_uniform_root_has_no_physical_subdivision_dependency(self):
        deep = ref.fixture([[[7, 7, 7, 7], 7, 7, 7], 0, 0])
        result = canonicalize(deep)
        self.assertEqual(result['roots'], ref.fixture([7, 0, 0])['roots'])
        self.assertEqual(result['pages'], [])

    def test_cycle_rejected(self):
        source = ref.fixture([[1, 2, 3, 4], 0, 0])
        source['pages'][0][:4] = source['roots'][0]
        with self.assertRaisesRegex(ValueError, 'cycle'):
            canonicalize(source)

    def test_incomplete_page_rejected(self):
        source = ref.fixture([[1, 2, 3, 4], 0, 0])
        source['pages'][0][17] = 3
        with self.assertRaisesRegex(ValueError, 'generation'):
            canonicalize(source)

    def test_budget_rejection_does_not_change_input(self):
        source = ref.fixture([[1, 2, 3, 4], 0, 0])
        before = copy.deepcopy(source)
        with self.assertRaisesRegex(ValueError, 'budget'):
            canonicalize(source, node_budget=2)
        self.assertEqual(before, source)
