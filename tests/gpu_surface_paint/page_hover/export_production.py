"""Run the existing production Brush replay and export its committed Page fixture."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys

HERE=Path(__file__).resolve().parent
sys.path.insert(0,str(HERE.parent/'verification'))
from gate_support import active_gui_processes, gpu_exclusive


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir',type=Path,required=True)
    parser.add_argument('--output',type=Path,required=True)
    args=parser.parse_args()
    out=args.output.resolve(); out.mkdir(parents=True,exist_ok=False)
    build=args.build_dir.resolve()
    exe=build/'tests/gpu_surface_paint/Release/gpu_paint_working_page_cache_gl_tests.exe'
    fixture=out/'brush-page.json'
    env=dict(os.environ,GPU_PAINT_PAGE_HOVER_EXPORT=str(fixture),
             GPU_PAINT_PAGE_HOVER_HEIGHT_EXPORT=str(out/"height-drag-page.json"))
    if active_gui_processes():
        raise RuntimeError('Close your CrealityPrint application before testing')
    command=['powershell','-NoProfile','-ExecutionPolicy','Bypass','-File',
        str(HERE.parent/'run_regression.ps1'),'-BuildDirectory',str(build),
        '-OutputDirectory',str(out/'native'),'-SkipBuild','-StageShaderResources',
        '-TestRegex','^gpu_paint_brush_page_connected_fill_gl$']
    with gpu_exclusive():
        result=subprocess.run(command,env=env,timeout=600)
    if result.returncode or not fixture.exists():
        raise RuntimeError(f'Production Brush replay failed: {result.returncode}')
    provenance={'command':command,'executable':str(exe),
        'executable_sha256':hashlib.sha256(exe.read_bytes()).hexdigest(),
        'fixture_sha256':hashlib.sha256(fixture.read_bytes()).hexdigest(),
        'height_drag_fixture_sha256':hashlib.sha256((out/'height-drag-page.json').read_bytes()).hexdigest(),
        'scope':'production GPU Brush Page receipt export; no hover GUI coverage'}
    (out/'provenance.json').write_text(json.dumps(provenance,indent=2)+'\n')


if __name__=='__main__':
    main()
