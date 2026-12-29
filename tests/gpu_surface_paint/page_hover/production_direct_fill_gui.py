"""Production immutable Page A/B. Times stop at GL submission, never Windows presentation."""
import argparse
import json
from pathlib import Path
import sys
import time
import traceback

import numpy as np
from PIL import Image, ImageFilter

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from production_fill_gui import ProductionApplication, observation, runtime_binary_manifest, shader_manifest
from cpu_page_lifecycle_gui import enter_tool, click_item
from cpu_page_predicate_gui import ui_parameters, slider
from gui_assertions import capture
from gate_support import gpu_exclusive, write_json, sha256
from run_native_component import verify_gui_policy
import gui_gate


def lifecycle_trial(app, point, output, color, paint_material):
    """Real brush, Undo/Redo and clipping on the production authority, never the test hover route."""
    baseline = gui_gate.identity(app.state())
    result = {}
    before_clip=ready(app)
    result['clip_parameters']=slider(app, 'fill.clip', .48)['painter']
    write_json(output/'clip-parameters.json',result['clip_parameters'])
    capture(app, output/'clip-before-hover')
    clip_pixel, clip_point=find_point(app,output/'clip-pick',color,(.65,.6))
    result['clip_seed_client']=clip_point
    app.op('mouse', event='move', x=clip_point[0], y=clip_point[1], owned=True, observation='activity')
    clipped = ready(app,before_clip['request'])
    result['clipped'] = dict(observation=clipped, exact=export_selection(app,clipped,output/'lifecycle-clipped'))
    slider(app, 'fill.clip', 0.)
    app.op('mouse', event='move', x=point[0], y=point[1], owned=True, observation='activity')
    result['clip_restored'] = ready(app,clipped['request'])
    assert gui_gate.identity(app.state()) == baseline, 'preview changed authoritative painting'
    click_item(app, 'tool.circle')
    click_item(app, f'palette.{paint_material}')
    slider(app, 'cursor.radius', 0.)
    for event in ('move', 'left_down', 'left_up'):
        app.op('mouse', event=event, x=point[0], y=point[1], owned=True, observation='activity')
        app.op('render', observation='activity')
    painted = app.settled(paint=True, timeout=180)
    gui_gate.require_gpu_stroke(painted)
    painted_identity = gui_gate.identity(painted)
    assert painted_identity != baseline, 'real brush did not change Page authority'
    click_item(app, 'tool.fill')
    click_item(app, 'fill.same_color')
    for name, command in (('painted', None), ('undo', 'undo'), ('redo', 'redo'), ('undo_final', 'undo')):
        if command:
            app.op(command, observation='activity')
            state = app.settled(paint=True, timeout=180)
            expected = painted_identity if command == 'redo' else baseline
            assert gui_gate.identity(state) == expected, 'history changed the complete authoritative Page'
        app.op('mouse', event='move', x=point[0], y=point[1], owned=True, observation='activity')
        value = ready(app)
        result[name] = dict(observation=value, exact=export_selection(app, value, output/('lifecycle-'+name)))
    for file in ('members_sha256', 'contours_sha256'):
        assert result['painted']['exact'][file] == result['redo']['exact'][file], 'Redo hover differs'
        assert result['undo']['exact'][file] == result['undo_final']['exact'][file], 'Undo hover differs'
    result['original_paint_restored'] = True
    # The click consumes the existing authoritative resolver. Record its complete
    # Page identity for on/off comparison, then undo instead of retaining paint.
    click_item(app, f'palette.{paint_material}')
    app.op('mouse', event='move', x=point[0], y=point[1], owned=True, observation='activity')
    hover = ready(app)
    for event in ('left_down', 'left_up'):
        app.op('mouse', event=event, x=point[0], y=point[1], owned=True, observation='activity')
        app.op('render', observation='activity')
    filled = app.settled(paint=True, timeout=180)
    gui_gate.require_gpu_stroke(filled)
    fill_identity = gui_gate.identity(filled)
    assert fill_identity != baseline, 'production Fill changed no authoritative Page'
    result['fill'] = dict(hover=hover, identity=fill_identity, observation=observation(app))
    app.op('mouse', event='move', x=point[0], y=point[1], owned=True, observation='activity')
    post_fill = ready(app, hover['request'])
    result['filled'] = dict(observation=post_fill, exact=export_selection(app,post_fill,output/'lifecycle-filled'))
    capture(app, output/'lifecycle-filled-visible')
    result['filled_wheel'] = wheel_trials(app,point,output/'filled-wheel',True)
    app.op('undo', observation='activity')
    assert gui_gate.identity(app.settled(paint=True, timeout=180)) == baseline, 'Fill Undo lost previous painting'
    result['fill_undo_restored'] = True
    result['angle_limits'] = []
    click_item(app, 'fill.edge_detection')
    for ratio, sequence, target in ((1., [120, -120, 120], 90.), (0., [-120, 120, -120], 0.)):
        slider(app, 'fill.angle', ratio)
        app.op('mouse', event='move', x=point[0], y=point[1], owned=True, observation='activity')
        prior = ready(app)
        events = [dict(event='wheel', x=point[0], y=point[1], rotation=n, delta=120, control=True) for n in sequence]
        reply = app.op('mouse_sequence', events=events, observation='activity')
        receipts = reply['mouse_dispatches']
        assert len(receipts) == len(events)
        for event, expected in zip(receipts, events):
            assert event['rotation'] == expected['rotation'] and event['control']
            a=ui_parameters(event['fill_parameters_before']); b=ui_parameters(event['fill_parameters_after'])
            assert b['angle_degrees'] == min(90,max(0,a['angle_degrees']+(1 if event['rotation']>0 else -1)))
        assert b['angle_degrees'] == target
        value = ready(app, prior['request'])
        assert value['first_draw_us'] >= receipts[-1]['finished_us'], 'saturation/reversal published an old angle'
        result['angle_limits'].append(dict(target=target, events=receipts, observation=value))
    return result


def ready(app, newer=None):
    deadline = time.monotonic()+45
    while time.monotonic() < deadline:
        app.op('render', observation='activity')
        value = observation(app)
        if value['state'] in ('rejected', 'inactive'):
            raise RuntimeError('Hover unavailable: '+str(value))
        if value['state'] == 'ready' and value.get('first_draw_ms', 0) > 0 and (newer is None or value['request'] > newer):
            return value
        time.sleep(.005)
    raise RuntimeError('Complete contour deadline exceeded')


def export_selection(app, value, output):
    app.op('page_fill_probe', action='attach', production_request=value['request'],
           output=str(output), roi_gl=[0, 0, 1, 1], selection_only=True, observation='activity')
    try:
        deadline = time.monotonic()+120
        while time.monotonic() < deadline:
            app.op('render', observation='activity')
            state = app.op('page_fill_probe', action='state', observation='activity')['page_fill_probe']
            if state.get('complete'):
                return dict(identity=state['identity'], members_sha256=sha256(output/'members.bin'),
                            contours_sha256=sha256(output/'contours.bin'))
            if state.get('state') == 'failed':
                raise RuntimeError('Selection export failed: '+str(state))
        raise RuntimeError('Selection export deadline')
    finally:
        app.op('page_fill_probe', action='release', observation='activity')


def find_point(app, output, color, relative):
    output.mkdir(parents=True,exist_ok=True)
    activity = app.op('state', observation='activity')['activity']
    shot, image, depth = capture(app, output/'before')
    rgb = np.asarray(image.convert('RGB')).astype(np.int16)
    r, g, b = rgb[:, :, 0], rgb[:, :, 1], rgb[:, :, 2]
    mask = {'red': (r > g*1.5) & (r > b*1.5) & (r > 35),
            'green': (g > r*1.5) & (g > b*1.5) & (g > 35),
            'blue': (b > r*1.5) & (b > g*1.2) & (b > 35),
            'yellow': (r > b*2) & (g > b*2) & (r > 35) & (g > 35),
            'orange': (r > g*1.2) & (g > b*1.3) & (r > 35),
            'pink': (r > g*1.5) & (b > g*1.5) & (r > 35)}[color]
    mask[:, :max(600, image.width//3)] = False
    mask[:100, :] = False
    mask[-100:, :] = False
    depths = np.frombuffer(depth, dtype=np.float32).reshape(image.height, image.width)[::-1]
    mask &= np.isfinite(depths) & (depths < .99999)
    mask = np.asarray(Image.fromarray(mask.astype(np.uint8)*255).filter(ImageFilter.MinFilter(5))) > 0
    ys, xs = np.where(mask)
    if not len(xs):
        raise RuntimeError('No interior colored model pixel; see before.png')
    index = np.argmin((xs-image.width*relative[0])**2 + (ys-image.height*relative[1])**2)
    canvas = activity['canvas']
    pixel = [int(xs[index]), int(ys[index])]
    point = (round(pixel[0]*canvas['client_width']/image.width), round(pixel[1]*canvas['client_height']/image.height))
    return pixel, point


def wheel_trials(app, point, output, export):
    output.mkdir(parents=True,exist_ok=True)
    click_item(app, 'fill.edge_detection')
    app.op('mouse', event='move', x=point[0], y=point[1], owned=True, observation='activity')
    before = ready(app)
    results = []
    for index, sequence in enumerate(([120], [-120], [120, -120, 120, -120], [120,120,-120], [-120])):
        events = [dict(event='wheel', x=point[0], y=point[1], rotation=n, delta=120, control=True) for n in sequence]
        reply = app.op('mouse_sequence', events=events, observation='activity')
        receipts = reply['mouse_dispatches']
        assert len(receipts) == len(events)
        for event, expected in zip(receipts, events):
            assert event['rotation'] == expected['rotation'] and event['control']
            a=ui_parameters(event['fill_parameters_before']);b=ui_parameters(event['fill_parameters_after'])
            assert b['angle_degrees'] == min(90,max(0,a['angle_degrees']+(1 if event['rotation']>0 else -1)))
        value = ready(app, before['request'])
        latency = (value['first_draw_us']-receipts[-1]['started_us'])/1000
        assert latency >= 0, 'obsolete contour was reported as the latest input'
        result = dict(sequence=sequence, native_events=receipts, observation=value,
                      last_input_to_complete_GL_ms=latency)
        if export:
            result['exact'] = export_selection(app,value,output/f'wheel-exact-{index}')
        results.append(result)
        before=value
    capture(app, output/'wheel-after')
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--application', required=True, type=Path)
    parser.add_argument('--project', required=True, type=Path)
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--samples', type=int, default=5)
    parser.add_argument('--direct', choices=('on','off'), default='on')
    parser.add_argument('--color', choices=('red','blue','yellow','orange','pink'), default='red')
    parser.add_argument('--paint-material', type=int, default=2, help='Different existing material for lifecycle brush and fill')
    parser.add_argument('--near', nargs=2,type=float,default=(.65,.6))
    parser.add_argument('--export',action='store_true')
    parser.add_argument('--wheel',action='store_true')
    parser.add_argument('--lifecycle',action='store_true')
    args = parser.parse_args()
    output = args.output.resolve()
    if output.exists(): raise RuntimeError('Fresh owned output required')
    output.mkdir(parents=True)
    report = dict(status='failed', samples=[], asset=str(args.project), asset_sha256=sha256(args.project),
                  direct=args.direct, color=args.color, near=args.near, paint_material=args.paint_material,
                  measurement='Native mouse/wheel dispatch to complete contour GL submission; Windows presentation unmeasured',
                  repetition='New painter/session per sample; process and OS file caches may remain warm', acceptance_complete=False)
    report['runtime_binaries']=runtime_binary_manifest(args.application)
    report['runtime_shaders']=shader_manifest(args.application.resolve().parent/'resources/shaders')
    old_environment = gui_gate.paint_environment
    def environment():
        env, removed = old_environment()
        env['CREALITY_PAINT_DIRECT_PAGE_PREVIEW'] = '1' if args.direct=='on' else '0'
        # This A/B isolates the preview algorithm and explicitly asserts GPU
        # leaf execution in its lifecycle. Keep that executor fixed; direct
        # Page commit has its own production_fill_window_gui.py A/B evidence.
        env['CREALITY_GPU_PAINT_FILL_DIRECT_PAGE'] = '0'
        return env, removed
    gui_gate.paint_environment = environment
    app = None
    with gpu_exclusive():
        report['external_before'] = verify_gui_policy(None)
        try:
            app = ProductionApplication(args.application.resolve(), output/'app', report.setdefault('app', {}))
            app.deadline=time.monotonic()+1200
            app.request('trigger_load_project2', dict(file=str(args.project.resolve()), discard_preset_changes=True), timeout=300)
            for sample in range(args.samples):
                # UI clicks do not clear the canvas hit. Leave it before entry
                # so this sample cannot reuse an unmeasured earlier query.
                app.op('mouse', event='move', x=0, y=0, owned=True, observation='activity')
                if sample:
                    click_item(app, 'tool.circle')
                    app.op('gizmo', target='none', observation='activity')
                    app.settled(paint=False, logical_closed=True, timeout=180)
                    # Logical publication may complete before the old scene
                    # presentation/conversion continuation. Finish that lifecycle
                    # before preparing another independently timed sample.
                    deadline = time.monotonic()+180
                    while True:
                        app.op('render', observation='activity')
                        closed = app.op('state', observation='activity')['activity']
                        painter = closed.get('painter', {})
                        assert not closed.get('painter_on'), 'painter reopened during exit'
                        if not painter.get('conversion_pending') and not painter.get('busy'):
                            break
                        if time.monotonic() >= deadline:
                            raise RuntimeError('Previous painter conversion did not finish')
                        time.sleep(.01)
                enter_tool(app)
                click_item(app, 'tool.fill')
                click_item(app, 'fill.same_color')
                if not sample:
                    pixel, point = find_point(app,output,args.color,args.near)
                    report.update(seed_pixel=pixel,seed_client=point)
                hit=app.op('mouse', event='move', x=point[0], y=point[1], owned=True, observation='activity')
                value=ready(app)
                assert value['cache_queries'] <= 1, 'first-hover sample reused a prebuilt region graph'
                receipt=hit['mouse_dispatch']
                value['input_to_complete_GL_ms']=(value['first_draw_us']-receipt['started_us'])/1000
                assert value['input_to_complete_GL_ms'] >= 0, 'sample returned a contour drawn before this hover'
                value['mouse_dispatch']=receipt
                report['samples'].append(value)
                capture(app, output/f'after-{sample}')
                if not sample and args.export:
                    report['exact']=export_selection(app,value,output/'exact')
                if not sample and args.wheel:
                    report['wheel']=wheel_trials(app,point,output,args.export)
            if args.lifecycle:
                report['lifecycle']=lifecycle_trial(app,point,output,args.color,args.paint_material)
            report['status'] = 'measured'
        except Exception:
            report['error'] = traceback.format_exc()
        finally:
            if app:
                app.closing = True
                try: app.close()
                except Exception:
                    report['cleanup_error'] = traceback.format_exc(); report['status'] = 'failed'
            gui_gate.paint_environment=old_environment
            try:
                runtime_binary_manifest(args.application, expected=report['runtime_binaries'])
                assert shader_manifest(args.application.resolve().parent/'resources/shaders') == report['runtime_shaders']
            except Exception:
                report['runtime_changed']=traceback.format_exc();report['status']='failed'
            if report['samples']:
                report['summary']={key:dict(median=float(np.median([s[key] for s in report['samples']])),
                    p95=float(np.percentile([s[key] for s in report['samples']],95)),n=len(report['samples']))
                    for key in ('selection_ms','first_draw_ms','input_to_complete_GL_ms','host_peak_bytes','upload_cpu_ms','draw_submit_cpu_ms')}
                report['over_500_ms']=[i for i,s in enumerate(report['samples']) if s['input_to_complete_GL_ms']>500]
            profile=output/'app/paint.profile.log'
            if profile.exists():
                report['stage_logs']=[line for line in profile.read_text(encoding='utf-8',errors='replace').splitlines()
                    if 'phase=gpu_paint_page_fill_hover result=drawn' in line]
                # Each painter starts request numbering again. Match the unique
                # native timestamp as well as ID; lifecycle fallbacks are separate.
                canonical=report['samples']+[w['observation'] for w in report.get('wheel',[])]
                lifecycle=report.get('lifecycle',{})
                canonical += [lifecycle[name]['observation'] for name in ('painted','undo','redo','undo_final','filled') if name in lifecycle]
                canonical += [w['observation'] for w in lifecycle.get('filled_wheel',[])]
                for sample in canonical:
                    lines=[line for line in report['stage_logs'] if f" request={sample['request']} " in line
                           and abs(int(line.split('ts_us=')[1].split()[0])-sample['first_draw_us'])<20000]
                    if not lines or (args.direct=='on' and not any(' direct_used=1 ' in line and
                            ' cache_builds=0 ' in line for line in lines)) or (args.direct=='off' and
                            not all(' direct_used=0 ' in line for line in lines)):
                        report['error']='Current Page A/B sample did not use the required route: '+str(sample['request'])
                        report['status']='failed'
                if args.lifecycle and args.direct=='on' and report.get('lifecycle'):
                    request=report['lifecycle']['clipped']['observation']['request']
                    clip_lines=[line for line in report['stage_logs'] if f' request={request} ' in line]
                    if not any('direct Page clipping uses precise fallback' in line for line in clip_lines):
                        report['error']='GUI clip sample did not exercise active clipping fallback';report['status']='failed'
            else:
                report['error']='Required production stage log is missing';report['status']='failed'
            write_json(output/'report.json', report)
    print(json.dumps({k: report[k] for k in ('status','summary','error') if k in report}, ensure_ascii=False))
    return int(report['status'] == 'failed')


if __name__ == '__main__':
    raise SystemExit(main())
