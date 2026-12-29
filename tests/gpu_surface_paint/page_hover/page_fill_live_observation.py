"""Keep full annotation scans outside a real GUI fill's live timing fence."""
import time


def require(condition,message):
    if not condition:raise RuntimeError(message)


class LiveFillObservation:
    def __init__(self,mode,*,verify_notifications,clock=time.monotonic,sleep=time.sleep):
        if mode not in ('activity','full'):raise ValueError('unknown live observation mode')
        self.mode=mode;self.verify_notifications=verify_notifications;self.clock=clock;self.sleep=sleep

    def _state(self,app,response,scope):
        value=response.get('activity' if scope=='activity' else 'state')
        require(isinstance(value,dict),'missing live observation')
        require(type(value.get('native_pid')) is int and value['native_pid']==app.process.pid and
                value.get('test_mode') is True,'live observation PID/test mode mismatch')
        require(value.get('painter_on',value.get('paint_on')) is True,'paint tool is no longer active')
        if scope=='activity':
            require(value.get('schema')=='gpu_paint_input_activity_v1' and value.get('clock')=='steady_clock_us' and
                    type(value.get('observed_us')) is int and value['observed_us']>=0,'invalid activity schema/clock')
        painter=value.get('painter')
        require(isinstance(painter,dict) and
                all(type(painter.get(key)) is bool for key in ('can_begin','busy','failed')),
                'incomplete live painter flags')
        require(isinstance(value.get('notifications'),list),'missing live notifications')
        self.verify_notifications(value)
        return value

    def op(self,app,name,**arguments):
        require('observation' not in arguments,'live observer owns response scope')
        response=app.op(name,observation=self.mode,**arguments)
        value=self._state(app,response,self.mode)
        require(not value['painter']['failed'],'real fill queue paused during live action')
        return response

    def wait_settled(self,app,report,label,seconds=120,*,began=None,start_request_id=None):
        entered=self.clock();deadline=entered+seconds;polls=0
        while self.clock()<deadline:
            # Preserve the old control's activity render; only its state scope differs.
            rendered=self._state(app,app.op('render',observation='activity'),'activity')
            if rendered['painter']['failed']:
                report[label+'_live_failure']=rendered
                raise RuntimeError('real fill queue paused before commit: '+label)
            value=self._state(app,app.op('state',observation=self.mode),self.mode);polls+=1
            painter=value['painter']
            if painter['failed']:
                report[label+'_live_failure']=value
                raise RuntimeError('real fill queue paused before commit: '+label)
            if painter['can_begin'] and not painter['busy']:
                ready=self.clock()
                fence=dict(observation=self.mode,polls=polls,start_request_id=start_request_id,
                    end_request_id=f'r{app.sequence:05d}',native_observed_us=value.get('observed_us'),
                    elapsed_ms=(ready-(entered if began is None else began))*1000,
                    endpoint='first checked ready response, before full semantic checkpoint')
                report.setdefault('live_ready_fences',{})[label]=fence
                # Full evidence is required in both modes, after the frozen endpoint.
                full_began=self.clock();full=app.state()
                full=self._state(app,{'state':full},'full')
                require(full['painter']['can_begin'] and not full['painter']['busy'] and not full['painter']['failed'],
                        'full checkpoint no longer matches settled live state: '+label)
                report.setdefault('full_checkpoints',{})[label]=dict(duration_ms=(self.clock()-full_began)*1000,
                    request_id=f'r{app.sequence:05d}',outside_live_timing=True)
                report[label]=full
                return full
            self.sleep(.05)
        raise RuntimeError('real operation did not settle: '+label)
