"""Protocol auditing must retain observation scope and reject incomplete timing."""
import json
import unittest

try:
    import page_fill_observation_metrics as metrics
except ModuleNotFoundError:
    metrics = None


def request(identifier, ms, *, scope='full', op='state', pid=73, **fields):
    payload = dict(request_id=identifier, native_pid=pid, op=op, **fields)
    if scope is not None:
        payload['observation'] = scope
    return dict(utc=f'2026-11-05T00:00:{ms // 1000:02d}.{ms % 1000:03d}+00:00', kind='request',
                value=dict(command='gpu_paint_test', payload=payload))


def response(identifier, ms, *, scope='full', pid=73, code=0):
    payload = dict(request_id=identifier, native_pid=pid)
    payload['activity' if scope == 'activity' else 'state'] = {'native_pid': pid}
    return dict(utc=f'2026-11-05T00:00:{ms // 1000:02d}.{ms % 1000:03d}+00:00', kind='response',
                value=dict(command='cmd_respone', payload=dict(code=code, error='OK', payload=payload)))


def transcript(*rows):
    return '\n'.join(json.dumps(row) for row in rows)


class PageFillObservationMetrics(unittest.TestCase):
    def setUp(self):
        self.assertIsNotNone(metrics, 'protocol observation audit has not been implemented')

    def parse(self, *rows, start='r1', end='r3', pid=73):
        return metrics.parse_observation_window(transcript(*rows),
            start_request_id=start, end_request_id=end, native_pid=pid)

    def sample(self):
        return [request('r1', 0, op='mouse', event='left_down'), response('r1', 750),
                request('r2', 800, scope='activity', op='render'), response('r2', 810, scope='activity'),
                request('r3', 860), response('r3', 1610)]

    def test_reports_scope_counts_intervals_and_nonoverlapping_window(self):
        result = self.parse(*self.sample())
        self.assertEqual(result['native_pid'], 73)
        self.assertEqual(result['request_count'], 3)
        self.assertEqual(result['full_requests'], 2)
        self.assertEqual(result['activity_requests'], 1)
        self.assertEqual(result['window_ms'], 1610)
        self.assertEqual(result['summed_response_ms'], 1510)
        self.assertEqual(result['response_ms']['full']['total'], 1500)
        self.assertEqual(result['response_ms']['full']['median'], 750)
        self.assertEqual(result['op_response_ms']['activity/render']['total'], 10)
        self.assertEqual(result['observations'][0]['event'], 'left_down')
        self.assertFalse(result['product_speedup_proven'])
        self.assertFalse(result['gui_fps_measured'])
        self.assertFalse(result['acceptance_complete'])

    def test_defaults_missing_observation_to_full_and_excludes_outside_window(self):
        rows = [request('before', 0), response('before', 1), request('a', 100, scope=None),
                response('a', 900), request('after', 1000), response('after', 2000)]
        result = self.parse(*rows, start='a', end='a')
        self.assertEqual(result['full_requests'], 1)
        self.assertEqual(result['window_ms'], 800)
        self.assertEqual(result['request_count'], 1)

    def test_handles_activity_only_and_nonlexicographic_ids(self):
        result = self.parse(request('r9', 0, scope='activity'), response('r9', 4, scope='activity'),
            request('r10', 54, scope='activity'), response('r10', 61, scope='activity'), start='r9', end='r10')
        self.assertEqual(result['full_requests'], 0)
        self.assertEqual(result['activity_requests'], 2)
        self.assertEqual(result['response_ms']['activity']['median'], 5.5)
        self.assertEqual(result['response_ms']['full']['count'], 0)

    def test_ignores_startup_notices_and_foreign_requests_with_different_ids(self):
        rows = self.sample()
        rows.insert(1, dict(utc='2026-11-05T00:00:00.001+00:00', kind='response',
                            value=dict(command='handle_app_cmd', payload='unrelated callback')))
        rows.insert(2, request('foreign', 2, pid=99))
        rows.insert(3, response('foreign', 3, pid=99))
        rows.insert(0, dict(utc='2026-11-05T00:00:00+00:00', kind='request',
                            value=dict(command='app_ready', payload={})))
        self.assertEqual(self.parse(*rows)['request_count'], 3)

    def test_rejects_missing_duplicate_reversed_and_truncated_window_markers(self):
        rows = self.sample()
        cases = [rows[1:], rows[:-1], rows+[rows[0]], rows+[rows[-1]],
                 [rows[4], rows[5], *rows[:4]], rows[:2]+rows[3:]]
        for case in cases:
            with self.subTest(case=case), self.assertRaises(ValueError):
                self.parse(*case)

    def test_rejects_wrong_pid_missing_pid_failed_reply_and_wrong_reply_name(self):
        for patch in ({'native_pid': 74}, {'native_pid': None}):
            rows = self.sample()
            rows[1]['value']['payload']['payload'].update(patch)
            with self.assertRaises(ValueError): self.parse(*rows)
        rows = self.sample(); rows[1]['value']['payload']['code'] = 1
        with self.assertRaises(ValueError): self.parse(*rows)
        rows = self.sample(); rows[1]['value']['command'] = 'wrong_response'
        with self.assertRaises(ValueError): self.parse(*rows)
        rows = self.sample(); rows[0]['value']['payload']['native_pid'] = 99
        with self.assertRaises(ValueError): self.parse(*rows)

    def test_rejects_unknown_scope_missing_op_and_wrong_response_scope(self):
        rows = self.sample(); rows[0]['value']['payload']['observation'] = 'fast'
        with self.assertRaises(ValueError): self.parse(*rows)
        rows = self.sample(); del rows[0]['value']['payload']['op']
        with self.assertRaises(ValueError): self.parse(*rows)
        rows = self.sample(); rows[3]['value']['payload']['payload'] = {'request_id':'r2','native_pid':73,'state':{}}
        with self.assertRaises(ValueError): self.parse(*rows)

    def test_rejects_naive_reversed_nonmonotonic_overlapping_and_invalid_timestamps(self):
        patches = [(0, '2026-11-05T00:00:00'), (1, '2026-11-04T23:59:59+00:00'),
                   (2, '2026-11-05T00:00:00.700+00:00'), (3, 'invalid'),
                   (4, '2026-11-05T00:00:00.805+00:00')]
        for index, value in patches:
            rows = self.sample(); rows[index]['utc'] = value
            with self.subTest(index=index), self.assertRaises(ValueError): self.parse(*rows)

    def test_rejects_invalid_inputs_and_malformed_json(self):
        for pid in (0, -1, True, '73'):
            with self.assertRaises(ValueError): self.parse(*self.sample(), pid=pid)
        for start, end in (('', 'r3'), ('r1', None)):
            with self.assertRaises(ValueError): self.parse(*self.sample(), start=start, end=end)
        with self.assertRaises(ValueError):
            metrics.parse_observation_window('{broken', start_request_id='r1', end_request_id='r3', native_pid=73)

    def test_rejects_duplicate_json_keys_and_unhashable_request_id(self):
        text = transcript(*self.sample()).replace('"native_pid": 73', '"native_pid": 73, "native_pid": 73', 1)
        with self.assertRaises(ValueError):
            metrics.parse_observation_window(text, start_request_id='r1', end_request_id='r3', native_pid=73)
        rows = self.sample(); rows[2]['value']['payload']['request_id'] = ['r2']
        with self.assertRaises(ValueError): self.parse(*rows)


if __name__ == '__main__':
    unittest.main()
