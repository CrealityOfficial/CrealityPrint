"""Production-valid rear-shell pick after clipping a complete front shell."""
import time


def reset_owned_project(app):
    from gui_gate import require
    reset=app.request('reset_project',dict(skip_confirm=True,silent=True),timeout=120)
    result=reset.get('payload',{})
    require(reset.get('code')==0 and result.get('result_code')==5103 and
            result.get('skip_confirm') is True and result.get('silent') is True,
            'owned fixture reset was cancelled or did not run silently')


def write_layered_cube(path,write_cube):
    write_cube(path)
    body=path.read_text(encoding='ascii').splitlines()[1:-1]
    shifted=[]
    for line in body:
        if line.startswith('vertex '):
            x,y,z=map(float,line.split()[1:]);line=f'vertex {x} {y+4.} {z}'
        shifted.append(line)
    path.write_text('\n'.join(['solid layered',*body,*shifted,'endsolid layered','']),encoding='ascii')


def exercise(app,shaders,output):
    from cpu_page_predicate_gui import (capture,canonical_members,owned_artifact,paint_identity,
        projected_point,read_jsonl,require,semantic_case,send_wheel,slider,stationary_input,
        stroke_at,wait_ready,write_cube,sha256,MAX_MEMBERS)
    output.mkdir();fixture=output/'two-shells.stl';write_layered_cube(fixture,write_cube)
    asset_sha256=sha256(fixture)
    reset_owned_project(app)
    loaded=app.request('trigger_load_project2',dict(file=str(fixture),discard_preset_changes=True),timeout=120)
    require(loaded['payload']['status']=='loaded','layered owned STL import failed')
    app.op('select_all');app.op('view',direction='front',fit='selection')
    state=app.settled(paint=False,timeout=120)
    require(len(state['volumes'])==1 and state['volumes'][0]['source_facets']==24,'layered fixture must retain24 facets in one volume')
    app.enter();app.click('tool.sphere');app.click('palette.4');slider(app,'cursor.radius',1.)
    app.op('page_hover',action='arm',engine='cpu_page',predicates=True,directory=str(shaders),observation='activity')
    app.op('render',observation='activity')
    _,image,depth=capture(app,output/'green-front')
    point=projected_point(app,image,depth,'green');producer=stroke_at(app,point)
    app.click('tool.fill');app.click('fill.same_color')
    app.op('mouse',event='move',x=point['x'],y=point['y'],owned=True,observation='activity');wait_ready(app)
    before=app.state();baseline=paint_identity(before);target=before['scene_volumes'][0]['n1_target']
    near=semantic_case(app,point,target,output,'front-shell',baseline,white=False)
    require(near['query']['selected']==12 and near['query']['edges']==0 and near['query']['seed_state']==4,
            'uniform front shell must be one closed orange12-root component')
    events=[]
    for _ in range(25):
        event=send_wheel(app,point['x'],point['y'],120,alt=True);stationary_input(event['activity'],point);events.append(event)
    # A cut through the front shell leaves an odd count of ray hits. Production
    # correctly rejects its inside-facing exit; this is an expected empty hit.
    deadline=time.monotonic()+5
    while True:
        app.op('render',observation='activity')
        empty=app.op('page_hover',action='state',observation='activity')['page_hover']
        if empty.get('state')=='inactive' and not empty.get('ready'):break
        require(time.monotonic()<deadline,'cut front-shell interior must become an empty production pick')
    require(abs(events[-1]['parameters']['clip_ratio']-.25)<1e-12,'real Alt notches did not reach quarter clipping')
    for _ in range(15):
        event=send_wheel(app,point['x'],point['y'],120,alt=True);stationary_input(event['activity'],point);events.append(event)
    rear=wait_ready(app,event['parameters'])
    # Sphere is a topology-connected brush: the disconnected rear shell keeps
    # the STL's exact Unpainted state0, even when it lies inside the radius.
    require(rear['physical_seed']!=near['query']['physical_seed'] and rear['clip_active'] and rear['selected']==12 and rear['edges']==0 and rear['seed_state']==0,
            'removing both front-shell hits must repick the complete unpainted rear shell')
    back=semantic_case(app,point,target,output,'rear-shell',baseline,white=False)
    def keys(case):
        result=case['oracle'];directory=output/('front-shell-oracle' if case is near else 'rear-shell-oracle')
        return set(canonical_members(read_jsonl(owned_artifact(result,'members_path',directory),MAX_MEMBERS)))
    first,last=keys(near),keys(back)
    require(len(first)==len(last)==12 and first.isdisjoint(last) and first|last=={(i,0,0,0) for i in range(24)},
            'independent production oracles must prove both disjoint complete shell components')
    require(paint_identity(app.state())==baseline,'read-only layered clipping changed source painting')
    app.op('gizmo',target='none',observation='activity');app.settled(paint=False,logical_closed=True,timeout=120)
    deadline=time.monotonic()+30
    while True:
        retired=app.op('page_hover',action='collect_block_retirement',observation='activity')['page_hover']
        if retired['block_retirement']['pending_batches']==0:break
        require(time.monotonic()<deadline,'layered contour retirement deadline');time.sleep(.01)
    released=app.op('page_hover',action='state',observation='activity')['page_hover']
    require(not released.get('armed') and all(released.get('release',{}).get(k) is True for k in
        ('owned_buffers_deleted','owned_programs_deleted','owned_vao_deleted')),'layered owned GL objects survived close')
    require(sha256(fixture)==asset_sha256,'layered source asset changed during execution')
    return dict(producer=producer,point=point,front=near,cut_interior=empty,alt_events=events,rear=back,
                fixture=str(fixture),asset_sha256=asset_sha256,asset_unchanged=True,
                expected_front_material=4,expected_rear_material=0,brush_scope='production topology-connected Sphere',
                disjoint_complete_shells=True,source_paint_unchanged=True,release=released,retirement=retired)
