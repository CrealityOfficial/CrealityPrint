"""CPU rejection tests for evidence from the default production Fill route."""
from array import array
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

from PIL import Image
import production_fill_gui as driver


def ready_value(**changes):
    return dict(production=True, attached=True, state='ready', error='',
                request=7, selected=123, edges=31, draws=2, mesh_revision=1,
                commit_revision=3, mesh=0, facet=125, cache_bytes=1024,
                host_peak_bytes=2048, first_draw_ms=31.5, parameter_generation=2, **changes)


def row(**changes):
    fields = dict(pid=41, phase='gpu_paint_page_fill', result='ready', queue_id=5,
                  clock='steady_us', seq=10, ts_us=1000, queries=1, input_samples=2,
                  selected=123, host_peak_bytes=2048, selector_materialized=0)
    fields.update(changes)
    return '[paint_prof] '+' '.join(f'{key}={value}' for key, value in fields.items())+'\n'


class ProductionObservationTests(unittest.TestCase):
    def test_request_timeout_cannot_run_past_business_deadline_but_cleanup_can(self):
        app = driver.ProductionApplication.__new__(driver.ProductionApplication)
        app.process, app.sampler, app.closing, app.deadline = None, None, False, 105
        with patch.object(driver.Application, 'request', return_value={}) as parent, \
                patch.object(driver.time, 'monotonic', return_value=101):
            app.request('test', {}, timeout=180)
            self.assertEqual(parent.call_args.kwargs['timeout'], 4)
        app.closing = True
        with patch.object(driver.Application, 'request', return_value={}) as parent, \
                patch.object(driver.time, 'monotonic', return_value=106):
            app.request('cleanup', {}, timeout=180)
            self.assertEqual(parent.call_args.kwargs['timeout'], 180)

    def test_missing_or_failed_memory_evidence_cannot_pass_on_close(self):
        valid = dict(samples=1, query_errors=[], sampler_errors=[], memory_guard_failure=None)
        for changes in ({}, dict(samples=0), dict(query_errors=['query failed']),
                        dict(sampler_errors=['thread failed']), dict(memory_guard_failure={'bytes': 1})):
            app = driver.ProductionApplication.__new__(driver.ProductionApplication)
            app.report = {}; app.sampler = SimpleNamespace(close=Mock(return_value=dict(valid, **changes)))
            with self.subTest(changes=changes), patch.object(driver.Application, 'close'):
                if changes:
                    with self.assertRaisesRegex(RuntimeError, 'memory sampling'):
                        app.close()
                else:
                    app.close()
                app.sampler.close.assert_called_once()

    def test_runtime_shader_binding_checks_deployed_bytes_not_only_source(self):
        with tempfile.TemporaryDirectory() as root:
            root = Path(root); source = root/'source'; source.mkdir()
            runtime = root/'app/resources/shaders'; runtime.mkdir(parents=True)
            (source/'fill.vs').write_text('source')
            (runtime/'fill.vs').write_text('source')
            executable = root/'app/CrealityPrint.exe'
            self.assertEqual(driver.bind_runtime_shaders(executable, source), driver.shader_manifest(source))
            (runtime/'fill.vs').write_text('old runtime')
            with self.assertRaisesRegex(RuntimeError, 'runtime/source shaders differ'):
                driver.bind_runtime_shaders(executable, source)

    def test_driver_never_arms_the_test_route(self):
        app = driver.ProductionApplication.__new__(driver.ProductionApplication)
        with patch.object(driver.Application, 'op', return_value={}) as parent:
            for action in ('arm', 'rearm', 'state'):
                with self.subTest(action=action), self.assertRaisesRegex(RuntimeError, 'cannot arm or call'):
                    app.op('page_hover', action=action)
            parent.assert_not_called()
            app.op('page_fill', observation='activity')
            parent.assert_called_once_with('page_fill', observation='activity')

    def test_observation_uses_actual_production_contract(self):
        value = ready_value()
        app = SimpleNamespace(op=Mock(return_value={'page_fill': value}))
        self.assertEqual(driver.observation(app), value)
        for invalid in ({'route': 'production', 'status': 'ready'},
                        dict(value, production=False), dict(value, attached=None), dict(value, state='armed')):
            app.op.return_value = {'page_fill': invalid}
            with self.subTest(invalid=invalid), self.assertRaises(RuntimeError):
                driver.observation(app)

    def test_ready_requires_actual_draw_and_current_bounded_original_mesh(self):
        self.assertEqual(driver.validate_ready(ready_value())['selected'], 123)
        for changes in (dict(draws=0), dict(edges=0), dict(selected=0), dict(attached=False),
                        dict(request=True), dict(facet=8461756), dict(mesh=1),
                        dict(first_draw_ms=float('nan')), dict(first_draw_ms=0),
                        dict(cache_bytes=32*1024*1024+1), dict(host_peak_bytes=128*1024*1024+1),
                        dict(error='stale Page'), dict(state='pending')):
            with self.subTest(changes=changes), self.assertRaises(RuntimeError):
                driver.validate_ready(dict(ready_value(), **changes))

    def test_parameter_change_requires_new_request_and_generation(self):
        old = ready_value()
        for changes in (dict(request=7, parameter_generation=3), dict(request=8, parameter_generation=2)):
            with self.subTest(changes=changes), self.assertRaisesRegex(RuntimeError, 'old production request'):
                driver.validate_ready(dict(old, **changes), newer_than=old)
        driver.validate_ready(dict(old, request=8, parameter_generation=3), newer_than=old)

    def test_retirement_waits_for_actual_gpu_allocation_release(self):
        value = dict(ready_value(), state='inactive', contour_bytes=992, contour_retirement_pending=True)
        self.assertFalse(driver.contour_retired(value))
        self.assertFalse(driver.contour_retired(dict(value, contour_bytes=128*1024*1024)))
        self.assertTrue(driver.contour_retired(dict(value, contour_bytes=0, contour_retirement_pending=False)))
        for invalid in (dict(value, contour_retirement_pending=False),
                        dict(value, contour_bytes=-1), dict(value, contour_bytes=128*1024*1024+1),
                        dict(value, contour_bytes=True), dict(value, contour_retirement_pending=None),
                        dict(value, error='Page fill contour retirement failed'), dict(value, state='ready')):
            with self.subTest(invalid=invalid), self.assertRaises(RuntimeError):
                driver.contour_retired(invalid)

    def test_retirement_polls_render_until_the_fence_finishes(self):
        pending = dict(ready_value(), state='inactive', contour_bytes=992, contour_retirement_pending=True)
        finished = dict(pending, contour_bytes=0, contour_retirement_pending=False)
        app = SimpleNamespace(op=Mock(), deadline=float('inf'))
        with patch.object(driver, 'observation', side_effect=[pending, finished]):
            self.assertEqual(driver.wait_contour_retired(app), finished)
        self.assertEqual(app.op.call_count, 2)
        app.op.assert_called_with('render', observation='activity')

    def test_seed_requires_visible_orange_surface_in_actual_depth(self):
        image = Image.new('RGB', (900, 300), (0, 220, 0))
        for y in range(130, 161):
            for x in range(650, 681):
                image.putpixel((x, y), (220, 100, 20))
        depth = array('f', [1.]*(900*300))
        with self.assertRaisesRegex(RuntimeError, 'no visible interior orange'):
            driver.visible_orange_seed(image, depth.tobytes())
        for y in range(130, 161):
            for x in range(650, 681):
                depth[(299-y)*900+x] = .4
        selected = driver.visible_orange_seed(image, depth.tobytes())
        self.assertTrue(652 <= selected['x'] <= 678 and 132 <= selected['y'] <= 158)
        self.assertAlmostEqual(selected['depth'], .4)
        with self.assertRaisesRegex(RuntimeError, 'depth dimensions'):
            driver.visible_orange_seed(image, b'')


class ProductionReceiptTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.path = Path(self.directory.name)/'paint.log'
        self.metrics = dict(queue_id=5, sealed_seq=9, committed_seq=11)
        self.selected = dict(selected=123)

    def receipt(self, text, *, metrics=None):
        self.path.write_text(text, encoding='utf-8')
        return driver.committed_resolver_receipt(self.path, 41, metrics or self.metrics, self.selected)

    def test_receipt_binds_actual_native_queue_to_hovered_component(self):
        receipt = self.receipt(row())
        self.assertEqual(receipt['queue_id'], '5')
        self.assertEqual(receipt['queries'], '1')

    def test_enabled_mode_or_test_only_receipt_is_not_production_evidence(self):
        for text in ('page_fill_enabled=1\n', row(phase='gpu_paint_test_page_fill')):
            with self.subTest(text=text), self.assertRaises(RuntimeError):
                self.receipt(text)

    def test_receipts_from_another_process_or_queue_are_rejected(self):
        for text in (row(pid=99), row(queue_id=6)):
            with self.subTest(text=text), self.assertRaisesRegex(RuntimeError, 'actual queue'):
                self.receipt(text)

    def test_missing_query_memory_or_selector_witness_is_rejected(self):
        for changes in (dict(queries=0), dict(input_samples=0), dict(selected=0),
                        dict(host_peak_bytes=0), dict(host_peak_bytes=128*1024*1024+1),
                        dict(selector_materialized=1), dict(clock='wall_time'), dict(seq=0)):
            with self.subTest(changes=changes), self.assertRaises(RuntimeError):
                self.receipt(row(**changes))

    def test_wrong_component_duplicate_and_outside_window_are_rejected(self):
        for text in (row(selected=124), row()+row(seq=11), row(seq=8), row(seq=12)):
            with self.subTest(text=text), self.assertRaises(RuntimeError):
                self.receipt(text)

    def test_rejected_or_experimental_route_cannot_hide_behind_one_valid_receipt(self):
        for text in (row()+row(result='rejected'), row()+row(phase='gpu_paint_test_page_fill')):
            with self.subTest(text=text), self.assertRaisesRegex(RuntimeError, 'rejected or experimental'):
                self.receipt(text)


class ProductionWorkerWiringTests(unittest.TestCase):
    """Migration guard only; the real original-model GUI remains the runtime proof."""
    def setUp(self):
        path = driver.ROOT/'src/slic3r/GUI/GpuSurfacePaint/Fill/PageFillSession.cpp'
        self.source = path.read_text(encoding='utf-8')
        self.worker = self.source.split('struct FillWork {', 1)[1].split('\n};', 1)[0]
        self.progress = self.worker.split('static void progress(void* pointer)', 1)[1].split('void run()', 1)[0]
        self.run = self.worker.split('void run()', 1)[1]

    def test_per_operation_callback_does_not_bypass_page_source_validation_batch(self):
        self.assertNotIn('SourceInput::check', self.progress)
        self.assertNotIn('current_page_baseline', self.progress)
        self.assertNotIn('page_history_snapshot_is_current', self.progress)
        self.assertIn('work.cancelled.load(std::memory_order_relaxed)', self.progress)
        self.assertIn('began+std::chrono::seconds(30)', self.run)
        self.assertIn('Clock::now()-began>=std::chrono::seconds(30)', self.run)
        self.assertIn('SourceInput::check(source.get());page_host_memory_checkpoint();', self.run)

    def test_source_identity_is_checked_at_capture_work_boundaries_and_publication(self):
        before_construct, after_construct = self.run.split('PageSource page(', 1)
        self.assertIn('SourceInput::check(source.get())', before_construct)
        before_query, after_query = after_construct.split('region = cpu_sparse::build_fill_batch', 1)
        self.assertIn('SourceInput::check(source.get())', before_query)
        self.assertIn('SourceInput::check(source.get())', after_query.split('complete = true', 1)[0])
        region_source = (driver.ROOT/'src/slic3r/GUI/GpuSurfacePaint/Fill/PageRegionSource.hpp').read_text(encoding='utf-8')
        self.assertIn('check(input.get());', region_source)
        self.assertIn('SourceInput::check(state.fill->source.get()); output = state.fill->region;', self.source)


class WheelLifecycleTests(unittest.TestCase):
    def exercise_wheel(self, *, clipped_request=13, clipped_generation=5, depth_changes=(48,),
                       missed=False, stale_miss=False, miss_depth_changed=True, restore_ratio=0):
        actions, captures = [], []
        values = [dict(ready_value(), request=10, parameter_generation=3),
                  dict(ready_value(), request=11, parameter_generation=4),
                  dict(ready_value(), request=12, parameter_generation=4),
                  dict(ready_value(), request=90, parameter_generation=50),
                  dict(ready_value(), request=91, parameter_generation=51)]
        clips = [dict(ready_value(), request=clipped_request+i, parameter_generation=clipped_generation+i)
                 for i in range(len(depth_changes))]
        if missed:
            clips[-1].update(state='inactive', mesh=-1, selected=int(stale_miss), edges=int(stale_miss),
                             contour_bytes=0, contour_retirement_pending=False)
        app = SimpleNamespace(state=Mock(return_value={}), op=Mock(return_value={'activity': {}}), deadline=float('inf'))
        alt_count = 0
        def ready(*args, **kwargs):
            actions.append('ready')
            return values.pop(0)
        def wheel(*args, **kwargs):
            nonlocal alt_count
            control = kwargs.get('control')
            actions.append('ctrl' if control else 'alt+' if args[3] > 0 else 'alt-')
            if not control:
                alt_count += 1 if args[3] > 0 else -1
            return dict(parameters=dict(clip_ratio=alt_count*.01 if alt_count else restore_ratio))
        def hidden(*args):
            actions.append('hide')
            return {}, SimpleNamespace(size=(640, 2)), b'zero_depth'
        def retired(*args):
            actions.append('retired')
            return dict(state='inactive', mesh=-1, selected=0, edges=0,
                        contour_bytes=0, contour_retirement_pending=False)
        def snap(*args):
            if Path(args[1]).name.startswith('clip-step-'):
                captures.append(str(args[1]))
                changed = depth_changes[min(len(captures)-1, len(depth_changes)-1)]
                return {}, 'clip_image', b'clip_depth' if changed else b'zero_depth'
            return {}, 'recovered_image', b'zero_depth'
        report = {'seed': {'pixel': {'x': 619, 'y': 1}}}
        fresh_seed = dict(x=625, y=0, depth=.4, evidence='actual current orange interior')
        with patch.object(driver, 'visible_orange_seed', return_value=fresh_seed), \
                patch.object(driver.original, 'to_client', return_value=(625, 0)), \
                patch.object(driver, 'page_value', return_value=['unchanged']), \
                patch.object(driver, 'click_item'), patch.object(driver, 'deferred_selectors'), \
                patch.object(driver, 'ready', side_effect=ready), \
                patch.object(driver, 'send_wheel', side_effect=wheel), \
                patch.object(driver, 'hide_and_capture', side_effect=hidden), \
                patch.object(driver, 'wait_contour_retired', side_effect=retired), \
                patch.object(driver, 'observation', side_effect=clips), \
                patch.object(driver, 'capture', side_effect=snap), \
                patch.object(driver, 'changed_model_depth', side_effect=depth_changes), \
                patch.object(driver, 'seed_depth_changed', return_value=miss_depth_changed), \
                patch.object(driver, 'visible_contour', return_value=dict(white_pixels=31)) as contour:
            driver.wheel_checks(app, report, Path('unused'))
            self.assertEqual(contour.call_count, 3)
        return actions, report

    def test_alt_restores_real_mouse_after_hidden_capture_and_uses_that_request(self):
        actions, report = self.exercise_wheel()
        start = max(i for i, action in enumerate(actions) if action == 'hide')
        self.assertEqual(actions[start:start+4], ['hide', 'retired', 'ready', 'alt+'])
        self.assertEqual(report['wheel_interaction']['alt_baseline']['request'], 12)
        self.assertEqual(report['wheel_interaction']['hidden_contour_retired']['contour_bytes'], 0)
        self.assertTrue(report['wheel_interaction']['zero_recovery_visible_contour'])

    def test_wheel_uses_current_visible_seed_without_overwriting_original_fill_evidence(self):
        _, report = self.exercise_wheel()
        self.assertEqual(report['seed']['pixel'], {'x': 619, 'y': 1})
        self.assertEqual(report['wheel_seed']['pixel']['x'], 625)
        self.assertEqual(report['wheel_seed']['client'], (625, 0))
        self.assertTrue(report['wheel_interaction']['before_ctrl_visible_contour'])
        self.assertTrue(report['wheel_interaction']['after_ctrl_visible_contour'])

    def test_alt_advances_past_empty_sphere_margin_and_unwinds_actual_notches(self):
        actions, report = self.exercise_wheel(depth_changes=(0, 0, 0, 0, 48))
        self.assertEqual(actions.count('alt+'), 25)
        self.assertEqual(actions.count('alt-'), 25)
        probes = report['wheel_interaction']['clip_probes']
        self.assertEqual([p['changed_model_depth_pixels'] for p in probes], [0, 0, 0, 0, 48])
        self.assertEqual(probes[-1]['clip_ratio'], .25)

    def test_non_intersecting_or_broken_clipper_cannot_pass_or_loop_forever(self):
        with self.assertRaisesRegex(RuntimeError, 'active Alt clipping did not change actual model depth'):
            self.exercise_wheel(depth_changes=(0,)*10)

    def test_a_clipped_away_seed_requires_empty_retired_hover_and_changed_seed_depth(self):
        _, report = self.exercise_wheel(missed=True)
        self.assertEqual(report['wheel_interaction']['clipped']['mesh'], -1)
        for invalid in (dict(stale_miss=True), dict(miss_depth_changed=False)):
            with self.subTest(invalid=invalid), self.assertRaisesRegex(RuntimeError, 'clipped-away seed'):
                self.exercise_wheel(missed=True, **invalid)

    def test_recovery_must_really_reach_zero_clip(self):
        with self.assertRaisesRegex(RuntimeError, 'zero clipping'):
            self.exercise_wheel(restore_ratio=.01)

    def test_mouse_recovery_request_alone_cannot_pass_alt_invalidation(self):
        for request, generation in ((12, 5), (13, 4)):
            with self.subTest(request=request, generation=generation), \
                    self.assertRaisesRegex(RuntimeError, 'active clip did not invalidate'):
                self.exercise_wheel(clipped_request=request, clipped_generation=generation)

    def test_wheel_visual_seed_requires_an_actual_large_current_color_footprint(self):
        image = Image.new('RGB', (900, 300), (0, 220, 0))
        for y in range(143, 158):
            for x in range(653, 668):
                image.putpixel((x, y), (220, 100, 20))
        depth = array('f', [.4]*(900*300)).tobytes()
        driver.visible_orange_seed(image, depth)
        with self.assertRaisesRegex(RuntimeError, 'no visible interior orange'):
            driver.visible_orange_seed(image, depth, interior_radius=8)
        for y in range(130, 161):
            for x in range(650, 681):
                image.putpixel((x, y), (220, 100, 20))
        selected = driver.visible_orange_seed(image, depth, interior_radius=8)
        self.assertTrue(658 <= selected['x'] <= 672 and 138 <= selected['y'] <= 152)

    def test_depth_evidence_uses_only_real_foreground_outside_the_tool_overlay(self):
        width, height = 640, 2
        before = array('f', [1.]*(width*height))
        after = array('f', before)
        before[620] = .4; after[620] = .5
        after[10] = .2  # UI area; never an actual model-depth witness.
        after[630] = .2  # Former background alone is not a model witness.
        self.assertEqual(driver.changed_model_depth(before.tobytes(), after.tobytes(), (width, height)), 1)
        self.assertTrue(driver.seed_depth_changed(before.tobytes(), after.tobytes(), (width, height), (620, 1)))
        self.assertFalse(driver.seed_depth_changed(before.tobytes(), after.tobytes(), (width, height), (621, 1)))
        with self.assertRaisesRegex(RuntimeError, 'depth dimensions'):
            driver.changed_model_depth(b'', after.tobytes(), (width, height))


class ProductionDrawDiagnosisTests(unittest.TestCase):
    def images(self):
        before = Image.new('RGB', (660, 80), (0, 130, 183))
        for x in range(600, 640):
            for y in range(20, 40):
                before.putpixel((x,y), (220,100,20))
        after = before.copy()
        for x in range(603, 635):
            after.putpixel((x,25), (255,255,255))
        after.putpixel((650,25), (255,255,255))
        after.putpixel((651,25), (255,255,255))
        depth = array('f', [.5]*(660*80)).tobytes()
        return before, after, depth

    def test_two_bad_pixels_remain_strictly_failed_even_with_a_complete_reference(self):
        before, after, depth = self.images()
        report = {}
        found = driver.strict_contour_observation(report, 'edge', before, after, depth, depth)
        self.assertFalse(found['pixel_visibility_qualified'])
        self.assertEqual(found['wrong_material_pixels'], 2)
        self.assertEqual([(p['x'],p['y']) for p in found['suspect_pixels']], [(650,25),(651,25)])
        self.assertEqual(found['suspect_pixels'][0]['before_rgb'], [0,130,183])
        self.assertEqual(found['new_white_pixels'], 34)
        report['draw_diagnosis'] = dict(complete=True, independent_membership=False)
        with self.assertRaisesRegex(RuntimeError, 'not an independent membership oracle'):
            driver.require_qualified_pixels(report)

    def test_other_visibility_or_depth_failures_are_not_swallowed_for_diagnosis(self):
        before, after, depth = self.images()
        for image, after_depth in ((before, depth), (after, bytes(len(depth)))):
            report = {}
            with self.subTest(image=image), self.assertRaises(AssertionError):
                driver.strict_contour_observation(report, 'edge', before, image, depth, after_depth)
            self.assertNotIn('strict_pixel_visibility_failures', report)

    def test_sample_roi_contains_every_suspect_in_actual_bottom_up_coordinates(self):
        roi = driver.diagnosis_roi([dict(x=837,y=596),dict(x=838,y=596)], (1535,992))
        x,y,width,height = roi
        for px in (837,838):
            self.assertTrue(x <= px < x+width and y <= 992-1-596 < y+height)
        with self.assertRaisesRegex(RuntimeError, 'bounded sample area'):
            driver.diagnosis_roi([dict(x=600,y=10),dict(x=900,y=10)], (1535,992))
        with self.assertRaisesRegex(RuntimeError, 'outside snapshot'):
            driver.diagnosis_roi([dict(x=1535,y=10)], (1535,992))

    def sampling_pair(self, directory):
        result = {}
        for phase in ('samples_off', 'samples_on'):
            files = {}
            for aspect in ('base_rgba','actual_rgba','base_depth','actual_depth'):
                path = Path(directory)/(phase+'-'+aspect)
                path.write_bytes(aspect.encode()*9000)
                files[aspect] = str(path)
            result[phase] = dict(complete=True, identity=dict(request=5,commit=4), files=files)
        return result

    def test_sampling_control_compares_actual_bytes_and_exact_request_identity(self):
        with tempfile.TemporaryDirectory() as directory:
            pair = self.sampling_pair(directory)
            self.assertTrue(driver.compare_sampling_control(pair)['actual_color_depth_equal'])
            pair['samples_on']['identity']['request'] = 6
            with self.assertRaisesRegex(RuntimeError, 'changed request/source/camera'):
                driver.compare_sampling_control(pair)
            pair['samples_on']['identity']['request'] = 5
            path = Path(pair['samples_on']['files']['actual_rgba'])
            data = bytearray(path.read_bytes()); data[-1] ^= 1; path.write_bytes(data)
            with self.assertRaisesRegex(RuntimeError, 'changed actual Painter actual_rgba'):
                driver.compare_sampling_control(pair)

    def test_failed_diagnostic_detaches_and_cannot_replace_the_production_request(self):
        selected = ready_value()
        receipt = dict(state='failed', complete=False, error='endpoint patch budget')
        actions = []
        def op(name, **arguments):
            actions.append((name, arguments))
            return {'page_fill_probe': receipt}
        app = SimpleNamespace(op=op, state=Mock(return_value={}), deadline=float('inf'))
        finding = dict(strict_pixel_visibility_failure='white contour outside seeded visible material: 2 pixels',
                       suspect_pixels=[dict(x=650,y=25)])
        report = {}
        with patch.object(driver, 'page_value', return_value=['same Page']), \
                patch.object(driver, 'observation', return_value=selected):
            driver.diagnose_current_draw(app, report, Path('unused'), selected, finding, (660,80))
        self.assertIn('endpoint patch budget', report['draw_diagnosis']['error'])
        self.assertFalse(report['draw_diagnosis']['complete'])
        self.assertTrue(report['draw_diagnosis']['same_request_and_page_retained'])
        self.assertEqual(actions[-1], ('page_fill_probe', dict(action='release', observation='activity')))
        self.assertFalse(any(name == 'page_hover' for name, _ in actions))
        with patch.object(driver, 'page_value', return_value=['same Page']), \
                patch.object(driver, 'observation', return_value=dict(selected, request=8)), \
                self.assertRaisesRegex(RuntimeError, 'changed or replaced the production request'):
            driver.diagnose_current_draw(app, {}, Path('unused'), selected, finding, (660,80))


if __name__ == '__main__':
    unittest.main()
