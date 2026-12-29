"""Compare complete production Page selections and visible outlines from an A/B pair."""
import argparse
import json
from pathlib import Path

import numpy as np
from PIL import Image


def canonical_rows(path, words):
    rows = np.fromfile(path, dtype='<u4').reshape(-1, words)
    # Integer records preserve exact dyadic geometry; ordering is not semantic.
    return rows[np.lexsort(tuple(rows[:, i] for i in range(words-1, -1, -1)))]


def compare(left, right):
    a, b = (json.loads((p/'report.json').read_text(encoding='utf-8')) for p in (left, right))
    assert a['status'] == b['status'] == 'measured'
    assert a['asset_sha256'] == b['asset_sha256'] and a['seed_client'] == b['seed_client']
    names = ['exact'] + [f'wheel-exact-{i}' for i in range(len(a.get('wheel', [])))]
    assert len(a.get('wheel', [])) == len(b.get('wheel', []))
    assert bool(a.get('lifecycle')) == bool(b.get('lifecycle'))
    if a.get('lifecycle'):
        names += ['lifecycle-'+k for k in ('clipped','painted','undo','redo','undo_final','filled')]
        names += ['filled-wheel/wheel-exact-'+str(i) for i in range(len(a['lifecycle']['filled_wheel']))]
        assert a['lifecycle']['fill']['identity'] == b['lifecycle']['fill']['identity'], 'authoritative Fill result differs'
    results = {}
    for name in names:
        for file, width in (('members.bin', 4), ('contours.bin', 8)):
            x = canonical_rows(left/name/file, width)
            y = canonical_rows(right/name/file, width)
            assert x.shape == y.shape and np.array_equal(x, y), (name, file, x.shape, y.shape)
            results[f'{name}/{file}'] = dict(equal=True, records=len(x))
    # Exclude changing UI/FPS and inspect every foreground-model pixel. White
    # contour masks are independent of material shading and font differences.
    captures = ['after-0'] + (['wheel-after'] if a.get('wheel') else [])
    if a.get('lifecycle'):
        captures += ['lifecycle-filled-visible', 'filled-wheel/wheel-after']
    for name in captures:
        arrays = [np.asarray(Image.open(p/(name+'.png')).convert('RGB')) for p in (left, right)]
        masks = []
        for p, rgb in zip((left, right), arrays):
            depth = np.fromfile(p/(name+'.depth-f32'), dtype='<f4').reshape(rgb.shape[:2])[::-1]
            mask = np.all(rgb > 235, axis=2) & (depth < .99999)
            mask[:, :600] = False
            mask[:90] = False
            mask[-70:] = False
            masks.append(mask)
        assert masks[0].any() and masks[1].any(), ('no visible model outline to compare', name)
        assert np.array_equal(*masks), ('visible white contour differs', name, int(np.count_nonzero(masks[0] ^ masks[1])))
        results[name+'/visible_white'] = dict(equal=True, pixels=int(masks[0].sum()))
    return dict(status='passed', a=str(left), b=str(right), comparisons=results,
                scope='Complete integer membership/normalized contours and captured visible white pixels; not presentation timing',
                acceptance_complete=False)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('left', type=Path)
    parser.add_argument('right', type=Path)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    result = compare(args.left, args.right)
    args.output.write_text(json.dumps(result, indent=2), encoding='utf-8')
    print(json.dumps(result))
