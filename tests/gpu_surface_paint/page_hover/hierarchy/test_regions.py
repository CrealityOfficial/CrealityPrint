import unittest
import random

import reference as ref
from hierarchy.canonical import canonicalize
from hierarchy.oracle import oracle
from hierarchy.regions import RegionIndex, MergeTree


def fan():
    # Adjacent angles 45,45,60 degrees: at 50 degrees the third edge is
    # blocked, but both its faces are still selected by the path via face 0.
    f = ref.fixture([2, 2, 2])
    f['vertices'] = [(0, 0, 0), (2, 0, 0), (0, 2, 0), (-2, -2, 2)]
    f['indices'] = [(0, 1, 2), (0, 2, 3), (0, 3, 1)]
    f['topology'] = [[2, 6], [ref.INVALID, 0], [1, 4],
                     [0, 6], [ref.INVALID, 0], [2, 4],
                     [1, 6], [ref.INVALID, 0], [0, 4]]
    return f


class OracleTests(unittest.TestCase):
    def test_oracle_obeys_missing_directed_source_link(self):
        f = ref.fixture([2, 2, 0])
        f['topology'][1] = [ref.INVALID, 0]
        selected, _ = oracle(f, (0, 0, 0))
        self.assertEqual(selected, {(0, 0, 0)})

    def test_clipped_seed_can_reach_unclipped_neighbor(self):
        f = ref.fixture([2, 2, 0])
        selected, boundary = oracle(f, (0, 0, 0), -1, (-1, -1, 0, 1))
        self.assertEqual(selected, {(0, 0, 0), (1, 0, 0)})
        self.assertEqual(boundary, [])

    def test_angle_rejected_edge_is_not_contour_when_alternate_path_exists(self):
        f = fan()
        selected, boundary = oracle(f, (0, 0, 0), 50)
        self.assertEqual(selected, {(0, 0, 0), (1, 0, 0), (2, 0, 0)})
        self.assertEqual(boundary, [])

    def test_canonical_clipping_does_not_follow_physical_subdivision(self):
        coarse = ref.fixture([2, 2, 0])
        physical = ref.fixture([[2, 2, 2, 2], 2, 0])
        self.assertEqual(oracle(canonicalize(physical), (1, 0, 0), -1, (1, 0, 0, -1.5)),
                         oracle(coarse, (1, 0, 0), -1, (1, 0, 0, -1.5)))


class RegionTests(unittest.TestCase):
    def test_reject_asymmetric_or_missing_source_topology(self):
        for changes in ({1: [ref.INVALID, 0]}, {1: [ref.INVALID, 0], 3: [ref.INVALID, 0]},
                        {1: [1, 5]}, {1: [1, 0]}):
            fixture = ref.fixture([2, 2, 0])
            for edge, value in changes.items():
                fixture['topology'][edge] = value
            with self.assertRaisesRegex(ValueError, 'topology'):
                RegionIndex(fixture)

    def test_serialized_tree_counts_16_byte_node_records(self):
        tree = MergeTree(3, [(0, 1, .9), (1, 2, .5)])
        self.assertEqual(tree.serialized_bytes(), 5*16 + 5*4*len(tree.jumps))

    def test_consumes_production_float_edge_predicate(self):
        f = ref.fixture([0, 0])
        f['vertices'] = [(0, 0, 0), (2, 0, 0), (0, 2, 0), (0, -31814, 31823)]
        f['indices'] = [(0, 1, 2), (1, 0, 3)]
        f['topology'] = [[1, 4], [ref.INVALID, 0], [ref.INVALID, 0],
                         [0, 4], [ref.INVALID, 0], [ref.INVALID, 0]]
        f['edge_weights'] = [(0, 1, .7070068120956421)]
        result = RegionIndex(f).query((0, 0, 0), 45, threshold=.7070067657322372)
        self.assertEqual(result.selected, {(0, 0, 0), (1, 0, 0)})

    def test_production_open_mesh_has_no_fill_contour_at_missing_neighbor(self):
        # TriangleSelector::append_touching_edges returns for neighbor == -1.
        result = RegionIndex(ref.fixture([2, 2, 0])).query((0, 0, 0))
        self.assertEqual(result.selected, {(0, 0, 0), (1, 0, 0)})
        self.assertEqual(result.boundary, [])

    def compare(self, f, seed, angle, clip=None, block=1):
        expected = oracle(f, seed, angle, clip)
        result = RegionIndex(f, block_roots=block).query(seed, angle, clip)
        self.assertEqual((result.selected, result.boundary), expected)

    def test_angle_reversals_and_alternate_path(self):
        index = RegionIndex(fan(), block_roots=1)
        for angle, count in [(50, 3), (0, 1), (90, 3), (30, 1), (-1, 3)]:
            result = index.query((0, 0, 0), angle)
            self.assertEqual(len(result.selected), count)
            self.assertEqual((result.selected, result.boundary), oracle(fan(), (0, 0, 0), angle))

    def test_same_root_islands_not_merged_by_material(self):
        f = ref.fixture([[2, 2, 2, 0], 0, 0])
        result = RegionIndex(f).query((0, 0, 1))
        self.assertEqual(result.selected, {(0, 0, 1)})

    def test_cut_internal_bridge_and_seed_exception(self):
        f = ref.fixture([[2, 2, 3, 2], 2, 0])
        for clip in [(1, 0, 0, -1.5), (-1, -1, 0, 1), (0, 1, 0, -.5), None]:
            for cell in ref.leaves(f):
                self.compare(f, cell['key'], 45, clip, block=64)

    def test_disconnected_coincident_geometry_is_not_adjacency(self):
        f = ref.fixture([2, 2, 2])
        f['vertices'][4:] = f['vertices'][:3]
        self.compare(f, (2, 0, 0), -1)

    def test_randomized_partitions_thresholds_and_clips(self):
        rng = random.Random(713)
        for case in range(20):
            def tree(depth):
                return rng.randrange(3) if depth == 0 or rng.random() < .4 else [tree(depth-1) for _ in range(4)]
            f = canonicalize(ref.fixture([tree(2), tree(2), tree(1)], fold=True))
            cells = ref.leaves(f)
            for block in (1, 2, 8):
                index = RegionIndex(f, block_roots=block)
                for angle in (-1, 0, 30, 54.7356, 60, 90):
                    seed = rng.choice(cells)['key']
                    clip = rng.choice([None, (1, 0, 0, -1.5), (0, 1, 0, -.5)])
                    result = index.query(seed, angle, clip)
                    self.assertEqual((result.selected, result.boundary), oracle(f, seed, angle, clip),
                                     (case, block, angle, seed, clip))

    def test_budget_fails_before_index_publication(self):
        with self.assertRaisesRegex(ValueError, 'budget'):
            RegionIndex(ref.fixture([[1, 2, 3, 4], 0, 0]), budget=16)
