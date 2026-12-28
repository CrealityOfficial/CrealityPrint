"""Post-endpoint frame attribution must not turn delayed GPU samples into new draws."""
import copy
import unittest

try:
    import cached_gui_profile as profile
except ModuleNotFoundError:
    profile = None


def frame(count, timestamp, *, cached=False, pid=73, mesh=0, **extra):
    values = dict(clock='steady_us', pid=pid, ts_us=timestamp,
                  phase='gpu_paint_render_frame', mesh_idx=mesh, render_count=count,
                  render_path='large_exact_committed_cached_background' if cached else 'committed_active_roots',
                  draw_calls=0 if cached else 2, submitted_vertices=0 if cached else 900,
                  model_body_draw=0 if cached else 1, cpu_total_us=12)
    if cached:
        values['hover_cache_hit'] = 1
    else:
        values.update(stable_frame_cache_hit=0, implicit_source_body_draw=1,
                      source_body_draw_vertices=600, source_body_indexed=1,
                      stable_frame_cache_match_reason='signature_mismatch')
    values.update(extra)
    return ' '.join(f'{key}={value}' for key, value in values.items())


class FrameAttribution(unittest.TestCase):
    def setUp(self):
        self.assertIsNotNone(profile, 'frame attribution helper has not been implemented')
        self.rows = [dict(event_us=100, handler_finished_us=110, drawn_us=155, current=True),
                     dict(event_us=200, handler_finished_us=210, drawn_us=200, current=False)]

    def parse(self, text, rows=None, **options):
        return profile.attribute_frames(text, self.rows if rows is None else rows,
                                        native_pid=73, stream_end_us=300, **options)

    def test_classifies_both_real_log_schemas_without_claiming_causality(self):
        result = self.parse('\n'.join([frame(1, 120), frame(2, 150, cached=True),
                                       frame(3, 220, cached=True)]))
        self.assertEqual(result['events'][0]['frame_counts'], dict(cached_background=1, source_body=1, other=0, pre_handler=0))
        self.assertEqual(result['events'][1]['frame_counts']['cached_background'], 1)
        self.assertEqual(result['events'][0]['render_counts'], [1, 2])
        self.assertFalse(result['event_causality_proven'])
        self.assertFalse(result['gui_fps_measured'])
        self.assertNotIn('passed', result)

    def test_half_open_event_windows_and_handler_frames_are_not_new_parameter_draws(self):
        result = self.parse('\n'.join([frame(1, 99), frame(2, 105), frame(3, 110),
                                       frame(4, 200), frame(5, 210), frame(6, 300)]))
        self.assertEqual(result['events'][0]['frame_counts']['pre_handler'], 1)
        self.assertEqual(result['events'][0]['frame_counts']['source_body'], 1)
        self.assertEqual(result['events'][1]['frame_counts']['pre_handler'], 1)
        self.assertEqual(result['events'][1]['frame_counts']['source_body'], 1)
        self.assertEqual([f['render_count'] for f in result['unattributed_frames']], [1, 6])

    def test_delayed_gpu_sample_belongs_to_original_frame_and_is_counted_once(self):
        result = self.parse('\n'.join([frame(10, 120),
            frame(11, 220, last_gpu_draw_time_render_count=10, last_gpu_draw_time_us=80000),
            frame(12, 230, last_gpu_draw_time_render_count=10, last_gpu_draw_time_us=80000)]))
        samples = result['events'][0]['gpu_samples']
        self.assertEqual([(s['render_count'], s['gpu_us']) for s in samples], [(10, 80000)])
        self.assertEqual(result['events'][1]['gpu_samples'], [])
        self.assertEqual(result['duplicate_gpu_sample_observations'], 1)
        self.assertEqual(result['events'][1]['frames_without_gpu_sample'], [11, 12])

    def test_sample_arriving_after_endpoint_can_qualify_old_frame_but_not_new_frame(self):
        result = self.parse('\n'.join([frame(10, 120),
            frame(11, 350, last_gpu_draw_time_render_count=10, last_gpu_draw_time_us=700)]))
        self.assertEqual(result['events'][0]['gpu_samples'][0]['render_count'], 10)
        self.assertEqual([f['render_count'] for f in result['unattributed_frames']], [11])

    def test_missing_foreign_and_handler_gpu_frames_stay_explicitly_unattributed(self):
        result = self.parse('\n'.join([frame(9, 105), frame(10, 120, pid=74),
            frame(11, 220, last_gpu_draw_time_render_count=9, last_gpu_draw_time_us=12),
            frame(12, 230, last_gpu_draw_time_render_count=8, last_gpu_draw_time_us=13),
            frame(13, 240, mesh=1, last_gpu_draw_time_render_count=10, last_gpu_draw_time_us=14)]))
        self.assertEqual({x['reason'] for x in result['unattributed_gpu_samples']},
                         {'pre_handler', 'referenced_frame_missing', 'foreign_pid_or_mesh'})
        self.assertEqual([x['render_count'] for x in result['unattributed_frames']], [10, 13])

    def test_unknown_lines_skip_and_unknown_render_paths_are_retained_as_other(self):
        result = self.parse('not a profile line\nphase=unrelated bad=value\n' +
                            frame(1, 120, render_path='future_render_path'))
        self.assertEqual(result['events'][0]['frame_counts']['other'], 1)
        self.assertEqual(result['events'][0]['frames'][0]['kind'], 'other')

    def test_relevant_malformed_fields_and_contradictory_cache_evidence_reject(self):
        for line in [frame(1, 'nan'), frame(1, 120, clock='wall'),
                     frame(1, 120, cached=True, draw_calls=1),
                     frame(1, 120, cached=True, hover_cache_hit=0),
                     frame(1, 120, cached=True, stable_frame_cache_hit=0),
                     frame(1, 120, model_body_draw=0),
                     frame(1, 120, last_gpu_draw_time_us=15),
                     frame(1, 120, last_gpu_draw_time_render_count=2, last_gpu_draw_time_us=15),
                     frame(1, 120)+' render_count=2']:
            with self.subTest(line=line), self.assertRaises(ValueError):
                self.parse(line)

    def test_closed_gui03_log_shapes_keep_old_gpu_count_outside_new_frame(self):
        # Literal fields from the closed GUI03 log; unrelated detail is omitted.
        text = '''fmt=kv trace=paint clock=steady_us seq=13048 ts_us=567588529062 pid=38808 tid=18367742927184812040 phase=gpu_paint_render_frame mesh_idx=0 render_count=10931 render_path=committed_active_roots draw_calls=2 submitted_vertices=25970529 model_body_draw=1 implicit_source_body_draw=1 source_body_draw_vertices=25385268 stable_frame_cache_hit=0 stable_frame_cache_match_reason=signature_mismatch last_gpu_draw_time_us=84878 last_gpu_draw_time_render_count=10923
fmt=kv trace=paint clock=steady_us seq=13305 ts_us=567610137443 pid=38808 tid=18367742927184812040 phase=gpu_paint_render_frame mesh_idx=0 render_count=11187 render_path=large_exact_committed_cached_background hover_cache_hit=1 draw_calls=0 submitted_vertices=0 model_body_draw=0 cpu_total_us=682'''
        rows = [dict(event_us=567588529000, handler_finished_us=567588529010,
                     drawn_us=567588529000, current=False)]
        result = profile.attribute_frames(text, rows, native_pid=38808, stream_end_us=567610137444)
        self.assertEqual(result['events'][0]['render_counts'], [10931, 11187])
        self.assertEqual(result['events'][0]['gpu_samples'], [])
        self.assertEqual(result['unattributed_gpu_samples'][0]['render_count'], 10923)
        self.assertEqual(result['unattributed_gpu_samples'][0]['reason'], 'referenced_frame_missing')

    def test_duplicate_frame_or_conflicting_gpu_sample_reject(self):
        for lines in [[frame(1, 120), frame(1, 130)],
                      [frame(1, 120), frame(2, 220, last_gpu_draw_time_render_count=1, last_gpu_draw_time_us=20),
                       frame(3, 230, last_gpu_draw_time_render_count=1, last_gpu_draw_time_us=21)]]:
            with self.subTest(lines=lines), self.assertRaises(ValueError):
                self.parse('\n'.join(lines))

    def test_invalid_event_clock_and_missing_last_endpoint_reject(self):
        for mutation in [dict(event_us=True), dict(handler_finished_us=99),
                         dict(current=1), dict(drawn_us=109)]:
            rows = copy.deepcopy(self.rows); rows[0].update(mutation)
            with self.subTest(mutation=mutation), self.assertRaises(ValueError):
                self.parse('', rows)
        with self.assertRaises(ValueError):
            self.parse('', list(reversed(self.rows)))
        with self.assertRaises(ValueError):
            profile.attribute_frames('', self.rows, native_pid=73, stream_end_us=205)

    def test_no_logged_frames_remains_missing_evidence_and_does_not_infer_from_current(self):
        result = self.parse('phase=unrelated')
        self.assertEqual(result['events'][0]['render_counts'], [])
        self.assertEqual(result['events'][0]['frame_counts']['source_body'], 0)
        self.assertTrue(result['events'][0]['current'])
        self.assertEqual(result['attributed_frame_count'], 0)


if __name__ == '__main__':
    unittest.main()
