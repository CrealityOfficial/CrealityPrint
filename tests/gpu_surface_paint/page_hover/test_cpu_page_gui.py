"""CPU regressions for the real GUI diagnostic's evidence and seed selection."""
from array import array
import contextlib
import copy
import io
import json
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

from PIL import Image
import cpu_page_gui as driver


class SeedReference(unittest.TestCase):
    def test_actual_leaf_inside_an_independent_reference_ancestor(self):
        self.assertTrue(driver.seed_in_reference([5, 9, 0, 2], {5: [(1, 1)]}))

    def test_other_root_or_cell_is_not_an_oracle_seed(self):
        for seed in ([6, 9, 0, 2], [5, 10, 0, 2], [5, 0, 0, 0]):
            self.assertFalse(driver.seed_in_reference(seed, {5: [(1, 1)]}))

    def test_malformed_key_cannot_drive_the_fixed_oracle(self):
        for seed in ([5, 4, 0, 1], [5, 0, 0, 32], [True, 0, 0, 0], [5, 0, 0]):
            with self.subTest(seed=seed), self.assertRaisesRegex(RuntimeError, 'invalid actual seed|exceeds level'):
                driver.seed_in_reference(seed, {})

    def test_sample_inventory_is_bounded_and_independent(self):
        members = {index: [(0, 0)] for index in range(10000)}
        roots = driver.sampled_roots(members)
        self.assertLessEqual(len(roots), 1024)
        self.assertIn(1141818, roots)
        self.assertEqual(roots, sorted(set(roots)))


class ProjectionSeed(unittest.TestCase):
    def setUp(self):
        self.image = Image.new('RGB', (900, 300), (255, 120, 20))
        self.depth = (array('f', [.5])*(900*300)).tobytes()

    def test_choose_is_deterministic_without_using_candidate_members(self):
        points = [dict(root=8, x=700., y=110., depth=.5),
                  dict(root=4, x=720., y=120., depth=.5)]
        seed = driver.choose_projected_seed(points, self.image, self.depth)
        self.assertEqual((seed['root'], seed['x'], seed['y']), (4, 720, 120))

    def test_occluded_or_wrong_material_points_are_rejected(self):
        for image, depth in ((self.image, .6), (Image.new('RGB', (900, 300), 'blue'), .5)):
            with self.subTest(depth=depth), self.assertRaisesRegex(RuntimeError, 'no independently projected'):
                driver.choose_projected_seed([dict(root=4, x=720., y=120., depth=depth)], image, self.depth)

    def test_malformed_projection_is_not_silently_ignored(self):
        with self.assertRaisesRegex(RuntimeError, 'invalid projected'):
            driver.choose_projected_seed([dict(root=4, x=float('nan'), y=120., depth=.5)], self.image, self.depth)


def draw_receipt(frame=208, draws=1):
    return dict(frame_serial=frame, request=3, draws=draws, contour_buffer=4,
        source_mesh_revision=1, source_commit_revision=1, borrowed_position_buffer=2,
        borrowed_index_buffer=3, seed_key=[1141818, 0, 0, 0], selected=137147,
        edges=56345, drawn_edges=56345)


def ready_state():
    state = dict(engine='cpu_page', armed=True, ready=True, state='ready', request=3, current_request=3,
        source_current=True, selected=137147, processed=137147, edges=56345, drawn_edges=56345, draws=1, gpu_errors=0,
        seed_state=4, seed_key=[1141818, 0, 0, 0], unsupported_clip=False,
        borrowed_position_buffer=2, borrowed_index_buffer=3, page_archive_borrowed=True, shared_topology=True,
        physical_seed=[1141818, 0, 0, 0], source_commit_revision=1, source_mesh_revision=1, source_provenance=1,
        gpu_outline_buffer=4, draw_receipts=[draw_receipt()],
        host_peak_bytes=42000000, source_content_peak_bytes=2641304, configured_source_content_bytes=5263000,
        error='')
    state.update({key: 1. for key in driver.TIMINGS})
    return state


class CompleteReady(unittest.TestCase):
    def test_complete_current_draw_has_distinct_scope(self):
        state = ready_state()
        self.assertIs(driver.validate_ready(state), state)

    def test_partial_stale_wrong_scope_or_oversized_results_cannot_pass(self):
        mutations = [('ready', False), ('state', 'pending'), ('processed', 1), ('draws', 0),
            ('source_current', False), ('current_request', 2), ('current_request', True),
            ('seed_state', 2), ('unsupported_clip', True), ('gpu_errors', 1),
            ('page_archive_borrowed', False), ('borrowed_index_buffer', False), ('drawn_edges', 1),
            ('shared_topology', False),
            ('host_peak_bytes', 128*1024*1024+1), ('configured_source_content_bytes', 16*1024*1024+1),
            ('cpu_selection_ms', float('nan')), ('request_to_first_draw_ms', -1), ('error', 'cancelled')]
        for key, value in mutations:
            with self.subTest(key=key, value=value), self.assertRaises(RuntimeError):
                state = ready_state(); state[key] = value
                driver.validate_ready(state)

    def test_missing_timings_or_memory_evidence_cannot_pass(self):
        for key in driver.TIMINGS + ('host_peak_bytes', 'source_content_peak_bytes', 'current_request'):
            with self.subTest(key=key), self.assertRaises(RuntimeError):
                state = ready_state(); state.pop(key)
                driver.validate_ready(state)


class ExportEvidence(unittest.TestCase):
    def test_partial_export_is_rejected_before_reading_any_files(self):
        for mutation in ({'complete': False}, {'request': 2}, {'gpu_payload_audited': False},
                         {'member_count': 1}, {'contour_gpu_bytes': 1}):
            with self.subTest(mutation=mutation), self.assertRaises(RuntimeError):
                exported = dict(complete=True, request=3, material=4, seed_key=[1141818, 0, 0, 0],
                    member_count=137147, boundary_count=56345, gpu_payload_audited=True,
                    contour_gpu_bytes=56345*32)
                exported.update(mutation)
                driver.check_export(exported, ready_state(), None, None)


class ActualActivityEnvelope(unittest.TestCase):
    def test_real_activity_reply_reaches_both_pre_and_post_mouse_observations(self):
        # Minimal envelope excerpt from cpu-page-gui-first protocol r00068.
        # Application.op() unwraps payload; lightweight observations use activity.
        captured = dict(activity=dict(schema='gpu_paint_input_activity_v1', native_pid=36120,
            canvas=dict(client_height=992, client_width=1535, render_height=992, render_width=1535, scale=1.),
            scene=dict(frame_serial=208, present_count=38, presented_frame_serial=41)),
            completion='submitted; poll read-only state for actual settlement',
            native_pid=36120, request_id='r00068')
        class ReachedPresentation(RuntimeError):
            pass
        class App:
            def __init__(self, directory):
                self.directory = directory; self.activity_calls = 0; self.painter_snapshots = 0
                self.process = SimpleNamespace(pid=36120)
            def op(self, operation, **arguments):
                if operation == 'page_hover':
                    if arguments.get('action') == 'state':
                        value = ready_state(); value['draws'] = 1+self.painter_snapshots
                        value['draw_receipts'] = [draw_receipt(208+self.painter_snapshots, value['draws'])]
                        activity = copy.deepcopy(captured['activity'])
                        activity['scene']['frame_serial'] += self.painter_snapshots
                        return dict(page_hover=value, activity=activity)
                    return dict(page_hover=dict(armed=True, engine='cpu_page'))
                if operation == 'state':
                    self.activity_calls += 1
                    result = dict(captured)
                    result['activity'] = dict(captured['activity'])
                    return result
                if operation == 'snapshot':
                    self.painter_snapshots += 1
                    self.assertion = arguments
                    activity = copy.deepcopy(captured['activity']); activity['scene']['frame_serial'] += 1
                    return dict(snapshot=dict(n1_observation=painter_swap()), activity=activity)
                return {}
            def settled(self, **arguments):
                return dict(volumes=[dict(source_facets=8461756, annotation_empty=False)])
            def state(self):
                return dict(ui=dict(rects={'tool.fill': dict(enabled=True)}),
                            scene_volumes=[dict(n1_target=target())])
            def enter(self):
                pass
            def click(self, item):
                pass
        with tempfile.TemporaryDirectory() as temporary:
            output = Path(temporary); (output/'paint.profile.log').write_bytes(b'')
            app = App(output)
            report = dict(nonexclusive_diagnostic=True)
            image = Image.new('RGB', (1535, 992))
            with patch.object(driver, 'capture', side_effect=[({}, image, b''), ReachedPresentation()]), \
                 patch.object(driver, 'project_seed', return_value=dict(x=720, y=120)), \
                 patch.object(driver, 'wait_ready', return_value=ready_state()):
                try:
                    with self.assertRaises(ReachedPresentation):
                        driver.exercise(app, output, {}, {1141818: [(0, 0)]}, output, report)
                except KeyError as error:
                    self.fail('real activity envelope was incorrectly read as state: '+str(error))
                except RuntimeError as error:
                    self.fail('actual Painter swap must not require a Scene presentation increment: '+str(error))
            self.assertEqual(app.activity_calls, 1)
            self.assertEqual(app.painter_snapshots, 1)
            self.assertEqual(app.assertion['n1_consumer'], 'painter')
            self.assertEqual(app.assertion['expected_target'], target())
            self.assertIsNone(report['timing']['within_3s_observed'])
            self.assertEqual(report['timing']['timing_qualification'], 'shared_gpu_diagnostic_only')


def target():
    # Target IDs from the actual cpu-page-gui-second before.json.
    return dict(annotation_target='mmu', geometry_id='000000000000004e', instance=0,
                instance_id='0000000000000054', object='000000000000004b',
                project='0000000000000007', volume='000000000000004e')


def painter_swap():
    hx = lambda value: format(value, '016x')
    return dict(schema='n1_scalar_frame_v2', status='unavailable',
        reason='actual_page_body_unqualified',
        claims=dict(scalar_only=True, images_allocated=False, image_allocation_scope='observer_only',
                    N1_verified=False, I1_verified=False, scale_verified=False, acceptance_complete=False),
        frame=dict(scope='painter_swap_only', before_frame_serial=hx(208), before_present_count=hx(38),
            body_frame_serial=hx(209), pre_swap_frame_serial=hx(209), after_frame_serial=hx(209),
            after_presented_frame_serial=hx(41), after_present_count=hx(38),
            before_presented_frame_serial=hx(41), swap_frame_serial=hx(209),
            native_success_conjunction=True, swap_attempted=True, swap_succeeded=True, scene_frame_active=False),
        body=dict(consumer='painter', occurrences=1, route='unavailable', complete=False,
                  full_range=False, initialized=False, pending=False, wireframe=False),
        binding=dict(native_pid=36120, consumer='painter', target=target()))


class ActualPainterPresentation(unittest.TestCase):
    def test_scene_counters_stay_unchanged_for_actual_painter_swap(self):
        observed = painter_swap()
        validate = getattr(driver, 'validate_painter_presentation', lambda *_: None)
        self.assertIs(validate(observed, target(), 36120), observed)
        self.assertEqual(observed['status'], 'unavailable')
        self.assertFalse(observed['claims']['N1_verified'])

    def test_wrong_consumer_target_pending_wireframe_or_failed_swap_is_rejected(self):
        mutations = [('frame', 'swap_attempted', False), ('frame', 'swap_succeeded', False),
            ('frame', 'native_success_conjunction', False), ('frame', 'scene_frame_active', True),
            ('frame', 'swap_succeeded', 1), ('frame', 'scope', 'scene_presented'),
            ('frame', 'pre_swap_frame_serial', '000000000000006e'),
            ('frame', 'after_present_count', '0000000000000024'),
            ('body', 'consumer', 'scene'), ('body', 'occurrences', 2), ('body', 'pending', True),
            ('body', 'wireframe', True), ('binding', 'consumer', 'scene'), ('binding', 'native_pid', 44673),
            ('binding', 'target', dict(target(), volume='0000000000000055'))]
        for section, key, value in mutations:
            with self.subTest(section=section, key=key, value=value), self.assertRaises(RuntimeError):
                observed = painter_swap(); observed[section][key] = value
                driver.validate_painter_presentation(observed, target(), 36120)


def roi_witness():
    # GUI6 actual observations: before208/draw2, scalar209, autonomous after210/draw4.
    # New fixed-size native draw instrumentation supplies the exact row for209.
    before = dict(page_hover=ready_state(), activity=dict(schema='gpu_paint_input_activity_v1',
                  native_pid=36120, scene=dict(frame_serial=208)))
    before['page_hover'].update(draws=2, draw_receipts=[draw_receipt(208, 2)])
    snapshot = dict(snapshot=dict(n1_observation=painter_swap()),
                    activity=dict(schema='gpu_paint_input_activity_v1', native_pid=36120,
                                  scene=dict(frame_serial=209)))
    after = copy.deepcopy(before); after['activity']['scene']['frame_serial'] = 210
    after['page_hover'].update(draws=4, draw_receipts=[draw_receipt(209, 3), draw_receipt(210, 4)])
    return before, snapshot, after


def ring_window_miss():
    witness = roi_witness(); after = witness[2]
    after['activity']['scene']['frame_serial'] = 217
    after['page_hover'].update(draws=11, draw_receipts=[draw_receipt(frame, frame-206) for frame in range(210, 218)])
    return witness


def shifted_witness(witness, delta):
    result = copy.deepcopy(witness)
    for reply in result:
        reply['activity']['scene']['frame_serial'] += delta
        if 'page_hover' in reply:
            reply['page_hover']['draws'] += delta
            for row in reply['page_hover']['draw_receipts']:
                row['frame_serial'] += delta; row['draws'] += delta
    frame = result[1]['snapshot']['n1_observation']['frame']
    for key in ('before_frame_serial', 'body_frame_serial', 'pre_swap_frame_serial',
                'after_frame_serial', 'swap_frame_serial'):
        frame[key] = format(int(frame[key], 16)+delta, '016x')
    return result


class ExactRoiPainterWitness(unittest.TestCase):
    def test_autonomous_after_frame_keeps_the_exact_native_swap_draw_receipt(self):
        before, snapshot, after = roi_witness()
        validate = getattr(driver, 'validate_roi_painter_witness', lambda *_: None)
        actual = validate(before, snapshot, after, target(), 36120, before['page_hover'])
        self.assertEqual(actual, (snapshot['snapshot']['n1_observation'], after['page_hover']))
        self.assertFalse(actual[0]['body']['complete'])
        self.assertEqual(actual[0]['status'], 'unavailable')

    def test_wrong_frames_extra_draw_mutation_or_partial_roi_cannot_certify_a_swap(self):
        changes = [('before_frame', 209), ('snapshot_frame', 208), ('after_frame', 208),
                   ('draws', 2), ('request', 4), ('selected', 137146), ('processed', 137146),
                   ('source_current', False), ('seed_key', [1141819, 0, 0, 0]),
                   ('source_commit_revision', 2), ('ready', False), ('drawn_edges', 1)]
        for name, value in changes:
            with self.subTest(name=name), self.assertRaises(RuntimeError):
                before, snapshot, after = roi_witness()
                if name == 'before_frame': before['activity']['scene']['frame_serial'] = value
                elif name == 'snapshot_frame': snapshot['activity']['scene']['frame_serial'] = value
                elif name == 'after_frame': after['activity']['scene']['frame_serial'] = value
                else: after['page_hover'][name] = value
                driver.validate_roi_painter_witness(before, snapshot, after, target(), 36120, before['page_hover'])

    def test_absent_duplicate_foreign_or_partial_exact_draw_receipt_is_rejected(self):
        changes = [('absent', None), ('duplicate', None), ('missing_ring', None),
            ('request', 4), ('seed_key', [1141819, 0, 0, 0]), ('source_commit_revision', 2),
            ('source_mesh_revision', 2), ('contour_buffer', 5), ('borrowed_position_buffer', 7),
            ('borrowed_index_buffer', 8), ('selected', 137146), ('edges', 56344),
            ('drawn_edges', 1), ('draws', 2), ('draws', 5)]
        for key, value in changes:
            with self.subTest(key=key, value=value), self.assertRaises(RuntimeError):
                before, snapshot, after = roi_witness()
                rows = after['page_hover']['draw_receipts']
                if key == 'absent': rows.pop(0)
                elif key == 'duplicate': rows.append(copy.deepcopy(rows[0]))
                elif key == 'missing_ring': after['page_hover'].pop('draw_receipts')
                else: rows[0][key] = value
                driver.validate_roi_painter_witness(before, snapshot, after, target(), 36120, before['page_hover'])

    def test_only_a_full_ring_window_miss_reobserves_the_same_roi(self):
        first, second = ring_window_miss(), shifted_witness(roi_witness(), 10)
        commands = []
        values = iter(first+second)
        def op(name, **arguments):
            commands.append((name, arguments)); return next(values)
        app = SimpleNamespace(process=SimpleNamespace(pid=36120), op=op)
        attempts = []
        _, after = driver.observe_roi_painter_swap(app, target(), ready_state(), attempts)
        self.assertEqual(after['draws'], 14)
        self.assertEqual([row['exact_roi_swap_witness'] for row in attempts], [False, True])
        self.assertEqual([name for name, _ in commands], ['page_hover', 'snapshot', 'page_hover']*2)
        self.assertTrue(all('before' in row and 'snapshot' in row and 'after' in row for row in attempts))

    def test_missing_or_semantic_failure_never_retries_and_three_window_misses_remain_incomplete(self):
        for failure in ('source', 'missing', 'window'):
            witness = ring_window_miss() if failure == 'window' else roi_witness()
            if failure == 'source':
                witness[2]['page_hover']['source_current'] = False
            elif failure == 'missing':
                witness[2]['page_hover']['draw_receipts'].pop(0)
            replies = iter(sum((shifted_witness(witness, index*10) for index in range(3)), ())); calls = []
            def op(name, **arguments):
                calls.append(name); return next(replies)
            app = SimpleNamespace(process=SimpleNamespace(pid=36120), op=op)
            attempts = []
            with self.subTest(failure=failure), self.assertRaises(RuntimeError):
                driver.observe_roi_painter_swap(app, target(), ready_state(), attempts)
            self.assertEqual(len(attempts), 3 if failure == 'window' else 1)
            self.assertEqual(len(calls), 9 if failure == 'window' else 3)
            self.assertTrue(all(not row['exact_roi_swap_witness'] for row in attempts))


class ClipZeroRecovery(unittest.TestCase):
    def test_zero_clip_recovers_the_original_complete_visible_roi_before_history(self):
        moves = []
        app = SimpleNamespace(op=lambda operation, **arguments: moves.append((operation, arguments)))
        before, after, depth = object(), object(), b'depth'
        snapshot, pixels = dict(frame_serial=9), dict(new_white_pixels=398, wrong_material_pixels=0, changed_depth_pixels=0)
        recover = getattr(driver, 'check_clip_zero_recovery', lambda *_: None)
        with patch.object(driver, 'wait_ready', return_value=ready_state()), \
             patch.object(driver, 'capture', return_value=(snapshot, after, depth)), \
             patch.object(driver, 'visible_contour', return_value=pixels) as visible:
            observed = recover(app, 1000, 622, before, depth, Path('clip-zero'), {1141818: [(0, 0)]})
            self.assertIsInstance(observed, dict)
            self.assertEqual(observed['query']['selected'], 137147)
            self.assertEqual(observed['pixels'], pixels)
            visible.assert_called_once_with(before, after, depth, depth, 'orange')
        self.assertEqual(moves, [('mouse', dict(event='move', x=1000, y=622, observation='activity'))])

    def test_still_clipped_partial_or_other_roi_cannot_count_as_recovery(self):
        for changed in (dict(unsupported_clip=True), dict(selected=137146, processed=137146),
                        dict(seed_key=[1141819, 0, 0, 0])):
            with self.subTest(changed=changed), self.assertRaises(RuntimeError):
                state = ready_state(); state.update(changed)
                with patch.object(driver, 'wait_ready', return_value=state):
                    driver.check_clip_zero_recovery(SimpleNamespace(op=lambda *a, **k: None),
                        1000, 622, None, b'', Path('unused'), {1141818: [(0, 0)]})


class AuthorizedCoexistence(unittest.TestCase):
    def test_explicit_other_project_pid_is_frozen_and_checked_around_owned_gui(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary); exe = root/'app/CrealityPrint.exe'; exe.parent.mkdir()
            exe.write_bytes(b'owned'); exe.with_name('CrealityPrint_Slicer.dll').write_bytes(b'dll')
            external = root/'other/CrealityPrint.exe'; external.parent.mkdir(); external.write_bytes(b'other')
            project = root/'paint.3mf'
            with project.open('wb') as stream: stream.truncate(163589588)
            reference = root/'reference'; reference.mkdir()
            for name in driver.REFERENCE_HASHES: (reference/name).write_bytes(b'fixed oracle')
            output = root/'out/gui'; closed = []
            frozen = dict(pid=48972, process_name='CrealityPrint', executable=str(external),
                executable_sha256='a'*64, creation_time_utc='2026-11-03T10:00:00Z')
            class OwnedApp:
                def __init__(self, executable, directory, case):
                    self.case = case
                def request(self, *arguments, **keywords):
                    return dict(payload=dict(status='loaded'))
                def close(self):
                    closed.append('owned only')
                    self.case.update(exit_code=0, process_safety=dict(samples=1, memory_guard_failure=None,
                        query_errors=[], sampler_errors=[]))
            def digest(path):
                return driver.ASSET_SHA if Path(path) == project else 'a'*64
            observations = []
            def verify(value):
                observations.append(copy.deepcopy(value)); return dict(external_instance=value)
            patches = (patch.object(driver, 'ROOT', root), patch.object(driver, 'REFERENCE', reference),
                patch.object(driver, 'REFERENCE_HASHES', {name:'a'*64 for name in driver.REFERENCE_HASHES}),
                patch.object(driver, 'sha256', side_effect=digest), patch.object(driver, 'source_manifest', return_value={}),
                patch.object(driver, 'read_reference', return_value={}),
                patch.object(driver, 'gpu_exclusive', return_value=contextlib.nullcontext()),
                patch.object(driver, 'CpuPageApplication', OwnedApp), patch.object(driver, 'exercise'))
            with contextlib.ExitStack() as stack:
                for mocked in patches: stack.enter_context(mocked)
                read = stack.enter_context(patch.object(driver, 'read_process_metadata', return_value=frozen, create=True))
                stack.enter_context(patch.object(driver, 'verify_gui_policy', side_effect=verify, create=True))
                try:
                    result = driver.main(['--application', str(exe), '--project', str(project),
                        '--output', str(output), '--coexist-with-pid', '48972'])
                except SystemExit as error:
                    self.fail('explicit GUI coexistence is unavailable: '+str(error))
            self.assertEqual(result, 0)
            report = json.loads((output/'report.json').read_text(encoding='utf-8'))
            freeze = json.loads((output/'execution-freeze.json').read_text(encoding='utf-8'))
            self.assertEqual(report['coexisting_gui_frozen'], frozen)
            self.assertEqual(freeze['coexisting_gui'], frozen)
            self.assertEqual(freeze['bindings'][str(external)], 'a'*64)
            self.assertTrue(report['nonexclusive_diagnostic'])
            self.assertFalse(report['performance_qualified'])
            self.assertFalse(report['acceptance_complete'])
            self.assertGreaterEqual(len(observations), 2)
            self.assertTrue(all(value == frozen for value in observations))
            self.assertGreaterEqual(read.call_count, 2)
            self.assertEqual(closed, ['owned only'])

    def test_invalid_pid_is_rejected_before_app_or_asset_work(self):
        for pid in ('0', '-1', '4294967296'):
            with self.subTest(pid=pid), contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                driver.main(['--application', 'not-opened.exe', '--output', 'not-created', '--coexist-with-pid', pid])

    def test_default_policy_pid_reuse_and_unexpected_guests_remain_rejected(self):
        import run_native_component as policy
        frozen = dict(pid=48972, process_name='CrealityPrint', executable=str(Path('other/CrealityPrint.exe').resolve()),
                      executable_sha256='a'*64, creation_time_utc='2026-11-03T10:00:00Z')
        gui = dict(Id=48972, Path=frozen['executable'])
        with patch.object(policy.native, 'active_gui_processes', return_value=[gui]), \
             patch.object(policy, 'read_process_metadata', return_value=frozen):
            self.assertEqual(driver.verify_gui_policy(frozen)['external_instance'], frozen)
            with self.assertRaises(driver.GuiPolicyError): driver.verify_gui_policy(None)
        for field, value in (('creation_time_utc', '2026-11-03T10:01:00Z'), ('executable_sha256', 'b'*64),
                             ('executable', str(Path('wrong/CrealityPrint.exe').resolve())), ('pid', 48973)):
            with self.subTest(field=field), patch.object(policy.native, 'active_gui_processes', return_value=[gui]), \
                 patch.object(policy, 'read_process_metadata', return_value=dict(frozen, **{field:value})), \
                 self.assertRaises(driver.GuiPolicyError):
                driver.verify_gui_policy(frozen)
        with patch.object(policy.native, 'active_gui_processes', return_value=[gui, dict(Id=99, Path='unexpected.exe')]), \
             self.assertRaises(driver.GuiPolicyError):
            driver.verify_gui_policy(frozen)


if __name__ == '__main__':
    unittest.main()
