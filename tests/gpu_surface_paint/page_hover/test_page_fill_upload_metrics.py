"""Native queue-window counters must not turn uploads into residency or FPS."""
import unittest

try:
    import page_fill_upload_metrics as metrics
except ModuleNotFoundError:
    metrics = None


def record(phase, seq, timestamp, *, pid=73, **fields):
    row = dict(clock='steady_us', pid=pid, seq=seq, ts_us=timestamp, phase=phase)
    row.update(fields)
    return ' '.join(f'{key}={value}' for key, value in row.items())


def marker(result, seq, timestamp, **fields):
    return record('gpu_paint_queue', seq, timestamp, queue_id=2, result=result, **fields)


def draw(seq, timestamp, *, blocks=100, uploaded=1000, prepare=25, load=20, **fields):
    values = dict(mesh_idx=0, loaded_blocks=blocks, uploaded_bytes=uploaded, staged_bytes=uploaded,
                  page_prepare_us=prepare, block_load_cpu_us=load)
    values.update(fields)
    return record('gpu_paint_paged_store_draw', seq, timestamp, **values)


def frame(seq, timestamp, *, count=1, route='live_hierarchy_cached_base_cow', **fields):
    values = dict(mesh_idx=0, render_count=count, render_path=route, live_hierarchy_cached_base=1,
                  stable_frame_cache_restored=1, cached_canonical_roots_skipped=1, archive_prepare_us=25)
    values.update(fields)
    return record('gpu_paint_render_frame', seq, timestamp, **values)


def profile(*body):
    return '\n'.join([marker('sealed', 10, 100),
                      marker('executing', 11, 110, stroke_id=9), *body,
                      marker('committed', 30, 300, stroke_id=9)])


class PageFillUploadMetrics(unittest.TestCase):
    def setUp(self):
        self.assertIsNotNone(metrics, 'commit-window metrics have not been implemented')

    def parse(self, text, **options):
        return metrics.parse_commit_window(text, **options)

    def test_sums_only_the_selected_native_queue_window(self):
        text = '\n'.join([draw(1, 10, blocks=999),
                          profile(draw(12, 120), frame(13, 130),
                                  draw(14, 140, blocks=7, uploaded=70, prepare=4, load=3),
                                  frame(15, 150, count=2, parent_page_origin_reuse=1)),
                          draw(40, 400, blocks=999)])
        result = self.parse(text)
        self.assertEqual(result['native_pid'], 73)
        self.assertEqual(result['elapsed_us'], 200)
        self.assertEqual(result['loaded_blocks'], 107)
        self.assertEqual(result['uploaded_bytes'], 1070)
        self.assertEqual(result['staged_bytes'], 1070)
        self.assertEqual(result['page_prepare_us'], 29)
        self.assertEqual(result['block_load_cpu_us'], 23)
        self.assertEqual(result['paged_draw_records'], 2)
        self.assertEqual(result['frame_counts']['cached_base_records'], 2)
        self.assertEqual(result['frame_counts']['restored_records'], 2)
        self.assertEqual(result['frame_counts']['skipped_parent_records'], 2)
        self.assertEqual(result['frame_counts']['parent_origin_reuse_records'], 1)
        self.assertFalse(result['physical_vram_measured'])
        self.assertFalse(result['gui_fps_measured'])
        self.assertFalse(result['acceptance_complete'])
        self.assertNotIn('passed', result)

    def test_render_count_can_repeat_across_distinct_production_route_records(self):
        result = self.parse(profile(draw(12, 120), frame(13, 130),
            frame(14, 140, route='large_exact_committed_cached_background')))
        self.assertEqual(result['render_records'], 2)
        self.assertEqual(result['unique_render_counts'], 1)
        self.assertEqual(result['route_records']['large_exact_committed_cached_background'], 1)

    def test_reused_parent_can_remove_all_page_draws_without_inventing_timing(self):
        result = self.parse(profile(frame(12, 120, parent_page_origin_reuse=1, archive_prepare_us=0)))
        self.assertEqual(result['uploaded_bytes'], 0)
        self.assertEqual(result['page_prepare_us'], 0)
        self.assertEqual(result['frame_counts']['expensive_cached_base_records'], 0)

    def test_foreign_mesh_and_process_are_not_counted(self):
        result = self.parse(profile(draw(12, 120), draw(13, 130, mesh_idx=1),
                                    draw(14, 140, pid=74), frame(15, 150)), native_pid=73)
        self.assertEqual(result['loaded_blocks'], 100)
        self.assertEqual(result['paged_draw_records'], 1)

    def test_multiple_processes_reusing_queue_id_require_explicit_pid(self):
        other = '\n'.join([marker('sealed', 1, 1, pid=74), marker('committed', 4, 4, pid=74)])
        with self.assertRaises(ValueError):
            self.parse(other+'\n'+profile(frame(12, 120)))
        result = self.parse(other+'\n'+profile(frame(12, 120)), native_pid=73)
        self.assertEqual(result['native_pid'], 73)

    def test_missing_truncated_duplicate_reversed_and_unmatched_markers_reject(self):
        good = profile(draw(12, 120), frame(13, 130))
        bad = [good.replace(marker('committed', 30, 300, stroke_id=9), ''),
               good.replace(marker('sealed', 10, 100), ''),
               good+'\n'+marker('committed', 31, 310, stroke_id=9),
               marker('sealed', 9, 90)+'\n'+good,
               '\n'.join(reversed(good.splitlines())),
               good.replace('seq=30 ts_us=300', 'seq=5 ts_us=90'),
               good.replace('result=committed stroke_id=9', 'result=committed stroke_id=8'),
               good.replace('result=committed', 'result=no_change')]
        for text in bad:
            with self.subTest(text=text), self.assertRaises(ValueError):
                self.parse(text)

    def test_pause_rejection_and_duplicate_record_sequence_reject(self):
        for middle in [marker('paused', 13, 130), marker('cancelled', 13, 130),
                       marker('rejected', 13, 130), draw(12, 120), frame(12, 125)]:
            with self.subTest(middle=middle), self.assertRaises(ValueError):
                self.parse(profile(draw(12, 120), middle, frame(15, 150)))

    def test_malformed_relevant_counters_and_clock_reject(self):
        for line in [draw(12, 120, blocks=-1), draw(12, 120, uploaded='nan'),
                     draw(12, 120, prepare=3, load=4), draw(12, 120)+' loaded_blocks=1',
                     draw(12, 120, clock='wall'), draw(12, 120).replace('uploaded_bytes=1000 ', ''),
                     frame(12, 120, parent_page_origin_reuse=2), frame(12, 120, cached_canonical_roots_skipped=-1),
                     draw(12, 120, blocks=1 << 64)]:
            with self.subTest(line=line), self.assertRaises(ValueError):
                self.parse(profile(line, frame(15, 150)))

    def test_irrelevant_lines_skip_but_empty_render_evidence_rejects(self):
        result = self.parse('unrelated text\nphase=other nonsense\n'+profile(frame(12, 120)))
        self.assertEqual(result['render_records'], 1)
        with self.assertRaises(ValueError):
            self.parse(profile(draw(12, 120)))

    def test_comparison_requires_actual_work_reduction_not_wall_time(self):
        reference = self.parse(profile(draw(12, 120), frame(13, 130)))
        candidate = self.parse(profile(draw(12, 120, blocks=2, uploaded=20, prepare=100, load=90), frame(13, 130)))
        result = metrics.require_reduced_upload_work(reference, candidate)
        self.assertEqual(result['saved_uploaded_bytes'], 980)
        self.assertEqual(result['saved_loaded_blocks'], 98)
        self.assertFalse(result['latency_target_certified'])
        for wrong in [reference, dict(candidate, uploaded_bytes=1000), dict(candidate, loaded_blocks=100),
                      dict(candidate, queue_id=3), dict(candidate, mesh_idx=1)]:
            with self.subTest(wrong=wrong), self.assertRaises(ValueError):
                metrics.require_reduced_upload_work(reference, wrong)


if __name__ == '__main__':
    unittest.main()
