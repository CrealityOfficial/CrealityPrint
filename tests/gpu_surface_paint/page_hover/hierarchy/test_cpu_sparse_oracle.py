"""CPU-only native sparse selector versus archived production and exact oracles.

Usage: python test_cpu_sparse_oracle.py --executable PATH --output NEW_DIRECTORY
An archived selector export is historical small-scene evidence, never current
production acceptance. No GUI, GPU context, or production application is opened.
"""
import argparse
from fractions import Fraction
import hashlib
import json
from pathlib import Path
import random
import subprocess
import sys

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[3]
sys.path.insert(0, str(HERE.parent))
import reference as ref
from hierarchy.canonical import canonicalize
from hierarchy.direct_reference import canonical_triangle, normalize_boundary_records
from hierarchy.oracle import oracle
from hierarchy.run_native_blocks import runtime_environment

BAD = 0xffffffff
D = 1 << 31


def sha256(path):
    digest = hashlib.sha256()
    with Path(path).open('rb') as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b''):
            digest.update(block)
    return digest.hexdigest()


def key4(key):
    if len(key) == 3:
        root, path, depth = key
        return root, path & BAD, path >> 32, depth
    if len(key) == 4:
        return tuple(key)
    raise ValueError('canonical identity requires three legacy or four current words')


def exact_vertex(point):
    scaled = tuple(Fraction(str(value)) * ref.D for value in point)
    if any(value.denominator != 1 for value in scaled):
        raise ValueError('fixture geometry is outside the exact oracle grid')
    return tuple(int(value) for value in scaled)


def geometry(root, vertices):
    return root, tuple(sorted(tuple(point) for point in vertices))


def read_fixture(path):
    fixture = json.loads(path.read_text(encoding='utf-8-sig'))
    if any(int(value) != value for point in fixture['vertices'] for value in point):
        raise ValueError('small independent oracle requires integral source vertices')
    fixture['vertices'] = [tuple(int(value) for value in point) for point in fixture['vertices']]
    return fixture


def compact_fixture(fixture, seed, material):
    """Only equality classes change: selected material becomes 4, all others 2."""
    groups = []
    active = set()

    def token(node):
        if node[1] & 7 == 1:
            return 4 if node[0] == material else 2
        if node[1] & 7 != 3 or node[2] in active:
            raise ValueError('invalid fixture Page kind/cycle')
        page = fixture['pages'][node[2]]
        if page[17] != node[3] or page[18] & 7 != 3:
            raise ValueError('invalid fixture Page generation')
        active.add(node[2])
        group = len(groups)
        groups.append(None)
        groups[group] = [token(page[4 * child:4 * child + 4]) for child in range(4)]
        active.remove(node[2])
        return 0x80000000 | group

    labels, mixed = [], []
    for root, node in enumerate(fixture['roots']):
        value = token(node)
        labels.append(value if value <= 64 else 255)
        if value > 64:
            mixed.append([root, value])
    topology = []
    for neighbor, metadata in fixture['topology'][:3 * len(labels)]:
        topology.append([BAD, 255, 0] if neighbor == BAD else
                        [neighbor, metadata & 3, int(bool(metadata & 4))])
    return dict(labels=labels, mixed_roots=mixed, groups=groups,
                topology=topology, seed=key4(seed))


def world_point(fixture, root, bary):
    vertices = [fixture['vertices'][index] for index in fixture['indices'][root]]
    x, y = bary
    result = tuple(sum(Fraction(str(vertices[index][axis])) * weight
                       for index, weight in enumerate((D - x - y, x, y))) * ref.D / D
                   for axis in range(3))
    if any(value.denominator != 1 for value in result):
        raise ValueError('native boundary is outside the independent world grid')
    return tuple(int(value) for value in result)


def logical_points(row):
    if len(row) != 8:
        raise ValueError('logical boundary shape')
    root, lo, hi, depth, edge, start, end, _ = row
    if edge not in range(3) or not 0 <= start < end <= D:
        raise ValueError('logical boundary interval')
    triangle = canonical_triangle((root, lo, hi, depth))
    a, b = triangle[edge], triangle[(edge + 1) % 3]
    points = []
    for parameter in (start, end):
        point = tuple(Fraction(a[k] * D + (b[k] - a[k]) * parameter, D) for k in range(2))
        if any(value.denominator != 1 for value in point):
            raise ValueError('native logical endpoint not integral')
        points.append(tuple(int(value) for value in point))
    return root, points


def draw_points(row):
    if len(row) != 8:
        raise ValueError('draw record shape')
    root, kind, line, start, end, *reserved = row
    if kind not in range(3) or not 0 <= start < end <= D or any(reserved):
        raise ValueError('draw record interval/reserved words')
    points = [(line, value) if kind == 0 else (value, line) if kind == 1 else
              (value, line - value) for value in (start, end)]
    if any(x < 0 or y < 0 or x + y > D for x, y in points):
        raise ValueError('draw coordinate outside source triangle')
    return root, points


def validate_answer(answer, fixture, expected_keys, expected_boundary):
    members = [key4(key) for key in answer['members']]
    if len(set(members)) != len(members) or set(members) != {key4(key) for key in expected_keys}:
        raise AssertionError('native canonical selected membership differs')
    # The exact oracle enumerates geometry independently of native path descent.
    cells = {key4(cell['key']): geometry(cell['key'][0], cell['world'])
             for cell in ref.leaves(canonicalize(fixture))}
    if {cells[key] for key in members} != {cells[key4(key)] for key in expected_keys}:
        raise AssertionError('native selected geometry differs')
    boundaries, contours = answer['boundaries'], answer['contours']
    if len(boundaries) != len(contours):
        raise AssertionError('native logical/draw count differs')
    logical_edges, draw_edges = [], []
    for boundary, contour in zip(boundaries, contours):
        root, points = logical_points(boundary)
        draw_root, draw = draw_points(contour)
        if root != draw_root or sorted(points) != sorted(draw):
            raise AssertionError('draw record does not match its logical boundary')
        logical_edges.append(tuple(world_point(fixture, root, point) for point in points))
        draw_edges.append(tuple(world_point(fixture, draw_root, point) for point in draw))
    if ref.normalize(logical_edges) != expected_boundary or ref.normalize(draw_edges) != expected_boundary:
        raise AssertionError('native full normalized contour geometry differs')
    # Also exercise the strict logical schema and preserve source identities.
    normalize_boundary_records(boundaries)
    return dict(member_count=len(members), boundary_count=len(boundaries), draw_count=len(contours))


def native_case(executable, output, name, fixture, seed, material, expected):
    path = output / (name + '.input.json')
    path.write_text(json.dumps(compact_fixture(fixture, seed, material)), encoding='utf-8')
    environment = runtime_environment(executable.parents[3], output / (name + '.profile.log'))
    result = subprocess.run([str(executable), '--cpu-sparse-core-fixture', str(path)],
                            env=environment, capture_output=True, text=True, timeout=60)
    (output / (name + '.stdout.txt')).write_text(result.stdout, encoding='utf-8')
    (output / (name + '.stderr.txt')).write_text(result.stderr, encoding='utf-8')
    if result.returncode:
        raise RuntimeError(f'{name}: native fixture exit {result.returncode}: {result.stderr[-2000:]}')
    records = [line for line in result.stdout.splitlines() if line.startswith('{')]
    if len(records) != 1:
        raise ValueError(f'{name}: expected exactly one native JSON object line, found {len(records)}')
    answer = json.loads(records[0])
    if not isinstance(answer, dict):
        raise ValueError(f'{name}: native answer must be an object')
    return dict(name=name, input_sha256=sha256(path),
                **validate_answer(answer, fixture, *expected))


def production_cases(executable, output, capture):
    fixture = read_fixture(capture / 'brush-page.json')
    exported = json.loads((capture / 'selector.json').read_text(encoding='utf-8-sig'))
    canonical = canonicalize(fixture)
    cells = ref.leaves(canonical)
    by_geometry = {geometry(cell['key'][0], cell['world']): cell for cell in cells}
    identities = [geometry(cell['root'], map(exact_vertex, cell['vertices'])) for cell in exported['cells']]
    if len(set(identities)) != len(cells) or set(identities) != set(by_geometry):
        raise AssertionError('archived selector and brush Page partitions differ')
    for identity, exported_cell in zip(identities, exported['cells']):
        if by_geometry[identity]['state'] != exported_cell['state']:
            raise AssertionError('archived selector and brush Page states differ')
    keys = [by_geometry[identity]['key'] for identity in identities]
    results = []
    for index, case in enumerate(exported['cases']):
        if case['angle'] >= 0 or case['clip'] is not None:
            continue
        seed = keys[case['seed']]
        material = exported['cells'][case['seed']]['state']
        expected = ({keys[i] for i in case['selected']}, ref.normalize([
            (exact_vertex(a), exact_vertex(b)) for a, b in case['boundary']]))
        if oracle(canonical, seed) != expected:
            raise AssertionError(f'archived production case {index} disagrees with independent geometry oracle')
        results.append(native_case(executable, output, f'production-{index:03}',
                                   fixture, seed, material, expected))
    if not results:
        raise AssertionError('no same-color inactive-clip production cases')
    return results


def random_cases(executable, output, count):
    rng = random.Random(20261103)

    def tree(depth):
        if depth == 0 or rng.random() < .55:
            return rng.choice((0, 1, 2, 4))
        return [tree(depth - 1) for _ in range(4)]

    results = []
    for index in range(count):
        fixture = ref.fixture([tree(3) for _ in range(3)], fold=bool(index % 2))
        canonical = canonicalize(fixture)
        cells = ref.leaves(canonical)
        chosen = cells[rng.randrange(len(cells))]
        expected = oracle(canonical, chosen['key'])
        results.append(native_case(executable, output, f'random-{index:03}', fixture,
                                   chosen['key'], chosen['state'], expected))
    return results


def height_cases(executable, output, capture):
    fixture = read_fixture(capture / 'height-drag-page.json')
    canonical = canonicalize(fixture)
    cells = ref.leaves(canonical)
    # This capture has no paired selector export; explicitly use the independent
    # exact geometry oracle and do not count it as a production-selector case.
    results = []
    for number, index in enumerate(sorted({0, len(cells) // 2, len(cells) - 1})):
        chosen = cells[index]
        results.append(native_case(executable, output, f'height-{number:03}', fixture,
            chosen['key'], chosen['state'], oracle(canonical, chosen['key'])))
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--executable', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--capture', type=Path, default=REPO / 'out/block-production-oracle-final')
    parser.add_argument('--random-cases', type=int, default=16)
    args = parser.parse_args()
    if not 1 <= args.random_cases <= 100:
        parser.error('--random-cases must be between 1 and 100')
    executable, output, capture = args.executable.resolve(), args.output.resolve(), args.capture.resolve()
    output.mkdir(parents=True, exist_ok=False)
    report = dict(status='failed', acceptance_complete=False, gui_tested=False, gpu_tested=False,
        evidence_scope='current native core versus historical small production capture and independent world geometry',
        production_capture_current=False, production_capture=str(capture), executable=str(executable))
    paths = [executable, Path(__file__), HERE / 'CpuSparseCore.hpp', HERE / 'CpuSparseSelfTest.hpp',
             HERE / 'oracle.py', HERE / 'canonical.py', HERE / 'direct_reference.py', HERE.parent / 'reference.py',
             HERE / 'run_native_blocks.py', HERE.parents[1] / 'verification/gate_support.py',
             capture / 'selector.json', capture / 'brush-page.json', capture / 'height-drag-page.json', capture / 'report.json']
    try:
        report['hashes'] = {str(path): sha256(path) for path in paths}
        archived = json.loads((capture / 'report.json').read_text(encoding='utf-8-sig'))
        report['archived_export_binding'] = dict(status=archived.get('status'),
            inputs_unchanged=archived.get('inputs_unchanged'), source_hashes=archived.get('hashes', {}))
        report['production_cases'] = production_cases(executable, output, capture)
        report['random_cases'] = random_cases(executable, output, args.random_cases)
        report['height_independent_cases'] = height_cases(executable, output, capture)
        if not all(sha256(Path(path)) == value for path, value in report['hashes'].items()):
            raise AssertionError('oracle/native inputs changed during execution')
        report['status'] = 'passed_cpu_sparse_small_oracles'
    except Exception as error:
        report['error'] = str(error)
        raise
    finally:
        (output / 'report.json').write_text(json.dumps(report, indent=2), encoding='utf-8')
    print(json.dumps(dict(status=report['status'], production_cases=len(report['production_cases']),
        random_cases=len(report['random_cases']), height_cases=len(report['height_independent_cases']),
        production_capture_current=False, acceptance_complete=False)))


if __name__ == '__main__':
    main()
