import unittest
from hierarchy.complete_group_layout import CompleteGroupCounts, layout, budget_assessment


class CompleteGroupLayoutTests(unittest.TestCase):
    def test_offsets_and_padding(self):
        r = layout(CompleteGroupCounts(10, 2, 3, 4, 5), 256)
        self.assertEqual((r.group_word_offset, r.member_word_offset, r.frontier_word_offset,
                          r.boundary_word_offset, r.total_words, r.raw_bytes, r.span_bytes),
                         (24, 32, 47, 67, 112, 448, 512))
        r = layout(CompleteGroupCounts(0, 0, 0, 0, 0), 256)
        self.assertEqual((r.total_words, r.raw_bytes, r.span_bytes), (24, 96, 256))

    def test_invalid_counts_and_alignment(self):
        for counts in (CompleteGroupCounts(32769, 0, 0, 0, 0), CompleteGroupCounts(1, 2, 1, 0, 0),
                       CompleteGroupCounts(1, 0, 1, 0, 0), CompleteGroupCounts(1, 0, 0, 1, 0),
                       CompleteGroupCounts(1, 1, 1, 1048577, 0), CompleteGroupCounts(-1, 0, 0, 0, 0)):
            with self.subTest(counts=counts), self.assertRaises(ValueError):
                layout(counts, 4)
        for alignment in (0, 3, -4):
            with self.assertRaises(ValueError):
                layout(CompleteGroupCounts(0, 0, 0, 0, 0), alignment)

    def test_overlap_and_fixed_bytes_count_toward_each_budget(self):
        block = layout(CompleteGroupCounts(1, 1, 1, 0, 0), 4)
        a = budget_assessment(18575080, 16 * 1024 * 1024 + block.span_bytes, 100, 200, 32 * 1024 * 1024)
        self.assertEqual(a.total_bytes, 18575080 + 100 + 200 + 16 * 1024 * 1024 + 132)
        self.assertFalse(a.fits)
        for mib in (64, 128):
            self.assertTrue(budget_assessment(18575080, 16 * 1024 * 1024 + block.span_bytes, 100, 200, mib * 1024 * 1024).fits)
        self.assertFalse(budget_assessment(32 * 1024 * 1024, block.span_bytes, 0, 0, 32 * 1024 * 1024).fits)

    def test_overflow(self):
        block = layout(CompleteGroupCounts(0, 0, 0, 0, 0), 4)
        with self.assertRaises(OverflowError):
            layout(CompleteGroupCounts(0, 0, 0, 0, 0), 1 << 64)
        with self.assertRaises(OverflowError):
            budget_assessment((1 << 64) - 1, 1, 0, 0, 32 * 1024 * 1024)
        with self.assertRaises(ValueError):
            budget_assessment(-1, 0, 0, 0, 32 * 1024 * 1024)

