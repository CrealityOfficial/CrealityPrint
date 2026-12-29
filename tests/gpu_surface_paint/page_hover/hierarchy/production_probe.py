"""Read-only, opt-in real project probe. Does not claim hover/GUI timing."""
import argparse
import json
from pathlib import Path
import shutil
import sys
import time

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
from production_gui import HoverApplication, ASSET_SHA
from gui_assertions import capture, unchanged_paint
from compact_lookup import source as lookup
from parallel_shader import source as shader
from gate_support import gpu_exclusive, sha256, write_json
from gui_gate import active_gui_processes, require


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--application', type=Path, required=True)
    parser.add_argument('--project', type=Path)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--preflight-only', action='store_true')
    parser.add_argument('--engine', choices=('probe','blocks'), default='probe')
    parser.add_argument('--budget-mib', type=int, choices=(32,64,128), default=32)
    parser.add_argument('--block-roots', type=int, choices=(256,1024,4096), default=256)
    parser.add_argument('--budget-probe', action='store_true')
    args = parser.parse_args()
    output = args.output.resolve(); output.mkdir(parents=True, exist_ok=False)
    staged = output/'shaders'; staged.mkdir()
    (staged/'production_lookup.glsl').write_text(lookup(), encoding='utf-8')
    (staged/'resident_hover.cs').write_text(shader(), encoding='utf-8')
    shutil.copyfile(HERE.parent/'resident_contour.vs', staged/'resident_contour.vs')
    shutil.copyfile(HERE/'canonical.cs', staged/'canonical.cs')
    if args.engine == 'blocks':
        for name in ('block_source.cs','block_build.cs','block_pack.cs'):
            shutil.copyfile(HERE/name, staged/name)
    report = dict(status='failed', acceptance_complete=False, case={}, gui_outline_tested=False)
    app = None
    inputs = [args.application, args.application.with_name('CrealityPrint_Slicer.dll'),
              HERE.parent/'Native.hpp', Path(__file__), HERE.parent/'production_gui.py',
              HERE.parent/'gui_assertions.py', HERE.parent/'compact_lookup.py',
              HERE.parent/'parallel_shader.py', HERE.parent/'resident_contour.vs',
              HERE.parents[1]/'verification/gui_gate.py', HERE.parents[1]/'verification/gate_support.py',
              HERE.parents[1]/'verification/large_height_gate.py'] + list(HERE.glob('*.hpp')) + list(HERE.glob('*.cs'))
    report['hashes'] = {str(p.resolve()): sha256(p) for p in inputs}
    try:
        with gpu_exclusive():
            require(not active_gui_processes(), 'existing GUI; nothing terminated')
            try:
                app = HoverApplication(args.application.resolve(), output/'app', report['case'])
                app.engine, app.page_source, app.local_steps = 'parallel', 'compact', 1
                if not args.preflight_only:
                    require(args.project and sha256(args.project) == ASSET_SHA, 'project identity differs')
                    report['asset_sha256'] = ASSET_SHA
                    loaded = app.request('trigger_load_project2', dict(file=str(args.project.resolve()), discard_preset_changes=True), timeout=180)
                    require(loaded['payload']['status'] == 'loaded', 'project did not load')
                    app.op('select_all'); app.op('view', direction='right', fit='selection')
                    app.settled(paint=False, timeout=120)
                    app.enter()
                config = dict(engine='blocks',budget_mib=args.budget_mib,block_roots=args.block_roots,budget_probe=args.budget_probe) if args.engine=='blocks' else dict(hierarchy_probe=True)
                armed = app.op('page_hover', action='arm', directory=str(staged), **config)['page_hover']
                require(armed.get('blocks_enabled' if args.engine=='blocks' else 'hierarchy_probe_enabled') is True, 'read-only probe not implemented')
                if args.engine=='blocks':
                    require(armed['blocks']['source']['identity'] and armed['blocks']['source']['borrowed_gpu_bytes']>0,
                        'block arm did not freeze production allocation inventory')
                    report['arm_source']=armed['blocks']['source']
                if not args.preflight_only:
                    deadline = time.monotonic()+180
                    while not app.state()['ui']['rects'].get('tool.fill', {}).get('enabled'):
                        require(time.monotonic() < deadline, 'fill entry deadline')
                        app.op('render'); time.sleep(.1)
                    app.click('tool.fill'); app.click('fill.same_color')
                    before = app.state()
                    shot, _, _ = capture(app, output/'before')
                    from PIL import Image, ImageFilter
                    image = Image.frombytes('RGBA', (shot['width'], shot['height']), Path(shot['rgba_path']).read_bytes()).transpose(Image.Transpose.FLIP_TOP_BOTTOM)
                    mask = Image.new('L', image.size)
                    for y in range(100, image.height-80):
                        for x in range(max(600, image.width//3), image.width-80):
                            r, g, b, _ = image.getpixel((x, y))
                            if r > 90 and r > g*1.2 and g > b*1.3: mask.putpixel((x, y), 255)
                    mask = mask.filter(ImageFilter.MinFilter(5))
                    points = [(x, y) for y in range(100, image.height-80)
                              for x in range(max(600, image.width//3), image.width-80) if mask.getpixel((x, y))]
                    require(points, 'no orange interior seed')
                    x, y = points[len(points)//2]
                    report['seed_pixel'] = [x, y]
                    app.op('mouse', event='move', x=x, y=y, observation='activity')
                    deadline = time.monotonic()+(195 if args.engine=='blocks' else 60)
                    while True:
                        app.op('render', observation='activity')
                        state = app.op('page_hover', action='state', observation='activity')['page_hover']
                        if state['state'] in ('hierarchy_probe_ready', 'block_scan_finished', 'rejected'): break
                        require(time.monotonic() < deadline, 'probe deadline')
                        time.sleep(.01)
                    report['probe'] = state
                    require(state['state'] == ('block_scan_finished' if args.engine=='blocks' else 'hierarchy_probe_ready'), json.dumps(state))
                    unchanged_paint(before, app.state())
                    report['paint_unchanged'] = True
                    if args.engine=='blocks':
                        report['block_scan']=state['blocks']
                        finished=app.op('page_hover',action='state',observation='activity')['page_hover']['blocks']
                        require(finished['scan_wall_ms']==state['blocks']['scan_wall_ms'],'completed scan clock changed')
                        report['scan_clock_frozen']=True
                        report['status']='recorded_block_diagnostic'
                        if args.budget_probe:
                            require(state['blocks']['budget_probe']['completed_retirement_collected'], 'budget retirement evidence missing')
                            def rearm(mib, abort=False):
                                until=time.monotonic()+2
                                while True:
                                    try:
                                        return app.op('page_hover',action='rearm',directory=str(staged),engine='blocks',
                                            budget_mib=mib,block_roots=args.block_roots,budget_probe=True,
                                            abort_after_canonical=abort)['page_hover']
                                    except RuntimeError as error:
                                        if 'previous block allocations are still retiring' not in str(error) or time.monotonic()>=until:raise
                                        time.sleep(.01)
                            def complete_probe():
                                app.op('mouse',event='move',x=x,y=y,observation='activity')
                                until=time.monotonic()+10
                                while True:
                                    app.op('render',observation='activity')
                                    result=app.op('page_hover',action='state',observation='activity')['page_hover']
                                    if result['state'] in ('block_scan_finished','rejected'):return result
                                    require(time.monotonic()<until,'rearm diagnostic deadline')
                                    time.sleep(.01)
                            rearm(args.budget_mib,True)
                            failed=complete_probe()
                            require(failed['state']=='rejected' and 'injected block canonical dispatch failure' in failed['error'],
                                'canonical-only retirement case did not run')
                            report['canonical_only_failure']=failed['blocks']
                            reset=rearm(32)
                            require(reset['blocks']['owned_live_bytes']==0 and reset['blocks']['budget_bytes']==33554432,
                                'mainline inherited diagnostic allowance')
                            mainline=complete_probe()
                            require(mainline['state']=='block_scan_finished','mainline rearm rejected')
                            report['rearm_mainline']=mainline['blocks']
                            receipt=mainline['blocks']['retirement_receipt']
                            require(receipt['pending_batches']==0 and receipt['deleted_buffers']>=16 and
                                receipt['collected_bytes']>=state['blocks']['owned_live_bytes']+failed['blocks']['owned_live_bytes'],
                                'queued or canonical-only storage was not retired')
                            require(mainline['blocks']['owned_peak_bytes']==33554432,'mainline budget pressure differs')
                            unchanged_paint(before,app.state())
                        return
                    require(state['hierarchy_probe']['borrowed_groups'], 'probe duplicated production groups')
                    app.op('page_hover', action='elapse_request_budget', observation='activity')
                    app.op('render', observation='activity')
                    retained = app.op('page_hover', action='state', observation='activity')['page_hover']
                    require(retained['state'] == 'hierarchy_probe_ready', 'completed probe expired without input change')
                    report['completed_survives_request_deadline'] = True
                report['status'] = 'passed_probe_only'
            finally:
                if app is not None: app.close()
    except BaseException as error:
        report['error'] = str(error)
        raise
    finally:
        report['inputs_unchanged'] = all(sha256(Path(p)) == h for p, h in report['hashes'].items())
        write_json(output/'report.json', report)
    print(json.dumps(dict(status=report['status'], probe=report.get('probe', {}).get('hierarchy_probe'))))


if __name__ == '__main__':
    main()
