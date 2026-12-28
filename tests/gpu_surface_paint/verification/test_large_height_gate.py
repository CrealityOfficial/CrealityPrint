"""Offline rejection contracts; these tests do not start a GPU or application."""
from array import array
import copy
import json
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest import mock

import large_height_gate as gate
import gui_gate
from gate_support import sha256


class SceneDepthTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix='height-scene-oracle-')
        self.addCleanup(self.temporary.cleanup)
        self.directory = Path(self.temporary.name)

    def frame(self, name, *, color=(0, 180, 0, 255), depth=None):
        size = 64
        rgb = self.directory/(name+'.rgba8'); z = self.directory/(name+'.depth-f32')
        rgb.write_bytes(bytes(color)*(size*size))
        values = array('f', depth if depth is not None else [.5]*(size*size))
        z.write_bytes(values.tobytes())
        return {'width': size, 'height': size, 'rgba_path': str(rgb), 'depth_path': str(z),
                'rgba_sha256': sha256(rgb), 'depth_sha256': sha256(z), 'view': 'front',
                'camera': {'view': list(range(16)), 'projection': list(range(16)), 'viewport': [0, 0, size, size]}}

    def test_color_change_preserves_full_source_geometry(self):
        result = gate.geometry_parity(self.frame('original'), self.frame('painted', color=(255, 0, 128, 255)))
        self.assertEqual(result['source_mask_pixels'], 4096)
        self.assertEqual(result['missing_source_pixels'], 0)
        self.assertFalse(result['readback_in_performance_measurement'])

    def test_only_colored_bands_without_body_is_rejected(self):
        after = [1.]*4096
        after[1280:1792] = [.5]*512
        with self.assertRaisesRegex(RuntimeError, 'lost original source depth'):
            gate.geometry_parity(self.frame('original'), self.frame('bands_only', color=(255, 0, 0, 255), depth=after))

    def test_one_missing_surface_pixel_is_rejected(self):
        after = [.5]*4096; after[2048] = 1.
        with self.assertRaisesRegex(RuntimeError, 'lost original source depth'):
            gate.geometry_parity(self.frame('original'), self.frame('hole', depth=after))

    def test_float_rounding_tolerance_is_bounded(self):
        result = gate.geometry_parity(self.frame('original'), self.frame('rounding', depth=[.500001]*4096))
        self.assertEqual(result['missing_source_pixels'], 0)
        with self.assertRaisesRegex(RuntimeError, 'lost original source depth'):
            gate.geometry_parity(self.frame('other'), self.frame('farther', depth=[.5001]*4096))

    def test_camera_change_cannot_claim_depth_parity(self):
        before, after = self.frame('original'), self.frame('after')
        after['camera']['view'][3] += .01
        with self.assertRaisesRegex(RuntimeError, 'exact same camera'):
            gate.geometry_parity(before, after)

    def test_only_double_roundoff_from_the_same_view_fit_is_accepted(self):
        before, after = self.frame('original'), self.frame('roundtrip')
        after['camera']['view'][3] += 1.1368683772161603e-13
        after['camera']['projection'][11] += 9.094947017729282e-13
        value = gate.geometry_parity(before, after)
        self.assertEqual(value['missing_source_pixels'], 0)
        self.assertEqual(value['depth_epsilon'], 1e-5)
        self.assertEqual(value['missing_fraction_limit'], 1e-4)

    def test_projection_and_viewport_changes_cannot_use_roundoff_exception(self):
        for key in ('projection', 'viewport'):
            before, after = self.frame('before-'+key), self.frame('after-'+key)
            after['camera'][key][0] += 1e-9 if key == 'projection' else 1
            with self.subTest(key=key), self.assertRaisesRegex(RuntimeError, 'exact same camera'):
                gate.geometry_parity(before, after)

    def test_changed_frame_bytes_are_rejected(self):
        before, after = self.frame('original'), self.frame('after')
        Path(after['depth_path']).write_bytes(array('f', [.5]*4095+[.2]).tobytes())
        with self.assertRaisesRegex(RuntimeError, 'frame bytes changed'):
            gate.geometry_parity(before, after)

    def test_nonfinite_depth_is_rejected(self):
        with self.assertRaisesRegex(RuntimeError, 'nonfinite depth'):
            gate.geometry_parity(self.frame('original'), self.frame('nan', depth=[float('nan')]*4096))

    def test_gray_bed_cannot_substitute_for_original_source_mask(self):
        with self.assertRaisesRegex(RuntimeError, 'substantial independent depth mask'):
            gate.geometry_parity(self.frame('bed', color=(128, 128, 128, 255)), self.frame('after'))


class HeightInputTests(unittest.TestCase):
    @staticmethod
    def bands(count):
        return [{'stroke_id': i+1, 'lower_affine_z': i*15., 'upper_affine_z': i*15.+8.} for i in range(count)]

    def test_all_four_separate_bands_are_required(self):
        gate.validate_bands(self.bands(4), 4)
        with self.assertRaisesRegex(RuntimeError, 'exactly the required number'):
            gate.validate_bands(self.bands(3), 4)

    def test_recoloring_same_height_cannot_reproduce_three_boundary_growth(self):
        value = self.bands(3); value[2].update(lower_affine_z=0., upper_affine_z=8.)
        with self.assertRaisesRegex(RuntimeError, 'overlap'):
            gate.validate_bands(value, 3)

    def test_duplicate_stroke_ids_are_rejected(self):
        value = self.bands(3); value[-1]['stroke_id'] = value[0]['stroke_id']
        with self.assertRaisesRegex(RuntimeError, 'exactly the required number'):
            gate.validate_bands(value, 3)

    def test_long_drag_union_is_not_one_8_mm_band(self):
        value = self.bands(2); value[-1]['upper_affine_z'] += 3.
        with self.assertRaisesRegex(RuntimeError, 'one bounded 8 mm band'):
            gate.validate_bands(value, 2)

    def test_actual_profile_filters_another_process(self):
        with tempfile.TemporaryDirectory(prefix='height-profile-contract-') as folder:
            path = Path(folder)/'paint.profile.log'
            path.write_text('seq=1 pid=44 phase=accepted stroke_id=3\n'
                            'seq=2 pid=45 phase=accepted stroke_id=9\n', encoding='utf-8')
            value = gate.native_records(path, 44)
            self.assertEqual(len(value), 1)
            self.assertEqual(value[0]['stroke_id'], '3')


def accepted_proof():
    return {'schema': 'active_gpu_height_replay_v1', 'active': True, 'metric_valid': True,
            'stroke_id': 1, 'mesh_idx': 0, 'mesh_revision': 1, 'domain_revision': 1,
            'base_commit_revision': 1, 'replay_input_hash': 12345, 'replay_hash_valid': True,
            'sample_count': 1, 'local_to_world_linear': [1., 0., 0., 0., 1., 0., .5, 0., 2.],
            'samples': [{'cursor_type': 3, 'target_state': 2, 'p0': [1., 2., 3.],
                         'height_mm': 8., 'lower_affine_z': 6.5, 'upper_affine_z': 14.5}]}


def committed_state():
    return {'native_pid': 44, 'painter': {'failed': False,
            'last_stroke': {'stroke_id': 1, 'gpu_supported_scope': True, 'commit_route': 'page_native',
                            'gpu_samples': 1, 'fallback_count': 0},
            'meshes': [{'last_render_used_gpu': True, 'last_render_provisional': False,
                        'lookup_fault_latched': False, 'residency_semantic_valid': True,
                        'residency_semantic': {'visible_hash': 555}}]}}


class AcceptedHeightProofTests(unittest.TestCase):
    def test_production_affine_z_uses_the_frozen_metric_row_and_local_hit(self):
        value = gate.accepted_height_band(accepted_proof(), 2)
        self.assertEqual(value['lower_affine_z'], 6.5)
        self.assertEqual(value['upper_affine_z'], 14.5)
        self.assertEqual(value['replay_input_hash'], 12345)

    def test_replay_hash_mismatch_is_rejected(self):
        proof = accepted_proof(); proof['replay_hash_valid'] = False
        with self.assertRaisesRegex(RuntimeError, 'session/hash/metric'):
            gate.accepted_height_band(proof, 2)

    def test_changed_frozen_transform_cannot_claim_the_old_band(self):
        proof = accepted_proof(); proof['local_to_world_linear'][8] += 1.
        with self.assertRaisesRegex(RuntimeError, 'affine Z'):
            gate.accepted_height_band(proof, 2)

    def test_wrong_color_or_height_cannot_claim_height8(self):
        for key, value in (('target_state', 3), ('height_mm', 7.9), ('cursor_type', 0)):
            proof = accepted_proof(); proof['samples'][0][key] = value
            with self.subTest(key=key), self.assertRaisesRegex(RuntimeError, 'selected 8 mm Height color'):
                gate.accepted_height_band(proof, 2)

    def test_a_multi_sample_drag_cannot_claim_a_single_height_click(self):
        proof = accepted_proof(); proof['samples'] *= 2; proof['sample_count'] = 2
        with self.assertRaisesRegex(RuntimeError, 'exactly one accepted'):
            gate.accepted_height_band(proof, 2)

    def test_nonfinite_local_coordinates_are_rejected(self):
        proof = accepted_proof(); proof['samples'][0]['p0'][0] = float('nan')
        with self.assertRaisesRegex(RuntimeError, 'invalid'):
            gate.accepted_height_band(proof, 2)


class RawHeightBindingTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix='accepted-height-contract-')
        self.addCleanup(temporary.cleanup)
        self.directory = Path(temporary.name)
        self.protocol = self.directory/'protocol.jsonl'; self.profile = self.directory/'paint.profile.log'
        proof = accepted_proof(); down_state = committed_state()
        down_state['painter']['accepted_height_input'] = proof
        state = committed_state()
        self.rows = []
        for number, (operation, reply) in enumerate((
                ({'op': 'mouse', 'event': 'left_down', 'x': 10, 'y': 20}, down_state),
                ({'op': 'render'}, down_state),
                ({'op': 'mouse', 'event': 'left_up', 'x': 10, 'y': 20}, state),
                ({'op': 'state'}, state)), 1):
            request = dict(operation, native_pid=44, request_id=f'r{number:05d}')
            self.rows += [{'kind': 'request', 'value': {'command': 'gpu_paint_test', 'payload': request}},
                          {'kind': 'response', 'value': {'command': 'cmd_respone', 'payload': {
                              'code': 0, 'payload': {'native_pid': 44, 'request_id': request['request_id'], 'state': copy.deepcopy(reply)}}}}]
        self.receipt = {'down_request_id': 'r00001', 'up_request_id': 'r00003', 'committed_request_id': 'r00004',
                        'accepted_input': proof, 'band': gate.accepted_height_band(proof, 2),
                        'page_identity': [555], 'real_stroke': state['painter']['last_stroke']}
        self.lines = ['seq=1 pid=44 phase=gpu_paint_stroke_intent stroke_id=1 operation=paint target_state=2 height_range=1',
                      'seq=2 pid=44 phase=gpu_paint_height_batches stroke_id=1 accepted_input_count=1 roots=123 batches=4']

    def verify(self, **kwargs):
        self.protocol.write_text('\n'.join(json.dumps(row) for row in self.rows)+'\n', encoding='utf-8')
        self.profile.write_text('\n'.join(self.lines)+'\n', encoding='utf-8')
        return gate.audit_height_inputs(self.protocol, self.profile, 44, [self.receipt], 1, **kwargs)

    def test_actual_direct_session_reply_and_gpu_commit_need_no_queue_sealed_log(self):
        self.assertEqual(self.verify(), [self.receipt['band']])

    def test_natural_quit_acknowledgment_does_not_require_a_state_snapshot(self):
        self.rows += [
            {'kind': 'request', 'value': {'command': 'gpu_paint_test', 'payload': {
                'op': 'quit', 'native_pid': 44, 'request_id': 'r00005'}}},
            {'kind': 'response', 'value': {'command': 'cmd_respone', 'payload': {'code': 0, 'payload': {
                'quit_requested': True, 'native_pid': 44, 'request_id': 'r00005'}}}}]
        self.assertEqual(self.verify(), [self.receipt['band']])

    def test_down_up_and_commit_replies_cannot_omit_observed_state(self):
        original = copy.deepcopy(self.rows)
        for response in (1, 5, 7):
            self.rows = copy.deepcopy(original)
            del self.rows[response]['value']['payload']['payload']['state']
            with self.subTest(response=response), self.assertRaisesRegex(RuntimeError, 'require actual process-bound state'):
                self.verify()

    def test_summary_without_the_actual_down_reply_is_rejected(self):
        del self.rows[1]
        with self.assertRaisesRegex(RuntimeError, 'actual request/response'):
            self.verify()

    def test_another_process_cannot_supply_accepted_height_input(self):
        self.rows[1]['value']['payload']['payload']['native_pid'] = 45
        with self.assertRaisesRegex(RuntimeError, 'ownership/order'):
            self.verify()

    def test_summary_cannot_rewrite_the_actual_session_hash(self):
        self.receipt['accepted_input']['replay_input_hash'] += 1
        with self.assertRaisesRegex(RuntimeError, 'summary differs'):
            self.verify()

    def test_intervening_drag_cannot_claim_single_point_evidence(self):
        self.rows[2]['value']['payload'].update(op='mouse', event='drag', x=11, y=20, left=True)
        with self.assertRaisesRegex(RuntimeError, 'intervening mouse'):
            self.verify()

    def test_other_stroke_commit_cannot_certify_this_accepted_input(self):
        self.rows[-1]['value']['payload']['payload']['state']['painter']['last_stroke']['stroke_id'] = 2
        with self.assertRaisesRegex(RuntimeError, 'actual GPU commit route'):
            self.verify()

    def test_cpu_fallback_cannot_certify_gpu_height(self):
        self.rows[-1]['value']['payload']['payload']['state']['painter']['last_stroke']['commit_route'] = 'cpu_replay'
        with self.assertRaisesRegex(RuntimeError, 'actual GPU commit'):
            self.verify()

    def test_native_intent_wrong_target_is_rejected(self):
        self.lines[0] = self.lines[0].replace('target_state=2', 'target_state=3')
        with self.assertRaisesRegex(RuntimeError, 'native stroke intent'):
            self.verify()

    def test_later_painter_stroke_id_collision_requires_an_explicit_native_bound(self):
        self.lines.append('seq=11 pid=44 phase=gpu_paint_stroke_intent stroke_id=1 operation=paint target_state=1 height_range=0')
        with self.assertRaisesRegex(RuntimeError, 'native stroke intent'):
            self.verify()
        self.assertEqual(self.verify(native_seq_through=10), [self.receipt['band']])

    def test_native_bound_does_not_hide_a_wrong_intent_in_the_height_session(self):
        self.lines.append('seq=3 pid=44 phase=gpu_paint_stroke_intent stroke_id=1 operation=paint target_state=1 height_range=0')
        with self.assertRaisesRegex(RuntimeError, 'native stroke intent'):
            self.verify(native_seq_through=10)

    def test_native_batches_from_another_pid_cannot_certify_height(self):
        self.lines[1] = self.lines[1].replace('pid=44', 'pid=45')
        with self.assertRaisesRegex(RuntimeError, 'native Height batches'):
            self.verify()

    def test_multiple_accepted_height_builds_cannot_claim_one_click(self):
        self.lines.append(self.lines[1].replace('seq=2', 'seq=3'))
        with self.assertRaisesRegex(RuntimeError, 'one accepted nonempty input'):
            self.verify()

    def test_compact_physical_scale_is_rederived_from_native_profile(self):
        self.lines += ['seq=3 pid=44 phase=gpu_paint_compact_group_reuse result=complete working_revision=2 physical_groups=72548852 shared_groups=412001',
                       'seq=4 pid=44 phase=gpu_paint_root_display result=ready working_revision=2 compact_build_planned_groups=72548852 compact_build_actual_groups=412001 compact_build_failure_reason=none',
                       'seq=5 pid=45 phase=gpu_paint_root_display result=ready working_revision=3 compact_build_planned_groups=90000000 compact_build_actual_groups=1']
        self.verify()
        value = gate.compact_diagnostics(self.profile, 44)
        self.assertTrue(value['crossed_old_physical_group_threshold'])
        self.assertEqual(value['maximum_planned_physical_groups'], 72_548_852)
        self.assertEqual(value['builds'][0]['compiler_shared_groups'], 412001)
        self.assertEqual(value['compiler_records'][0]['physical_groups'], 72_548_852)
        self.assertEqual(value['profile_sha256'], sha256(self.profile))

    def test_completed_compiler_without_uploaded_root_display_remains_in_diagnostics(self):
        self.lines += ['seq=3 pid=44 phase=gpu_paint_compact_group_reuse result=complete working_revision=3 physical_groups=72548852 shared_groups=412001 reused_groups=72136851']
        self.verify()
        value = gate.compact_diagnostics(self.profile, 44)
        self.assertEqual(value['builds'], [])
        self.assertTrue(value['crossed_old_physical_group_threshold'])
        self.assertEqual(value['compiler_records'][0]['working_revision'], 3)
        self.assertEqual(value['profile_sha256'], sha256(self.profile))


class DensityMatchedFixtureTests(unittest.TestCase):
    def test_three_stroke_fixture_matches_retained_density_inputs(self):
        self.assertEqual(gate.HEIGHT_Y_FRACTIONS[3], (.742, .704, .81))
        self.assertEqual(gate.HEIGHT_Y_FRACTIONS[1], gate.HEIGHT_Y_FRACTIONS[3][:1])
        self.assertEqual(gate.HEIGHT_Y_FRACTIONS[2], gate.HEIGHT_Y_FRACTIONS[3][:2])

    def test_four_stroke_fixture_appends_the_fourth_band_after_dense_three(self):
        self.assertEqual(gate.HEIGHT_Y_FRACTIONS[4], gate.HEIGHT_Y_FRACTIONS[3]+(.611,))


class StageMemoryTests(unittest.TestCase):
    def samples(self):
        return [{'native_pid': 44, 'monotonic_s': t, 'resident_bytes': resident,
                 'private_bytes': private, 'lifetime_peak_resident_bytes': 1000,
                 'lifetime_peak_commit_bytes': 2000}
                for t, resident, private in ((1., 100, 200), (2., 200, 400), (3., 150, 300))]

    def test_cpu_process_private_and_resident_peaks_stay_distinct(self):
        value = gate.summarize_memory(self.samples(), 44, 1.5, 3.1)
        self.assertEqual(value['resident_before_bytes'], 100)
        self.assertEqual(value['sampled_peak_resident_bytes'], 200)
        self.assertEqual(value['sampled_peak_private_bytes'], 400)
        self.assertEqual(value['sampled_private_growth_bytes'], 200)
        self.assertEqual(value['lifetime_peak_commit_bytes'], 2000)
        self.assertFalse(value['physical_vram_measured'])

    def test_another_pid_memory_cannot_satisfy_this_stage(self):
        value = self.samples(); value[-1]['native_pid'] += 1
        with self.assertRaisesRegex(RuntimeError, 'another process'):
            gate.summarize_memory(value, 44, 1.5, 3.1)

    def test_missing_phase_samples_are_incomplete(self):
        with self.assertRaisesRegex(RuntimeError, 'No owned-process memory sample'):
            gate.summarize_memory(self.samples(), 44, 10., 11.)

    def test_exit_latency_limit_is_enforced(self):
        gate.verify_exit_limits({'production_exit': {'schema': 'production_exit_scene_and_model_ready_v1', 'elapsed_ms': 30_000},
                                 'memory': {'sampled_private_growth_bytes': 4 << 30}})


class NativeExitBindingTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix='native-exit-binding-')
        self.addCleanup(temporary.cleanup); self.directory = Path(temporary.name)
        self.protocol = self.directory/'protocol.jsonl'; self.profile = self.directory/'paint.profile.log'
        before = committed_state(); before.update(project_id=7, snapshot_time=6, paint_on=True, painter_on=True,
            project_page_state=0, scene={'present_count': 48, 'presented_frame_serial': 100})
        before['painter']['meshes'][0].update(committed_revision=4, source_facets=gate.FACETS, volume_id=74)
        before['painter']['meshes'][0]['model_annotation_timestamp'] = 1
        before['volumes'] = [{'object_id': 71, 'volume_id': 74, 'source_facets': gate.FACETS,
            'annotation_empty': True, 'annotation_bitstream_bits': 0,
            'annotation_hash_schema': 'fnv1a64_triangle_splitting_data_v1_le', 'annotation_hash': 111,
            'annotation_mapping_count': 0, 'annotation_used_state_bits': 256,
            'registry_annotation_target': 'mmu_segmentation',
            'annotation_token_valid': True, 'registry_annotation_token_valid': True,
            'annotation_token': 12345678, 'registry_annotation_token': 12345678,
            'paint_annotations': {'paint': {'annotation_timestamp': 1}}}]
        after = copy.deepcopy(before); after.update(paint_on=False, painter_on=False,
            scene={'present_count': 53, 'presented_frame_serial': 401})
        after['volumes'][0].update(annotation_empty=False, annotation_bitstream_bits=936_526_868,
            annotation_hash=222, annotation_mapping_count=2_014_348, annotation_token=87654321,
            registry_annotation_token=87654321)
        after['volumes'][0]['paint_annotations']['paint']['annotation_timestamp'] = 2
        self.protocol_rows = []
        for number, (operation, state) in enumerate(((
            {'op': 'state'}, before), ({'op': 'gizmo', 'target': 'none'}, after), ({'op': 'state'}, after)), 1):
            request_id = f'r{number:05d}'
            self.protocol_rows += [
                {'kind': 'request', 'value': {'command': 'gpu_paint_test', 'payload': dict(
                    operation, native_pid=44, request_id=request_id)}},
                {'kind': 'response', 'value': {'command': 'cmd_respone', 'payload': {'code': 0,
                    'payload': {'native_pid': 44, 'request_id': request_id, 'state': copy.deepcopy(state)}}}}]
        self.binding = {'baseline_request_id': 'r00001', 'exit_request_id': 'r00002',
                        'observed_request_id': 'r00003', 'exit_ordinal': 1, 'native_after_seq': 99}
        def event(seq, ts, phase, result, **values):
            return dict(seq=str(seq), ts_us=str(ts), pid='44', phase=phase, result=result,
                        **{key: str(value) for key, value in values.items()})
        self.events = [
            event(101, 1000000, 'gpu_paint_conversion', 'started', entering=0, object_id=71),
            event(102, 1010000, 'gpu_paint_conversion', 'waiting_scene', entering=0, object_id=71, after_present_count=48),
            event(103, 1011000, 'gpu_paint_page_project_coordinator', 'prepare_only_advanced',
                  project_id=7, object_id=71, volume_id=74, commit_revision=4, source_snapshot_time=6,
                  source_annotation_timestamp=1, private_worker_started=1, model_mutated=0, page_actions_dispatched=0),
            event(104, 1012000, 'gpu_paint_page_final_materialization', 'started', volume_id=74, commit_revision=4),
            event(105, 6300000, 'gpu_paint_scene_presentation', 'complete', presented=1, page_frame_complete=1,
                  frame_pending=0, present_count=49, frame_serial=200, presented_frame_serial=200),
            event(106, 28000000, 'gpu_paint_page_final_provider', 'ready', volume_id=74, commit_revision=4,
                  stage='complete', full_store_materialized_nodes=0, legacy_plan_materialized_nodes=0),
            event(107, 28050000, 'gpu_paint_page_final_materialization', 'ready', volume_id=74, commit_revision=4,
                  full_store_materialized_nodes=0, legacy_plan_materialized_nodes=0),
            event(108, 28060000, 'gpu_paint_page_project_coordinator', 'model_published', project_id=7, volume_id=74,
                  target=0, commit_revision=4, source_snapshot_time=6, current_snapshot_time=6,
                  legacy_annotation_published=1, page_authority_unchanged=1, annotation_timestamp=2),
            event(109, 28070000, 'gpu_paint_hierarchy_compatibility_project_coordinator', 'published', project_id=7,
                  object_id=71, volume_id=74, commit_revision=4, source_snapshot_time=6, current_snapshot_time=6,
                  live_annotation_timestamp=1, compatibility_status='published', publication_stage='complete',
                  stale_reason='none', gui_thread=1, legacy_annotation_published=1, entry_released=1, cpu_full_materialization=0),
            event(110, 29091639, 'gpu_paint_conversion', 'ready', entering=0, object_id=71,
                  scene_presented=1, scene_present_count=52, presented_frame_serial=400),
            event(100, 1000000, 'gpu_paint_page_project_coordinator', 'accepted',
                  project_id=7, object_id=71, volume_id=74, commit_revision=4,
                  source_snapshot_time=6, current_snapshot_time=6, prepared_reused=0,
                  preparation_retiring=0, authority_retained=1, model_mutated=0)]

    def receipt(self):
        self.protocol.write_text('\n'.join(json.dumps(row) for row in self.protocol_rows)+'\n', encoding='utf-8')
        self.profile.write_text('\n'.join(' '.join(key+'='+value for key, value in row.items())
            for row in sorted(self.events, key=lambda row: int(row['seq'])))+'\n', encoding='utf-8')
        return gate.native_exit_receipt(self.protocol, self.profile, 44, self.binding)

    def test_native_conversion_time_requires_complete_scene_and_current_model_publication(self):
        result = self.receipt()
        self.assertEqual(result['elapsed_ms'], 28091.639)
        self.assertEqual(result['first_complete_scene_ms'], 5300.)
        self.assertEqual(result['commit_revision'], 4)
        self.assertEqual(result['baseline_annotation_timestamp'], 1)
        self.assertEqual(result['published_annotation_timestamp'], 2)
        self.assertEqual(result['evidence_rows']['model_published']['seq'], '108')

    def test_missing_native_ready_cannot_use_external_command_completion(self):
        del self.events[9]
        with self.assertRaisesRegex(RuntimeError, 'ready event'):
            self.receipt()

    def test_duplicate_ready_events_cannot_choose_the_fastest_one(self):
        self.events.append(dict(self.events[9], seq='111'))
        with self.assertRaisesRegex(RuntimeError, 'ready event'):
            self.receipt()

    def test_reversed_native_timestamps_are_rejected(self):
        self.events[9]['ts_us'] = '999999'
        with self.assertRaisesRegex(RuntimeError, 'reversed'):
            self.receipt()

    def test_other_object_ready_cannot_certify_this_exit(self):
        self.events[9]['object_id'] = '72'
        with self.assertRaisesRegex(RuntimeError, 'mismatched native exit ready'):
            self.receipt()

    def test_other_pid_cannot_supply_a_native_exit(self):
        for row in self.events: row['pid'] = '45'
        with self.assertRaisesRegex(RuntimeError, 'native exit start'):
            self.receipt()

    def test_exit_ordinal_must_match_actual_toolbar_request(self):
        self.binding['exit_ordinal'] = 2
        with self.assertRaisesRegex(RuntimeError, 'ordinal differs'):
            self.receipt()

    def test_native_start_cannot_precede_the_frozen_baseline(self):
        self.binding['native_after_seq'] = 101
        with self.assertRaisesRegex(RuntimeError, 'precedes its current baseline'):
            self.receipt()

    def test_final_ready_without_model_published_is_rejected(self):
        del self.events[7]
        with self.assertRaisesRegex(RuntimeError, 'model_published'):
            self.receipt()

    def test_wrong_model_revision_is_rejected(self):
        self.events[7]['commit_revision'] = '3'
        with self.assertRaisesRegex(RuntimeError, 'model_published'):
            self.receipt()

    def test_changed_source_snapshot_cannot_publish_as_current_baseline(self):
        self.events[7]['source_snapshot_time'] = '5'
        with self.assertRaisesRegex(RuntimeError, 'model_published'):
            self.receipt()

    def test_changed_old_annotation_timestamp_is_rejected(self):
        self.events[8]['live_annotation_timestamp'] = '0'
        with self.assertRaisesRegex(RuntimeError, 'compatibility_project_coordinator/published'):
            self.receipt()

    def test_scene_without_complete_page_ack_is_rejected(self):
        self.events[4]['page_frame_complete'] = '0'
        with self.assertRaisesRegex(RuntimeError, 'complete Scene frame'):
            self.receipt()

    def test_model_publication_before_scene_ack_is_rejected(self):
        self.events[7]['seq'] = '104'
        with self.assertRaisesRegex(RuntimeError, 'publish Model only after complete Scene'):
            self.receipt()

    def test_private_producer_started_after_scene_is_not_overlap(self):
        self.events[3].update(seq='106', ts_us='6400000')
        with self.assertRaisesRegex(RuntimeError, 'prepare privately before Scene ACK'):
            self.receipt()

    def test_prepare_only_may_not_mutate_model_or_dispatch_page_actions(self):
        for key in ('model_mutated', 'page_actions_dispatched'):
            original = self.events[2][key]; self.events[2][key] = '1'
            with self.subTest(key=key), self.assertRaisesRegex(RuntimeError, 'private prepare-only'):
                self.receipt()
            self.events[2][key] = original

    def test_summary_timing_tampering_cannot_override_raw_native_timestamps(self):
        actual = self.receipt()
        phase = {'exit_binding': self.binding, 'production_exit': dict(actual, elapsed_ms=1),
                 'elapsed_ms': 32000, 'external_observed_elapsed_ms': 32000,
                 'memory': {'sampled_private_growth_bytes': 0}}
        with self.assertRaisesRegex(RuntimeError, 'differ from raw native evidence'):
            gate.audit_exit_phase(self.protocol, self.profile, 44, phase)

    def test_external_observer_elapsed_is_retained_independently(self):
        phase = {'exit_binding': self.binding, 'production_exit': self.receipt(),
                 'elapsed_ms': 32000, 'external_observed_elapsed_ms': 32000,
                 'memory': {'sampled_private_growth_bytes': 4 << 30}}
        self.assertEqual(gate.audit_exit_phase(self.protocol, self.profile, 44, phase)['elapsed_ms'], 28091.639)
        phase['external_observed_elapsed_ms'] = 28091.639
        with self.assertRaisesRegex(RuntimeError, 'External command/observation'):
            gate.audit_exit_phase(self.protocol, self.profile, 44, phase)

    def test_same_close_handoff_prefix_is_included_in_the_30_second_limit(self):
        self.events[10]['ts_us'] = '500000'
        actual = self.receipt()
        self.assertEqual(actual['conversion_elapsed_ms'], 28091.639)
        self.assertEqual(actual['handoff_before_conversion_ms'], 500.)
        self.assertEqual(actual['elapsed_ms'], 28591.639)

    def test_handoff_work_cannot_be_moved_outside_the_engineering_limit(self):
        self.events[9]['ts_us'] = '30500000'
        self.events[10]['ts_us'] = '100000'
        actual = self.receipt()
        self.assertEqual(actual['conversion_elapsed_ms'], 29500.)
        self.assertEqual(actual['elapsed_ms'], 30400.)
        with self.assertRaisesRegex(RuntimeError, '30 s'):
            gate.verify_exit_limits({'production_exit': actual, 'memory': {'sampled_private_growth_bytes': 0}})

    def test_fresh_private_worker_may_start_before_conversion_started(self):
        self.events[3].update(seq='100', ts_us='1000000')
        self.events[10].update(seq='98', ts_us='990000')
        self.binding['native_after_seq'] = 97
        actual = self.receipt()
        self.assertEqual(actual['handoff_before_conversion_ms'], 10.)

    def prepared_candidate(self):
        self.events[10]['prepared_reused'] = '1'
        self.events[2].update(private_worker_started='0', candidate_ready='1')
        self.events[3].update(phase='gpu_paint_page_prepare', result='final_output_started', seq='90', ts_us='100000')
        self.events[5].update(seq='91', ts_us='200000')
        self.events[6].update(phase='gpu_paint_page_prepare', result='ready', seq='92', ts_us='210000',
            preparation_mode='page_final_packed', full_store_retained='0', model_mutated='0', history_mutated='0')

    def test_current_scope_can_reuse_a_private_candidate_completed_before_exit(self):
        self.prepared_candidate()
        actual = self.receipt()
        self.assertTrue(actual['prepared_reused'])
        self.assertEqual(actual['evidence_rows']['producer_started']['seq'], '90')
        self.assertEqual(actual['evidence_rows']['producer_ready']['seq'], '92')
        self.assertEqual(actual['elapsed_ms'], 28091.639)

    def test_current_scope_can_inherit_an_exact_private_worker_already_running(self):
        self.events[10]['preparation_retiring'] = '1'
        self.events[3].update(phase='gpu_paint_page_prepare', result='final_output_started', seq='90', ts_us='100000')
        actual = self.receipt()
        self.assertFalse(actual['prepared_reused'])
        self.assertTrue(actual['private_preparation_inherited'])
        self.assertEqual(actual['evidence_rows']['producer_started']['seq'], '90')

    def test_historical_candidate_without_current_handoff_reuse_proof_is_rejected(self):
        self.prepared_candidate(); self.events[10]['prepared_reused'] = '0'
        with self.assertRaisesRegex(RuntimeError, 'actual current-value private producer start'):
            self.receipt()

    def test_reused_candidate_requires_current_ready_candidate_scope(self):
        self.prepared_candidate(); self.events[2].update(candidate_ready='0', private_worker_started='1')
        with self.assertRaisesRegex(RuntimeError, 'current-baseline ready candidate proof'):
            self.receipt()

    def test_reused_candidate_cannot_use_another_revision_provider(self):
        self.prepared_candidate(); self.events[5]['commit_revision'] = '3'
        with self.assertRaisesRegex(RuntimeError, 'private PageFinal provider ready'):
            self.receipt()

    def test_current_source_annotation_token_must_match_target_observation(self):
        self.protocol_rows[1]['value']['payload']['payload']['state']['volumes'][0]['registry_annotation_token'] = 87654321
        with self.assertRaisesRegex(RuntimeError, 'source annotation token/timestamp'):
            self.receipt()

    def test_missing_same_close_accepted_cannot_choose_a_historical_fast_candidate(self):
        self.prepared_candidate(); del self.events[10]
        with self.assertRaisesRegex(RuntimeError, 'exact same-close accepted handoff'):
            self.receipt()

    def typed_history(self, value, active, stored=None, identity=88):
        snapshots = ([{'index': 0, 'timestamp': stored, 'snapshot_type': 6, 'model_id': 7,
                       'is_topmost': False, 'topmost_captured': False}] if stored is not None else [])
        snapshots.append({'index': len(snapshots), 'timestamp': active,
                          'snapshot_type': 6 if stored is not None else 1,
                          'model_id': 0, 'is_topmost': True, 'topmost_captured': False})
        value['application_history'] = {'schema': 'main_stack_snapshot_metadata_v1', 'stack_kind': 'main',
            'stack_identity': identity, 'active_snapshot_time': active, 'snapshot_count': len(snapshots),
            'tail_begin_index': 0, 'tail_limit': 8, 'snapshots': snapshots}

    def single_leaving_snapshot(self):
        for index in (1, 3, 5):
            self.protocol_rows[index]['value']['payload']['payload']['state']['volumes'][0]['paint_annotations']['paint']['annotation_object_id'] = 78
        before = self.protocol_rows[1]['value']['payload']['payload']['state']
        after = self.protocol_rows[5]['value']['payload']['payload']['state']
        self.typed_history(before, 6)
        after.update(snapshot_time=7, gizmo_name='none', gizmo_on=False, project_page_state=0)
        self.typed_history(after, 7, 6)
        self.events.append({'seq': '111', 'ts_us': '30000000', 'pid': '44',
            'phase': 'gpu_paint_application_undo_storage', 'result': 'stored', 'format': 'packed_bits_v1',
            'object_id': '78', 'annotation_timestamp': '2', 'snapshot_time': '6',
            'mapping_count': '2014348', 'bit_count': '936526868', 'used_state_count': '256',
            'serialized_bytes': '133180731', 'full_payload_staging_copies': '0'})

    def test_exact_leaving_snapshot_can_advance_after_native_publication(self):
        self.single_leaving_snapshot()
        actual = self.receipt()
        self.assertEqual(actual['source_snapshot_time'], 6)
        self.assertEqual(actual['observed_snapshot_time'], 7)
        self.assertEqual(actual['leaving_snapshot']['packed_undo_event']['snapshot_time'], '6')
        self.assertEqual(actual['leaving_snapshot']['published_content']['annotation_hash'], 222)
        self.assertEqual(actual['evidence_rows']['model_published']['current_snapshot_time'], '6')

    def test_real_allocator_gap_is_bound_to_typed_leaving_not_baseline_plus_one(self):
        self.single_leaving_snapshot()
        after = self.protocol_rows[5]['value']['payload']['payload']['state']
        after['snapshot_time'] = 8; self.typed_history(after, 8, 7)
        self.events[-1]['snapshot_time'] = '7'
        actual = self.receipt()
        self.assertEqual(actual['observed_snapshot_time'], 8)
        self.assertEqual(actual['leaving_snapshot']['main_stack_proof']['stored_snapshot_time'], 7)
        self.assertEqual(actual['evidence_rows']['model_published']['current_snapshot_time'], '6')

    def test_advanced_snapshot_requires_typed_main_stack_metadata(self):
        self.single_leaving_snapshot()
        self.protocol_rows[5]['value']['payload']['payload']['state'].pop('application_history')
        with self.assertRaisesRegex(RuntimeError, 'MainStack identity/cursor'): self.receipt()

    def test_typed_leaving_rejects_another_stack_annotation_object_or_snapshot_type(self):
        self.single_leaving_snapshot(); original = copy.deepcopy(self.protocol_rows)
        for field in ('stack_identity', 'stack_kind', 'snapshot_type', 'annotation_object_id', 'captured'):
            self.protocol_rows = copy.deepcopy(original)
            value = self.protocol_rows[5]['value']['payload']['payload']['state']
            if field == 'stack_identity': value['application_history']['stack_identity'] += 1
            elif field == 'stack_kind': value['application_history']['stack_kind'] = 'gizmos'
            elif field == 'snapshot_type': value['application_history']['snapshots'][0]['snapshot_type'] = 0
            elif field == 'annotation_object_id': value['volumes'][0]['paint_annotations']['paint'][field] += 1
            else: value['application_history']['snapshots'][-1]['topmost_captured'] = True
            with self.subTest(field=field), self.assertRaises(RuntimeError): self.receipt()

    def test_typed_leaving_cannot_hide_an_extra_snapshot(self):
        self.single_leaving_snapshot(); after = self.protocol_rows[5]['value']['payload']['payload']['state']
        after['snapshot_time'] = 9; self.typed_history(after, 9, 8)
        history = after['application_history']; history['snapshots'].insert(0,
            {'index': 0, 'timestamp': 7, 'snapshot_type': 0, 'model_id': 7, 'is_topmost': False, 'topmost_captured': False})
        for index, item in enumerate(history['snapshots']): item['index'] = index
        history['snapshot_count'] = 3
        with self.assertRaisesRegex(RuntimeError, 'unexplained or multiple snapshot'): self.receipt()

    def test_exact_annotation_object_and_single_target_write_are_required(self):
        self.single_leaving_snapshot(); original = copy.deepcopy(self.events)
        self.events[-1]['object_id'] = '999'
        with self.assertRaisesRegex(RuntimeError, 'post-ready packed Undo'): self.receipt()
        self.events = copy.deepcopy(original); self.events.append(dict(self.events[-1], seq='112', snapshot_time='7'))
        with self.assertRaisesRegex(RuntimeError, 'post-ready packed Undo'): self.receipt()

    def retirement_queued(self):
        for event in self.events:
            event['seq'] = str(int(event['seq'])*10); event['tid'] = 'gui'
        self.events[10].update(preparation_retiring='1', prepared_reused='0')
        self.events[2].update(private_worker_started='0', candidate_ready='0')
        self.events[3].update(seq='1051', ts_us='6400000', tid='worker')
        def event(seq, phase, result, **fields):
            return dict(pid='44', tid='gui', seq=str(seq), ts_us=str(900000+seq), phase=phase, result=result,
                        **{key: str(value) for key, value in fields.items()})
        self.events.extend([
            event(990, 'gpu_paint_page_prepare', 'final_output_started', volume_id=74, commit_revision=4,
                  worker_thread_starts=1, maximum_candidates=1, gui_drives_next_slice=0, full_store_retained=0),
            event(995, 'gpu_paint_page_prepare', 'cancelled', reason='scene_handoff_superseded',
                  commit_revision=4, mesh_idx=0, worker_started=1, captured=1, candidate_ready=0, model_mutated=0, history_mutated=0),
            event(996, 'gpu_paint_page_prepare_memory', 'retired', boundary='gui_owners_retired',
                  volume_id=74, commit_revision=4, detached_worker_may_still_own_allocations=1),
            event(1005, 'gpu_paint_page_project_coordinator', 'preparation_retirement_pending',
                  project_id=7, volume_id=74, projection_started=0, compatibility_started=0,
                  cold_history_retiring=0, weak_retirement_barrier=1, authority_retained=1)])
        self.events[-1]['ts_us'] = '1000000'
        self.protocol_rows[1]['value']['payload']['payload']['state']['painter']['meshes'][0]['index'] = 0

    def test_explicit_retirement_queues_before_original_scene_without_claiming_early_worker(self):
        self.retirement_queued(); actual = self.receipt()
        self.assertTrue(actual['retirement_barrier_queued'])
        self.assertFalse(actual['private_producer_started_before_first_scene'])
        self.assertEqual(actual['first_complete_scene_ms'], 5300.)
        self.assertEqual(actual['elapsed_ms'], 28091.639)

    def test_queued_retirement_requires_barrier_cancel_and_retired_ownership(self):
        self.retirement_queued(); original = copy.deepcopy(self.events)
        for result in ('preparation_retirement_pending', 'cancelled', 'retired'):
            self.events = [row for row in original if row['result'] != result]
            with self.subTest(result=result), self.assertRaises(RuntimeError): self.receipt()

    def test_queued_retirement_rejects_wrong_baseline_or_authority(self):
        self.retirement_queued(); original = copy.deepcopy(self.events)
        for key in ('volume_id', 'project_id', 'projection_started', 'compatibility_started', 'authority_retained', 'weak_retirement_barrier'):
            self.events = copy.deepcopy(original); self.events[-1][key] = '999'
            with self.subTest(key=key), self.assertRaises(RuntimeError): self.receipt()

    def test_queued_retirement_rejects_foreign_old_worker_or_new_worker_before_prepare(self):
        self.retirement_queued(); original = copy.deepcopy(self.events)
        self.events[-4]['commit_revision'] = '3'
        with self.assertRaises(RuntimeError): self.receipt()
        self.events = copy.deepcopy(original); self.events[3]['seq'] = '1029'
        with self.assertRaises(RuntimeError): self.receipt()

    def test_observed_snapshot_cannot_advance_without_actual_packed_undo_storage(self):
        self.single_leaving_snapshot(); self.events.pop()
        with self.assertRaisesRegex(RuntimeError, 'lacks its exact post-ready packed Undo event'):
            self.receipt()

    def test_observed_snapshot_multiple_hops_are_rejected(self):
        self.single_leaving_snapshot()
        self.protocol_rows[5]['value']['payload']['payload']['state']['snapshot_time'] = 8
        with self.assertRaisesRegex(RuntimeError, 'MainStack identity/cursor'):
            self.receipt()

    def test_snapshot_sequence_cannot_reverse_even_if_it_returns_to_the_baseline(self):
        self.protocol_rows[3]['value']['payload']['payload']['state']['snapshot_time'] = 7
        with self.assertRaisesRegex(RuntimeError, 'reversed or multiple snapshot'):
            self.receipt()

    def test_leaving_snapshot_undo_event_must_follow_native_ready(self):
        self.single_leaving_snapshot(); self.events[-1].update(seq='109', ts_us='28080000')
        with self.assertRaisesRegex(RuntimeError, 'lacks its exact post-ready packed Undo event'):
            self.receipt()

    def test_leaving_snapshot_storage_must_match_exact_published_annotation(self):
        self.single_leaving_snapshot()
        for key in ('snapshot_time', 'annotation_timestamp', 'mapping_count', 'bit_count', 'used_state_count'):
            previous = self.events[-1][key]; self.events[-1][key] = str(int(previous)+1)
            with self.subTest(key=key), self.assertRaisesRegex(RuntimeError, 'lacks its exact post-ready packed Undo event'):
                self.receipt()
            self.events[-1][key] = previous

    def test_leave_snapshot_cannot_change_the_published_content_or_token(self):
        self.single_leaving_snapshot()
        self.protocol_rows[5]['value']['payload']['payload']['state']['volumes'][0]['annotation_token'] += 1
        with self.assertRaisesRegex(RuntimeError, 'changed published content/token/volume'):
            self.receipt()

    def test_an_intervening_mutator_cannot_explain_a_new_snapshot(self):
        self.single_leaving_snapshot()
        self.protocol_rows[4:4] = [{'kind': 'request', 'value': {'command': 'gpu_paint_test',
            'payload': {'native_pid': 44, 'request_id': 'r00009', 'op': 'undo'}}}]
        with self.assertRaisesRegex(RuntimeError, 'mutating request intervened'):
            self.receipt()

    def test_an_intervening_legacy_project_command_cannot_hide_from_snapshot_audit(self):
        self.single_leaving_snapshot()
        self.protocol_rows[4:4] = [{'kind': 'request', 'value': {'command': 'trigger_load_project2',
            'payload': {'file': 'another-project.3mf'}}}]
        with self.assertRaisesRegex(RuntimeError, 'mutating request intervened'):
            self.receipt()

    def test_a_leaving_snapshot_cannot_advance_before_publication(self):
        self.single_leaving_snapshot()
        state = self.protocol_rows[3]['value']['payload']['payload']['state']
        state['snapshot_time'] = 7; state['project_page_state'] = 1
        with self.assertRaisesRegex(RuntimeError, 'changed published content/token/volume or preceded publication'):
            self.receipt()
        with self.assertRaisesRegex(RuntimeError, '30 s'):
            gate.verify_exit_limits({'production_exit': {'schema': 'production_exit_scene_and_model_ready_v1', 'elapsed_ms': 30_001},
                                     'memory': {'sampled_private_growth_bytes': 0}})

    def test_exit_memory_growth_limit_is_enforced_independently(self):
        with self.assertRaisesRegex(RuntimeError, '4 GiB'):
            gate.verify_exit_limits({'production_exit': {'schema': 'production_exit_scene_and_model_ready_v1', 'elapsed_ms': 1},
                                     'memory': {'sampled_private_growth_bytes': (4 << 30)+1}})

    def test_external_observation_time_cannot_replace_native_completion_evidence(self):
        with self.assertRaisesRegex(RuntimeError, 'requires actual native'):
            gate.verify_exit_limits({'elapsed_ms': 1, 'memory': {'sampled_private_growth_bytes': 0}})

    def test_native_time_is_independent_of_external_observer_scan_cost(self):
        gate.verify_exit_limits({'elapsed_ms': 32_000, 'external_observed_elapsed_ms': 32_000,
                                 'production_exit': {'schema': 'production_exit_scene_and_model_ready_v1', 'elapsed_ms': 29_000},
                                 'memory': {'sampled_private_growth_bytes': 4 << 30}})


class ActualHistoryBoundaryTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix='height-history-contract-')
        self.addCleanup(self.temporary.cleanup)
        self.directory = Path(self.temporary.name)
        self.protocol = self.directory/'protocol.jsonl'
        self.profile = self.directory/'paint.profile.log'
        self.fixture(3)

    def fixture(self, count):
        self.rows = []; self.native = []; self.states = {}; self.sequence = 0
        def state(value, snapshot, *, empty=False):
            return {'native_pid': 44, 'project_id': 7, 'snapshot_time': snapshot,
                'paint_on': True, 'can_undo': not empty, 'can_redo': True,
                'volumes': [{'object_id': 71, 'volume_id': 74, 'source_facets': gate.FACETS,
                    'annotation_empty': empty, 'annotation_hash': value+100,
                    'annotation_token': value+200, 'annotation_bitstream_bits': 0 if empty else 128,
                    'annotation_mapping_count': 0 if empty else 4, 'annotation_used_state_bits': 256}],
                'painter': {'busy': False, 'failed': False, 'history_pending': False,
                    'meshes': [{'residency_semantic_valid': True, 'residency_semantic': {'visible_hash': value}}]}}
        def add(op, value):
            self.sequence += 1; request_id = f'r{self.sequence:05d}'
            value = copy.deepcopy(value)
            self.rows += [{'kind': 'request', 'value': {'command': 'gpu_paint_test',
                'payload': {'native_pid': 44, 'request_id': request_id, 'op': op}}},
                {'kind': 'response', 'value': {'command': 'cmd_respone', 'payload': {'code': 0,
                    'payload': {'native_pid': 44, 'request_id': request_id, 'state': value}}}}]
            self.states[request_id] = value
            return request_id
        def native_pair(direction, source, target, boundaries):
            seq = len(self.native)+1
            self.native += [dict(seq=seq, ts_us=seq*100, pid=44,
                phase='gpu_paint_application_history_navigation', result='requested', direction=direction,
                source_snapshot_time=source, target_snapshot_time=target,
                target_snapshot_type=1 if direction == 'undo' else -1,
                entering_boundaries=boundaries, leaving_boundaries=boundaries),
                dict(seq=seq+1, ts_us=(seq+1)*100, pid=44,
                     phase='gpu_paint_application_history_timing', boundary='application_restore_complete',
                     direction=direction, source_snapshot_time=source, target_snapshot_time=target)]
        initial = state(10, 3, empty=True)
        self.binding = {'schema': 'actual_height_live_and_grouped_history_v1', 'initial_request_id': add('state', initial)}
        self.receipts = []
        committed = []
        for ordinal in range(count):
            value = state(11+ordinal, 4+ordinal); committed.append(value)
            self.receipts.append({'down_request_id': add('mouse', initial), 'committed_request_id': add('state', value)})
        final = committed[-1]
        predecessor = copy.deepcopy(committed[-2] if count > 1 else initial); predecessor['can_redo'] = True
        def round_trip(before, undone, redone, boundaries):
            after_seq = len(self.native)
            result = {'before_request_id': add('state', before), 'undo_request_id': add('undo', undone),
                      'undone_request_id': add('state', undone), 'redo_request_id': add('redo', redone),
                      'redone_request_id': add('state', redone), 'native_after_seq': after_seq}
            native_pair('undo', before['snapshot_time'], undone['snapshot_time'], boundaries)
            native_pair('redo', undone['snapshot_time'], redone['snapshot_time'], boundaries)
            result['native_through_seq'] = len(self.native)
            return result
        self.binding['live_stroke'] = round_trip(final, predecessor, final, 0)
        self.exit = {'baseline_request_id': add('state', final), 'observed_request_id': add('state', final)}
        reopened = copy.deepcopy(final); reopened['snapshot_time'] = count+5
        redone = copy.deepcopy(final); redone['snapshot_time'] = count+6
        self.binding['grouped_session'] = round_trip(reopened, initial, redone, 1)

    def audit(self):
        self.protocol.write_text('\n'.join(json.dumps(row) for row in self.rows)+'\n', encoding='utf-8')
        self.profile.write_text('\n'.join(' '.join(f'{key}={value}' for key, value in row.items())
                                        for row in self.native)+'\n', encoding='utf-8')
        return gate.audit_height_history(self.protocol, self.profile, 44, self.binding, self.receipts, self.exit)

    def test_exact_live_stroke_and_reduced_session_round_trips_pass_for_all_counts(self):
        for count in gate.STROKE_COUNTS:
            with self.subTest(count=count):
                self.fixture(count); value = self.audit()
                self.assertEqual(value['initial_page_identity'], [10])
                self.assertEqual(value['final_page_identity'], [10+count])
                self.assertEqual(value['grouped_session']['undone_identity'], [10])
                self.assertEqual(value['live_stroke']['undone_identity'], [9+count] if count > 1 else [10])

    def test_a_grouped_undo_cannot_substitute_for_live_stroke_undo(self):
        self.states[self.binding['live_stroke']['undone_request_id']]['painter']['meshes'][0]['residency_semantic']['visible_hash'] = 10
        with self.assertRaisesRegex(RuntimeError, 'wrong live-stroke or grouped-session Page'):
            self.audit()

    def test_a_live_penultimate_value_cannot_substitute_for_grouped_original(self):
        self.states[self.binding['grouped_session']['undone_request_id']]['painter']['meshes'][0]['residency_semantic']['visible_hash'] = 12
        with self.assertRaisesRegex(RuntimeError, 'wrong live-stroke or grouped-session Page'):
            self.audit()

    def test_initial_identity_must_precede_the_first_accepted_height_input(self):
        self.binding['initial_request_id'] = self.binding['grouped_session']['undone_request_id']
        with self.assertRaisesRegex(RuntimeError, 'before the first Height stroke'):
            self.audit()

    def test_exact_published_annotation_must_survive_grouped_redo(self):
        self.states[self.binding['grouped_session']['redone_request_id']]['volumes'][0]['annotation_hash'] += 1
        with self.assertRaisesRegex(RuntimeError, 'exact original or published annotation'):
            self.audit()

    def test_native_restore_completion_is_mandatory(self):
        self.native.pop()
        with self.assertRaisesRegex(RuntimeError, 'did not finish its native'):
            self.audit()

    def test_native_history_target_must_match_observed_snapshot_cursor(self):
        self.native[0]['target_snapshot_time'] += 1
        with self.assertRaisesRegex(RuntimeError, 'target disagrees'):
            self.audit()

    def test_live_stroke_cannot_cross_a_reduced_session_boundary(self):
        self.native[0]['entering_boundaries'] = 1
        with self.assertRaisesRegex(RuntimeError, 'wrong live-stroke or reduced-session boundaries'):
            self.audit()

    def test_grouped_session_must_cross_both_enter_and_leave_boundaries(self):
        self.native[4]['leaving_boundaries'] = 0
        with self.assertRaisesRegex(RuntimeError, 'wrong live-stroke or reduced-session boundaries'):
            self.audit()

    def test_fake_read_only_undo_request_is_rejected(self):
        request_id = self.binding['live_stroke']['undo_request_id']
        for row in self.rows:
            if row['kind'] == 'request' and row['value']['payload']['request_id'] == request_id:
                row['value']['payload']['op'] = 'state'
        with self.assertRaisesRegex(RuntimeError, 'actual Plater Undo then Redo'):
            self.audit()

    def test_intervening_mutation_cannot_manufacture_an_undo_result(self):
        target = self.binding['live_stroke']['undone_request_id']
        index = next(i for i, row in enumerate(self.rows) if row['kind'] == 'request' and
                     row['value']['payload']['request_id'] == target)
        self.rows.insert(index, {'kind': 'request', 'value': {'command': 'trigger_load_project2', 'payload': {}}})
        with self.assertRaisesRegex(RuntimeError, 'different mutating action'):
            self.audit()

    def test_missing_extra_live_history_phase_cannot_be_hidden_in_exit_order(self):
        self.exit['baseline_request_id'] = self.binding['live_stroke']['before_request_id']
        with self.assertRaisesRegex(RuntimeError, 'bracket the actual toolbar exit'):
            self.audit()

    def test_native_wrong_process_cannot_certify_history(self):
        self.native[1]['pid'] = 45
        with self.assertRaisesRegex(RuntimeError, 'did not finish its native'):
            self.audit()

    def test_source_geometry_change_cannot_claim_restored_paint(self):
        self.states[self.binding['live_stroke']['undone_request_id']]['volumes'][0]['volume_id'] += 1
        with self.assertRaisesRegex(RuntimeError, 'source project/object/volume'):
            self.audit()


class LargeInventoryTests(unittest.TestCase):
    def report(self):
        return {'source_manifest_sha256': 'source', 'engineering_limits': copy.deepcopy(gate.ENGINEERING_LIMITS),
                'asset': {'source_facets': gate.FACETS, 'simplification': False}, 'cases': []}

    def test_empty_inventory_cannot_certify_large_height(self):
        result = gate.audit_report(self.report(), 'source', 'exe')
        self.assertEqual(result['status'], 'failed')
        self.assertTrue(any('1/2/3/4' in item for item in result['issues']))

    def test_source_mismatch_is_rejected(self):
        result = gate.audit_report(self.report(), 'different-source', 'exe')
        self.assertTrue(any('source digest' in item for item in result['issues']))

    def test_engineering_limits_cannot_be_raised_by_the_result(self):
        report = self.report(); report['engineering_limits']['exit_elapsed_ms'] = 120_000
        result = gate.audit_report(report, 'source', 'exe')
        self.assertTrue(any('engineering limits' in item for item in result['issues']))

    def test_simplified_asset_is_rejected(self):
        report = self.report(); report['asset']['simplification'] = True
        result = gate.audit_report(report, 'source', 'exe')
        self.assertTrue(any('unsimplified' in item for item in result['issues']))

    def test_focused_three_stroke_run_cannot_claim_full_stage(self):
        report = self.report(); report['cases'] = [{'id': 'gpu_height8_3_stroke_exit', 'stroke_count': 3, 'status': 'passed'}]
        result = gate.audit_report(report, 'source', 'exe')
        self.assertEqual(result['status'], 'failed')
        self.assertTrue(any('1/2/3/4' in item for item in result['issues']))

    def test_missing_external_stl_is_incomplete_evidence(self):
        with tempfile.TemporaryDirectory(prefix='height-missing-asset-') as folder:
            with self.assertRaises(gate.IncompleteEvidence):
                gate.validate_asset(Path(folder)/'missing.stl', gate.HERE/'assets_manifest.json')


class IsolatedProfileTests(unittest.TestCase):
    def test_four_colors_are_opt_in_and_old_two_color_profile_is_unchanged(self):
        with tempfile.TemporaryDirectory(prefix='height-palette-seed-') as folder:
            root = Path(folder); source = root/'resources/profiles'
            (source/'Creality').mkdir(parents=True)
            (source/'Creality'/'repository-preset.json').write_text('{}')
            (source/'Creality.json').write_text('{}')
            with mock.patch.object(gui_gate, 'ROOT', root):
                gui_gate.seed_profile(root/'default')
                gui_gate.seed_profile(root/'large', filament_colors=gate.COLORS)
            default = json.loads((root/'default/Creality.conf').read_text().split('\n# MD5')[0])
            large = json.loads((root/'large/Creality.conf').read_text().split('\n# MD5')[0])
            self.assertEqual(default['presets']['filament_colors'], '#00FF00;#FF0000')
            self.assertEqual(len(default['presets']['filaments']), 2)
            self.assertNotIn('orca_presets', default)
            self.assertEqual(large['presets']['filament_colors'], ';'.join(gate.COLORS))
            self.assertEqual(len(large['presets']['filaments']), 4)
            actual_machine_slots = large['orca_presets'][0]
            self.assertEqual(actual_machine_slots['machine'], 'Creality K2 Plus 0.4 nozzle')
            self.assertEqual(actual_machine_slots['filament_colors'], ','.join(gate.COLORS))
            for name in ('filament', 'filament_01', 'filament_02', 'filament_03'):
                self.assertEqual(actual_machine_slots[name], large['presets']['filaments'][0])
            self.assertNotIn('filament_04', actual_machine_slots)


class ActualUiSelectionTests(unittest.TestCase):
    def app(self):
        value = gate.HeightApplication.__new__(gate.HeightApplication)
        value.report = {}
        return value

    def state(self, selected, frame):
        return {'ui': {'frame': frame, 'rects': {'tool.height': {'selected': selected, 'enabled': True}}},
                'painter': {'cursor_type': 0}}

    def test_new_panel_focus_retry_requires_real_selected_result(self):
        app = self.app()
        with mock.patch.object(gui_gate.Application, 'click', side_effect=[self.state(False, 3), self.state(True, 6)]) as click:
            result = app.click('tool.height')
        self.assertTrue(result['ui']['rects']['tool.height']['selected'])
        self.assertEqual(click.call_count, 2)
        self.assertEqual(app.report['ui_selection_retries'][0]['observed_ui_frame'], 3)

    def test_retries_cannot_turn_an_unselected_product_item_into_success(self):
        app = self.app()
        with mock.patch.object(gui_gate.Application, 'click', return_value=self.state(False, 3)) as click:
            with self.assertRaisesRegex(RuntimeError, 'did not select.*three clicks'):
                app.click('tool.height')
        self.assertEqual(click.call_count, 3)


class FailedHeightRecoveryTests(unittest.TestCase):
    def test_failed_product_state_is_rejected_immediately_and_retained(self):
        with tempfile.TemporaryDirectory(prefix='height-failed-state-') as folder:
            app = gate.HeightApplication.__new__(gate.HeightApplication)
            app.report = {'status': 'failed'}; app.directory = Path(folder)
            app.sequence = 0; app.process = SimpleNamespace(pid=44); app.closing = False
            state = committed_state(); state['painter']['failed'] = True
            with mock.patch.object(app, 'request', return_value={'payload': {'state': state}}) as request:
                with self.assertRaisesRegex(gate.ProductPaintFailure, 'pending input is retained'):
                    app.op('render')
            self.assertEqual(request.call_count, 1)
            self.assertEqual(app.report['status'], 'failed')
            saved = json.loads((Path(folder)/'failure-state.json').read_text())
            self.assertEqual(saved['native_pid'], 44)
            self.assertTrue(saved['state']['painter']['failed'])

    def test_real_undo_cleanup_cannot_turn_a_failed_case_green(self):
        app = gate.HeightApplication.__new__(gate.HeightApplication)
        app.report = {'status': 'failed', 'error': {'message': 'retained failure'}}
        app.closing = False; app.process = SimpleNamespace(poll=lambda: None); app.channel = object()
        app.last_request_id = 'r00077'
        bad = committed_state(); bad['painter']['failed'] = True
        with mock.patch.object(app, 'state', side_effect=[bad, committed_state()]), \
                mock.patch.object(app, 'op') as command, \
                mock.patch.object(gui_gate.Application, 'close') as parent_close:
            app.close()
        self.assertEqual(command.call_args_list, [mock.call('undo'), mock.call('render')])
        parent_close.assert_called_once_with()
        self.assertEqual(app.report['status'], 'failed')
        self.assertEqual(app.report['error']['message'], 'retained failure')
        self.assertEqual(app.report['failed_case_cleanup'][0]['action'], 'actual_plater_undo')

    def test_failed_pending_input_is_not_polled_for_600_seconds_during_close(self):
        app = gate.HeightApplication.__new__(gate.HeightApplication)
        app.closing = True
        bad = committed_state(); bad['painter']['failed'] = True
        with mock.patch.object(app, 'state', return_value=bad), \
                mock.patch.object(gui_gate.Application, 'settled') as parent_settled:
            with self.assertRaisesRegex(RuntimeError, 'remains after actual Undo'):
                app.settled(paint=False)
        parent_settled.assert_not_called()

    def test_height_gesture_uses_exact_same_point_down_and_up_without_drag(self):
        app = gate.HeightApplication.__new__(gate.HeightApplication)
        app.sequence = 0; app.last_request_id = None
        state = committed_state(); state.update(
            selection_projected_corners=[[x, y] for x in (100, 500) for y in (100, 500) for _ in range(2)],
            canvas={'client_width': 1000, 'client_height': 1000, 'render_width': 1000, 'render_height': 1000})
        operations = []
        def op(name, **arguments):
            app.sequence += 1; app.last_request_id = f'r{app.sequence:05d}'
            operations.append(dict(arguments, op=name))
            value = copy.deepcopy(state)
            if arguments.get('event') == 'left_down':
                value['painter']['accepted_height_input'] = accepted_proof()
            return {'state': value}
        with mock.patch.object(app, 'settled', return_value=state), mock.patch.object(app, 'op', side_effect=op):
            _, receipt = app.height_stroke(.68, 2)
        mouse = [value for value in operations if value['op'] == 'mouse']
        self.assertEqual([value['event'] for value in mouse], ['move', 'left_down', 'left_up'])
        self.assertEqual([(value['x'], value['y']) for value in mouse], [(360, 372)]*3)
        self.assertEqual(receipt['band']['stroke_id'], 1)


class LargeLogicalCloseContracts(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(); self.addCleanup(temporary.cleanup)
        self.directory = Path(temporary.name)
        self.closed = dict(gizmo_name='none', gizmo_on=False, paint_on=False,
                           painter_on=False, cut_on=False, project_page_state=0,
                           camera={}, scene={'presented_frame_serial': 7})

    def app(self, states):
        app = gate.HeightApplication.__new__(gate.HeightApplication)
        app.closing = False; app.directory = self.directory
        app.state = mock.Mock(side_effect=states)
        app.op = mock.Mock()
        return app

    def test_large_actual_close_waits_readonly_past_off_ready_and_retained_slot(self):
        app = self.app([dict(self.closed, gizmo_name='painting', project_page_state=2),
                        dict(self.closed, gizmo_name='painting'), self.closed])
        with mock.patch.object(gate.time, 'sleep'):
            self.assertEqual(app.settled(paint=False, cut=False, logical_closed=True), self.closed)
        self.assertEqual(app.op.call_args_list, [mock.call('render')]*3)

    def test_ordinary_scene_capture_requires_logical_close_before_snapshot(self):
        app = self.app([self.closed]); app.settled = mock.Mock(return_value=self.closed)
        rgba = self.directory/'actual.rgba8'; rgba.write_bytes(b'1234')
        depth = self.directory/'actual.depth-f32'; depth.write_bytes(b'1234')
        snapshot = {'schema': 'actual_gui_preswap_rgba8_depth_f32_v1', 'frame_serial': 7,
                    'rgba_path': str(rgba), 'depth_path': str(depth)}
        app.op.side_effect = [None, {'snapshot': snapshot, 'state': self.closed}]
        gate.capture(app, self.directory, 'proof', 'front')
        app.settled.assert_called_once_with(paint=False, cut=False, logical_closed=True)
        self.assertEqual(app.op.call_args_list[-1], mock.call('snapshot', prefix=str(self.directory/'proof')))

    def test_ordinary_capture_never_reads_frame_before_real_manager_close(self):
        app = self.app([dict(self.closed, gizmo_name='painting', project_page_state=2)])
        with mock.patch.object(gate.time, 'monotonic', side_effect=[0., 0., 601.]), \
                mock.patch.object(gate.time, 'sleep'):
            with self.assertRaisesRegex(RuntimeError, 'never reached settled'):
                gate.capture(app, self.directory, 'proof', 'front')
        self.assertEqual(app.op.call_args_list, [mock.call('view', direction='front', fit='selection'), mock.call('render')])



class OrderedMemoryFenceTests(unittest.TestCase):
    """Exercise the actual sampler registry without querying or starting a GUI."""
    def setUp(self):
        import io
        self.process = mock.Mock(pid=44)
        self.process.poll.return_value = None
        self.sampler = gate.ProcessSampler(self.process, 'unused-offline-memory.jsonl')
        self.sampler.stream = io.StringIO()
        self.current = 999
        self.sampler.query_values = lambda: {'resident_bytes': self.current//2,
            'private_bytes': self.current, 'lifetime_peak_resident_bytes': 5000,
            'lifetime_peak_commit_bytes': 9000}
        self.sampler.sample_once = lambda: self.sampler._sample_once(self.sampler.query_values)
        self.clock = mock.patch.object(gate.time, 'monotonic', return_value=100.)
        self.clock.start(); self.addCleanup(self.clock.stop)
        self.utc = mock.patch.object(gate, 'utc_now', return_value='2026-10-22T00:00:00+00:00')
        self.utc.start(); self.addCleanup(self.utc.stop)
        self.sampler.sample_once()  # A same-tick pre-phase peak is not this phase.
        self.current = 100; self.sampler.begin_phase('enter')
        self.current = 400; self.sampler.sample_once()  # Mandatory inside peak.
        self.current = 200; self.summary = self.sampler.end_phase('enter')
        self.current = 2000; self.sampler.sample_once()  # Same-tick future peak.
        self.records = self.raw()
        self.evidence = {'schema': gate.MEMORY_STREAM_SCHEMA, 'records': len(self.records),
            'samples': len(self.sampler.rows), 'phase_fences': 2, 'query_errors': [], 'sampler_errors': []}
        self.phases = {'enter': {'memory': copy.deepcopy(self.summary),
            'started_utc': self.summary['phase_start_fence']['utc'],
            'finished_utc': self.summary['phase_end_fence']['utc'],
            'elapsed_ms': 0., 'readback_in_measurement': False}}

    def raw(self):
        return [json.loads(line) for line in self.sampler.stream.getvalue().splitlines()]

    def parse(self, records=None):
        return gate.parse_memory_stream(self.records if records is None else records, 44)

    def audit(self):
        return gate.audit_phase_memory(self.records, 44, self.evidence, self.phases)

    def reject(self, edit, pattern):
        records = copy.deepcopy(self.records); edit(records)
        with self.assertRaisesRegex(RuntimeError, pattern): self.parse(records)

    def test_actual_coarse_clock_reproduces_old_inclusive_count_and_peak_defect(self):
        legacy = gate.summarize_memory(self.sampler.rows, 44, 100., 100.)
        self.assertEqual(legacy['sample_count'], 5)
        self.assertEqual(legacy['sampled_peak_private_bytes'], 2000)
        self.assertEqual(self.summary['sample_count'], 3)
        self.assertEqual(self.summary['sampled_peak_private_bytes'], 400)

    def test_both_same_tick_boundaries_exclude_outside_samples(self):
        self.assertEqual(self.summary['private_before_bytes'], 100)
        self.assertEqual(self.summary['sampled_peak_private_bytes'], 400)
        self.assertEqual(self.summary['sampled_private_growth_bytes'], 300)

    def test_later_same_tick_sample_cannot_retroactively_change_sealed_phase(self):
        before = gate.summarize_fenced_memory(self.sampler.rows, 44, self.sampler.fences['enter'])
        self.current = 8000; self.sampler.sample_once()
        self.assertEqual(gate.summarize_fenced_memory(self.sampler.rows, 44, self.sampler.fences['enter']), before)

    def test_actual_inside_same_tick_peak_cannot_be_cropped(self):
        stream = self.parse()
        self.assertEqual(gate.summarize_fenced_memory(stream['samples'], 44, stream['phases']['enter']), self.summary)
        self.assertEqual(self.summary['sampled_peak_private_bytes'], 400)

    def test_persisted_json_roundtrip_audits_exact_actual_summary(self):
        self.assertEqual(self.audit()['record_count'], 7)
        self.assertEqual(len(self.audit()['samples']), 5)

    def test_sample_and_record_counts_are_distinct(self):
        self.evidence['samples'] = self.evidence['records']
        with self.assertRaisesRegex(RuntimeError, 'counts differ'): self.audit()

    def test_forged_summary_count_is_rejected(self):
        self.phases['enter']['memory']['sample_count'] -= 1
        with self.assertRaisesRegex(RuntimeError, 'Stage peak differs'): self.audit()

    def test_forged_summary_peak_is_rejected(self):
        self.phases['enter']['memory']['sampled_peak_private_bytes'] = 200
        with self.assertRaisesRegex(RuntimeError, 'Stage peak differs'): self.audit()

    def test_summary_only_cropped_prefix_is_rejected(self):
        self.phases['enter']['memory']['phase_end_fence']['sample_through_ordinal'] -= 1
        with self.assertRaisesRegex(RuntimeError, 'Stage peak differs'): self.audit()

    def test_raw_end_watermark_cannot_crop_preceding_peak(self):
        self.reject(lambda r: r[5].update(sample_through_ordinal=2), 'actual preceding samples')

    def test_raw_start_watermark_cannot_absorb_prephase_sample(self):
        self.reject(lambda r: r[1].update(sample_through_ordinal=0), 'actual preceding samples')

    def test_record_ordinal_gap_is_rejected(self):
        self.reject(lambda r: r[3].update(record_ordinal=9), 'record ordinals')

    def test_record_ordinal_duplicate_is_rejected(self):
        self.reject(lambda r: r[3].update(record_ordinal=3), 'record ordinals')

    def test_sample_ordinal_gap_is_rejected(self):
        self.reject(lambda r: r[3].update(sample_ordinal=9), 'sample ordinals')

    def test_foreign_pid_is_rejected(self):
        self.reject(lambda r: r[4].update(native_pid=45), 'another process')

    def test_reversed_observation_time_is_rejected(self):
        self.reject(lambda r: r[4].update(monotonic_s=99.), 'timestamps')

    def test_nan_observation_time_is_rejected(self):
        self.reject(lambda r: r[4].update(monotonic_s=float('nan')), 'timestamps')

    def test_unknown_stream_schema_is_rejected(self):
        self.reject(lambda r: r[0].update(schema='old_timestamp_only'), 'stream schema')

    def test_unknown_raw_record_type_is_rejected(self):
        self.reject(lambda r: r[4].update(record_type='arbitrary'), 'record type')

    def test_non_utc_timestamp_is_rejected(self):
        self.reject(lambda r: r[0].update(utc='2026-10-22T00:00:00+08:00'), 'not UTC')

    def test_timezone_free_timestamp_is_rejected(self):
        self.reject(lambda r: r[0].update(utc='2026-10-22T00:00:00'), 'not UTC')

    def test_utc_z_timestamp_is_accepted(self):
        for row in self.records: row['utc'] = '2026-10-22T00:00:00Z'
        self.assertEqual(len(self.parse()['phases']), 1)

    def test_missing_end_fence_is_rejected_even_with_same_tick_future_sample(self):
        records = copy.deepcopy(self.records); records.pop(5)
        for number,row in enumerate(records,1): row['record_ordinal'] = number
        with self.assertRaisesRegex(RuntimeError, 'missing samples or phase fences'): self.parse(records)

    def test_mismatched_phase_end_is_rejected(self):
        self.reject(lambda r: r[5].update(phase_id='other'), 'matching unique start')

    def test_overlapping_raw_phase_is_rejected(self):
        self.reject(lambda r: r[5].update(record_type='phase_start', phase_id='other'), 'overlap or repeat')

    def test_repeated_phase_name_is_rejected(self):
        records = copy.deepcopy(self.records)
        tail = copy.deepcopy(self.records[1:6])
        for row in tail:
            row['record_ordinal'] += len(records)-1
            if row['record_type']=='sample': row['sample_ordinal'] += 4
            else: row['sample_through_ordinal'] += 4
        records += tail
        with self.assertRaisesRegex(RuntimeError, 'overlap or repeat'): self.parse(records)

    def test_fence_inventory_must_equal_business_phase_inventory(self):
        self.phases['extra'] = copy.deepcopy(self.phases['enter'])
        with self.assertRaisesRegex(RuntimeError, 'phase inventory'): self.audit()

    def test_phase_elapsed_cannot_differ_from_actual_raw_fences(self):
        self.phases['enter']['elapsed_ms'] = -1.
        with self.assertRaisesRegex(RuntimeError, 'sealed timing'): self.audit()

    def test_at_least_two_mandatory_samples_are_required(self):
        records = copy.deepcopy(self.records)
        records = [records[1], records[2], records[5]]
        for i,row in enumerate(records,1): row['record_ordinal'] = i
        records[0]['sample_through_ordinal'] = 0
        records[1]['sample_ordinal'] = 1
        records[2]['sample_through_ordinal'] = 1
        with self.assertRaisesRegex(RuntimeError, 'No owned-process memory sample'): self.parse(records)

    def test_failing_start_query_prevents_business_action(self):
        self.sampler.query_values = lambda: None
        app = SimpleNamespace(state=lambda: {'host_memory': {}})
        case = {'phases': []}
        with self.assertRaisesRegex(RuntimeError, 'phase-start.*query failed'):
            with gate.phase(app, self.sampler, case, 'failed_start'):
                self.fail('Business must not execute without mandatory initial observation')
        self.assertEqual(case['phases'], [])

    def test_failing_end_query_does_not_write_success_fence(self):
        self.sampler.begin_phase('failed_end')
        self.sampler.query_values = lambda: None
        with self.assertRaisesRegex(RuntimeError, 'phase-end.*query failed'):
            self.sampler.end_phase('failed_end')
        self.assertNotIn('end', self.sampler.fences['failed_end'])

    def test_sampling_failure_preserves_original_product_failure(self):
        app = SimpleNamespace(state=lambda: {'host_memory': {}})
        case = {'phases': []}
        with self.assertRaisesRegex(gate.ProductPaintFailure, 'original product error'):
            with gate.phase(app, self.sampler, case, 'failed_product'):
                self.sampler.query_values = lambda: None
                raise gate.ProductPaintFailure('original product error')
        self.assertIn('phase-end', case['phases'][0]['memory_evidence_error']['message'])
        self.assertNotIn('memory', case['phases'][0])

    def test_sampling_failure_without_product_failure_is_not_success(self):
        app = SimpleNamespace(state=lambda: {'host_memory': {}})
        case = {'phases': []}
        with self.assertRaisesRegex(RuntimeError, 'phase-end.*query failed'):
            with gate.phase(app, self.sampler, case, 'failed_sampling'):
                self.sampler.query_values = lambda: None
        self.assertIn('memory_evidence_error', case['phases'][0])

    def test_query_and_append_cannot_straddle_phase_fence(self):
        import threading
        entered, release, fence_done = threading.Event(), threading.Event(), threading.Event()
        failures = []
        def slow_query():
            entered.set()
            if not release.wait(2): raise RuntimeError('Offline query synchronization timed out')
            return self.sampler.query_values()
        def query():
            try: self.sampler._sample_once(slow_query)
            except BaseException as error: failures.append(error)
        def fence():
            try: self.sampler.begin_phase('after_slow_query')
            except BaseException as error: failures.append(error)
            finally: fence_done.set()
        a, b = threading.Thread(target=query), threading.Thread(target=fence)
        a.start(); self.assertTrue(entered.wait(2)); b.start()
        try: self.assertFalse(fence_done.wait(.05))
        finally: release.set(); a.join(2); b.join(2)
        self.assertFalse(a.is_alive() or b.is_alive()); self.assertEqual(failures, [])
        records = self.raw()
        self.assertEqual([row['record_type'] for row in records[-3:]], ['sample','phase_start','sample'])

    def test_existing_owned_process_safety_guard_remains_enforced(self):
        self.current = gate.ENGINEERING_LIMITS['owned_process_private_safety_bytes']+1
        self.sampler.sample_once()
        self.process.terminate.assert_called_once_with()
        self.assertEqual(self.sampler.memory_guard_failure['native_pid'], 44)
        self.assertEqual(self.sampler.memory_guard_failure['reason'], 'owned_process_private_safety_limit')

    def test_raw_negative_memory_value_is_rejected(self):
        self.reject(lambda r: r[3].update(private_bytes=-1), 'Invalid CPU memory sample')

    def test_closed_child_cannot_supply_mandatory_phase_sample(self):
        self.process.poll.return_value = 0
        with self.assertRaisesRegex(RuntimeError, 'phase-start.*query failed'):
            self.sampler.begin_phase('after_exit')

    def test_nonempty_query_error_inventory_is_incomplete(self):
        self.evidence['query_errors'] = [5]
        with self.assertRaisesRegex(RuntimeError, 'sampling has query/background errors'): self.audit()

    def test_missing_query_error_inventory_is_incomplete(self):
        self.evidence.pop('query_errors')
        with self.assertRaisesRegex(RuntimeError, 'missing error inventory'): self.audit()

    def test_nonempty_background_error_inventory_is_incomplete(self):
        self.evidence['sampler_errors'] = [{'type': 'OSError', 'message': 'query failed'}]
        with self.assertRaisesRegex(RuntimeError, 'sampling has query/background errors'): self.audit()

    def test_missing_background_error_inventory_is_incomplete(self):
        self.evidence.pop('sampler_errors')
        with self.assertRaisesRegex(RuntimeError, 'missing error inventory'): self.audit()

    def test_actual_background_query_exception_cannot_hide_behind_successful_final_samples(self):
        self.sampler.sample_once = mock.Mock(side_effect=OSError('physical query failed'))
        self.sampler._run()
        self.assertTrue(self.sampler.stop_event.is_set())
        self.assertEqual(self.sampler.sampler_errors[0]['type'], 'OSError')
        self.sampler.sample_once = lambda: self.sampler._sample_once(self.sampler.query_values)
        self.sampler.begin_phase('recovered'); self.sampler.end_phase('recovered')
        self.assertIn('end', self.sampler.fences['recovered'])
        evidence = dict(self.evidence, sampler_errors=self.sampler.sampler_errors)
        with self.assertRaisesRegex(RuntimeError, 'sampling has query/background errors'):
            gate.audit_phase_memory(self.raw(),44,evidence,self.phases)

    def test_actual_background_flush_exception_is_persisted_as_failure(self):
        actual_flush = self.sampler.stream.flush
        with mock.patch.object(self.sampler.stream, 'flush', side_effect=OSError('raw flush failed')):
            self.sampler._run()
        self.assertEqual(self.sampler.sampler_errors[0]['message'], 'raw flush failed')
        self.sampler.begin_phase('recovered_flush'); self.sampler.end_phase('recovered_flush')
        self.assertIn('end',self.sampler.fences['recovered_flush'])
        self.assertTrue(self.sampler.sampler_errors)
        with self.assertRaisesRegex(RuntimeError, 'record ordinals'):
            self.parse(self.raw())

    def test_midphase_failed_query_does_not_disappear_after_end_recovers(self):
        self.sampler.begin_phase('query_recovery')
        with self.sampler.lock: self.sampler._query_failed_locked(5)
        self.sampler.end_phase('query_recovery')
        evidence = dict(self.evidence,query_errors=self.sampler.errors)
        with self.assertRaisesRegex(RuntimeError, 'sampling has query/background errors'):
            gate.audit_phase_memory(self.raw(),44,evidence,self.phases)

    def test_natural_child_exit_query_race_is_allowed_only_outside_phases(self):
        self.process.poll.return_value = 0
        with self.sampler.lock: self.sampler._query_failed_locked(5)
        self.assertEqual(self.sampler.errors,[])

    def test_live_child_query_error_is_not_an_exit_race(self):
        with self.sampler.lock: self.sampler._query_failed_locked(5)
        self.assertEqual(self.sampler.errors,[5])

    def test_active_phase_child_exit_query_race_remains_incomplete(self):
        self.sampler.begin_phase('active_query')
        self.process.poll.return_value = 0
        with self.sampler.lock: self.sampler._query_failed_locked(5)
        self.assertEqual(self.sampler.errors,[5])


if __name__ == '__main__':
    unittest.main()
