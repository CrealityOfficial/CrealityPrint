import unittest
from hierarchy import timeline


class PresentedTimeline(unittest.TestCase):
    def sample(self, hz=10, delay=30):
        events=[dict(id=i,scheduled_ms=i*1000/hz,posted_ms=i*1000/hz,
                     applied_ms=i*1000/hz,valid_hit=True) for i in range(5*hz)]
        frames=[dict(time_ms=e['applied_ms']+delay,request=e['id'],complete=True) for e in events]
        return events,frames

    def test_current_updates_pass(self):
        for hz in (10,20):
            self.assertTrue(timeline.evaluate(*self.sample(hz))['passed'])

    def test_superseded_intermediate_requests_can_still_meet_update_rate(self):
        events,frames=self.sample(20)
        result=timeline.evaluate(events,frames[::2])
        self.assertTrue(result['passed'])
        self.assertEqual(result['unpresented_requests'],50)

    def test_every_result_stale_fails(self):
        result=timeline.evaluate(*self.sample(20,60))
        self.assertFalse(result['passed'])
        self.assertEqual(result['stale_completions'],99)

    def test_delayed_parameter_application_fails(self):
        events,frames=self.sample()
        for e in events:e['applied_ms']+=300
        for f in frames:f['time_ms']+=300
        self.assertFalse(timeline.evaluate(events,frames)['passed'])

    def test_only_last_result_fails(self):
        events,frames=self.sample()
        result=timeline.evaluate(events,frames[-1:])
        self.assertFalse(result['passed'])
        self.assertEqual(result['completed_requests'],1)

    def test_equivalent_reuse_requires_independent_reference(self):
        events,frames=self.sample()
        for f in frames:f['request']=0;f['equivalent']=True
        self.assertFalse(timeline.evaluate(events,frames)['passed'])
        proof=dict(reference_id='verified-full-members-and-boundaries',members='a',boundary='b')
        for e in events:e['reference']=proof
        for f in frames:f['reference']=proof
        self.assertTrue(timeline.evaluate(events,frames)['passed'])

    def test_missing_input_and_partial_frames_fail(self):
        events,frames=self.sample()
        events[10]['applied_ms']=None
        self.assertFalse(timeline.evaluate(events,frames)['passed'])
        events,frames=self.sample()
        frames[10]['complete']=False
        self.assertFalse(timeline.evaluate(events,frames)['passed'])

    def test_latency_and_gap_boundaries(self):
        events,frames=self.sample()
        events[0]['posted_ms']=-70
        events[0]['scheduled_ms']=-70
        self.assertTrue(timeline.evaluate(events,frames)['passed'])
        events[0]['posted_ms']=-70.001
        events[0]['scheduled_ms']=-70.001
        self.assertFalse(timeline.evaluate(events,frames)['passed'])
        events,frames=self.sample()
        result=timeline.evaluate(events,frames[3:])
        self.assertGreater(result['max_current_outline_gap_ms'],200)
        self.assertFalse(result['passed'])

    def test_too_short_or_duplicate_requests_not_qualified(self):
        events,frames=self.sample()
        self.assertFalse(timeline.evaluate(events[:10],frames[:10])['passed'])
        frames=frames*10
        self.assertFalse(timeline.evaluate(events,frames)['passed'])
