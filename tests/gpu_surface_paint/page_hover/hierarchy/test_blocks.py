import math
import random
import unittest

import reference as ref
from hierarchy.canonical import canonicalize
from hierarchy.oracle import oracle
from hierarchy.test_regions import fan
from hierarchy import blocks


class BlockCompression(unittest.TestCase):
    def compare(self, fixture, partitions, clips=(None,)):
        for clip in clips:
            summaries = [blocks.build_block(fixture, roots, clip, 1 << 20) for roots in partitions]
            for cell in ref.leaves(fixture):
                for angle in (-1, 0, 30, 45, 50, 60, 90):
                    threshold = -1 if angle < 0 else math.cos(math.radians(angle))-1e-4
                    actual = blocks.query(summaries, fixture, cell['key'], threshold, clip)
                    self.assertEqual(actual, oracle(fixture, cell['key'], angle, clip))

    def test_all_thresholds_and_alternate_path_not_boundary(self):
        self.compare(fan(), [(0,), (1, 2)])
        self.compare(fan(), [(0, 1, 2)])

    def test_internal_island_has_no_terminal(self):
        fixture = ref.fixture([[2, 2, 2, 0], 0, 0])
        summary = blocks.build_block(fixture, (0, 1, 2), None, 1024)
        self.assertEqual(summary['terminals'], [])
        self.assertEqual(summary['links'], [])
        self.assertEqual(blocks.query([summary], fixture, (0, 0, 1), -1, None)[0], {(0, 0, 1)})

    def test_clip_cuts_hidden_bridge_and_clipped_seed_exception(self):
        fixture = ref.fixture([[2, 2, 3, 2], 2, 0])
        self.compare(fixture, [(0,), (1, 2)],
                     ((1, 0, 0, -1.5), (-1, -1, 0, 1), (0, 1, 0, -.5), None))

    def test_coarse_fine_cross_block_randomized(self):
        rng = random.Random(417)
        for _ in range(8):
            roots = [[rng.choice((0, 2, [2, 0, 2, 2])) for _ in range(4)], 2, 0]
            fixture = canonicalize(ref.fixture(roots))
            self.compare(fixture, [(0, 2), (1,)], (None, (1, 0, 0, -1.25)))

    def test_missing_terminal_never_complete(self):
        fixture = fan()
        summaries = [blocks.build_block(fixture, (i,), None, 1024) for i in range(3)]
        summaries[1]['terminals'].clear()
        with self.assertRaisesRegex(ValueError, 'terminal'):
            blocks.query(summaries, fixture, (0, 0, 0), -1, None)

    def test_budget_rejection_and_stale_clip(self):
        fixture = fan()
        summary = blocks.build_block(fixture, (0,), None, 1024)
        with self.assertRaisesRegex(ValueError, 'budget'):
            blocks.build_block(fixture, (0,), None, summary['bytes']-1)
        with self.assertRaisesRegex(ValueError, 'clip'):
            blocks.expand_block(summary, fixture, ((0, 0, 0),), -1, (0, 1, 0, 0))

    def test_path_suppression_preserves_every_edge_threshold(self):
        # Literal graph exercises terminal tree suppression independently of geometry.
        edges = [(0, 1, .9), (1, 2, .6), (2, 3, .8), (1, 4, .7), (4, 5, .4)]
        kept, links = blocks.compress_forest(6, edges, {0, 3, 5})
        self.assertEqual(set(kept), {0, 1, 3, 5})
        self.assertEqual(set(links), {(0, 1, .9), (1, 3, .6), (1, 5, .4)})
        for threshold in sorted({v for _, _, w in edges for v in (w, math.nextafter(w, -math.inf), math.nextafter(w, math.inf))}):
            for seed in (0, 3, 5):
                def walk(es):
                    chosen, todo = {seed}, [seed]
                    while todo:
                        i = todo.pop()
                        for a, b, w in es:
                            j = b if a == i else a if b == i else None
                            if j is not None and j not in chosen and w >= threshold:
                                chosen.add(j); todo.append(j)
                    return chosen & {0, 3, 5}
                self.assertEqual(walk(links), walk(edges))
