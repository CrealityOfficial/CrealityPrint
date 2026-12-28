"""Reject incomplete evidence in the real Page lifecycle GUI regression."""
import copy
from pathlib import Path
import tempfile
import unittest

import cpu_page_lifecycle_gui as driver


def state(attached=True):
    return dict(armed=True, state='inactive' if attached else 'detached',
                lifecycle=dict(persistent=True, attached=attached,
                               attachments=1, releases=0 if attached else 1, error=''))


class LifecycleEvidence(unittest.TestCase):
    def test_real_detached_opt_in_stays_armed_without_a_live_runtime(self):
        observed = state(False)
        self.assertIs(driver.lifecycle(observed, attached=False), observed['lifecycle'])

    def test_lost_opt_in_is_rejected_even_in_old_binary_reproduction(self):
        for strict in (False, True):
            with self.subTest(strict=strict), self.assertRaisesRegex(RuntimeError, 'lost its opt-in'):
                driver.lifecycle(dict(armed=False), attached=False, strict=strict)

    def test_old_binary_missing_metadata_is_tolerated_only_in_red_reproduction(self):
        self.assertIsNone(driver.lifecycle(dict(armed=True), attached=True, strict=False))
        with self.assertRaisesRegex(RuntimeError, 'lifecycle evidence'):
            driver.lifecycle(dict(armed=True), attached=True)

    def test_incomplete_wrong_attachment_or_failed_evidence_is_rejected(self):
        for key, value in [('persistent', False), ('attached', False), ('attachments', True),
                           ('releases', -1), ('error', 'allocation failed')]:
            with self.subTest(key=key), self.assertRaises(RuntimeError):
                observed = state(); observed['lifecycle'][key] = value
                driver.lifecycle(observed, attached=True)
        with self.assertRaisesRegex(RuntimeError, 'live request'):
            observed = state(False); observed['state'] = 'ready'
            driver.lifecycle(observed, attached=False)


class SelectorAndProfileEvidence(unittest.TestCase):
    def test_expanded_or_unobserved_geometry_cannot_pass(self):
        observed = dict(painter=dict(selectors=[dict(source_geometry_deferred=True,
                                                    paint_state_deferred=True)]))
        driver.deferred_selectors(observed)
        for key in ('source_geometry_deferred', 'paint_state_deferred'):
            with self.subTest(key=key), self.assertRaisesRegex(RuntimeError, 'expanded'):
                mutated = copy.deepcopy(observed); mutated['painter']['selectors'][0][key] = False
                driver.deferred_selectors(mutated)

    def test_actual_selector_attempt_or_paused_queue_is_a_failure(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)/'paint.profile.log'
            path.write_text('[paint_prof] phase=gpu_paint_test_page_fill result=ready selected=123\n', encoding='utf-8')
            self.assertEqual(driver.profile_evidence(path),
                             dict(exact_selector_prepares=0, paused_queues=0, page_fill_ready=1))
            for line in ('phase=gpu_paint_fill_exact_prepare result=pending\n',
                         'phase=gpu_paint_queue result=paused reason=failed\n'):
                with self.subTest(line=line), self.assertRaises(RuntimeError):
                    path.write_text(line, encoding='utf-8'); driver.profile_evidence(path)


if __name__ == '__main__':
    unittest.main()
