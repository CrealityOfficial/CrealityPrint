"""Run verifier contract tests and reject accidental zero-test discovery."""
from pathlib import Path
import sys
import unittest


REQUIRED_CONTRACT_CASE_MINIMUMS = {'test_strict_height_seed_profile': 6,
 'test_large_height_gate': 168,
 'test_gui_gate': 127,
 'test_thumbnail_save_evidence': 36,
 'tests_cross_target_gate': 3,
 'test_penup_evidence': 15,
 'test_penup_driver': 4,
 'test_penup_stage': 7,
 'test_activity_evidence': 11,
 'test_activity_native_seam': 2,
 'test_height_pin_observation': 17,
 'test_work_receipt_observation': 11,
 'test_depth_stage_reader': 66,
 'test_strict_depth_gate': 15,
 'test_owned_gui_launcher': 5,
 'test_native_input_receipts': 19,
 'test_painter_input_receipts': 16,
 'test_accepted_height_inputs': 52,
 'test_accepted_height_numeric': 29,
 'test_accepted_height_numeric_types': 10,
 'test_accepted_height_context': 21,
 'test_height_bed_enclosure': 9,
 'test_accepted_height_gui_hooks': 8,
 'test_accepted_height_history_hooks': 2,
 'test_accepted_height_rounding': 19,
 'test_accepted_height_case': 26,
 'test_accepted_height_case_types': 3,
 'test_accepted_height_finalization': 9,
 'test_accepted_height_live_history': 17,
 'test_accepted_height_history_profile': 14,
 'test_accepted_height_history': 23,
 'test_run_gate': 74,
 'test_regression_data_isolation': 24,
 'test_a4_observation_gui': 36,
 'test_a4_observation_gate': 27,
 'test_accepted_height_finalization_rows': 11,
 'test_accepted_height_u64_fields': 3,
 'test_accepted_height_actual_history_contract': 6,
 'test_accepted_height_local_history': 18,
 'test_accepted_height_context_descriptors': 17,
 'test_accepted_height_original_exclusions': 7,
 'test_accepted_height_frozen_input': 18,
 'test_strict_height_cpu_once': 10,
 'test_strict_height_consumers': 20,
 'test_source_facet_bridges': 11}


def contract_inventory(suite):
    result = {}
    for item in suite:
        if isinstance(item, unittest.TestSuite):
            for name, count in contract_inventory(item).items():
                result[name] = result.get(name, 0) + count
        else:
            name = type(item).__module__.split('.')[-1]
            result[name] = result.get(name, 0) + 1
    return result


def main():
    directory = Path(__file__).resolve().parent
    suite = unittest.defaultTestLoader.discover(str(directory), pattern='test*.py')
    count = suite.countTestCases()
    if not count:
        print('ERROR: no verification contract tests were discovered.', file=sys.stderr)
        return 2
    inventory = contract_inventory(suite)
    missing = {module: minimum for module, minimum in REQUIRED_CONTRACT_CASE_MINIMUMS.items()
               if inventory.get(module, 0) < minimum}
    if missing:
        print('ERROR: required verification contract module coverage is missing: '+str(missing), file=sys.stderr)
        return 2
    print(f'Verification contract tests discovered: {count}', flush=True)
    result = unittest.TextTestRunner(verbosity=2).run(suite)
    return 0 if result.wasSuccessful() else 1


if __name__ == '__main__':
    sys.exit(main())
