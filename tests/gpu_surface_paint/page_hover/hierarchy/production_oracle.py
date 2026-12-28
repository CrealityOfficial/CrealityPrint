"""Compare the experiment with real Page projection / CPU selector output."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
sys.path.insert(0, str(HERE.parents[1]/'verification'))
from gate_support import active_gui_processes, gpu_exclusive, powershell_script, sha256, write_json
from hierarchy.canonical import canonicalize
from hierarchy.regions import RegionIndex
from hierarchy.oracle import oracle
import reference as ref


def validate(fixture, exported, gpu=None):
    if any(int(v) != v for point in fixture['vertices'] for v in point):
        raise ValueError('small production oracle requires exact integral source geometry')
    fixture = dict(fixture, vertices=[tuple(int(v) for v in point) for point in fixture['vertices']])
    canonical = canonicalize(fixture)
    cells = ref.leaves(canonical)
    def vertex(v):
        scaled = tuple(round(x*ref.D) for x in v)
        if any(abs(s/ref.D-x) > 1e-7 for s, x in zip(scaled, v)):
            raise ValueError('oracle fixture outside exact integer geometry')
        return scaled
    def identity(root, state, vertices):
        return root, state, tuple(sorted(vertices))
    by_geometry = {identity(c['key'][0], c['state'], c['world']): c['key'] for c in cells}
    exported_ids = [identity(c['root'], c['state'], [vertex(v) for v in c['vertices']])
                    for c in exported['cells']]
    if len(set(exported_ids)) != len(cells) or set(exported_ids) != set(by_geometry):
        raise AssertionError('production selector canonical leaf partition differs')
    keys = [by_geometry[key] for key in exported_ids]
    index = RegionIndex(canonical)
    from hierarchy.blocks import build_block, query as block_query
    block_cache={}
    gpu_samples = []
    for number, case in enumerate(exported['cases']):
        seed = keys[case['seed']]
        expected = ({keys[i] for i in case['selected']}, ref.normalize([
            (vertex(a), vertex(b)) for a, b in case['boundary']]))
        independent = oracle(canonical, seed, case['angle'], case['clip'])
        actual = index.query(seed, case['angle'], case['clip'])
        clip_key=tuple(case['clip']) if case['clip'] is not None else None
        if clip_key not in block_cache:
            block_cache[clip_key]=[build_block(canonical,(root,),case['clip'],1<<20)
                                   for root in range(len(canonical['indices']))]
        from math import cos,radians
        block_actual=block_query(block_cache[clip_key],canonical,seed,
            -1 if case['angle']<0 else cos(radians(case['angle']))-1e-4,case['clip'])
        if block_actual!=expected:raise AssertionError(f'block expansion differs from CPU selector case {number}')
        if independent != expected or (actual.selected, actual.boundary) != expected:
            raise AssertionError(f'CPU selector case {number} differs: seed={seed}, angle={case["angle"]}, clip={case["clip"]}')
        if gpu is not None:
            from math import cos, radians
            view, _ = index.view(seed, case['clip'])
            gpu.upload(view['tree'], view['mapping'], [s[0] for s in index.segments])
            threshold = -1 if case['angle'] < 0 else cos(radians(case['angle']))-1e-4
            flags, boundary, metrics = gpu.query(view['mapping'][index.by_key[seed]], threshold)
            selected = {c['key'] for c, flag in zip(index.cells, flags) if flag}
            edges = [(s[1], s[2]) for s, flag in zip(index.segments, boundary) if flag]
            if (selected, ref.normalize(edges)) != expected:
                raise AssertionError(f'GPU query differs from actual CPU selector: {number}')
            gpu_samples.append(metrics['native_wall_ms'])
    result = dict(canonical_leaves=len(cells), production_selector_cases=len(exported['cases']),
                  block_model_selector_cases=len(exported['cases']),gpu_query_cases=len(gpu_samples), native_query_ms=gpu_samples)
    critical = exported['critical_angle']
    assert critical['block_source_weight']==critical['weight'], 'block source CPU float predicate differs'
    assert exported['block_nonfinite_normal_rejected'], 'block source admitted a nonfinite normal'
    assert exported['block_zero_normal_weight'] == 0, 'block source zero normal differs from legacy CPU weight'
    f = ref.fixture([0, 0]); f['vertices'] = [(0,0,0), (2,0,0), (0,2,0), (0,-31814,31823)]
    f['indices'] = [(0,1,2), (1,0,3)]
    f['topology'] = [[1,4], [ref.INVALID,0], [ref.INVALID,0], [0,4], [ref.INVALID,0], [ref.INVALID,0]]
    expected = {(i, 0, 0) for i in critical['selected']}
    recomputed = RegionIndex(f).query((0,0,0), 45).selected
    f['edge_weights'] = [(0,1,critical['weight'])]
    numeric = RegionIndex(f)
    assert numeric.query((0,0,0),45, threshold=critical['threshold']).selected == expected
    summaries=[build_block(f,(i,),None,1024) for i in range(2)]
    assert block_query(summaries,f,(0,0,0),critical['threshold'],None)[0]==expected
    if gpu is not None:
        view, _ = numeric.view((0,0,0))
        gpu.upload(view['tree'], view['mapping'], [s[0] for s in numeric.segments])
        flags, _, _ = gpu.query(view['mapping'][0], critical['threshold'])
        assert {c['key'] for c, flag in zip(numeric.cells, flags) if flag} == expected
    result['critical_angle'] = dict(**critical, recomputed_double_agrees=(recomputed == expected),
                                  predicate_source='actual production CPU float dot and angle threshold')
    return result


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--build-dir', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    output = args.output.resolve(); output.mkdir(parents=True, exist_ok=False)
    build = args.build_dir.resolve()
    exe = build/'tests/gpu_surface_paint/Release/gpu_paint_working_page_cache_gl_tests.exe'
    paths = [exe, HERE.parents[1]/'BrushPageFillReplay.hpp', HERE/'SelectorOracle.ipp',
             HERE.parent/'reference.py', HERE.parent/'gl_context.py',
             HERE.parents[1]/'verification/gate_support.py'] + list(HERE.glob('*.py')) + list(HERE.glob('*.cs')) + list(HERE.glob('*.hpp'))
    report = dict(status='failed', acceptance_complete=False, gui_tested=False,
                  hashes={str(p): sha256(p) for p in paths})
    env = dict(os.environ, GPU_PAINT_PAGE_HOVER_EXPORT=str(output/'brush-page.json'),
               GPU_PAINT_PAGE_HOVER_HEIGHT_EXPORT=str(output/'height-drag-page.json'),
               GPU_PAINT_HIERARCHY_SELECTOR_EXPORT=str(output/'selector.json'))
    command = powershell_script(HERE.parents[1]/'run_regression.ps1',
        ['-BuildDirectory', build, '-OutputDirectory', output/'native', '-SkipBuild',
         '-StageShaderResources', '-TestRegex', '^gpu_paint_brush_page_connected_fill_gl$'])
    try:
        with gpu_exclusive():
            if active_gui_processes():
                raise RuntimeError('existing GUI; nothing terminated')
            with (output/'native.log').open('xb') as log:
                result = subprocess.run(command, env=env, stdout=log, stderr=subprocess.STDOUT, timeout=600)
            if result.returncode:
                raise RuntimeError(f'production replay exited {result.returncode}; see native.log')
        if not (output/'selector.json').exists():
            raise AssertionError('production selector export is not implemented')
        from gl_context import Context
        from hierarchy.gpu import GpuQuery
        with gpu_exclusive():
            if active_gui_processes():
                raise RuntimeError('existing GUI; nothing terminated')
            with Context() as gl:
                gpu = GpuQuery(gl)
                try:
                    report.update(validate(json.loads((output/'brush-page.json').read_text()),
                                           json.loads((output/'selector.json').read_text()), gpu))
                finally:
                    gpu.close()
        report['status'] = 'passed_small_production_oracle'
    except BaseException as error:
        report['error'] = str(error)
        raise
    finally:
        report['inputs_unchanged'] = all(sha256(Path(p)) == h for p, h in report['hashes'].items())
        write_json(output/'report.json', report)
    print(json.dumps({k: v for k, v in report.items() if k != 'hashes'}))


if __name__ == '__main__':
    main()
