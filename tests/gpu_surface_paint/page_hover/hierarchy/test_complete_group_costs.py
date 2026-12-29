"""Measurement contracts; native production runs establish actual stage costs."""
import copy
import unittest

from hierarchy import run_native_component as driver


STAGES = ('pre_run', 'cold_prepare', 'fine', 'labels', 'census', 'cache_pack',
          'replay_prepare', 'replay_execute_wait', 'replay_readback', 'frontier',
          'pending_grouping', 'request_checks', 'final_validation')


def measured_component():
    stages = {name: 0.0 for name in STAGES}
    stages.update(pre_run=10.0, cold_prepare=20.0, fine=30.0, replay_execute_wait=40.0)
    return dict(stat_readback_mode='per_task', query_wall_ms=120.0, preparation_wall_ms=10.0, cache_replays=2, canonical_dispatches=11,
        cost_profile=dict(schema='gpu_fill_complete_group_cost_v1', stage_wall_ms=stages,
            unattributed_wall_ms=20.0, gpu_timing_scope='canonical_only', fine_nodes=256,
            fine_edges=128, stat_read_calls=2, stat_read_bytes=40,
            api=dict(dispatch_calls=9, dispatch_wall_ms=3.0, wait_calls=4, wait_wall_ms=6.0,
                     read_calls=5, read_bytes=128, read_wall_ms=1.0),
            canonical=dict(started=True, complete=True, rounds=11, gpu_interval_ms=12.0,
                upload_wall_ms=1.0, submit_wall_ms=1.0, fence_api_wall_ms=2.0,
                fence_elapsed_ms=13.0, readback_wall_ms=1.0, completed_probe_wall_ms=15.0)))


class CompleteGroupCostContract(unittest.TestCase):
    def setUp(self):
        self.assertTrue(callable(getattr(driver, 'validate_cost_profile', None)),
                        'complete-group stage-cost validator is missing')

    def test_valid_nested_values_are_not_added_to_exclusive_wall(self):
        driver.validate_cost_profile(measured_component())

    def test_task_mask_accepts_zero_actual_statistics_reads(self):
        component = measured_component()
        component['stat_readback_mode'] = 'task_mask'
        component['cost_profile'].update(stat_read_calls=0, stat_read_bytes=0)
        driver.validate_cost_profile(component)

    def test_mode_and_actual_statistics_counter_equations_are_required(self):
        for mode, calls, size in ((None, 2, 40), ('unknown', 2, 40), (True, 2, 40),
                                  ('per_task', 0, 0), ('per_task', 2, 39),
                                  ('task_mask', 1, 20), ('task_mask', 0, 20)):
            component = measured_component()
            if mode is None: del component['stat_readback_mode']
            else: component['stat_readback_mode'] = mode
            component['cost_profile'].update(stat_read_calls=calls, stat_read_bytes=size)
            with self.subTest(mode=mode, calls=calls, size=size), self.assertRaises(RuntimeError):
                driver.validate_cost_profile(component)

    def test_rejects_missing_nonfinite_negative_or_overlapping_stages(self):
        base = measured_component()
        cases = []
        missing = copy.deepcopy(base); del missing['cost_profile']['stage_wall_ms']['census']; cases.append(missing)
        for value in (float('nan'), float('inf'), -1.0, True):
            bad = copy.deepcopy(base); bad['cost_profile']['stage_wall_ms']['census'] = value; cases.append(bad)
        overlap = copy.deepcopy(base); overlap['cost_profile']['stage_wall_ms']['fine'] += 1; cases.append(overlap)
        for case in cases:
            with self.subTest(case=case), self.assertRaises(RuntimeError):
                driver.validate_cost_profile(case)

    def test_rejects_missing_or_inconsistent_nested_counters(self):
        for field, value in (('read_calls', True), ('read_bytes', 39), ('read_wall_ms', -1),
                             ('wait_calls', 1.5)):
            bad = measured_component(); bad['cost_profile']['api'][field] = value
            with self.subTest(field=field), self.assertRaises(RuntimeError):
                driver.validate_cost_profile(bad)
        bad = measured_component(); bad['cost_profile']['stat_read_calls'] = 3
        with self.assertRaises(RuntimeError): driver.validate_cost_profile(bad)
        bad = measured_component(); del bad['cost_profile']['api']['dispatch_calls']
        with self.assertRaises(RuntimeError): driver.validate_cost_profile(bad)

    def test_incomplete_canonical_wall_is_null_and_completion_is_not_invented(self):
        component = measured_component()
        component['cost_profile']['canonical'].update(complete=False, completed_probe_wall_ms=None)
        driver.validate_cost_profile(component)
        missing = copy.deepcopy(component)
        del missing['cost_profile']['canonical']['completed_probe_wall_ms']
        with self.assertRaises(RuntimeError): driver.validate_cost_profile(missing)
        for patch in (dict(completed_probe_wall_ms=0.0), dict(complete=True),
                      dict(started=False), dict(rounds=True)):
            bad = copy.deepcopy(component); bad['cost_profile']['canonical'].update(patch)
            with self.subTest(patch=patch), self.assertRaises(RuntimeError):
                driver.validate_cost_profile(bad)

    def test_missing_profile_is_rejected(self):
        with self.assertRaises(RuntimeError): driver.validate_cost_profile(dict(query_wall_ms=1))


if __name__ == '__main__':
    unittest.main()
