"""Owned real-application Page hover regression. Never uses the user's profile."""
from pathlib import Path
import argparse
import json
import sys
import time
import shutil
import production_shader
from gui_assertions import capture, visible_contour, unchanged_paint, hover_state, assert_hidden

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'verification'))
from gui_gate import Application, active_gui_processes, require
from gate_support import gpu_exclusive, sha256, utc_now, write_json
from large_height_gate import ProcessSampler


class HoverApplication(Application):
    """Same owned-process RAM guard as the existing large-model GUI regressions."""
    def __init__(self,*args,**kwargs):
        self.sampler=None
        self.deadline=time.monotonic()+600
        super().__init__(*args,**kwargs)

    def request(self,command,value,*,timeout=60,allow_error=False):
        if self.process is not None and self.sampler is None:
            self.sampler=ProcessSampler(self.process,self.directory/'process-memory.jsonl')
            self.sampler.start()
        if self.sampler is not None:
            require(not self.sampler.memory_guard_failure,'owned process RAM guard failed')
        require(self.closing or time.monotonic()<self.deadline,'finite hover GUI deadline exceeded')
        return super().request(command,value,timeout=timeout,allow_error=allow_error)

    def op(self,name,**arguments):
        if name=='page_hover' and arguments.get('action') in ('arm','rearm'):
            arguments['parallel']=getattr(self,'engine','serial')=='parallel';arguments['local_steps']=getattr(self,'local_steps',1);arguments['borrow_compact']=getattr(self,'page_source','working')=='compact'
        return super().op(name,**arguments)

    def close(self):
        try:
            try:
                if self.process is not None and self.process.poll() is None and self.channel:
                    self.op('page_hover',action='disarm')
            finally:
                super().close()
        finally:
            if self.sampler is not None:self.report['process_safety']=self.sampler.close()

ASSET_SHA = '3393bf8896dce45551634a3e63a2d16e88e1a3ee05567a3856054145e3c2af5e'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--application', required=True, type=Path)
    parser.add_argument('--project', required=True, type=Path)
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--page-source',choices=('working','compact'),default='working')
    parser.add_argument('--local-steps',type=int,choices=(1,8,32),default=1)
    parser.add_argument('--engine',choices=('serial','parallel'),default='serial')
    parser.add_argument('--seed-color', choices=('blue','orange'), default='blue')
    parser.add_argument('--view',choices=('front','right'),default='front')
    parser.add_argument('--fault-probes-only',action='store_true')
    args = parser.parse_args()
    output = args.output.resolve()
    require(not output.exists(), 'output must be new')
    output.mkdir(parents=True)
    shaders=output/'shaders'
    shaders.mkdir()
    from compact_lookup import source as compact_lookup_source
    (shaders/'production_lookup.glsl').write_text(compact_lookup_source() if args.engine=='parallel' else production_shader.lookup_source(),encoding='utf-8')
    for name in ('resident_hover.cs','resident_contour.vs'):
        if name=='resident_hover.cs' and args.engine=='parallel':
            from parallel_shader import source
            (shaders/name).write_text(source(),encoding='utf-8')
        else:shutil.copyfile(Path(__file__).with_name(name),shaders/name)
    report = dict(schema='page_hover_production_gui_v1', status='failed',
                  acceptance_complete=False, engine=args.engine, page_source=args.page_source, local_steps=args.local_steps, started_utc=utc_now(), case={})
    app = None
    inputs = sorted(Path(__file__).parent.glob('*.*')) + [production_shader.SOURCE,
        args.application.resolve(), args.application.resolve().with_name('CrealityPrint_Slicer.dll')]
    root=Path(__file__).resolve().parents[3]
    inputs += [root/p for p in ('src/slic3r/Utils/TestHelper.cpp',
        'src/slic3r/Utils/GpuPaintTestCommands.ipp',
        'src/slic3r/GUI/Gizmos/GLGizmoPainterBase.cpp',
        'src/slic3r/GUI/Gizmos/GLGizmoMmuSegmentation.cpp',
        'src/slic3r/GUI/GpuSurfacePaint/Integration/PainterIntegration.cpp',
        'tests/gpu_surface_paint/CMakeLists.txt',
        'src/slic3r/GUI/GpuSurfacePaint/Rendering/MeshResources.cpp')]
    inputs = [p for p in inputs if p.is_file() and p.suffix not in ('.pyc','.md')]
    report['input_hashes'] = {str(p.resolve()): sha256(p) for p in inputs}
    try:
        require(args.project.stat().st_size == 163589588 and sha256(args.project) == ASSET_SHA,
                'original painted 8461756-facet asset differs')
        report['asset_sha256'] = ASSET_SHA
        with gpu_exclusive():
            require(not active_gui_processes(), 'existing GUI; no process was terminated')
            try:
                app = HoverApplication.__new__(HoverApplication)
                app.engine=args.engine;app.local_steps=args.local_steps;app.page_source=args.page_source
                app.__init__(args.application.resolve(), output / 'app', report['case'])
                loaded = app.request('trigger_load_project2',
                                     dict(file=str(args.project.resolve()), discard_preset_changes=True), timeout=180)
                require(loaded['payload']['status'] == 'loaded', 'actual 3MF import failed')
                app.op('select_all')
                app.op('view', direction='right', fit='selection')
                before = app.settled(paint=False, timeout=120)
                write_json(output / 'before.json', before)
                require(len(before['volumes']) == 1 and before['volumes'][0]['source_facets'] == 8461756,
                        'actual model facet count differs')
                require(not before['volumes'][0]['annotation_empty'], 'actual painted annotation missing')
                app.enter()
                app.op('view',direction=args.view,fit='selection')
                # This explicit test operation must be backed by the real application,
                # not a JSON fixture or a separately uploaded mesh snapshot.
                armed = app.op('page_hover', action='arm', directory=str(shaders))
                require(armed.get('page_hover', {}).get('armed') is True,
                        'production Page hover experiment unavailable')
                write_json(output / 'armed.json', armed)
                profile = app.directory/'paint.profile.log'
                profile_begin = profile.stat().st_size
                deadline=time.monotonic()+180
                while not app.state()['ui']['rects'].get('tool.fill',{}).get('enabled'):
                    require(time.monotonic()<deadline,'production fill tool never became available')
                    app.op('render');time.sleep(.1)
                app.click('tool.fill')
                app.click('fill.same_color')
                fill_state = app.state()
                write_json(output/'fill-state.json',fill_state)
                shot,image,before_depth=capture(app,output/'fill-before')
                write_json(output/'fill-before.json',shot)
                from PIL import Image, ImageFilter
                image=Image.frombytes('RGBA',(shot['width'],shot['height']),Path(shot['rgba_path']).read_bytes()).transpose(Image.Transpose.FLIP_TOP_BOTTOM)
                image.save(output/'fill-before.png')
                width,height=image.size
                mask=Image.new('L',image.size)
                pixels=image.load();marked=mask.load()
                for y in range(100,height-80):
                    for x in range(max(600,width//3),width-80):
                        r,g,b,_=pixels[x,y]
                        selected=(b>90 and b>r*1.5 and b>g*1.2) if args.seed_color=='blue' else (r>90 and r>g*1.2 and g>b*1.3)
                        if selected:marked[x,y]=255
                # Choose a reproducible interior pixel; this only drives native
                # mouse input. The GPU obtains material/leaf identity from Page.
                interior=mask.filter(ImageFilter.MinFilter(5))
                points=[(x,y) for y in range(100,height-80) for x in range(max(600,width//3),width-80) if interior.getpixel((x,y))]
                require(points,'no interior '+args.seed_color+' seed in fixed view')
                remaining=set(points);components=[]
                while remaining:
                    start=min(remaining,key=lambda p:(p[1],p[0]));remaining.remove(start)
                    component=[start]
                    for px,py in component:
                        for other in ((px-1,py),(px+1,py),(px,py-1),(px,py+1)):
                            if other in remaining:remaining.remove(other);component.append(other)
                    if len(component)>=100:components.append(component)
                require(components,'no bounded visible seed component')
                component=min(components,key=lambda points:min(p[1] for p in points))
                cx=sum(p[0] for p in component)/len(component);cy=sum(p[1] for p in component)/len(component)
                x,y=min(component,key=lambda p:(p[0]-cx)**2+(p[1]-cy)**2)
                report['seed_color']=args.seed_color
                report['seed_pixel']=[x,y]
                from fault_probes import run as fault_probes
                if args.fault_probes_only:
                    report['fault_probes']=fault_probes(app,shaders,x,y,output,image,before_depth)
                    report['status']='passed_fault_probes_only'
                else:
                    app.op('mouse',event='move',x=x,y=y,observation='activity')
                    deadline=time.monotonic()+75
                    progress_second=-1
                    while True:
                        app.op('render',observation='activity')
                        observed=app.op('page_hover',action='state',observation='activity')['page_hover']
                        second=int(observed['query_wall_ms']/1000)
                        if second!=progress_second:
                            write_json(output/('query-%03d.json'%second),observed)
                            progress_second=second
                        if observed['state'] in ('ready','rejected'):break
                        require(time.monotonic()<deadline,'actual hover did not terminate')
                        time.sleep(.01)
                    write_json(output/'query-latest.json',observed)
                    report['query']=observed
                    original_state=2 if args.seed_color=='blue' else 4
                    if not observed['ready']:
                        unchanged_paint(fill_state,app.state())
                        report['failure_retained_original_paint']=True
                        report['failure_hidden']=assert_hidden(app,image,before_depth,output/'rejected')
                        # A failed positive case remains failed. Still exercise
                        # cleanup/recovery in this already-owned real application.
                        app.op('page_hover',action='disarm',observation='activity')
                        app.op('mouse',event='move',x=width-2,y=height-2,observation='activity')
                        app.op('page_hover',action='arm',directory=str(shaders),observation='activity')
                        report['fault_probes']=fault_probes(app,shaders,x,y,output,image,before_depth)
                    require(observed['ready'], 'actual Page hover failed: '+json.dumps(observed))
                    require(observed['seed_state']==original_state,'visible seed color and Page material disagree')
                    require(observed['processed']==observed['selected'] and observed['gpu_errors']==0,
                            'query published an incomplete selected component')
                    require(all(observed[k] for k in ('borrowed_position_buffer','borrowed_index_buffer','borrowed_page_buffer')),
                            'query did not borrow production resources')
                    if args.page_source=='compact':
                        require(observed['compact_active'] and observed['compact_index_ready'] and all(observed['borrowed_compact_buffers'][:3]),'query did not borrow the certified compact display')
                        require(observed['compact_checks']['current_display_certificate'],'current compact display lacks exact coverage')
                        require(observed['admitted_retained_bytes']>=8461756+observed['compact_roots']*8+observed['compact_groups']*16,'compact buffers omitted from admission')
                        require(observed['page_demands']==0 and observed['page_upload_bytes']==0,
                                'certified compact query still reloaded Page data')
                    else:
                        require(observed['page_demands']>0 and observed['page_evictions']>0 and observed['page_upload_bytes']>0,
                                'real query did not exercise Page misses and eviction')
                    after,after_image,after_depth=capture(app,output/'fill-after')
                    write_json(output/'fill-after.json',after)
                    report['pixels']=visible_contour(image,after_image,before_depth,after_depth,args.seed_color)
                    unchanged_paint(fill_state,app.state())
                    with profile.open('rb') as stream:
                        stream.seek(profile_begin)
                        lines=stream.read().decode('utf-8',errors='replace').splitlines()
                    legacy=[line for line in lines if 'phase=gpu_paint_hierarchy_legacy_selector_preflight' in line]
                    require(not legacy,'experimental hover still entered the legacy CPU selector path')
                    report['legacy_selector_preflight_calls']=len(legacy)
                    if args.engine=='parallel':
                        from history_case import wait_ready
                        app.op('mouse',event='move',x=x+1,y=y,observation='activity')
                        reused=wait_ready(app)
                        require(reused['cache_hits']>observed['cache_hits'],'nearby same-component motion rebuilt the query')
                        require(all(reused[k]==observed[k] for k in ('selected','processed','edges','seed_state')),
                                'membership reuse changed complete component geometry')
                        _,reuse_image,reuse_depth=capture(app,output/'same-component-reuse')
                        report['same_component_reuse']=dict(query=reused,pixels=visible_contour(image,reuse_image,before_depth,reuse_depth,args.seed_color))
                        app.op('mouse',event='move',x=x,y=y,observation='activity')
                        wait_ready(app)

                    report['fault_probes']=fault_probes(app,shaders,x,y,output,image,before_depth)
                    unchanged_paint(fill_state,app.state())
                    checks={}
                    report['lifecycle']=checks
                    app.op('mouse',event='move',x=width-2,y=height-2,observation='activity')
                    checks['leave']=assert_hidden(app,image,before_depth,output/'leave')
                    # A new real request is superseded before its connected region
                    # completes; delayed fence results must not restore the old line.
                    app.op('mouse',event='move',x=x,y=y,observation='activity')
                    started=hover_state(app)
                    require(started['state']=='pending','supersession case did not observe actual Pending')
                    app.op('mouse',event='move',x=width-2,y=height-2,observation='activity')
                    checks['superseded']=assert_hidden(app,image,before_depth,output/'superseded')
                    require(checks['superseded']['state']['request']>started['request'], 'mouse request ID did not advance')
                    app.op('render',observation='activity')
                    require(not hover_state(app)['ready'],'late fence result restored a cancelled contour')
                    app.op('mouse',event='move',x=x,y=y,observation='activity')
                    app.click('tool.circle')
                    checks['tool']=assert_hidden(app,image,before_depth,output/'tool-circle')
                    app.click('tool.fill')
                    app.op('mouse',event='move',x=x,y=y,observation='activity')
                    original=hover_state(app)
                    app.op('view',direction='rear',fit='selection',observation='activity')
                    app.op('render',observation='activity')
                    changed=hover_state(app)
                    require(changed['request']>original['request'],'camera change retained stale hit identity')
                    checks['camera']=dict(before=original,after=changed)
                    app.op('mouse',event='move',x=width-2,y=height-2,observation='activity')
                    app.op('view',direction=args.view,fit='selection',observation='activity')
                    checks['camera_return']=assert_hidden(app,image,before_depth,output/'camera-return')
                    unchanged_paint(fill_state,app.state())
                    # The recorded rectangle is the real clipping slider, not a
                    # back-door mutation of the painter's clipping state.
                    for event in ('move','left_down','left_up'):
                        app.op('ui',id='fill.clip',event=event,x_fraction=.5,observation='activity')
                        app.op('render',observation='activity')
                    require(app.state()['ui']['rects']['fill.clip']['selected'],'real clipping slider stayed at zero')
                    clip_shot,_,clip_depth=capture(app,output/'clip-active')
                    require(clip_depth!=before_depth,'clipping did not alter the actual surface depth')
                    require(not hover_state(app)['ready'],'clipping UI retained the old contour')
                    for event in ('move','left_down','left_up'):
                        app.op('ui',id='fill.clip',event=event,x_fraction=0.,observation='activity')
                        app.op('render',observation='activity')
                    require(not app.state()['ui']['rects']['fill.clip']['selected'],'real clipping slider did not return to zero')
                    app.op('mouse',event='move',x=width-2,y=height-2,observation='activity')
                    checks['clip_return']=assert_hidden(app,image,before_depth,output/'clip-return')
                    checks['clip_active_snapshot']=clip_shot
                    from history_case import exercise
                    checks['history']=exercise(app,x,y,original_state,4 if original_state==2 else 2)
                    # Closing the real gizmo must release this experiment, including
                    # its outstanding request, before the model leaves its owner.
                    app.op('mouse',event='move',x=x,y=y,observation='activity')
                    app.op('gizmo',target='none',observation='activity')
                    closed=app.settled(paint=False,logical_closed=True,timeout=120)
                    released=hover_state(app)
                    require(not released['armed'],'closing gizmo retained experiment resources')
                    require(released['release']['scratch_bytes']>0 and all(released['release'][k] for k in
                        ('owned_buffers_deleted','owned_programs_deleted','owned_vao_deleted')),
                        'owned GL objects survived gizmo close')
                    require(closed['volumes'][0]['paint_annotations']==fill_state['volumes'][0]['paint_annotations'],
                            'closing read-only experiment changed original painting')
                    checks['gizmo_close']=dict(release=released,paint_unchanged=True)
                    app.enter()
                    app.op('view',direction=args.view,fit='selection')
                    app.op('page_hover',action='arm',directory=str(shaders))
                    app.click('tool.fill');app.click('fill.same_color')
                    _,reentry_image,reentry_depth=capture(app,output/'reentry-before')
                    app.op('mouse',event='move',x=x,y=y,observation='activity')
                    from history_case import wait_ready
                    reentered=wait_ready(app)
                    require(reentered['seed_state']==original_state,'reentry changed original hovered material')
                    _,reentry_after,reentry_after_depth=capture(app,output/'reentry-after')
                    checks['reentry']=dict(query=reentered,pixels=visible_contour(reentry_image,reentry_after,
                        reentry_depth,reentry_after_depth,args.seed_color))
                    report['lifecycle']=checks
                    report['status'] = 'passed_stage_only'
                    report['remaining'] = ['full_gate']
            finally:
                if app is not None:
                    app.close()
    except Exception as error:
        report['error'] = str(error)
    finally:
        report['inputs_unchanged'] = all(sha256(p)==report['input_hashes'][str(p.resolve())] for p in inputs)
        if not report['inputs_unchanged']:
            report['status']='failed'
            report['error']='test inputs changed during execution'
        report['finished_utc'] = utc_now()
        write_json(output / 'report.json', report)
    print(json.dumps({'status': report['status'], 'error': report.get('error'), 'output': str(output)}))
    return 0 if report['status'] in ('passed_stage_only','passed_fault_probes_only') else 1


if __name__ == '__main__':
    raise SystemExit(main())
