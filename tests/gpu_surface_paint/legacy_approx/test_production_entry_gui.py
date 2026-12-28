"""Offline trust-boundary checks; no GUI process, window or GPU is opened."""
import copy
from contextlib import nullcontext
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch
import zipfile

import production_entry_gui as driver


def model_state():
    channel = dict(annotation_hash_schema='fnv1a64_triangle_splitting_data_v1_le',
                   annotation_hash=123, annotation_empty=False, annotation_timestamp=7,
                   annotation_mapping_count=10, annotation_bitstream_bits=18, annotation_used_state_bits=2)
    return dict(volumes=[dict(volume_id=5, object_id=3, source_facets=100,
        paint_annotations={name:dict(channel) for name in ('paint', 'support', 'seam', 'fuzzy')})])


def page_state():
    state = model_state()
    state['painter'] = dict(meshes=[dict(index=0, residency_semantic_valid=True,
        residency_semantic=dict(version=2, roots=100, nodes=120, default_state=0,
                                structure_hash=456, visible_hash=123,
                                revision=dict(commit=8, stroke=9)))])
    return state


def profile(seq, **changes):
    values = dict(pid=71, seq=seq, phase='gpu_paint_page_native_authority_commit',
                  result='ready', stroke_id=8, cpu_vectors_mutated=0, semantic_visible_hash=123)
    values.update(changes)
    return ' '.join(f'{key}={value}' for key, value in values.items())+'\n'


class OriginalAndHistoryEvidenceTests(unittest.TestCase):
    def test_main_gives_each_owned_phase_a_cleanup_id_before_natural_exit(self):
        events = []
        class OwnedApplication:
            def __init__(self, executable, directory, case, **options):
                events.append(('start', case.get('id')))
        def finish(app, directory, case):
            self.assertTrue(case['id'], 'GPU lifetime inspection requires a nonempty case ID')
            events.append(('finish', case['id']))
            self.assertEqual(case['requires_gpu_lifetime_evidence'], directory.name == 'app')
            case['exit_code'] = 0
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            original = root/'original.3mf'; original.write_bytes(b'original bytes')
            binding = dict(path=str(original), sha256=driver.sha256(original))
            with patch.multiple(driver, ROOT=root, bind_original=Mock(return_value=binding),
                    source_manifest=Mock(return_value={}), verify_gui_policy=Mock(return_value=[]),
                    gpu_exclusive=nullcontext, exercise=Mock()), \
                    patch.multiple(driver.cabbage, CabbageApplication=OwnedApplication,
                        runtime_binary_manifest=Mock(return_value={}), shader_manifest=Mock(return_value={}),
                        finish_case=finish), patch('builtins.print'):
                code = driver.main(['--original', str(original), '--application', str(root/'app.exe'),
                                    '--output', str(root/'out'/'case')])
            self.assertEqual(code, 0)
        self.assertEqual([event for event, _ in events], ['start', 'finish', 'start', 'finish'])
        self.assertEqual(events[0][1], events[1][1])
        self.assertEqual(events[2][1], events[3][1])
        self.assertNotEqual(events[0][1], events[2][1])

    def test_each_phase_sets_backend_before_loading_its_own_original(self):
        for gpu in (False, True):
            original = model_state(); original['object_count'] = 4
            converted = page_state()
            calls = []
            app = SimpleNamespace(op=lambda name, **values: calls.append((name, values)),
                request=lambda command, value, **options: (
                    calls.append((command, value)), dict(payload=dict(status='loaded')))[1],
                settled=Mock(return_value=original))
            report = {}
            with patch.object(driver, 'cpu_entry') as cpu, patch.object(driver, 'converted_entry',
                    return_value=converted) as enter, patch.object(driver, 'history_phase') as history:
                driver.exercise(app, Path('original.3mf'), 3, report, gpu=gpu)
            self.assertEqual(calls, [('acceleration', dict(enabled=gpu)),
                ('trigger_load_project2', dict(file='original.3mf', discard_preset_changes=True))])
            if gpu:
                self.assertIs(report['gpu_original_state'], original)
                enter.assert_called_once_with(app, original, 3, report)
                history.assert_called_once_with(app, original, converted, report)
                cpu.assert_not_called()
            else:
                self.assertIs(report['original_state'], original)
                cpu.assert_called_once_with(app, original, 3, report)
                enter.assert_not_called(); history.assert_not_called()

    def test_gpu_entry_binds_all_candidate_attempts_to_the_fresh_selected_object(self):
        original = model_state(); original['volumes'][0]['annotation_hash'] = 123
        converted = page_state(); converted['volumes'][0]['annotation_hash'] = 321
        converted['volumes'][0]['paint_annotations']['paint']['annotation_hash'] = 321
        converted.update(acceleration_enabled=True,
            scene_volumes=[dict(object_index=3, n1_target=dict(object='3', volume='5'))])
        converted['painter']['meshes'][0].update(volume_id=5, page_native=True)
        receipt = dict(seq='22', phase='gpu_paint_legacy_conversion', result='adopted',
            volume_id='5', undo_snapshot='1', source_token_reused='0', tolerance_mm='0.05')
        app = SimpleNamespace()
        with patch.object(driver.cabbage, 'enter_one_object', return_value=converted) as enter, \
                patch.object(driver, 'profile_rows', side_effect=[[], [receipt]]):
            report = {}
            self.assertIs(driver.converted_entry(app, original, 3, report), converted)
            enter.assert_called_once_with(app, 3)
        foreign = dict(receipt, seq='21', volume_id='9')
        with patch.object(driver.cabbage, 'enter_one_object', return_value=converted), \
                patch.object(driver, 'profile_rows', side_effect=[[], [foreign, receipt]]), \
                self.assertRaisesRegex(RuntimeError, 'changed selected volumes'):
            driver.converted_entry(app, original, 3, {})

    def test_page_history_rejects_hidden_structure_changes_with_same_visible_hash(self):
        baseline = page_state(); expected = driver.page_value(baseline)
        revised = copy.deepcopy(baseline)
        revised['painter']['meshes'][0]['residency_semantic']['revision'] = dict(commit=90, stroke=91)
        revised['volumes'][0]['paint_annotations']['paint']['annotation_timestamp'] += 1
        driver.verify_history_state(revised, baseline, expected, [], 'redo_conversion')
        for field in ('roots', 'nodes', 'default_state', 'structure_hash', 'visible_hash'):
            changed = copy.deepcopy(baseline)
            changed['painter']['meshes'][0]['residency_semantic'][field] += 1
            with self.subTest(field=field), self.assertRaisesRegex(RuntimeError, 'complete production Page'):
                driver.verify_history_state(changed, baseline, expected, [], 'redo_conversion')

    def test_all_history_steps_reject_a_new_conversion_instead_of_restoration(self):
        original = page_state()
        for label in ('undo_brush', 'undo_conversion', 'redo_conversion', 'redo_brush'):
            expected = None if label == 'undo_conversion' else driver.page_value(original)
            with self.subTest(label=label), self.assertRaisesRegex(RuntimeError, 'fresh lossy conversion'):
                driver.verify_history_state(original, original, expected, [dict(result='adopted')], label)

    def test_cpu_entry_requires_disabled_acceleration_and_unchanged_original(self):
        original = model_state()
        state = copy.deepcopy(original)
        state.update(acceleration_enabled=False, paint_on=True, painter=dict(meshes=[dict(index=0)],
            selectors=[dict(source_geometry_deferred=False, paint_state_deferred=False)]))
        driver.verify_cpu_entry(state, original, [])
        for mutation in ('enabled', 'page', 'gpu_render', 'annotation', 'tool_closed', 'empty_selectors',
                         'geometry_deferred', 'paint_deferred', 'missing_materialization', 'adopted'):
            changed = copy.deepcopy(state); conversions = []
            if mutation == 'enabled': changed['acceleration_enabled'] = True
            elif mutation == 'page': changed['painter']['meshes'][0]['residency_semantic_valid'] = True
            elif mutation == 'gpu_render': changed['painter']['meshes'][0]['last_render_used_gpu'] = True
            elif mutation == 'annotation': changed['volumes'][0]['paint_annotations']['paint']['annotation_hash'] += 1
            elif mutation == 'tool_closed': changed['paint_on'] = False
            elif mutation == 'empty_selectors': changed['painter']['selectors'] = []
            elif mutation == 'geometry_deferred': changed['painter']['selectors'][0]['source_geometry_deferred'] = True
            elif mutation == 'paint_deferred': changed['painter']['selectors'][0]['paint_state_deferred'] = True
            elif mutation == 'missing_materialization': changed['painter']['selectors'][0].pop('paint_state_deferred')
            else: conversions = [dict(result='adopted')]
            with self.subTest(mutation=mutation), self.assertRaises(RuntimeError):
                driver.verify_cpu_entry(changed, original, conversions)

    def test_materialized_cpu_entry_needs_no_gpu_mesh_resources(self):
        original = model_state()
        state = copy.deepcopy(original)
        state.update(acceleration_enabled=False, paint_on=True, painter=dict(meshes=[],
            selectors=[dict(source_geometry_deferred=False, paint_state_deferred=False)]))
        driver.verify_cpu_entry(state, original, [])

    def test_cpu_object_binding_uses_actual_selected_source_without_gpu_meshes(self):
        state = dict(project_id=1, painter=dict(meshes=[]),
            i1_pre_down_metadata=dict(source_binding_available=True,
                targets=[dict(project='1', object='3', volume='5')]),
            scene_volumes=[dict(object_index=2, n1_target=dict(project='1', object='3', volume='5'))],
            volumes=[dict(object_id=3, volume_id=5)])
        self.assertEqual(driver.cpu_selected_object(state), (2, {5}))
        for mutation in ('unavailable', 'foreign_project', 'foreign_object', 'foreign_volume', 'ambiguous_index'):
            changed = copy.deepcopy(state)
            if mutation == 'unavailable': changed['i1_pre_down_metadata']['source_binding_available'] = False
            elif mutation == 'foreign_project': changed['i1_pre_down_metadata']['targets'][0]['project'] = '2'
            elif mutation == 'foreign_object': changed['i1_pre_down_metadata']['targets'][0]['object'] = '4'
            elif mutation == 'foreign_volume': changed['i1_pre_down_metadata']['targets'][0]['volume'] = '6'
            else: changed['scene_volumes'].append(dict(changed['scene_volumes'][0], object_index=3))
            with self.subTest(mutation=mutation), self.assertRaises(RuntimeError):
                driver.cpu_selected_object(changed)

    def test_conversion_receipts_are_scoped_to_the_current_entry(self):
        old = dict(seq='5', phase='gpu_paint_legacy_conversion', result='adopted')
        current = dict(old, seq='21')
        other = dict(current, phase='gpu_paint_entry_import')
        rejected = dict(current, result='rejected')
        self.assertEqual(driver.conversion_receipts([old, current, other, rejected], 20), [current])

    def test_automatic_conversion_requires_exact_selected_volume_and_gpu_evidence(self):
        original = model_state()
        converted = page_state()
        original['volumes'][0]['annotation_hash'] = 123
        converted['volumes'][0]['annotation_hash'] = 321
        converted['volumes'][0]['paint_annotations']['paint']['annotation_hash'] = 321
        converted['acceleration_enabled'] = True
        converted['painter']['meshes'][0]['page_native'] = True
        receipt = dict(volume_id='5', undo_snapshot='1', source_token_reused='0', tolerance_mm='0.05')
        self.assertEqual(driver.verify_converted_entry(converted, original, {5}, [receipt]), {5})
        for mutation in ('foreign_volume', 'no_receipt', 'duplicate', 'no_undo', 'old_token',
                         'tolerance', 'disabled', 'cpu_path', 'no_page', 'other_channel', 'unchanged'):
            changed = copy.deepcopy(converted); receipts = [dict(receipt)]; selected = {5}
            if mutation == 'foreign_volume': selected = {6}
            elif mutation == 'no_receipt': receipts = []
            elif mutation == 'duplicate': receipts += [dict(receipt)]
            elif mutation == 'no_undo': receipts[0]['undo_snapshot'] = '0'
            elif mutation == 'old_token': receipts[0]['source_token_reused'] = '1'
            elif mutation == 'tolerance': receipts[0]['tolerance_mm'] = '0.5'
            elif mutation == 'disabled': changed['acceleration_enabled'] = False
            elif mutation == 'cpu_path': changed['painter']['meshes'][0]['page_native'] = False
            elif mutation == 'no_page': changed['painter']['meshes'][0]['residency_semantic_valid'] = False
            elif mutation == 'other_channel': changed['volumes'][0]['paint_annotations']['support']['annotation_hash'] += 1
            else:
                changed['volumes'][0]['annotation_hash'] = 123
                changed['volumes'][0]['paint_annotations']['paint']['annotation_hash'] = 123
            with self.subTest(mutation=mutation), self.assertRaises(RuntimeError):
                driver.verify_converted_entry(changed, original, selected, receipts)

    def test_original_file_is_pinned_without_a_staged_conversion(self):
        with tempfile.TemporaryDirectory() as root:
            path = Path(root)/'original.3mf'
            with zipfile.ZipFile(path, 'w') as archive:
                archive.writestr('3D/model.model', 'original')
            before = path.read_bytes()
            value = driver.bind_original(path, expected_sha=driver.sha256(path))
            self.assertFalse(value['staged_conversion'])
            self.assertEqual(before, path.read_bytes())
            with self.assertRaisesRegex(RuntimeError, 'pinned asset'):
                driver.bind_original(path, expected_sha='0'*64)

    def test_undo_content_equality_ignores_epoch_but_detects_every_channel_or_size_change(self):
        state = model_state(); baseline = driver.annotation_content(state)
        changed = copy.deepcopy(state)
        changed['volumes'][0]['paint_annotations']['paint']['annotation_timestamp'] += 1
        self.assertEqual(driver.annotation_content(changed), baseline)
        for channel in ('paint', 'support', 'seam', 'fuzzy'):
            for field in ('annotation_hash', 'annotation_mapping_count', 'annotation_bitstream_bits'):
                changed = copy.deepcopy(state)
                changed['volumes'][0]['paint_annotations'][channel][field] += 1
                with self.subTest(channel=channel, field=field):
                    self.assertNotEqual(driver.annotation_content(changed), baseline)

    def test_current_gpu_stroke_receipt_allows_earlier_no_fallback_only(self):
        state = dict(painter=dict(last_stroke=dict(stroke_id=8), meshes=[dict(
            residency_semantic_valid=True, residency_semantic=dict(visible_hash=123))]))
        summary = profile(22, phase='stroke_summary', gpu_commit_route='page_native',
                          gpu_fallback_count=0, gpu_commit_fallback_count=0)
        with tempfile.TemporaryDirectory() as root:
            path = Path(root)/'paint.log'
            path.write_text(profile(5, phase='gpu_paint_entry_import', result='cpu_fallback')+profile(21)+summary)
            receipt = driver.stroke_receipt(path, 71, state, after_seq=20)
            self.assertEqual(receipt['stroke_id'], 8)
            for tail in (profile(23, result='cpu_fallback'), profile(23),
                         profile(23, semantic_visible_hash=999)):
                path.write_text(profile(21)+summary+tail)
                with self.subTest(tail=tail), self.assertRaises(RuntimeError):
                    driver.stroke_receipt(path, 71, state, after_seq=20)
            path.write_text(profile(21, pid=72)+summary)
            with self.assertRaisesRegex(RuntimeError, 'unique current Page commit'):
                driver.stroke_receipt(path, 71, state, after_seq=20)


if __name__ == '__main__':
    unittest.main()
