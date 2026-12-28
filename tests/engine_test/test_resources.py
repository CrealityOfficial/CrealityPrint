"""Pure-data checks; no slicer, GPU, or process launch. Not a benchmark."""
import json
from pathlib import Path
import sys
import tempfile
import unittest

sys.dont_write_bytecode = True
import resources


def sample(t, cpu=None, gpu=None, memory=None, start=None, end=None):
    return dict(time=t, cpu_pct=cpu, gpu_pct=gpu, working_set_mib=memory,
                private_mib=memory, cpu_start=start, cpu_end=end,
                gpu_start=start, gpu_end=end)


class StatisticsTests(unittest.TestCase):
    def summary(self, samples):
        return resources.summarize("case", dict(stage="stage", start=10., end=20.,
                                               elapsed_ms=10000.), samples, 0., 30.)

    def test_zero_counts_missing_does_not(self):
        row = self.summary([sample(11, 0, memory=0, start=10, end=11),
                            sample(12, 20, memory=100, start=11, end=12), sample(13)])
        self.assertEqual(row["cpu_pct_n"], 2)
        self.assertEqual(row["cpu_pct_min"], 0)
        self.assertEqual(row["cpu_pct_max"], 20)
        self.assertEqual(row["cpu_pct_mean"], 10)
        self.assertEqual(row["working_set_mib_mean"], 50)
        self.assertIsNone(row["gpu_pct_mean"])

    def test_rate_intervals_must_be_fully_inside(self):
        row = self.summary([sample(10.1, 99, 99, 10, 9, 10.1),
                            sample(19.9, 99, 99, 30, 19, 20.1),
                            sample(15, 20, 40, 20, 14, 15)])
        self.assertEqual(row["cpu_pct_n"], 1)
        self.assertEqual(row["gpu_pct_mean"], 40)
        self.assertEqual(row["working_set_mib_n"], 3)

    def test_empty_and_nonfinite_samples(self):
        for samples in ([], [sample(15, memory=float("nan"))]):
            self.assertIsNone(self.summary(samples)["working_set_mib_mean"])

    def test_unequal_intervals_are_weighted_by_time(self):
        row = self.summary([sample(10, memory=0),
                            sample(11, 0, 0, 100, 10, 11),
                            sample(20, 100, 100, 100, 11, 20)])
        self.assertEqual(row['cpu_pct_mean'], 90)
        self.assertEqual(row['gpu_pct_mean'], 90)
        self.assertEqual(row['working_set_mib_mean'], 90)
        self.assertEqual(row['cpu_pct_weight_seconds'], 10)

    def test_missing_sample_does_not_fill_the_gap_or_become_zero(self):
        row = self.summary([sample(10, memory=100), sample(11), sample(19, memory=300)])
        self.assertEqual(row['working_set_mib_weight_seconds'], 2)
        self.assertEqual(row['working_set_mib_mean'], 200)
        self.assertEqual(row['working_set_mib_min'], 100)

    def test_loading_and_after_completion_samples_are_excluded(self):
        row = self.summary([sample(9, memory=9000), sample(10, memory=100),
                            sample(19, memory=100), sample(21, memory=9000)])
        self.assertEqual(row['working_set_mib_max'], 100)
        self.assertEqual(row['working_set_mib_mean'], 100)

    def test_anchor_identity_and_bounds(self):
        meta = dict(run_id="one", pid=7, start_clock=10., end_clock=20.)
        document = dict(schema=1, clock=resources.CLOCK, run_id="one", pid=7,
                        stages=[dict(stage="walls", start=11., end=15.)])
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "anchors.json"
            path.write_text(json.dumps(document), encoding="utf-8")
            self.assertEqual(resources.stages(path, meta)[0]["elapsed_ms"], 4000.)
            for field, value in (("clock", "unix"), ("run_id", "old"), ("pid", 8)):
                changed = dict(document, **{field: value})
                path.write_text(json.dumps(changed), encoding="utf-8")
                with self.assertRaises(ValueError):
                    resources.stages(path, meta)
            document["stages"][0]["end"] = 21.
            path.write_text(json.dumps(document), encoding="utf-8")
            with self.assertRaises(ValueError):
                resources.stages(path, meta)


if __name__ == "__main__":
    unittest.main()
