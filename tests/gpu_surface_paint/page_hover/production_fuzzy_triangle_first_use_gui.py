"""Untouched fuzzy Triangle: default Page preparation, first hover/click and history.

Real production wx events; no preparatory brush or synthetic Page injection.
"""
import argparse
import math
import re
import sys
import time
import traceback
import zipfile
import xml.etree.ElementTree as ET
from pathlib import Path

from production_support_gap_gui import fixture, snapshot, NS
from gui_gate import (Application, require, close_after_case, paint_annotations,
                      non_mmu_page_identity, render_to_client, require_unchanged_channels)
from gate_support import active_gui_processes, gpu_exclusive, sha256, write_json

ROOT = Path(__file__).resolve().parents[3]


def cone(path):
    # 361 sides: 363 vertices / 722 triangles, like the reported untouched cone.
    fixture(path)
    with zipfile.ZipFile(path) as archive:
        files = {name: archive.read(name) for name in archive.namelist()}
    tree = ET.fromstring(files['3D/3dmodel.model'])
    mesh = tree.find('.//{' + NS + '}mesh')
    mesh.clear()
    vertices = ET.SubElement(mesh, '{' + NS + '}vertices')
    points = [(0., 0., 291.59), (0., 0., 0.)]
    points += [(20.715 * math.cos(i * 2 * math.pi / 361),
                20.715 * math.sin(i * 2 * math.pi / 361), 0.) for i in range(361)]
    for p in points:
        ET.SubElement(vertices, '{' + NS + '}vertex', dict(zip(('x', 'y', 'z'), map(str, p))))
    triangles = ET.SubElement(mesh, '{' + NS + '}triangles')
    for i in range(361):
        a, b = i + 2, (i + 1) % 361 + 2
        for ids in ((0, a, b), (1, b, a)):
            ET.SubElement(triangles, '{' + NS + '}triangle', dict(zip(('v1', 'v2', 'v3'), map(str, ids))))
    ET.register_namespace('', NS)
    files['3D/3dmodel.model'] = ET.tostring(tree, encoding='utf-8', xml_declaration=True)
    with zipfile.ZipFile(path, 'w', zipfile.ZIP_DEFLATED) as archive:
        for name, value in files.items():
            archive.writestr(name, value)


def point(state):
    xs, ys = zip(*state['selection_projected_corners'])
    x, y = render_to_client(state['canvas'], min(xs) + .53 * (max(xs)-min(xs)),
                            min(ys) + .7 * (max(ys)-min(ys)))
    return round(x), round(y)


def content(state):
    return non_mmu_page_identity(state, allow_initial_default=True)


def click(app, p, shift=False):
    # Deliberately no move/hover/render before Down: exercise click-first admission.
    for event in ('left_down', 'left_up'):
        app.op('mouse', event=event, x=p[0], y=p[1], shift=shift)
    return app.settled(painter='fuzzy')


def hover(app, p):
    app.op('mouse', event='move', x=p[0], y=p[1])
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline:
        app.op('render')
        value = app.op('page_fill')['page_fill']
        require(value.get('state') != 'rejected', 'Fresh Triangle Page hover rejected: ' + str(value))
        if value.get('state') == 'ready' and value.get('draws', 0) > 0:
            require(value['selection_mode'] == 'triangle' and value['selected'] == 1 and value['edges'] == 3,
                    'Fresh Triangle must highlight exactly one leaf')
            return value
        time.sleep(.02)
    raise RuntimeError('Untouched model Triangle did not prepare a Page hover: ' + str(value))


def codes(path):
    with zipfile.ZipFile(path) as archive:
        require(archive.testzip() is None, 'Saved 3MF CRC failure')
        return [t.get('paint_fuzzy_skin', '0') or '0' for name in archive.namelist() if name.endswith('.model')
                for t in ET.fromstring(archive.read(name)).findall('.//{' + NS + '}triangle')]


def run(exe, directory, model, mode):
    report = dict(id='fuzzy_triangle_first_use', mode=mode, status='running', requires_gpu_lifetime_evidence=True)
    app = Application.__new__(Application)
    try:
        app.__init__(exe, directory, report)
        app.op('acceleration', enabled=True)
        loaded = app.request('trigger_load_project2', dict(file=str(model), discard_preset_changes=True))
        require(loaded['payload']['status'] == 'loaded', 'Fresh fixture import failed')
        before = app.enter('fuzzy')
        original = content(before)
        channels = paint_annotations(before)
        require(all(row[2] for row in channels['fuzzy']), 'Fixture must have no previous fuzzy stroke')
        if mode == 'brush':
            brush = app.stroke(painter='fuzzy', click_only=True)
            require(brush['painter']['last_stroke']['commit_route'] == 'page_native' and
                    content(brush) != original, 'Shared bootstrap broke the first ordinary brush')
            app.op('undo')
            require(content(app.settled(painter='fuzzy')) == original, 'First brush Undo lost empty baseline')
            report['first_brush'] = brush
        selected = app.click('tool.pointer', painter='fuzzy')
        p = point(selected)
        # Leave ImGui capture without hovering a model face. Down itself must
        # perform the raycast; a stale UI capture is not a Triangle failure.
        canvas = selected['canvas']
        app.op('mouse', event='move', x=canvas['client_width']-2, y=canvas['client_height']-2)
        app.op('render')
        if mode == 'hover':
            report['first_hover'] = hover(app, p)
            ready = app.settled(painter='fuzzy')
            require(content(ready) == original and paint_annotations(ready) == channels and
                    ready['snapshot_time'] == before['snapshot_time'],
                    'Preparing default Page changed painting/history')
            snapshot(app, 'first-hover')
            app.click('tool.circle', painter='fuzzy')
            app.click('tool.pointer', painter='fuzzy')
            report['reused_hover'] = hover(app, p)
            require(content(app.state()) == original and app.state()['snapshot_time'] == before['snapshot_time'],
                    'Tool switch created painting/history while reusing the default baseline')
        added = click(app, p)
        report['first_click'] = added
        require(content(added) != original, 'First Triangle click did not change fuzzy painting')
        require(added['painter']['last_stroke']['commit_route'] == 'page_native' and
                added['painter']['last_stroke']['fallback_count'] == 0,
                'First Triangle click fell back to legacy CPU')
        records = [dict(re.findall(r'\b(\w+)=([^\s]+)', line))
                   for line in (directory/'paint.profile.log').read_text(encoding='utf-8-sig').splitlines()]
        # Blank entry now records the exact Published origin for scene Undo.
        # Hover and click must share it without creating a second implicit seed.
        seeds = [r for r in records if r.get('phase') == 'gpu_paint_entry_import' and
                 r.get('result') == 'page_seed_verified' and r.get('target') == '3']
        require(len(seeds) == 1 and seeds[0].get('initial_history_entries') == '0' and
                not any(r.get('phase') == 'gpu_paint_page_baseline_bootstrap' and
                        r.get('reason') == 'implicit_default_seeded' for r in records),
                'Hover and click did not share one history-free entry baseline')
        require(any(r.get('phase') == 'gpu_paint_hierarchy_authority_runtime_restore' and
                    r.get('status') == 'ready_imported' and r.get('published_registry_proof') == '1' and
                    r.get('annotation_unchanged') == '1' and r.get('legacy_exact_value_validated') == '1' and
                    r.get('legacy_source_nodes') == '0' for r in records),
                'Default entry lacks an exact Published empty origin for scene Undo')
        require(any(r.get('phase') == 'gpu_paint_page_fill' and r.get('result') == 'ready' and
                    r.get('mode') == 'triangle' and r.get('selector_materialized') == '0' and
                    r.get('selected') == '1' and 0 < int(r.get('host_peak_bytes', 0)) <= 128*1024*1024
                    for r in records), 'First click lacks bounded production Page single-leaf evidence')
        report['default_bootstrap'] = seeds[0]
        require_unchanged_channels(channels, paint_annotations(added), 'fuzzy')
        added_content = content(added)
        repeated = click(app, p)
        require(content(repeated) == added_content and repeated['snapshot_time'] == added['snapshot_time'],
                'Same-state click changed painting/history')
        app.op('undo')
        undone = app.settled(painter='fuzzy')
        require(content(undone) == original, 'First Triangle Undo did not restore empty painting')
        app.op('redo')
        require(content(app.settled(painter='fuzzy')) == added_content, 'First Triangle Redo lost painting')
        erased = click(app, p, shift=True)
        require(content(erased) == original, 'Triangle Shift erase did not restore empty painting')
        app.op('undo')
        require(content(app.settled(painter='fuzzy')) == added_content, 'Erase Undo lost Triangle painting')
        # A brush after Triangle must continue the same Page lineage.
        app.click('tool.circle', painter='fuzzy')
        brushed = app.stroke(painter='fuzzy', lane=1)
        require(brushed['painter']['last_stroke']['commit_route'] == 'page_native', 'Following brush lost Page authority')
        app.op('undo')
        require(content(app.settled(painter='fuzzy')) == added_content, 'Brush Undo lost first Triangle')
        app.op('gizmo', target='none')
        app.settled(painter=False, logical_closed=True)
        path = directory/'triangle.3mf'
        app.op('save', path=str(path))
        saved = codes(path)
        require(sum(v != '0' for v in saved) == 1, 'Saved first Triangle must paint exactly one original face')
        app.request('trigger_load_project2', dict(file=str(path), discard_preset_changes=True))
        require(content(app.enter('fuzzy')) == added_content, 'Saved Triangle changed on reentry')
        report.update(status='passed', saved_codes=saved, before=before, undone=undone)
    except Exception as error:
        report.update(status='failed', error=str(error), traceback=traceback.format_exc())
    finally:
        close_after_case(app, report)
        write_json(directory.parent/(directory.name+'-report.json'), report)
    print(directory.name, report['status'], report.get('error', ''), flush=True)
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--modes', nargs='+', choices=('hover', 'click', 'brush'), default=['hover', 'click', 'brush'])
    args = parser.parse_args()
    exe, out = args.exe.resolve(), args.output.resolve()
    require(not out.exists(), 'Use a fresh output directory')
    with gpu_exclusive():
        require(not active_gui_processes(), 'User GUI must not run concurrently')
        out.mkdir(parents=True)
        model = out/'fresh-cone.3mf'
        cone(model)
        inputs = [exe, exe.with_name('CrealityPrint_Slicer.dll'), Path(__file__).resolve(),
                  ROOT/'src/slic3r/GUI/Gizmos/GLGizmoPainterBase.cpp', ROOT/'src/slic3r/GUI/Gizmos/GLGizmoPainterBase.hpp']
        inputs += list((ROOT/'src/slic3r/GUI/GpuSurfacePaint').rglob('*.cpp'))
        inputs += list((ROOT/'src/slic3r/GUI/GpuSurfacePaint').rglob('*.hpp'))
        inputs += list((ROOT/'resources/shaders/140/surface_paint').glob('*'))
        hashes = {str(p): sha256(p) for p in inputs if p.is_file()}
        cases = [run(exe, out/mode, model, mode) for mode in args.modes]
        unchanged = all(sha256(Path(p)) == h for p, h in hashes.items())
        passed = unchanged and all(c['status'] == 'passed' for c in cases)
        write_json(out/'report.json', dict(status='passed' if passed else 'failed', inputs=hashes,
            inputs_unchanged=unchanged, cases=cases, full_gate_run=False, acceptance_complete=False))
        return 0 if passed else 1


if __name__ == '__main__':
    sys.exit(main())
