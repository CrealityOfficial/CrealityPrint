"""Faults injected into the actual native resource/query paths in an owned GUI."""
import time
from gui_assertions import hover_state, assert_hidden
from gui_gate import require
from gate_support import write_json


def run(app, shaders, x, y, output, baseline_image, baseline_depth):
    results={};errors=[]
    canvas=app.state()['canvas']
    def move_away():
        app.op('mouse',event='move',x=canvas['client_width']-2,y=canvas['client_height']-2,observation='activity')
        app.op('render',observation='activity')
    try:
        app.op('mouse',event='move',x=x,y=y,observation='activity')
        app.op('render',observation='activity')
        before=hover_state(app)
        require((before['state']=='pending' and before['fence_live']) or before['ready'],
                'real pending or completed GPU query required')
        if before['ready']:
            app.op('page_hover',action='elapse_request_budget',observation='activity')
            app.op('render',observation='activity')
            retained=hover_state(app)
            require(retained['ready'] and retained['request']==before['request'],
                    'completed contour expired under the query execution deadline')
            results['completed_after_deadline']=retained
        rejected=app.op('page_hover',action='reject_pending',observation='activity')['page_hover']
        results['pending_rejection']=dict(before=before,after=rejected)
        require(rejected['state']=='rejected' and not rejected['fence_live'] and not rejected['dirty'],
                'rejection retained a live fence or an automatic retry')
        for _ in range(3):app.op('render',observation='activity')
        later=hover_state(app);results['pending_rejection']['later']=later
        require(later['state']=='rejected' and not later['ready'],'rejected query republished on a later frame')
        results['pending_rejection']['pixels']=assert_hidden(app,baseline_image,baseline_depth,output/'fault-rejected')
    except Exception as error:errors.append('pending_rejection: '+str(error))
    finally:
        app.op('page_hover',action='rearm',directory=str(shaders),observation='activity')
        write_json(output/'fault-probes.json',dict(results=results,errors=errors))
    try:
        move_away()
        app.op('page_hover',action='rearm',directory=str(shaders),fail_allocation_once=True,observation='activity')
        app.op('mouse',event='move',x=x,y=y,observation='activity')
        deadline=time.monotonic()+20
        while True:
            failed=hover_state(app)
            if failed['state']=='rejected':break
            require(time.monotonic()<deadline,'injected allocation failure was not reached')
            time.sleep(.01)
        results['allocation_failure']=dict(failed=failed)
        require(failed['allocation_attempts']==1 and failed['scratch_bytes']==0 and not failed['dirty'],
                'allocation failure retained partial scratch or an automatic retry')
        for _ in range(3):app.op('render',observation='activity')
        stable=hover_state(app);results['allocation_failure']['stable']=stable
        require(stable['state']=='rejected' and stable['allocation_attempts']==1,
                'failed allocation retried without a new mouse request')
        move_away();app.op('mouse',event='move',x=x,y=y,observation='activity')
        app.op('render',observation='activity')
        retried=hover_state(app);results['allocation_failure']['retried']=retried
        require(retried['allocation_attempts']==2 and retried['scratch_bytes']>0 and retried['state']!='rejected',
                'new request could not recover from a transient allocation failure')
        require(retried['state']=='pending','deadline control requires actual pending work')
        app.op('page_hover',action='elapse_request_budget',observation='activity')
        app.op('render',observation='activity')
        expired=hover_state(app);results['allocation_failure']['deadline_rejected']=expired
        require(expired['state']=='rejected' and not expired['ready'] and not expired['fence_live'],
                'pending request ignored its hard execution deadline')
    except Exception as error:errors.append('allocation_failure: '+str(error))
    finally:
        app.op('page_hover',action='rearm',directory=str(shaders),observation='activity')
        write_json(output/'fault-probes.json',dict(results=results,errors=errors))
    require(not errors,'; '.join(errors))
    move_away();app.op('page_hover',action='rearm',directory=str(shaders),observation='activity')
    return results
