"""Offline checks for cross-target evidence; never launch an application."""
from array import array
from copy import deepcopy
import json
from pathlib import Path
import tempfile
import unittest

from cross_target_gate import (DRAG_LANES, audit_report, audit_frame_view, audit_first_fuzzy_frames,
    audit_gl_ledger, audit_retained_lineage, color_parity, drag_points, exit_scene_ready,
    visible_fuzzy_change, retained_growth)
from gate_support import sha256
from gui_gate import paint_annotations


class CrossTargetEvidenceTests(unittest.TestCase):
    def test_summary_changes_cannot_hide_raw_reentry_or_presave_annotation_drift(self):
        page = {'painter_on': True, 'painter_kind': 'fuzzy', 'painter_annotation_target': 'fuzzy_skin',
                'painter': {'meshes': [{'residency_semantic_valid': True, 'mesh_owner_matches_model': True,
                    'mesh_hash_valid': True, 'annotation_target': 'fuzzy_skin', 'source_facets': 12,
                    'committed_revision': 3, 'residency_semantic': {'version': 2, 'roots': 12,
                        'default_state': 0, 'nodes': 20, 'structure_hash': 23, 'visible_hash': 55,
                        'revision': {'commit': 3}}}]}}
        saved = {'volumes': [{'volume_id': 7, 'paint_annotations': {
            target: {'annotation_hash_schema': 'fnv1a64_triangle_splitting_data_v1_le',
                     'annotation_hash': value, 'annotation_empty': False, 'annotation_timestamp': 4}
            for target, value in [('paint', 101), ('fuzzy', 202), ('seam', 303), ('support', 404)]}}]}
        responses = {'exit-before': {'state': page}, 'save-before': {'state': saved}}
        phases = {'exit_fuzzy': {'exit_binding': {'baseline_request_id': 'exit-before'}}}
        case = {'fuzzy_identity': [55], 'final_annotations': paint_annotations(saved),
                'save_receipt': {'request_binding': {'before_request_id': 'save-before'}}}
        audit_retained_lineage(case, responses, phases)
        audit_retained_lineage(json.loads(json.dumps(case)), responses, phases)
        rewritten = deepcopy(case); rewritten['fuzzy_identity'] = [99]
        with self.assertRaisesRegex(RuntimeError, 'raw pre-exit Page'):
            audit_retained_lineage(rewritten, responses, phases)
        rewritten = deepcopy(case); rewritten['final_annotations']['fuzzy'][0] = (7, 999, False, 4)
        with self.assertRaisesRegex(RuntimeError, 'raw pre-save'):
            audit_retained_lineage(rewritten, responses, phases)

    def test_closed_idle_painter_still_needs_this_exit_native_ready_and_scene_ack(self):
        before = {'volumes': [{'object_id': 9}], 'scene': {'present_count': 10}}
        observed = {'painter_on': False, 'gizmo_name': 'none', 'project_page_state': 0,
                    'scene': {'present_count': 11, 'presented_frame_serial': 110}}
        binding = {'native_after_seq': 100, 'exit_ordinal': 2}
        event = lambda seq, result, **fields: dict(phase='gpu_paint_conversion', entering='0',
            seq=str(seq), ts_us=str(seq*100), result=result, object_id='9', **fields)
        rows = [event(1, 'started'), event(2, 'ready', scene_presented='1',
                    scene_present_count='10', presented_frame_serial='100'), event(101, 'started')]
        self.assertFalse(exit_scene_ready(before, observed, rows, binding))
        wrong = event(103, 'ready', scene_presented='1', scene_present_count='11', presented_frame_serial='110')
        wrong['object_id'] = '8'
        self.assertFalse(exit_scene_ready(before, observed, rows+[wrong], binding))
        ready = event(103, 'ready', scene_presented='1', scene_present_count='11', presented_frame_serial='110')
        no_ack = deepcopy(observed); no_ack['scene']['present_count'] = 10
        self.assertFalse(exit_scene_ready(before, no_ack, rows+[ready], binding))
        self.assertTrue(exit_scene_ready(before, observed, rows+[ready], binding))

    def test_fuzzy_z_projection_may_differ_from_scene_but_xy_and_own_camera_are_fixed(self):
        # Actual RED-b source/Fuzzy matrices; the raw pixel fixture is reduced.
        view = [1., 0., -0., -175., 0., 0., 1., -124.02808380126953,
                0., -1., 0., -824.6979999999999, 0., 0., 0., 1.]
        projection = [4.167178162434744, 0., 0., 0., 0., 6.448204112235214, 0., 0.,
                      0., 0., -4.57254851865134, -4345.462223759414, 0., 0., -1., 0.]
        with tempfile.TemporaryDirectory() as tmp:
            def snapshot(name, rgba, z):
                color, depth = Path(tmp)/(name+'.rgba8'), Path(tmp)/(name+'.depth-f32')
                color.write_bytes(bytes(rgba)*1024); depth.write_bytes(array('f', [z]*1024).tobytes())
                return {'width': 32, 'height': 32, 'view': 'front',
                        'camera': {'view': list(view), 'projection': list(projection), 'viewport': [0, 0, 32, 32]},
                        'rgba_path': str(color), 'depth_path': str(depth),
                        'rgba_sha256': sha256(color), 'depth_sha256': sha256(depth)}
            source = snapshot('source', [0, 255, 0, 255], .8)
            before = snapshot('before', [128, 128, 128, 255], .4)
            after = snapshot('after', [0, 255, 0, 255], .4)
            for frame in (before, after):
                frame['camera']['projection'][10:12] = [-2.828498489223492, -2498.9561230407317]
                frame['camera']['view'][11] = -824.698
            self.assertEqual(visible_fuzzy_change(source, before, after)['depth_changed_pixels'], 0)
            xy = deepcopy(before); xy['camera']['projection'][0] += .01
            with self.assertRaisesRegex(RuntimeError, 'XY'):
                visible_fuzzy_change(source, xy, deepcopy(xy))
            moved = deepcopy(after); moved['camera']['projection'][10] += .01
            with self.assertRaisesRegex(RuntimeError, 'Fuzzy camera'):
                visible_fuzzy_change(source, before, moved)
            changed_depth = snapshot('changed-depth', [0, 255, 0, 255], .41)
            changed_depth['camera'] = deepcopy(after['camera'])
            with self.assertRaisesRegex(RuntimeError, 'Fuzzy depth'):
                visible_fuzzy_change(source, before, changed_depth)

    def test_drag_down_starts_at_the_previously_hit_height_point(self):
        state = {'selection_projected_corners': [[0, 0], [1000, 1000]]*4,
                 'canvas': {'client_width': 1000, 'render_width': 1000,
                            'client_height': 1000, 'render_height': 1000}}
        self.assertEqual(drag_points(state, DRAG_LANES[0]), (650, 700, 742))
        self.assertEqual(drag_points(state, DRAG_LANES[1]), (650, 700, 704))

    def test_frame_metadata_cannot_substitute_for_the_actual_view_request(self):
        requests = {'r1': {'op': 'view', 'direction': 'front', 'fit': 'selection'},
                    'r2': {'op': 'snapshot'}}
        positions = {'r1': 1, 'r2': 2}
        frame = {'request_id': 'r2', 'view': 'front'}
        audit_frame_view(frame, 'front', requests, positions)
        frame['view'] = 'right'
        with self.assertRaisesRegex(RuntimeError, 'view'):
            audit_frame_view(frame, 'right', requests, positions)

    def test_declared_gl_success_cannot_hide_an_unpaired_real_allocation(self):
        with tempfile.TemporaryDirectory() as tmp:
            profile = Path(tmp)/'paint.profile.log'
            profile.write_text('phase=gpu_paint_buffer_lifetime pid=17 tid=1 seq=1 lifetime=1 '
                               'buffer_id=1 bytes=16 tracked_live_bytes=16 result=allocation_requested '
                               'scope=instrumented_gl_thread\n', encoding='utf-8')
            with self.assertRaisesRegex(RuntimeError, 'GL lifetime'):
                audit_gl_ledger(profile, 17, {'verification_passed': True, 'processes': [17]})

    def test_mmu_frame_cannot_be_the_first_fuzzy_before_image(self):
        case = {'first_fuzzy_frames': {'before': {'request_id': 's1'}, 'after': {'request_id': 's2'}}}
        responses = {'s1': {'state': {'painter_on': True, 'painter_kind': 'paint'}},
                     's2': {'state': {'painter_on': True, 'painter_kind': 'fuzzy'}}}
        with self.assertRaisesRegex(RuntimeError, 'active Fuzzy'):
            audit_first_fuzzy_frames(case, {}, responses, {})

    def test_missing_business_evidence_cannot_certify_acceptance(self):
        result = audit_report({}, 'source', 'executable')
        self.assertEqual(result['status'], 'incomplete')
        self.assertFalse(result['stage_complete'])
        self.assertTrue(result['issues'])

    def test_retained_growth_uses_closed_mmu_baseline_and_fuzzy_final_sample(self):
        limit = 4 << 30
        phases = {name: {'memory': {'phase_end_fence': {'sample_through_ordinal': ordinal}}}
                  for name, ordinal in [('exit_mmu', 1), ('exit_fuzzy', 2)]}
        samples = [{'sample_ordinal': 1, 'private_bytes': 100},
                   {'sample_ordinal': 2, 'private_bytes': 100+limit}]
        self.assertEqual(retained_growth(phases, {'samples': samples})['growth_bytes'], limit)
        samples[1]['private_bytes'] += 1
        with self.assertRaisesRegex(RuntimeError, 'Retained cross-target'):
            retained_growth(phases, {'samples': samples})

    def test_raw_model_pixels_catch_lost_mmu_color_even_when_depth_survives(self):
        with tempfile.TemporaryDirectory() as tmp:
            def snapshot(name, rgba):
                prefix = Path(tmp)/name
                color = prefix.with_suffix('.rgba8'); depth = prefix.with_suffix('.depth-f32')
                color.write_bytes(bytes(rgba)*1024)
                depth.write_bytes(array('f', [.5]*1024).tobytes())
                return {'width': 32, 'height': 32, 'view': 'front',
                        'camera': {'view': list(range(16)), 'projection': list(range(16)), 'viewport': [0, 0, 32, 32]},
                        'rgba_path': str(color), 'depth_path': str(depth),
                        'rgba_sha256': sha256(color), 'depth_sha256': sha256(depth)}
            source = snapshot('source', [0, 255, 0, 255])
            mmu = snapshot('mmu', [255, 0, 128, 255])
            unchanged = snapshot('retained', [255, 0, 128, 255])
            self.assertEqual(color_parity(source, mmu, unchanged)['changed_pixels'], 0)
            gray = snapshot('lost', [128, 128, 128, 255])
            with self.assertRaisesRegex(RuntimeError, 'MMU color'):
                color_parity(source, mmu, gray)
            green = snapshot('fuzzy', [0, 255, 0, 255])
            self.assertGreater(visible_fuzzy_change(source, gray, green)['changed_pixels'], 0)
            with self.assertRaisesRegex(RuntimeError, 'visible Fuzzy'):
                visible_fuzzy_change(source, gray, gray)


if __name__ == '__main__':
    unittest.main()
