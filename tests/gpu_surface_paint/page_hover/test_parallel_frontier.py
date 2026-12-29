"""Hardware regression: an actual connected frontier must execute concurrently."""
import argparse
import json
from pathlib import Path
from resident_validation import Context, Resident, gpu_exclusive, active_gui_processes
import reference as ref


def check(query, fixture):
    assert all(float(v).is_integer() for row in fixture['vertices'] for v in row)
    fixture['vertices'] = [[int(v) for v in row] for row in fixture['vertices']]
    state, keys, edges, metrics = query.run(fixture, 0, (.413, .127))
    expected, boundary, _ = ref.component(fixture, 0, (.413, .127))
    from run import decoded_edges
    assert state[3] == 0 and state[0] == state[1]
    assert {(k[0], k[1] + (k[2] << 32), k[3]) for k in keys} == expected
    assert len(keys) == len(expected)
    assert ref.normalize(decoded_edges(fixture, edges)) == boundary
    assert metrics.get('max_active_workers', 1) > 1, 'connected frontier remained serial'
    assert query.probe(0, (.413, .127)) == 1, 'cached component missed original seed'
    assert query.probe(0, (.213, .511)) == 0, 'cached component accepted another region'
    print(json.dumps(metrics))


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--height', required=True, type=Path)
    parser.add_argument('--serial', action='store_true')
    args = parser.parse_args()
    if args.serial:
        implementation = Resident
    else:
        from parallel_validation import Parallel
        implementation = Parallel
    with gpu_exclusive():
        assert not active_gui_processes()
        with Context() as gl:
            query = implementation(gl)
            try:
                check(query, json.loads(args.height.read_text()))
            finally:
                query.close()
