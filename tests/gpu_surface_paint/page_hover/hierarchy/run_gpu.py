"""Run bounded hardware tests, serially, without launching or closing a GUI."""
import argparse
import hashlib
import json
from pathlib import Path
import sys
import time

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
sys.path.insert(0, str(HERE.parents[1] / 'verification'))
from gl_context import Context
from gate_support import gpu_exclusive, active_gui_processes
from hierarchy.gpu import GpuCanonical, GpuQuery
from hierarchy.canonical import canonicalize
from hierarchy.regions import RegionIndex, MergeTree
from hierarchy.oracle import oracle
from hierarchy.test_regions import fan
import reference as ref


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--scale', action='store_true')
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    report = dict(status='failed', acceptance_complete=False, cases=[])
    inputs = list(HERE.glob('*.py')) + list(HERE.glob('*.cs')) + [
        HERE.parent/'reference.py', HERE.parent/'gl_context.py',
        HERE.parents[1]/'verification/gate_support.py']
    report['hashes'] = {str(p): hashlib.sha256(p.read_bytes()).hexdigest() for p in inputs}
    try:
        with gpu_exclusive():
            assert not active_gui_processes(), 'existing user GUI; nothing terminated'
            with Context() as gl:
                report['renderer'] = gl.renderer
                canonical = GpuCanonical(gl)
                samples = [
                    ('uniform', [[2, 2, 2, 2]], [2]),
                    ('forward_reference', [[0x80000001]*4, [7]*4], [7, 7]),
                    ('backward_reference', [[7]*4, [0x80000000]*4], [7, 7]),
                    ('mixed', [[0x80000001, 3, 2, 2], [2]*4], [0x80000000, 2]),
                    ('depth31', [[0x80000000|(i+1)]*4 for i in range(30)]+[[4]*4], [4]*31),
                ]
                for name, groups, expected in samples:
                    actual, metrics = canonical.run(groups)
                    assert actual == expected, (name, actual, expected)
                    report['cases'].append(dict(name=name, **metrics))
                    for split in (0, 2, len(groups)*4):
                        actual, metrics = canonical.run(groups, borrowed_split=split)
                        assert actual == expected, ('borrowed_'+name, split, actual, expected)
                        report['cases'].append(dict(name='borrowed_'+name, split_words=split, **metrics))
                for name, groups, budget in [
                    ('cycle', [[0x80000000]*4], 32*1024*1024),
                    ('invalid_child', [[0x80000001]*4], 32*1024*1024),
                    ('invalid_color', [[65]*4], 32*1024*1024),
                    ('budget', [[2]*4], 16),
                ]:
                    rejected = False
                    try:
                        canonical.run(groups, budget)
                    except ValueError:
                        rejected = True
                    assert rejected, name + ' was incorrectly published'
                    report['cases'].append(dict(name=name, rejected=True))
                retained = gl.buffer(0, bytes(256))
                try:
                    rejected = False
                    try:
                        canonical.run([[2]*4], budget=256)
                    except ValueError:
                        rejected = True
                    assert rejected, 'canonical budget ignores retained buffers'
                    report['cases'].append(dict(name='canonical_retained_budget', rejected=True))
                finally:
                    gl.delete_buffers([retained])
                query = GpuQuery(gl)
                for name, fixture in [('fan', fan()), ('mixed', ref.fixture([[2, 2, 3, 2], 2, 0], fold=True)),
                                      ('islands', ref.fixture([[2, 2, 2, 0], 0, 0]))]:
                    fixture = canonicalize(fixture)
                    index = RegionIndex(fixture, block_roots=1)
                    for clip in [None, (1, 0, 0, -1.5), (-1, -1, 0, 1)]:
                        for seed in (index.cells[0]['key'], index.cells[-1]['key']):
                            view, _ = index.view(seed, clip)
                            upload = query.upload(view['tree'], view['mapping'], [s[0] for s in index.segments])
                            for angle in [-1, 0, 30, 50, 90, 30]:
                                from math import cos, radians
                                threshold = -1 if angle < 0 else cos(radians(angle))-1e-4
                                flags, boundaries, metrics = query.query(view['mapping'][index.by_key[seed]], threshold)
                                selected = {c['key'] for c, flag in zip(index.cells, flags) if flag}
                                edges = [(s[1], s[2]) for s, flag in zip(index.segments, boundaries) if flag]
                                expected = oracle(fixture, seed, angle, clip)
                                assert (selected, ref.normalize(edges)) == expected, (name, clip, seed, angle)
                                report['cases'].append(dict(name='region_'+name, angle=angle, clip=clip, seed=seed,
                                                           selected=len(selected), **upload, **metrics))
                query.close()
                if args.scale:
                    # Adversarial long merge chain: binary jumps must keep warm
                    # queries bounded despite the original component diameter.
                    report['scale'] = []
                    for count in (16384, 65536, 131072):
                        begin = time.perf_counter()
                        tree = MergeTree(count, [(i, i+1, 1-i/count) for i in range(count-1)])
                        prepare_ms = (time.perf_counter()-begin)*1000
                        upload = query.upload(tree, list(range(count)),
                                              [[0]]+[[i, i+1] for i in range(count-1)]+[[count-1]])
                        samples = []
                        for threshold in (.5, .9, .1, .5, .9, .1):
                            flags, boundaries, metrics = query.query(0, threshold)
                            expected = min(count, int((1-threshold)*count+1e-10)+2)
                            assert sum(flags) == expected and sum(boundaries) == 1, (count, threshold)
                            samples.append(metrics['native_wall_ms'])
                        report['scale'].append(dict(regions=count, cpu_prepare_ms=prepare_ms, **upload,
                            native_samples_ms=samples, gui_tested=False, production_borrowed=False))
                        # Peak accounting must reject replacement with too little
                        # room and keep the previous buffers queryable.
                        rejected = False
                        try:
                            query.upload(tree, list(range(count)), [[0]], budget=16)
                        except ValueError:
                            rejected = True
                        assert rejected
                        assert sum(query.query(0, .5)[0]) == count//2+2
                        query.close()
                report['status'] = 'passed_gpu_stage_only'
    except BaseException as error:
        report['error'] = str(error)
        raise
    finally:
        report['inputs_unchanged'] = all(hashlib.sha256(Path(p).read_bytes()).hexdigest() == h
                                         for p, h in report['hashes'].items())
        (args.output / 'report.json').write_text(json.dumps(report, indent=2)+'\n', encoding='utf-8')
    print(json.dumps(dict(status=report['status'], cases=len(report['cases']), renderer=report['renderer'])))


if __name__ == '__main__':
    main()
