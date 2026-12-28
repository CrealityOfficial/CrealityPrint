"""Strict foreground RGBA and whole-canvas depth for same-binary fill diagnostics."""
import argparse
from array import array
import json
import math
import re
from pathlib import Path


def compare(reference, candidate):
    for report in (reference,candidate):
        for key in ('asset_sha256','executable_sha256','slicer_sha256','shader_sha256'):
            if not isinstance(report.get(key),str) or not re.fullmatch('[0-9a-fA-F]{64}',report[key]):
                raise ValueError('missing/invalid A/B provenance: '+key)
        if not isinstance(report.get('point'),dict) or not report['point']:
            raise ValueError('missing frozen mouse point')
    for key in ('asset_sha256','executable_sha256','slicer_sha256','shader_sha256','point'):
        if reference.get(key) != candidate.get(key):
            raise ValueError('different A/B input: '+key)
    for report in (reference,candidate):
        if report.get('actual_commit_undo_redo_passed') is not True or report.get('same_color_noop_passed') is not True:
            raise ValueError('incomplete real fill behavior')
    a,b=reference['terminal_snapshot'],candidate['terminal_snapshot']
    for shot in (a,b):
        if any(type(shot.get(key)) is not int or shot[key]<=0 for key in ('width','height')):
            raise ValueError('invalid canvas dimensions')
    if (a['width'],a['height'])!=(b['width'],b['height']):raise ValueError('different canvas')
    def payload(shot):
        rgba=Path(shot['rgba_path']).read_bytes();depth=array('f')
        depth.frombytes(Path(shot.get('depth_path',shot.get('depth_f32_path'))).read_bytes())
        if len(rgba)!=a['width']*a['height']*4 or len(depth)*4!=len(rgba):raise ValueError('incomplete raster')
        return rgba,depth
    rgba_a,depth_a=payload(a);rgba_b,depth_b=payload(b)
    changed_depth=changed_rgba=foreground=0;maximum=0.
    for i,(x,y) in enumerate(zip(depth_a,depth_b)):
        if not math.isfinite(x) or not math.isfinite(y) or not 0.<=x<=1. or not 0.<=y<=1.:
            raise ValueError('invalid depth')
        difference=abs(x-y);maximum=max(maximum,difference);changed_depth+=difference>1e-5
        if x<1. or y<1.:
            foreground+=1;changed_rgba+=rgba_a[i*4:i*4+4]!=rgba_b[i*4:i*4+4]
    result=dict(depth_changed_pixels=changed_depth,depth_max_abs_difference=maximum,
        foreground_pixels=foreground,foreground_rgba_changed_pixels=changed_rgba,
        acceptance_complete=False,scope='terminal frame only; intermediate prefix checked separately in native renderer')
    if not foreground or changed_depth or changed_rgba:
        raise ValueError('strict A/B raster differs: '+json.dumps(result))
    return result


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('reference',type=Path);parser.add_argument('candidate',type=Path)
    args=parser.parse_args()
    print(json.dumps(compare(json.loads(args.reference.read_text(encoding='utf-8')),
                             json.loads(args.candidate.read_text(encoding='utf-8')))))
