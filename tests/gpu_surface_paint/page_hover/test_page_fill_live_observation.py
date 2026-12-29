import copy
from types import SimpleNamespace
import unittest

from page_fill_live_observation import LiveFillObservation


def state(activity=True, *, busy=False, failed=False):
    result=dict(native_pid=71,test_mode=True,notifications=[],painter_on=True,paint_on=True,
                painter=dict(can_begin=not busy and not failed,busy=busy,failed=failed))
    if activity:result.update(schema='gpu_paint_input_activity_v1',clock='steady_clock_us',observed_us=12345)
    else:result['full_annotation_witness']='kept'
    return result


class App:
    def __init__(self,states=None):
        self.process=SimpleNamespace(pid=71);self.sequence=0;self.now=0.;self.calls=[]
        self.states=list(states or [state()]);self.full=state(False);self.full_calls=0
        self.full_hook=lambda:None
    def op(self,name,**kwargs):
        self.sequence+=1;scope=kwargs.get('observation','full');self.calls.append((name,scope))
        self.now+=.01
        value=copy.deepcopy(self.states[min(self.sequence//2-1,len(self.states)-1)]) if name=='state' else state()
        if scope=='full':value=state(False,busy=value['painter']['busy'],failed=value['painter']['failed'])
        return {('activity' if scope=='activity' else 'state'):value}
    def state(self):
        self.full_hook();self.sequence+=1;self.full_calls+=1;self.calls.append(('checkpoint','full'))
        self.now+=5.;return copy.deepcopy(self.full)


class LiveObservationTests(unittest.TestCase):
    def observer(self,app,mode='activity',check=None):
        self.notifications=[]
        def verify(value):
            self.notifications.append(value)
            if check:check(value)
        return LiveFillObservation(mode,verify_notifications=verify,clock=lambda:app.now,
                                   sleep=lambda value:setattr(app,'now',app.now+value))

    def test_timed_activity_inputs_never_request_full_state(self):
        app=App();observer=self.observer(app)
        observer.op(app,'mouse',event='left_down');observer.op(app,'render');observer.op(app,'mouse',event='left_up')
        self.assertEqual(app.calls,[('mouse','activity'),('render','activity'),('mouse','activity')])
        self.assertEqual(len(self.notifications),3);self.assertEqual(app.full_calls,0)

    def test_full_control_keeps_original_input_response_scope(self):
        app=App();observer=self.observer(app,'full')
        observer.op(app,'mouse',event='left_down');observer.op(app,'render')
        self.assertEqual(app.calls,[('mouse','full'),('render','full')])

    def test_ready_fence_precedes_full_checkpoint_and_keeps_full_evidence(self):
        app=App();report={};observer=self.observer(app)
        def hook():
            self.assertIn('after_fill',report['live_ready_fences'])
            self.assertAlmostEqual(report['live_ready_fences']['after_fill']['elapsed_ms'],20.)
        app.full_hook=hook
        actual=observer.wait_settled(app,report,'after_fill',began=0.,start_request_id='r00001')
        self.assertEqual(actual['full_annotation_witness'],'kept')
        self.assertEqual(report['after_fill'],actual)
        self.assertEqual(report['live_ready_fences']['after_fill']['end_request_id'],'r00002')
        self.assertEqual(report['live_ready_fences']['after_fill']['observation'],'activity')
        self.assertAlmostEqual(report['full_checkpoints']['after_fill']['duration_ms'],5000.)
        self.assertAlmostEqual(app.now,5.02);self.assertEqual(app.full_calls,1)

    def test_busy_polls_keep_fifty_ms_cadence_then_validate_full(self):
        app=App([state(busy=True),state()]);report={};observer=self.observer(app)
        observer.wait_settled(app,report,'fill')
        self.assertEqual(app.calls[:4],[('render','activity'),('state','activity')]*2)
        self.assertEqual(report['live_ready_fences']['fill']['polls'],2)
        self.assertAlmostEqual(report['live_ready_fences']['fill']['elapsed_ms'],90.)

    def test_full_poll_control_still_renders_activity_and_observes_full(self):
        app=App();report={};self.observer(app,'full').wait_settled(app,report,'fill')
        self.assertEqual(app.calls,[('render','activity'),('state','full'),('checkpoint','full')])

    def test_paused_queue_fails_without_full_ready_checkpoint(self):
        app=App([state(failed=True)]);report={}
        with self.assertRaisesRegex(RuntimeError,'paused'):
            self.observer(app).wait_settled(app,report,'fill')
        self.assertEqual(app.full_calls,0);self.assertNotIn('fill',report.get('live_ready_fences',{}))
        self.assertTrue(report['fill_live_failure']['painter']['failed'])

    def test_busy_timeout_does_not_publish_readiness(self):
        app=App([state(busy=True)]);report={}
        with self.assertRaisesRegex(RuntimeError,'settle'):
            self.observer(app).wait_settled(app,report,'fill',seconds=.05)
        self.assertEqual(app.full_calls,0);self.assertNotIn('live_ready_fences',report)

    def test_invalid_live_pid_schema_flags_or_missing_notifications_reject(self):
        variants=[]
        for key,value in [('native_pid',72),('schema','other'),('clock','utc'),('test_mode',False)]:
            bad=state();bad[key]=value;variants.append(bad)
        bad=state();bad.pop('notifications');variants.append(bad)
        bad=state();bad['painter']['can_begin']='true';variants.append(bad)
        bad=state();bad['observed_us']=-1;variants.append(bad)
        bad=state();bad['painter_on']=False;variants.append(bad)
        for bad in variants:
            with self.subTest(value=bad):
                app=App([bad])
                with self.assertRaises(RuntimeError):self.observer(app).wait_settled(app,{},'fill')

    def test_notification_failure_is_not_hidden_by_activity_scope(self):
        app=App();report={}
        def fail(_):raise RuntimeError('warning retained')
        with self.assertRaisesRegex(RuntimeError,'warning retained'):
            self.observer(app,check=fail).wait_settled(app,report,'fill')
        self.assertEqual(app.full_calls,0)

    def test_render_failure_cannot_be_hidden_by_a_later_state(self):
        app=App();report={};original=app.op
        def failing_render(name,**kwargs):
            response=original(name,**kwargs)
            if name=='render':response['activity']['painter']['failed']=True
            return response
        app.op=failing_render
        with self.assertRaisesRegex(RuntimeError,'paused'):
            self.observer(app).wait_settled(app,report,'fill')
        self.assertEqual(app.calls,[('render','activity')]);self.assertEqual(app.full_calls,0)

    def test_full_validation_must_still_be_settled(self):
        app=App();app.full=state(False,busy=True);report={}
        with self.assertRaisesRegex(RuntimeError,'full checkpoint'):
            self.observer(app).wait_settled(app,report,'fill')
        self.assertNotIn('fill',report)

    def test_failed_action_response_is_rejected(self):
        app=App();app.op=lambda *_args,**_kwargs:{'activity':state(failed=True)}
        with self.assertRaisesRegex(RuntimeError,'paused'):self.observer(app).op(app,'mouse',event='left_up')

    def test_unknown_mode_is_rejected(self):
        with self.assertRaises(ValueError):self.observer(App(),'unsupported')


if __name__=='__main__':unittest.main()
