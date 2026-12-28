"""Offline rejection tests; these do not stand in for the actual application run."""
import unittest
from types import SimpleNamespace
from unittest.mock import Mock, patch

import production_triangle_gui as driver


def hover(**changes):
    value = dict(production=True, attached=True, state='ready', error='',
        selection_mode='triangle', request=7, parameter_generation=3,
        selected=1, edges=3, draws=2, mesh=0, facet=12, mesh_revision=1,
        commit_revision=2, cache_builds=0, cache_queries=0, cache_bytes=0,
        host_peak_bytes=4096, first_draw_ms=1.2)
    return dict(value, **changes)


def row(phase, **changes):
    fields = dict(clock='steady_us', pid=41, seq=2, ts_us=100, phase=phase)
    fields.update(changes)
    return ' '.join(f'{key}={value}' for key, value in fields.items())+'\n'


def wheel(**changes):
    before = dict(mode='triangle', clip_ratio=0., angle_degrees=30.)
    after = dict(before, clip_ratio=.01)
    value = dict(schema='native_wx_mouse_dispatch_v1', clock='steady_clock_us',
        native_pid=41, event='wheel', x=700, y=300, rotation=120, delta=120,
        wheel_axis='vertical', alt=True, control=False, shift=False,
        owned=True, owned_event=True, started_us=100, finished_us=105,
        fill_parameters_before=before, fill_parameters_after=after)
    value.update(changes)
    return dict(mouse_dispatch=value, activity=dict(painter=dict(after)))


def transaction(*, accepted=None, receipt=None, seal=None):
    return ''.join((
        row('gpu_paint_region_queue', **dict(dict(seq=8, ts_us=80, result='accepted', queue_id=5, operation=4), **(accepted or {}))),
        row('gpu_paint_queue', **dict(dict(seq=10, ts_us=100, result='sealed', queue_id=5, target=0, samples=3), **(seal or {}))),
        row('gpu_paint_page_fill', **dict(dict(seq=11, ts_us=110, result='ready', queue_id=5, mode='triangle',
            selected=3, input_samples=3, queries=3, host_peak_bytes=4096, selector_materialized=0), **(receipt or {}))),
        row('gpu_paint_queue', seq=12, ts_us=120, result='executing', queue_id=5, stroke_id=9),
        row('gpu_paint_paged_store_draw', seq=13, ts_us=130, mesh_idx=0, loaded_blocks=2,
            uploaded_bytes=80, staged_bytes=80, page_prepare_us=25, block_load_cpu_us=20),
        row('gpu_paint_render_frame', seq=14, ts_us=140, mesh_idx=0, render_count=1,
            render_path='live_hierarchy_cached_base_cow', parent_page_origin_reuse=1),
        row('gpu_paint_queue', seq=15, ts_us=150, result='committed', queue_id=5, stroke_id=9)))


def page_state(value):
    return dict(painter=dict(selectors=[dict(source_geometry_deferred=True, paint_state_deferred=True)],
        meshes=[dict(residency_semantic_valid=True, residency_semantic=dict(version=1, roots=20, nodes=value,
            default_state=0, structure_hash=str(value), visible_hash=str(value)))]))


class TriangleEvidenceTests(unittest.TestCase):
    def test_one_physical_leaf_and_zero_component_cache_are_required(self):
        self.assertEqual(driver.validate_triangle_ready(hover())['selected'], 1)
        for changes in (dict(selection_mode='connected'), dict(selection_mode=None),
                        dict(selected=4), dict(edges=6), dict(cache_builds=1),
                        dict(cache_queries=1), dict(cache_bytes=96), dict(facet=20)):
            with self.subTest(changes=changes), self.assertRaises(RuntimeError):
                driver.validate_triangle_ready(hover(**changes), facets=20)

    def test_new_request_draw_memory_and_source_are_not_optional(self):
        for changes in (dict(draws=0), dict(state='pending'), dict(production=False),
                        dict(request=True), dict(first_draw_ms=0),
                        dict(host_peak_bytes=128*1024*1024+1)):
            with self.subTest(changes=changes), self.assertRaises(RuntimeError):
                driver.validate_triangle_ready(hover(**changes))
        with self.assertRaises(RuntimeError):
            driver.validate_triangle_ready(hover(), newer_than=hover())

    def test_hover_polls_real_light_activity_then_checks_full_selectors_once(self):
        pending = hover(state='pending', selected=0, edges=0, draws=0)
        states = iter([pending, pending, hover()])
        observations = []
        def op(name, **arguments):
            self.assertEqual(arguments['observation'], 'activity')
            observations.append(name)
            return dict(page_fill=next(states)) if name == 'page_fill' else dict(
                activity=dict(painter=dict(failed=False), notifications=[]))
        app = SimpleNamespace(op=Mock(side_effect=op), deadline=float('inf'), state=Mock(return_value=page_state(21)))
        with patch.object(driver.time, 'sleep'):
            self.assertEqual(driver.ready(app, (700, 300), 8461756), hover())
        self.assertEqual(observations, ['mouse', 'render', 'page_fill', 'render', 'page_fill', 'render', 'page_fill'])
        app.state.assert_called_once_with()

    def test_ready_full_checkpoint_still_rejects_a_materialized_selector(self):
        state = page_state(21)
        state['painter']['selectors'][0]['paint_state_deferred'] = False
        app = SimpleNamespace(deadline=float('inf'), state=Mock(return_value=state),
            op=Mock(return_value=dict(activity=dict(painter=dict(failed=False), notifications=[]))))
        with patch.object(driver.common, 'observation', return_value=hover()), self.assertRaisesRegex(RuntimeError, 'full production CPU selector'):
            driver.ready(app, (700, 300), 8461756)
        app.state.assert_called_once_with()

    def test_no_legacy_prepare_is_allowed_even_when_it_claims_cache_hit(self):
        for phase in ('gpu_paint_fill_exact_prepare', 'gpu_paint_hierarchy_legacy_selector_preflight',
                      'gpu_paint_test_page_fill'):
            with self.subTest(phase=phase), self.assertRaises(RuntimeError):
                driver.validate_triangle_profile(row(phase, result='ready', source='verified_selector_cache'), 41)
        with self.assertRaises(RuntimeError):
            driver.validate_triangle_profile(row('gpu_paint_queue', result='paused'), 41)
        self.assertEqual(driver.validate_triangle_profile(
            row('gpu_paint_fill_exact_prepare', pid=99), 41), [])

    def test_triangle_wheel_requires_real_modifier_step_and_unchanged_angle(self):
        self.assertEqual(driver.validate_wheel_reply(wheel(), 41, (700, 300), 120)['rotation'], 120)
        for changes in (dict(native_pid=99), dict(alt=False), dict(control=True),
                        dict(owned_event=False), dict(x=701), dict(finished_us=99),
                        dict(fill_parameters_after=dict(mode='triangle', clip_ratio=.02, angle_degrees=30.)),
                        dict(fill_parameters_after=dict(mode='triangle', clip_ratio=.01, angle_degrees=31.)),
                        dict(fill_parameters_after=dict(mode='other', clip_ratio=.01, angle_degrees=30.))):
            with self.subTest(changes=changes), self.assertRaises(RuntimeError):
                driver.validate_wheel_reply(wheel(**changes), 41, (700, 300), 120)

    def test_commit_binds_the_actual_triangle_samples_target_and_work(self):
        evidence = driver.triangle_commit_evidence(transaction(), 41, 7, target=0, minimum_samples=2, minimum_selected=2)
        self.assertEqual(evidence['native_commit']['elapsed_us'], 50)
        self.assertEqual(evidence['native_commit']['loaded_blocks'], 2)
        self.assertEqual(evidence['native_commit']['uploaded_bytes'], 80)
        self.assertEqual(evidence['native_commit']['frame_counts']['parent_origin_reuse_records'], 1)
        for options in (dict(accepted=dict(operation=1)), dict(accepted=dict(pid=99)),
                        dict(seal=dict(target=3)), dict(seal=dict(samples=2)),
                        dict(receipt=dict(mode='connected')), dict(receipt=dict(input_samples=2)),
                        dict(receipt=dict(selected=1)), dict(receipt=dict(queries=0)),
                        dict(receipt=dict(selector_materialized=1)), dict(receipt=dict(host_peak_bytes=128*1024*1024+1))):
            with self.subTest(options=options), self.assertRaises(RuntimeError):
                driver.triangle_commit_evidence(transaction(**options), 41, 7, target=0, minimum_samples=2, minimum_selected=2)

    def test_receipt_cannot_be_reordered_or_borrow_a_different_native_time(self):
        for options in (dict(accepted=dict(seq=16)), dict(accepted=dict(ts_us=101)),
                        dict(receipt=dict(ts_us=99)), dict(receipt=dict(ts_us=151))):
            with self.subTest(options=options), self.assertRaises(RuntimeError):
                driver.triangle_commit_evidence(transaction(**options), 41, 7, target=0)
        lines = transaction().splitlines(True)
        lines[1], lines[2] = lines[2], lines[1]
        with self.assertRaises(RuntimeError):
            driver.triangle_commit_evidence(''.join(lines), 41, 7, target=0)

    def test_history_compares_complete_page_and_rejects_a_materialized_selector(self):
        before, after = page_state(21), page_state(25)
        for undone, redone in ((before, after), (page_state(22), after), (before, page_state(24)),
                              (dict(painter=dict(before['painter'], selectors=[dict(source_geometry_deferred=False)])), after)):
            live = SimpleNamespace(op=Mock(), wait_settled=Mock(side_effect=[undone, redone]))
            report, app = {}, object()
            with self.subTest(undone=undone, redone=redone):
                if undone == before and redone == after:
                    driver.history_pair(app, live, report, 'drag', driver.page_value(before), driver.page_value(after))
                    self.assertEqual(live.op.call_args_list[0].args, (app, 'undo'))
                    self.assertEqual(live.op.call_args_list[1].args, (app, 'redo'))
                    self.assertTrue(report['history']['drag']['redo_complete_page_equal'])
                else:
                    with self.assertRaises(RuntimeError):
                        driver.history_pair(app, live, report, 'drag', driver.page_value(before), driver.page_value(after))

    def test_real_input_failure_releases_the_owned_mouse_and_does_not_publish_success(self):
        app = SimpleNamespace(process=SimpleNamespace(pid=41), sequence=0)
        live = SimpleNamespace(op=Mock(side_effect=[{}, {}, RuntimeError('render failed'), {}]))
        report = {}
        with patch.object(driver, 'profile_text', return_value=''), self.assertRaisesRegex(RuntimeError, 'render failed'):
            driver.gesture(app, live, report, 'erase', [(700, 300)], [], target=0, shift=True)
        self.assertEqual(live.op.call_args.kwargs, dict(event='left_up', x=700, y=300, shift=True, owned=True))
        self.assertNotIn('gestures', report)


if __name__ == '__main__':
    unittest.main()
