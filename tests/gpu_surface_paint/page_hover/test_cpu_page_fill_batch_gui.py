"""Evidence contract checks; the companion driver supplies actual GUI evidence."""
import copy
from pathlib import Path
import tempfile
import unittest

import cpu_page_fill_batch_gui as batch


class PageValueEvidence(unittest.TestCase):
    def setUp(self):
        self.state = dict(painter=dict(meshes=[dict(residency_semantic_valid=True,
            residency_semantic=dict(version=2, roots=8, nodes=24, default_state=0,
                structure_hash=123, visible_hash=456, revision=dict(commit=2)))]))

    def test_structure_is_part_of_whole_page_comparison(self):
        changed = copy.deepcopy(self.state)
        changed['painter']['meshes'][0]['residency_semantic']['structure_hash'] += 1
        self.assertNotEqual(batch.page_value(self.state), batch.page_value(changed))

    def test_commit_count_is_not_part_of_logical_batch_single_comparison(self):
        changed = copy.deepcopy(self.state)
        changed['painter']['meshes'][0]['residency_semantic']['revision']['commit'] += 1
        self.assertEqual(batch.page_value(self.state), batch.page_value(changed))

    def test_missing_or_unproven_page_cannot_pass(self):
        for changed in (dict(painter=dict(meshes=[])), copy.deepcopy(self.state)):
            if changed['painter']['meshes']:
                changed['painter']['meshes'][0]['residency_semantic_valid'] = False
            with self.assertRaises(RuntimeError):
                batch.page_value(changed)


class ProfileEvidence(unittest.TestCase):
    def test_batch_seals_are_not_confused_with_brush_seals(self):
        with tempfile.TemporaryDirectory(dir=batch.ROOT/'out') as folder:
            path = Path(folder)/'profile.log'
            path.write_text('phase=gpu_paint_queue result=sealed queue_id=1 samples=5\n'
                'phase=gpu_paint_region_queue result=accepted operation=1 queue_id=2\n'
                'phase=gpu_paint_queue result=sealed queue_id=2 samples=2\n'
                'phase=gpu_paint_test_page_fill result=ready queue_id=2 selected=31\n', encoding='utf-8')
            result = batch.profile_evidence(path)
        self.assertEqual([value['samples'] for value in result['fill_seals']], ['2'])
        self.assertEqual(result['ready'][0]['selected'], '31')

    def test_real_pause_rejection_and_selector_attempts_remain_failures(self):
        with tempfile.TemporaryDirectory(dir=batch.ROOT/'out') as folder:
            path = Path(folder)/'profile.log'
            path.write_text('phase=gpu_paint_test_page_fill result=rejected reason=Page fill frozen intent unavailable\n'
                'phase=gpu_paint_queue result=paused reason=test_page_fill_rejected\n'
                'phase=gpu_paint_hierarchy_legacy_selector_preflight result=pending\n', encoding='utf-8')
            result = batch.profile_evidence(path)
        self.assertEqual(len(result['rejected']), 1)
        self.assertEqual(len(result['paused']), 1)
        self.assertEqual(result['exact_selector_prepares'], 1)


if __name__ == '__main__':
    unittest.main()
