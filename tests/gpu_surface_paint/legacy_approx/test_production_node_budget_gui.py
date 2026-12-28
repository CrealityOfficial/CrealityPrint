"""Check that the current native-entry diagnostic cannot accept conversion evidence."""
import copy
import unittest

import production_node_budget_gui as driver
from test_production_entry_gui import model_state


class NativeEntryEvidenceTests(unittest.TestCase):
    def test_requires_large_exact_entry_unchanged_annotation_and_real_gpu_rendering(self):
        original = model_state()
        original['project_id'] = 71
        entered = copy.deepcopy(original)
        entered['acceleration_enabled'] = True
        entered['painter'] = dict(meshes=[dict(page_native=True, residency_semantic_valid=True,
            last_render_used_gpu=True, residency_semantic=dict(nodes=2097206))])
        started = dict(phase='gpu_paint_entry_import', result='cpu_started', seq='20',
            project_id='71', object_id='3', volume_id='5', target='0')
        receipt = dict(phase='gpu_paint_entry_import', result='cpu_finished', seq='21', volume_id='5', target='0',
            status='imported_complete', source_nodes='2097206', completed_roots='60')
        self.assertEqual(driver.verify_native_entry(entered, original, [started, receipt]), receipt)
        for mutation in ('missing', 'small', 'failed', 'converted', 'fallback', 'annotation',
                         'disabled', 'not_native', 'invalid', 'not_rendered', 'small_page',
                         'no_start', 'old_finish', 'foreign_volume', 'foreign_project'):
            state = copy.deepcopy(entered)
            current = dict(receipt)
            rows = [dict(started), current]
            mesh = state['painter']['meshes'][0]
            if mutation == 'missing': rows = []
            elif mutation == 'small': current['source_nodes'] = '2000000'
            elif mutation == 'failed': current['status'] = 'budget_exceeded'
            elif mutation == 'converted': rows.append(dict(phase='gpu_paint_legacy_conversion', result='adopted'))
            elif mutation == 'fallback': rows.append(dict(result='cpu_fallback'))
            elif mutation == 'annotation': state['volumes'][0]['paint_annotations']['paint']['annotation_hash'] += 1
            elif mutation == 'disabled': state['acceleration_enabled'] = False
            elif mutation == 'not_native': mesh['page_native'] = False
            elif mutation == 'invalid': mesh['residency_semantic_valid'] = False
            elif mutation == 'not_rendered': mesh['last_render_used_gpu'] = False
            elif mutation == 'small_page': mesh['residency_semantic']['nodes'] = 60
            elif mutation == 'no_start': rows = [current]
            elif mutation == 'old_finish': current['seq'] = '19'
            elif mutation == 'foreign_volume': current['volume_id'] = '6'
            else: rows[0]['project_id'] = '72'
            with self.subTest(mutation=mutation), self.assertRaises(RuntimeError):
                driver.verify_native_entry(state, original, rows)


if __name__ == '__main__':
    unittest.main()
