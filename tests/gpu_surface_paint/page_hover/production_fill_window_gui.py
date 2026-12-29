"""Focused real Page Fill executor regression. Own app/data only; no full gate."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import time
import traceback
import numpy as np
from PIL import Image, ImageFilter

from production_direct_fill_gui import (ProductionApplication, enter_tool, click_item,
    find_point, ready, export_selection, capture, gpu_exclusive, verify_gui_policy,
    runtime_binary_manifest, shader_manifest, sha256, write_json, gui_gate)
from cpu_page_fill_batch_gui import page_value
from cpu_page_predicate_gui import slider


def events(profile, marker):
    if not profile.exists():
        return []
    with profile.open(encoding='utf-8', errors='replace') as stream:
        return [dict(re.findall(r'(\w+)=([^\s]+)', line)) for line in stream
                if marker in line]


def windows(profile):
    return events(profile, 'phase=gpu_paint_region_window result=accepted')


def check_retirement(profile, window_count):
    retired=events(profile, 'phase=gpu_paint_persistent_hierarchy_wire_compaction')
    ordinary=[e for e in retired if e.get('result')=='applied' and e.get('trigger')=='threshold']
    assert len(ordinary)<=window_count, 'ordinary wire retirement ran per GPU slice instead of per complete window'
    return len(ordinary)


def press(app, point):
    for event in ('left_down', 'left_up'):
        app.op('mouse', event=event, x=point[0], y=point[1], owned=True, observation='activity')


def wait_committed(app, profile, after, timeout=240):
    """Observe logs only: do not force draws or full-state readbacks while timing."""
    deadline=time.monotonic()+timeout
    while time.monotonic()<deadline:
        rows=events(profile, 'phase=gpu_paint_queue result=committed')
        if len(rows)>after: return rows[-1]
        failed=events(profile, 'phase=gpu_paint_page_region_edit result=failed')
        if failed: raise AssertionError(f'Direct Page worker rejected fill: {failed[-1]}')
        paused=events(profile, 'phase=gpu_paint_queue result=paused')
        if paused: raise AssertionError(f'Fill queue paused: {paused[-1]}')
        if app.process.poll() is not None: raise AssertionError('application exited during fill')
        time.sleep(.02)
    raise AssertionError('Fill did not complete autonomously')


def retained_colors(before, after, depth):
    """Compare interior material pixels in real pre-swap frames, excluding UI/edges."""
    assert before.size==after.size
    def labels(image):
        rgb=np.asarray(image.convert('RGB')).astype(np.int16)
        r,g,b=rgb[:,:,0],rgb[:,:,1],rgb[:,:,2]
        out=np.zeros(r.shape,np.uint8)
        for index,mask in enumerate(((g>r*1.5)&(g>b*1.5)&(g>35),
            (r>g*1.5)&(r>b*1.5)&(r>35), (b>r*1.5)&(b>g*1.2)&(b>35),
            (r>b*2)&(g>b*2)&(r>35)&(g>35)),1):
            out[mask]=index
        return out
    a,b=labels(before),labels(after)
    visible=np.frombuffer(depth,dtype=np.float32).reshape(a.shape)[::-1]<.99999
    visible[:,:max(600,before.width//3)]=False
    visible[:100,:]=False; visible[-100:,:]=False
    counts={}
    for color in range(1,5):
        mask=np.asarray(Image.fromarray(((a==color)&visible).astype(np.uint8)*255).
            filter(ImageFilter.MinFilter(5)))>0
        count=int(mask.sum())
        if count<100: continue
        retained=int(((b==color)&mask).sum())
        assert retained>=count*.998, f'previous material {color} disappeared/changed: {retained}/{count}'
        counts[str(color)]=dict(pixels=count,retained=retained)
    assert len(counts)>=2, 'fixture must display several original colors'
    return counts


def coverage(path):
    """Canonical depth-16 interval union; equal geometry despite leaf folding.
    This is outside the timed interaction and does not require rendering."""
    keys=np.fromfile(path,dtype='<u4').reshape(-1,4)
    assert len(keys) and np.all(keys[:,2]==0) and np.all(keys[:,3]<=16)
    lo=keys[:,1].astype(np.uint64)
    lo=((lo<<16)|(lo>>16)) & 0xffffffff
    lo=((lo & 0x00ff00ff)<<8)|((lo & 0xff00ff00)>>8)
    lo=((lo & 0x0f0f0f0f)<<4)|((lo & 0xf0f0f0f0)>>4)
    lo=((lo & 0x33333333)<<2)|((lo & 0xcccccccc)>>2)
    end=lo+(np.uint64(1) << (32-2*keys[:,3]).astype(np.uint64))
    order=np.lexsort((lo,keys[:,0])); roots=keys[order,0];lo=lo[order];end=end[order]
    assert np.all((roots[1:]!=roots[:-1])|(lo[1:]>=end[:-1])), 'overlapping selection keys'
    starts=np.r_[True,(roots[1:]!=roots[:-1])|(lo[1:]!=end[:-1])]
    stops=np.r_[starts[1:],True]
    rows=np.column_stack((roots[starts],lo[starts],end[stops])).astype('<u8')
    return dict(intervals=len(rows),sha256=hashlib.sha256(rows.tobytes()).hexdigest(),
        area_units=int(np.sum(rows[:,2]-rows[:,1])))


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--application', type=Path, required=True)
    parser.add_argument('--project', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--color', default='blue')
    parser.add_argument('--target', type=int, default=2)
    parser.add_argument('--near', type=float, nargs=2, default=(.65,.65))
    parser.add_argument('--min-members', type=int, default=262145)
    parser.add_argument('--add-target', action='store_true')
    parser.add_argument('--executor', choices=('window','direct'), default='window')
    parser.add_argument('--continuous', choices=('on','off'), default='on')
    parser.add_argument('--require-continuous', action='store_true')
    parser.add_argument('--verify-next-brush', action='store_true')
    parser.add_argument('--min-commit-peak-mib', type=float, default=0., help='Require actual direct Page producer memory above this amount')
    args=parser.parse_args()
    output=args.output.resolve()
    if output.exists(): raise RuntimeError('Fresh owned output required')
    output.mkdir(parents=True)
    report=dict(status='failed', acceptance_complete=False, project=str(args.project),
        asset_sha256=sha256(args.project), runtime_binaries=runtime_binary_manifest(args.application),
        runtime_shaders=shader_manifest(args.application.resolve().parent/'resources/shaders'),
        continuous=args.continuous, executor=args.executor,
        scope='Production Fill queue with passive log timing, exact coverage, one Undo/Redo and prepublication cancellation; Windows presentation unmeasured')
    root=Path(__file__).resolve().parents[3]
    report['source_hashes']={name:sha256(root/name) for name in (
        'src/slic3r/GUI/GpuSurfacePaint/Integration/PainterQueue.cpp',
        'src/slic3r/GUI/GpuSurfacePaint/Integration/PainterIntegration.cpp',
        'src/slic3r/GUI/GpuSurfacePaint/Integration/StrokeQueue.hpp',
        'src/slic3r/GUI/Gizmos/GLGizmoPainterBase.hpp',
        'src/slic3r/GUI/GpuSurfacePaint/Working/StrokePipeline.hpp',
        'src/slic3r/GUI/GpuSurfacePaint/Working/PersistentHierarchyWorkingBridge.cpp',
        'src/slic3r/Utils/GpuPaintTestCommands.ipp',
        'tests/gpu_surface_paint/page_hover/Hooks.hpp',
        'tests/gpu_surface_paint/page_hover/production_fill_window_gui.py',
        'src/libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp',
        'src/slic3r/GUI/GpuSurfacePaint/Fill/CpuPageFillLimits.hpp',
        'src/slic3r/GUI/GpuSurfacePaint/Archive/CanonicalPageSource.hpp',
        'src/slic3r/GUI/GpuSurfacePaint/Archive/CanonicalPageSource.cpp',
        'src/slic3r/GUI/GpuSurfacePaint/Archive/WorkingPageArchive.hpp',
        'src/slic3r/GUI/GpuSurfacePaint/Archive/WorkingPageArchive.cpp',
        'src/slic3r/GUI/GpuSurfacePaint/Operations/PageRegionEdit.hpp',
        'src/slic3r/GUI/GpuSurfacePaint/Operations/PageRegionEditTask.hpp')}
    old_environment=gui_gate.paint_environment
    def environment():
        env,removed=old_environment()
        env['CREALITY_GPU_PAINT_FILL_DIRECT_PAGE']='1' if args.executor=='direct' else '0'
        env['CREALITY_GPU_PAINT_FILL_PROGRESS']='1' if args.continuous=='on' else '0'
        return env,removed
    gui_gate.paint_environment=environment
    app=None
    with gpu_exclusive():
        report['external_before']=verify_gui_policy(None)
        try:
            app=ProductionApplication(args.application.resolve(), output/'app', report.setdefault('app',{}))
            app.deadline=time.monotonic()+1200
            profile=output/'app/paint.profile.log'
            app.request('trigger_load_project2',dict(file=str(args.project.resolve()),discard_preset_changes=True),timeout=300)
            enter_tool(app)
            if args.add_target:
                click_item(app, 'filament.add')
                app.settled(paint=True, timeout=120)
            click_item(app,'tool.fill')
            click_item(app,'fill.same_color')
            click_item(app,f'palette.{args.target}')
            pixel,point=find_point(app,output/'seed',args.color,args.near)
            report.update(seed_pixel=pixel,seed_client=point)
            app.op('mouse',event='move',x=point[0],y=point[1],owned=True,observation='activity')
            hover=ready(app)
            report['hover']=hover
            assert args.min_members <= hover['selected'] <= 50_000_000, 'fixture did not exercise intended member range'
            report['original_selection']=export_selection(app,hover,output/'original-selection')
            baseline=app.state()
            original=page_value(baseline)
            write_json(output/'before.json',baseline)
            prior_commits=len(events(profile,'phase=gpu_paint_queue result=committed'))
            press(app,point)
            completed=wait_committed(app,profile,prior_commits)
            filled=app.settled(paint=True,timeout=240)
            if args.executor=='window':
                gui_gate.require_gpu_stroke(filled)
            else:
                # Direct Page preparation intentionally has no GPU leaf replay.
                # Require the admitted Page transaction and committed GPU draw,
                # rather than fabricating a positive compute sample counter.
                stroke_profile=filled['painter']['last_stroke']
                assert stroke_profile['gpu_supported_scope'] and stroke_profile['commit_route']=='page_native'
                assert stroke_profile['gpu_samples']==0 and stroke_profile['fallback_count']==0
                assert any(m.get('last_render_used_gpu') and not m.get('last_render_provisional') and
                    not m.get('lookup_fault_latched') for m in filled['painter']['meshes']), 'direct Page result was not rendered by the committed GPU path'
            painted=page_value(filled)
            assert painted != original, 'Fill made no authoritative change'
            write_json(output/'filled.json',filled)
            entries=windows(profile)
            executing=events(profile,'phase=gpu_paint_queue result=executing')[-1]
            report['executor_to_queue_commit_ms']=(int(completed['ts_us'])-int(executing['ts_us']))/1000
            if args.executor=='window':
                assert len(entries)>1, 'real click did not execute multiple windows'
                assert len({e['queue_id'] for e in entries})==1, 'multiple logical strokes in one click'
                total=int(entries[0]['total']); consumed=0
                assert total==hover['selected']
                for item in entries:
                    count=int(item['cells']); consumed+=count
                    assert 0<count<=262144 and int(item['consumed'])==consumed and int(item['total'])==total
                    assert int(item['wire_roots'])<=524288 and int(item['wire_segments'])<=1088
                assert consumed==total, 'member sequence was truncated or duplicated'
                report['completed_windows']=entries
                report['first_window_to_queue_commit_ms']=(int(completed['ts_us'])-int(entries[0]['ts_us']))/1000
                report['ordinary_retirements']=check_retirement(profile,len(entries))
            else:
                started=events(profile,'phase=gpu_paint_page_region_edit result=started')
                prepared=events(profile,'phase=gpu_paint_page_region_edit result=ready')
                assert len(started)==len(prepared)==1 and not entries, 'direct Page path not used exclusively'
                assert int(prepared[0]['members'])==hover['selected'], 'direct Page members omitted'
                assert int(started[0]['limit_bytes']) == 1024*1024*1024, 'direct Page commit must use its independent 1 GiB cap'
                assert int(prepared[0]['limit_bytes']) == int(started[0]['limit_bytes']), 'commit budget diagnostics disagree'
                assert args.min_commit_peak_mib*1024*1024 <= int(prepared[0]['peak_bytes']) <= int(prepared[0]['limit_bytes']), 'direct Page producer did not exercise the requested bounded memory range'
                assert prepared[0]['memory_domain'] == 'none', 'successful commit reported a memory rejection'
                report['direct_page']=dict(started=started[0],prepared=prepared[0])
            # Same disconnected patch must contain all and only the original members.
            app.op('mouse',event='move',x=point[0],y=point[1],owned=True,observation='activity')
            after=ready(app,hover['request'])
            report['filled_selection']=export_selection(app,after,output/'filled-selection')
            if args.executor=='window':
                assert report['original_selection']['members_sha256']==report['filled_selection']['members_sha256'], 'Fill changed selected topology/membership'
            else:
                original_coverage=coverage(output/'original-selection/members.bin')
                filled_coverage=coverage(output/'filled-selection/members.bin')
                assert original_coverage==filled_coverage, 'direct Page edit changed exact geometric membership'
                report['normalized_selection']=original_coverage
            capture(app,output/'filled-visible')
            app.op('undo',observation='activity')
            restored=app.settled(paint=True,timeout=180)
            assert page_value(restored)==original, 'one Undo did not restore the entire original Page'
            app.op('redo',observation='activity')
            redone=app.settled(paint=True,timeout=180)
            assert page_value(redone)==painted, 'one Redo did not restore the entire filled Page'
            if args.verify_next_brush:
                # Exercise the ordinary GPU brush against the new immutable
                # (possibly shared) Page output, outside the timed Fill sample.
                click_item(app,'tool.circle'); click_item(app,'palette.1')
                slider(app,'cursor.radius',0.)
                app.op('mouse',event='move',x=point[0]+200,y=point[1],owned=True,observation='activity')
                _,brush_before,brush_depth=capture(app,output/'next-brush-before')
                before_brush_commits=len(events(profile,'phase=gpu_paint_queue result=committed'))
                app.op('mouse',event='move',x=point[0],y=point[1],owned=True,observation='activity')
                press(app,point); wait_committed(app,profile,before_brush_commits)
                brushed=app.settled(paint=True,timeout=240)
                gui_gate.require_gpu_stroke(brushed)
                brush_value=page_value(brushed)
                assert brush_value!=painted, 'subsequent GPU brush did not change the filled Page'
                app.op('mouse',event='move',x=point[0]+200,y=point[1],owned=True,observation='activity')
                _,brush_after,_=capture(app,output/'next-brush-after')
                a=np.asarray(brush_before.convert('RGB')).astype(np.int16)
                b=np.asarray(brush_after.convert('RGB')).astype(np.int16)
                mask=np.frombuffer(brush_depth,dtype=np.float32).reshape(a.shape[:2])[::-1]<.99999
                mask[:,:max(600,brush_before.width//3)]=False
                mask[:100,:]=False;mask[-100:,:]=False
                yy,xx=np.indices(mask.shape)
                mask &= (xx-pixel[0])**2+(yy-pixel[1])**2>80**2
                mask=np.asarray(Image.fromarray(mask.astype(np.uint8)*255).filter(ImageFilter.MinFilter(5)))>0
                count=int(mask.sum()); same=int((mask & (np.max(np.abs(a-b),axis=2)<=2)).sum())
                assert count>1000 and same>=count*.998, 'GPU brush changed distant shared Page pixels'
                report['next_gpu_brush']=dict(distant_pixels=count,unchanged_pixels=same)
                app.op('undo',observation='activity')
                assert page_value(app.settled(paint=True,timeout=180))==painted
                app.op('redo',observation='activity')
                assert page_value(app.settled(paint=True,timeout=180))==brush_value
                app.op('undo',observation='activity')
                assert page_value(app.settled(paint=True,timeout=180))==painted
                click_item(app,'tool.fill');click_item(app,'fill.same_color');click_item(app,f'palette.{args.target}')
            app.op('undo',observation='activity')
            assert page_value(app.settled(paint=True,timeout=180))==original
            report['single_undo_redo_exact']=True
            # Hold only result delivery on the second direct click. The real
            # worker still runs; this makes prepublication cancellation repeatable.
            app.op('mouse',event='move',x=point[0]+200,y=point[1],owned=True,observation='activity')
            _,before_image,before_depth=capture(app,output/'cancel-before')
            app.op('mouse',event='move',x=point[0],y=point[1],owned=True,observation='activity')
            ready(app)
            if args.executor=='direct':
                app.op('page_region_delivery',hold=True,observation='activity')
            press(app,point)
            deadline=time.monotonic()+180
            prefix=None
            while time.monotonic()<deadline:
                app.op('render',observation='activity')
                if args.executor=='window':
                    second=[e for e in windows(profile) if e['queue_id']!=entries[0]['queue_id']]
                    if second:
                        prefix=second[-1]
                        assert int(prefix['consumed'])<int(prefix['total']), 'fixture missed cancellation window'
                        break
                else:
                    second=events(profile,'phase=gpu_paint_page_region_edit result=ready')
                    if len(second)>1:
                        prefix=second[-1]; break
                time.sleep(.01)
            assert prefix, 'no private candidate/prefix to cancel'
            if args.require_continuous:
                prior_displays=len(events(profile,'phase=gpu_paint_region_display result=retained'))
                _,draining_image,_=capture(app,output/'draining-visible')
                assert len(events(profile,'phase=gpu_paint_region_display result=retained'))>prior_displays, 'no retained predecessor draw during private Fill'
                report['retained_display_colors']=retained_colors(before_image,draining_image,before_depth)
                assert page_value(app.state())==original, 'private windows published early'
            app.op('undo',observation='activity')
            if args.executor=='direct':
                app.op('page_region_delivery',hold=False,observation='activity')
            cancelled=app.settled(paint=True,timeout=180)
            assert page_value(cancelled)==original, 'cancelled window prefix changed authority'
            assert not cancelled['painter']['failed'] and cancelled['painter']['queue_pending']==0
            report['cancelled_prefix']=prefix
            report['partial_cancel_preserved_original']=True
            progress=events(profile,'phase=gpu_paint_region_progress')
            report['continuous_progress']=progress
            if args.require_continuous and args.executor=='window':
                assert any(e.get('result')=='armed' for e in progress), 'bounded independent Fill progress was not armed'
                assert any(e.get('result')=='poll' for e in progress), 'no independent Fill window polling'
            report['status']='passed'
        except Exception:
            report['error']=traceback.format_exc()
        finally:
            if app:
                if args.executor=='direct':
                    try: app.op('page_region_delivery',hold=False,observation='activity')
                    except Exception: pass
                app.closing=True
                try: app.close()
                except Exception:
                    report['cleanup_error']=traceback.format_exc();report['status']='failed'
            try:
                runtime_binary_manifest(args.application, expected=report['runtime_binaries'])
                assert shader_manifest(args.application.resolve().parent/'resources/shaders')==report['runtime_shaders']
            except Exception:
                report['runtime_changed']=traceback.format_exc();report['status']='failed'
            write_json(output/'report.json',report)
    print(json.dumps({k:report[k] for k in ('status','error','cleanup_error') if k in report},ensure_ascii=False))
    return 0 if report['status']=='passed' else 1

if __name__=='__main__':
    raise SystemExit(main())
