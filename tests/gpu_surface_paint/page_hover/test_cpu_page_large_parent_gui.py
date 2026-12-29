"""CPU-only rejection tests for large-parent GUI evidence contracts."""
from array import array
import copy
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

from PIL import Image
import cpu_page_large_parent_gui as driver


def row(seq, phase, **fields):
    values = dict(fmt='kv', clock='steady_us', seq=seq, ts_us=seq*1000, pid=41,
                  phase=phase, **fields)
    return '[paint_prof] '+' '.join(f'{key}={value}' for key, value in values.items())+'\n'


def native_window(*, committed=True, reuse=1, blocks=2, uploaded=128):
    values = [row(1, 'gpu_paint_region_queue', result='accepted', operation=1, queue_id=5),
              row(2, 'gpu_paint_queue', result='sealed', queue_id=5),
              row(3, 'gpu_paint_queue', result='executing', queue_id=5, stroke_id=9),
              row(4, 'gpu_paint_paged_store_draw', mesh_idx=0, loaded_blocks=blocks,
                  uploaded_bytes=uploaded, staged_bytes=uploaded, page_prepare_us=100,
                  block_load_cpu_us=50),
              row(5, 'gpu_paint_render_frame', mesh_idx=0, render_count=1,
                  render_path='live_hierarchy_cached_base_cow', parent_page_origin_reuse=reuse,
                  cached_canonical_roots_skipped=reuse, live_hierarchy_cached_base=1,
                  stable_frame_cache_restored=1, archive_prepare_us=100),
              row(6, 'gpu_paint_canonical_page_receipt', result='prepublication_candidate_ready',
                  stroke_id=9, target_commit_revision=3, changed_root_count=70000)]
    if committed:
        values.append(row(7, 'gpu_paint_queue', result='committed', queue_id=5, stroke_id=9))
    return ''.join(values)


def state(commit=3, stroke=9):
    return dict(painter=dict(meshes=[dict(residency_semantic_valid=True,
        residency_semantic=dict(revision=dict(commit=commit, stroke=stroke)))]))


class ManifestAndWindowEvidence(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.path = Path(self.directory.name)/'paint.log'

    def tearDown(self):
        self.directory.cleanup()

    def evidence(self, text):
        self.path.write_text(text, encoding='utf-8')
        result = driver.ProfileEvidence(self.path, 41)
        result.pump()
        return result

    def test_manifest_requires_receipt_bound_to_the_current_committed_page(self):
        observed = self.evidence(native_window())
        self.assertEqual(observed.manifest(state())['count'], 70000)
        with self.assertRaisesRegex(RuntimeError, 'no committed native receipt'):
            observed.manifest(state(commit=4))
        with self.assertRaisesRegex(RuntimeError, 'no committed native receipt'):
            observed.manifest(state(stroke=10))

    def test_prepublication_or_growth_counter_alone_is_insufficient(self):
        observed = self.evidence(native_window(committed=False))
        with self.assertRaisesRegex(RuntimeError, 'no committed native receipt'):
            observed.manifest(state())
        observed = self.evidence(row(1, 'gpu_paint_archive_growth', canonical_manifest_roots=120000))
        with self.assertRaisesRegex(RuntimeError, 'no committed native receipt'):
            observed.manifest(state())

    def test_actual_fill_window_contains_work_and_native_total(self):
        observed = self.evidence(native_window())
        metric = driver.validate_reuse(observed.fill_metrics({5}))
        self.assertEqual(metric['elapsed_us'], 5000)
        self.assertEqual(metric['loaded_blocks'], 2)
        self.assertEqual(metric['uploaded_bytes'], 128)

    def test_enabled_option_cannot_replace_an_actual_reuse_record(self):
        observed = self.evidence(native_window(reuse=0))
        with self.assertRaisesRegex(RuntimeError, 'actually reuse/skip'):
            driver.validate_reuse(observed.fill_metrics({5}))

    def test_one_hit_does_not_hide_a_broad_parent_replay(self):
        for fields in (dict(blocks=6000), dict(uploaded=128*1024*1024)):
            with self.subTest(fields=fields):
                observed = self.evidence(native_window(**fields))
                with self.assertRaisesRegex(RuntimeError, 'broad parent'):
                    driver.validate_reuse(observed.fill_metrics({5}))

    def test_incomplete_fill_cannot_generate_successful_metrics(self):
        observed = self.evidence(native_window(committed=False))
        with self.assertRaisesRegex(RuntimeError, 'completed real Fill'):
            observed.fill_metrics({5})

    def test_partial_log_tail_is_not_consumed_until_completed(self):
        text = native_window()
        self.path.write_text(text[:-1], encoding='utf-8')
        observed = driver.ProfileEvidence(self.path, 41);observed.pump()
        self.assertFalse(observed.completed)
        with self.path.open('a', encoding='utf-8') as stream:
            stream.write('\n')
        observed.pump()
        self.assertEqual(observed.manifest(state())['count'], 70000)

    def test_post_commit_uploads_are_in_the_ready_and_capture_tail_ledgers(self):
        text = native_window()+row(8, 'gpu_paint_paged_store_draw', mesh_idx=0, stroke_id=9,
            loaded_blocks=4000, uploaded_bytes=300000000, staged_bytes=300000000,
            page_prepare_us=500, block_load_cpu_us=400)
        text += row(9, 'gpu_paint_render_frame', mesh_idx=0, stroke_id=0, render_count=2,
            render_path='committed', archive_prepare_us=500)
        text += row(11, 'gpu_paint_paged_store_draw', mesh_idx=0, stroke_id=0,
            loaded_blocks=3, uploaded_bytes=4096, staged_bytes=4096,
            page_prepare_us=30, block_load_cpu_us=20)
        observed = self.evidence(text);commit = observed.fill_metrics({5})
        ready = observed.tail_metrics(commit, 10000)
        capture = observed.tail_metrics(commit, 12000, start_us=10000)
        self.assertEqual(commit['loaded_blocks'], 2)
        self.assertEqual(ready['loaded_blocks'], 4000)
        self.assertEqual(ready['uploaded_bytes'], 300000000)
        self.assertEqual(capture['loaded_blocks'], 3)
        self.assertEqual(capture['uploaded_bytes'], 4096)
        with self.assertRaisesRegex(RuntimeError, 'broad parent'):
            driver.validate_total_work(commit, ready, capture)

    def test_tail_rejects_a_subsequent_queue_or_history_change(self):
        for next_row in (row(8, 'gpu_paint_queue', result='sealed', queue_id=6),
                         row(8, 'gpu_paint_region_queue', result='accepted', operation=1, queue_id=6),
                         row(8, 'gpu_paint_queue', result='undo', pending=0),
                         row(8, 'gpu_paint_render_frame', mesh_idx=0, stroke_id=10,
                             render_count=2, render_path='live')):
            with self.subTest(next_row=next_row):
                observed = self.evidence(native_window()+next_row)
                with self.assertRaisesRegex(RuntimeError, 'another queue|history|stroke'):
                    observed.tail_metrics(observed.fill_metrics({5}), 10000)

    def test_tail_requires_its_own_native_process_and_ordered_endpoint(self):
        observed = self.evidence(native_window());commit = observed.fill_metrics({5})
        with self.assertRaisesRegex(RuntimeError, 'endpoint'):
            observed.tail_metrics(commit, 6000)
        with self.assertRaisesRegex(RuntimeError, 'process'):
            observed.tail_metrics(dict(commit, native_pid=99), 10000)

    def test_commit_window_also_rejects_work_from_another_queue(self):
        lines = native_window().splitlines(keepends=True)
        lines[5] = row(6, 'gpu_paint_queue', result='accepted', queue_id=6)
        observed = self.evidence(''.join(lines))
        with self.assertRaisesRegex(RuntimeError, 'another queue'):
            observed.fill_metrics({5})


class PreparationEvidence(unittest.TestCase):
    def prepared(self, parent):
        return dict(rearm=dict(action='rearm', engine='cpu_page', predicates=True, reuse=True,
            page_fill=True, parent_page_reuse=parent, persistent_session=True, directory='same shaders'),
            source=dict(page=[dict(visible_hash=123)], revision=[dict(commit=3, stroke=9)],
                camera=dict(view=list(range(16)), projection=list(range(16)), viewport=[0, 0, 1600, 1000]),
                hover=dict(seed_state=3, seed_key=[1, 2, 3, 4], physical_seed=5,
                    selected=16, processed=16, edges=9, drawn_edges=9,
                    source_commit_revision=3, source_mesh_revision=1, source_provenance=1)))

    def test_ab_requires_symmetric_rearm_and_exact_source_camera_query(self):
        a, b = self.prepared(True), self.prepared(False)
        self.assertTrue(driver.validate_ab_preparation(a, b)['same_camera'])
        for section, key, value in (('rearm', 'reuse', False), ('rearm', 'action', 'arm'),
                ('source', 'camera', {}), ('source', 'revision', [dict(commit=4, stroke=9)]),
                ('source', 'page', [dict(visible_hash=124)]), ('source', 'hover', {})):
            changed = copy.deepcopy(b);changed[section][key] = value
            with self.subTest(section=section, key=key), self.assertRaises(RuntimeError):
                driver.validate_ab_preparation(a, changed)

    def test_real_long_drag_is_bounded_continuous_and_toward_model_center(self):
        points = driver.drag_path((100, 200), (400, 600))
        self.assertEqual(points[0], (100, 200))
        self.assertGreaterEqual(len(points), 9)
        import math
        self.assertGreaterEqual(math.dist(points[0], points[-1]), 96)
        self.assertLessEqual(math.dist(points[0], points[-1]), 120)
        self.assertTrue(all(8 <= math.dist(a, b) <= 12.8 for a, b in zip(points, points[1:])))
        self.assertLess(math.dist(points[-1], (400, 600)), math.dist(points[0], (400, 600)))

    def test_both_ab_rearms_call_the_same_native_preparation_with_one_different_option(self):
        app = Mock()
        app.op.side_effect = [dict(page_hover=dict(armed=True, page_fill_enabled=True,
            parent_page_reuse_enabled=parent)) for parent in (True, False)]
        a = driver.rearm_fill(app, Path('same shaders'), True)
        b = driver.rearm_fill(app, Path('same shaders'), False)
        calls = app.op.call_args_list
        self.assertEqual([call.args for call in calls], [('page_hover',), ('page_hover',)])
        self.assertEqual([call.kwargs['action'] for call in calls], ['rearm', 'rearm'])
        self.assertTrue(all(call.kwargs['observation'] == 'activity' for call in calls))
        candidate, control = self.prepared(True), self.prepared(False)
        candidate['rearm'], control['rearm'] = a, b
        self.assertTrue(driver.validate_ab_preparation(candidate, control)['symmetric_rearm'])

    def test_ab_requires_both_native_and_first_checked_ready_time_improvements(self):
        candidate = dict(metrics=dict(elapsed_us=1000), live_timing=dict(elapsed_ms=12.))
        control = dict(metrics=dict(elapsed_us=2000), live_timing=dict(elapsed_ms=20.))
        result = driver.validate_ab_timing(candidate, control)
        self.assertEqual(result['native_time_saved_us'], 1000)
        self.assertEqual(result['checked_ready_time_saved_ms'], 8.)
        for slower in (dict(metrics=dict(elapsed_us=2000), live_timing=dict(elapsed_ms=12.)),
                       dict(metrics=dict(elapsed_us=1000), live_timing=dict(elapsed_ms=21.))):
            with self.subTest(slower=slower), self.assertRaisesRegex(RuntimeError, 'time'):
                driver.validate_ab_timing(slower, control)


class RepaintEvidence(unittest.TestCase):
    def page(self, commit, stroke, visible_hash):
        value = state(commit, stroke)
        semantic = value['painter']['meshes'][0]['residency_semantic']
        semantic.update(version=1, roots=8461756, nodes=50, default_state=0,
                        structure_hash=123, visible_hash=visible_hash)
        semantic['revision'].update(mesh=1, domain=1)
        return value

    def test_repaint_requires_a_changed_current_page_and_forward_committed_revision(self):
        before, after = self.page(8, 15, 100), self.page(9, 16, 101)
        proof = dict(count=130000, revision=dict(commit=9, stroke=16, mesh=1, domain=1))
        result = driver.validate_repaint(before, after, proof, 120000)
        self.assertTrue(result['page_changed'])
        self.assertEqual(result['after_revision'], proof['revision'])
        for changed, receipt in ((self.page(9, 16, 100), proof),
                (self.page(8, 16, 101), proof), (self.page(9, 15, 101), proof),
                (after, dict(proof, count=119999)),
                (after, dict(proof, revision=dict(commit=8, stroke=15, mesh=1, domain=1)))):
            with self.subTest(changed=changed, receipt=receipt), self.assertRaises(RuntimeError):
                driver.validate_repaint(before, changed, receipt, 120000)


class UiApplication:
    def __init__(self, *, focus=True, visible=True, enabled=True, fail_held_render=False):
        self.process = SimpleNamespace(pid=41)
        self.calls, self.held = [], False
        self.focus, self.visible, self.enabled = focus, visible, enabled
        self.fail_held_render = fail_held_render

    def op(self, name, **arguments):
        self.calls.append((name, arguments))
        if name == 'ui':
            if arguments['event'] == 'left_down':self.held = True
            if arguments['event'] == 'left_up':self.held = False
        if name == 'render' and self.held and self.fail_held_render:
            self.fail_held_render = False
            raise RuntimeError('injected render failure after down')
        return dict(activity=dict(native_pid=41, test_mode=True, painter_on=True,
            schema='gpu_paint_input_activity_v1', clock='steady_clock_us', observed_us=len(self.calls),
            notifications=[], painter=dict(can_begin=True, busy=False, failed=False, meshes=[]),
            ui=dict(rects={'tool.fill':dict(visible=self.visible, enabled=self.enabled)},
                input=dict(canvas_has_focus=self.focus, mouse_down_0=self.held,
                    canvas_has_capture=False, canvas_is_mouse_dragging=False))))


class ActivityUiEvidence(unittest.TestCase):
    def test_click_uses_only_actual_activity_actions_and_releases_the_button(self):
        app = UiApplication()
        with patch.object(driver, 'verify_notifications') as notifications:
            driver.click_item(app, 'tool.fill')
        self.assertTrue(all(arguments.get('observation') == 'activity' for _, arguments in app.calls))
        self.assertEqual([arguments['event'] for name, arguments in app.calls if name == 'ui'],
                         ['move', 'left_down', 'left_up'])
        self.assertFalse(app.held)
        self.assertEqual(notifications.call_count, len(app.calls))

    def test_focus_failure_never_sends_a_down(self):
        app = UiApplication(focus=False)
        with self.assertRaisesRegex(RuntimeError, 'focus'):
            driver.click_item(app, 'tool.fill')
        self.assertFalse(any(arguments.get('event') == 'left_down' for _, arguments in app.calls))

    def test_hidden_or_disabled_target_never_sends_a_down(self):
        for flags in (dict(visible=False), dict(enabled=False)):
            app = UiApplication(**flags)
            with self.subTest(flags=flags), self.assertRaisesRegex(RuntimeError, 'visible|enabled'):
                driver.click_item(app, 'tool.fill')
            self.assertFalse(any(arguments.get('event') == 'left_down' for _, arguments in app.calls))

    def test_up_is_attempted_in_finally_after_down_render_failure(self):
        app = UiApplication(fail_held_render=True)
        with self.assertRaisesRegex(RuntimeError, 'injected render failure'):
            driver.click_item(app, 'tool.fill')
        self.assertEqual([arguments['event'] for name, arguments in app.calls if name == 'ui'],
                         ['move', 'left_down', 'left_up'])
        self.assertFalse(app.held)


class ImageEvidence(unittest.TestCase):
    def images(self):
        width, height = 130, 100
        image = Image.new('RGBA', (width, height), (30, 120, 60, 255))
        depth = array('f', [.5 if i % width < 110 else 1. for i in range(width*height)]).tobytes()
        return ({}, image, depth)

    def test_model_color_is_strict_but_ui_only_changes_are_separately_reported(self):
        first = self.images();second = ({}, first[1].copy(), first[2])
        second[1].putpixel((129, 50), (250, 1, 1, 255))
        result = driver.compare_model_images(first, second)
        self.assertEqual(result['model_rgba_changed_pixels'], 0)
        self.assertEqual(result['full_rgba_changed_pixels'], 1)
        second[1].putpixel((50, 50), (250, 1, 1, 255))
        with self.assertRaisesRegex(RuntimeError, 'foreground RGBA'):
            driver.compare_model_images(first, second)

    def test_any_depth_pixel_difference_is_rejected(self):
        first = self.images();values = array('f');values.frombytes(first[2]);values[-1] = .9
        with self.assertRaisesRegex(RuntimeError, 'complete scene depth'):
            driver.compare_model_images(first, ({}, first[1].copy(), values.tobytes()))


if __name__ == '__main__':
    unittest.main()
