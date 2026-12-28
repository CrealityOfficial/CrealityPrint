"""Bounded block experiment driver; reports are partial until the full gate."""
import argparse
import json
import sys
from pathlib import Path


def parse_args(argv=None):
    parser = argparse.ArgumentParser()
    parser.add_argument('--stage', choices=('budget', 'blocks', 'scan'), required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--budget-mib', type=int, choices=(32, 64, 128), default=32)
    parser.add_argument('--budgets', nargs='+', type=int, choices=(32, 64, 128), default=[32, 64, 128])
    parser.add_argument('--application', type=Path)
    parser.add_argument('--project', type=Path)
    parser.add_argument('--block-roots', type=int, choices=(256,1024,4096), default=256)
    return parser.parse_args(argv)


def gpu_blocks(args):
    here = Path(__file__).resolve().parent
    sys.path.insert(0, str(here.parent))
    sys.path.insert(0, str(here.parents[1]/'verification'))
    from gl_context import Context
    from gate_support import gpu_exclusive, active_gui_processes, sha256
    from hierarchy.block_gpu import BlockGpu
    from hierarchy.blocks import compress_forest
    import random
    import struct
    report = dict(status='failed', acceptance_complete=False, cases=[])
    args.output.mkdir(parents=True, exist_ok=False)
    paths = list(here.glob('*.py')) + list(here.glob('*.cs')) + [here.parent/'gl_context.py']
    report['hashes'] = {str(p.resolve()): sha256(p) for p in paths}
    try:
        with gpu_exclusive():
            if active_gui_processes():
                raise RuntimeError('existing GUI; nothing terminated')
            with Context() as gl:
                report['renderer'] = gl.renderer
                gpu = BlockGpu(gl)
                rng = random.Random(591)
                fixtures = [(6, [(0, 1, .9), (1, 2, .6), (2, 3, .8), (1, 4, .7), (4, 5, .4)], {0, 3, 5}),
                            (3, [(0,1,-0.0),(1,2,.9),(0,2,.8)], {0,1}),
                            (3, [], set()), (3, [], {0, 2})]
                for count in (8, 64, 256, 1024, 4096):
                    edges = [(i, i+1, rng.choice((.25, .5, .75, 1.))) for i in range(count-1)]
                    edges += [(i, i+2, rng.choice((.25, .5, .75, 1.))) for i in range(count-2)]
                    fixtures.append((count, edges, set(range(0, count, 11))))
                for count, edges, terminals in fixtures:
                    edges = [(a, b, struct.unpack('<f', struct.pack('<f', w))[0]) for a, b, w in edges]
                    expected = compress_forest(count, edges, terminals)
                    kept, links, metrics = gpu.run(count, edges, terminals, args.budget_mib*1024*1024)
                    if kept != expected[0] or sorted(links) != sorted(expected[1]):
                        raise AssertionError((count, kept[:16], links[:16], expected[1][:16]))
                    report['cases'].append(dict(nodes=count, terminals=len(terminals), kept=len(kept), **metrics))
                import reference as ref
                from hierarchy.test_regions import fan
                report['source_cases']=[]
                for fixture in (ref.fixture([2,2,0]), ref.fixture([[2,2,3,2],2,0]),
                                ref.fixture([[[2,2,2,2],3,2,[2,0,2,0]],2,0]), fan()):
                    for begin,count in ((0,3),(0,1),(1,2)):
                        report['source_cases'].append(gpu.source_fixture(fixture,begin,count,args.budget_mib*1024*1024))
                fragmented=ref.fixture([[[2,0,2,3],0,2,3] if i%3==0 else 2 for i in range(256)])
                fragmented['vertices']=[p for i in range(256) for p in ((i*3,0,0),(i*3+1,0,0),(i*3,1,0))]
                fragmented['indices']=[(i*3,i*3+1,i*3+2) for i in range(256)]
                fragmented['topology']=[[ref.INVALID,0] for _ in range(256*3)]
                report['source_cases'].append(gpu.source_fixture(fragmented,0,256,args.budget_mib*1024*1024))
                report['source_cases'].append(gpu.source_fixture(fragmented,0,256,args.budget_mib*1024*1024,node_limit=128,expected_error=8))
                def subdivided(depth):
                    return [2,2,3,2] if depth==1 else [subdivided(depth-1) for _ in range(4)]
                dense=ref.fixture([[subdivided(7),subdivided(6),subdivided(6),subdivided(6)],2,0])
                report['source_cases'].append(gpu.source_fixture(dense,0,1,args.budget_mib*1024*1024))
                for seed in range(6):
                    source_rng=random.Random(seed+711)
                    def adaptive(depth):
                        return source_rng.randrange(4) if depth==0 or source_rng.random()<.35 else [adaptive(depth-1) for _ in range(4)]
                    fixture=ref.fixture([adaptive(5),adaptive(5),adaptive(5)])
                    for begin,count in ((0,3),(0,1)):
                        report['source_cases'].append(gpu.source_fixture(fixture,begin,count,args.budget_mib*1024*1024))
                report['status'] = 'passed_gpu_compression_only'
    except BaseException as error:
        report['error'] = str(error)
        raise
    finally:
        report['inputs_unchanged'] = all(sha256(Path(p)) == h for p, h in report['hashes'].items())
        (args.output/'report.json').write_text(json.dumps(report, indent=2)+'\n')
    print(json.dumps(dict(status=report['status'], cases=len(report['cases']))))


def native_scan(args):
    import subprocess
    here=Path(__file__).resolve().parent
    if not args.application or not args.project:
        raise ValueError('native scan requires --application and --project')
    args.output.mkdir(parents=True,exist_ok=False)
    report=dict(status='failed_diagnostic_run',acceptance_complete=False,groups=[])
    try:
        for mib in args.budgets:
            directory=args.output/f'budget-{mib}'
            command=[sys.executable,str(here/'production_probe.py'),'--application',str(args.application),
                     '--project',str(args.project),'--output',str(directory),'--engine','blocks',
                     '--budget-mib',str(mib),'--block-roots',str(args.block_roots)]
            if args.stage=='budget':command.append('--budget-probe')
            with (args.output/f'budget-{mib}.log').open('xb') as log:
                result=subprocess.run(command,stdout=log,stderr=subprocess.STDOUT,timeout=750)
            path=directory/'report.json'
            group=json.loads(path.read_text()) if path.exists() else {'error':'missing owned-session report'}
            report['groups'].append(dict(budget_mib=mib,exit_code=result.returncode,
                status=group.get('status','failed'),scan=group.get('block_scan'),error=group.get('error')))
        if all(g['exit_code']==0 and g['status']=='recorded_block_diagnostic' for g in report['groups']):
            report['status']='diagnostic_only'
    finally:
        (args.output/'report.json').write_text(json.dumps(report,indent=2)+'\n')
    print(json.dumps(dict(status=report['status'],report=str(args.output/'report.json'))))
    return 0 if report['status']=='diagnostic_only' else 1


if __name__ == '__main__':
    args = parse_args()
    if args.stage == 'blocks':
        gpu_blocks(args)
    elif args.stage in ('scan','budget'):
        raise SystemExit(native_scan(args))
