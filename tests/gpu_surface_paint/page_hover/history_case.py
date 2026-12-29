"""Real GPU paint and Plater history while the resident hover seam is armed."""
import time
from gui_assertions import hover_state
from gui_gate import identity, require, require_gpu_stroke


def wait_ready(app, timeout=60):
    deadline=time.monotonic()+timeout
    while time.monotonic()<deadline:
        app.op('render',observation='activity')
        state=hover_state(app)
        require(state.get('armed'),'history unexpectedly disabled the active experiment')
        require(state['state']!='rejected','history hover rejected: '+str(state))
        if state['ready']:return state
        time.sleep(.01)
    raise RuntimeError('history hover deadline exceeded')


def exercise(app, x, y, original_state=2, painted_state=4):
    baseline=app.state(); baseline_value=identity(baseline)
    app.click('tool.circle');app.click('palette.'+str(painted_state))
    for event in ('move','left_down','left_up'):
        app.op('mouse',event=event,x=x,y=y,observation='activity')
        app.op('render',observation='activity')
    painted=app.settled(paint=True,timeout=120)
    require_gpu_stroke(painted)
    painted_value=identity(painted)
    require(painted_value!=baseline_value,'history probe did not create a real Page change')
    app.click('tool.fill');app.click('fill.same_color')
    app.op('mouse',event='move',x=x,y=y,observation='activity')
    first=wait_ready(app)
    require(first['seed_state']==painted_state,'actual brush did not replace the hovered material')
    app.op('undo',observation='activity')
    undone=app.settled(paint=True,timeout=120)
    require(identity(undone)==baseline_value,'real Undo did not restore the original Page value')
    app.op('render',observation='activity');cancelled=hover_state(app)
    require(cancelled.get('armed') and cancelled['request']>first['request'],
            'Undo retained the old hover request')
    require(not cancelled['ready'] or cancelled['seed_state']==original_state,
            'Undo published the old hover on the restored original Page')
    app.op('redo',observation='activity')
    redone=app.settled(paint=True,timeout=120)
    require(identity(redone)==painted_value,'real Redo did not restore the painted Page value')
    restored=wait_ready(app)
    require(restored['request']>cancelled['request'],'Redo retained the superseded request')
    require(all(restored[k]==first[k] for k in ('selected','edges','seed_state','seed_depth')),
            'restored Page produced different hover geometry')
    app.op('undo',observation='activity')
    final=app.settled(paint=True,timeout=120)
    require(identity(final)==baseline_value,'history probe failed to restore the original painting')
    return dict(original_value=baseline_value,painted_value=painted_value,
                first_hover=first,undo_hover=cancelled,redo_hover=restored,
                original_paint_restored=True)
