"""Owned production GUI regression for large conversion, cancellation and CPU recovery.

The input is never rewritten. No converter override or painting-state injection is
used: preparation runs through the real painter, cancellation clicks its wx button,
and mode changes use the actual Preferences checkbox.

Historical scope: run this conversion-specific diagnostic only against binaries
from before native adaptive (2/3/4-child) import. Its conversion-worker/history
assertions intentionally remain unchanged. Current entry, cancellation and
brush history are covered by production_node_budget_gui.py; adaptive paint,
CPU/GPU switching and save/reopen by ../page_hover/production_adaptive_subdivision_gui.py.
The historical multi-volume conversion cancellation stages are not current
native-import acceptance evidence.
"""
from __future__ import annotations
import argparse
from pathlib import Path
import sys
import time
import traceback
import copy
import zipfile
import xml.etree.ElementTree as ET

HERE = Path(__file__).resolve().parent
for directory in (HERE.parent / "verification", HERE.parent / "page_hover", HERE.parent / "page_hover/hierarchy"):
    sys.path.insert(0, str(directory))
import run_cabbage_gpu as cabbage
from production_entry_gui import annotation_content, history_phase, conversion_receipts, profile_rows
from production_acceleration_preference_gui import preferences, annotations
from production_project_save_gui import load
from gate_support import active_gui_processes, gpu_exclusive, sha256, write_json
from gui_gate import require
from production_support_gap_gui import fixture, NS


class LargeApplication(cabbage.CabbageApplication):
    def settled(self, **options):
        options.setdefault("timeout", 900)
        return super().settled(**options)


def two_volume_fixture(path):
    base = path.with_suffix('.base.3mf')
    fixture(base)
    tree = '88443'
    for _ in range(8):
        tree = tree * 4 + '3'
    with zipfile.ZipFile(base) as archive:
        files = {name: archive.read(name) for name in archive.namelist()}
    model = ET.fromstring(files['3D/3dmodel.model'])
    resources = model.find('{'+NS+'}resources')
    first = resources.find('{'+NS+'}object')
    second = copy.deepcopy(first)
    second.set('id', '2')
    for part, large in ((first, False), (second, True)):
        for index, face in enumerate(part.findall('.//{'+NS+'}triangle')):
            face.attrib.pop('paint_supports', None)
            face.set('paint_color', tree if large and index < 6 else '841' if index == (6 if large else 0) else '4')
    resources.append(second)
    assembly = ET.SubElement(resources, '{'+NS+'}object', id='3', type='model', name='Cancellable two-part painting')
    components = ET.SubElement(assembly, '{'+NS+'}components')
    ET.SubElement(components, '{'+NS+'}component', objectid='1')
    ET.SubElement(components, '{'+NS+'}component', objectid='2', transform='1 0 0 0 1 0 0 0 1 25 0 0')
    model.find('{'+NS+'}build/{'+NS+'}item').set('objectid', '3')
    ET.register_namespace('', NS)  # Production 3MF reader expects unprefixed core element names.
    files['3D/3dmodel.model'] = ET.tostring(model, encoding='utf-8', xml_declaration=True)
    with zipfile.ZipFile(path, 'x', zipfile.ZIP_DEFLATED) as archive:
        for name, value in files.items():
            archive.writestr(name, value)


def begin(app):
    app.op("select_all")
    app.op("view", direction="front", fit="selection")
    app.op("render")
    before = app.state()
    app.op("gizmo", target="paint")
    return before


def wait_closed(app):
    deadline = time.monotonic() + 180
    while time.monotonic() < deadline:
        app.op("render")
        state = app.state()
        if not state["paint_on"] and not app.op("preparation")["preparation"]["open"]:
            return state
        time.sleep(.1)
    raise RuntimeError("Cancelled preparation did not release its barrier")


def switch(app, enabled):
    state = preferences(app)
    require(state["enabled"], "Preferences mode switch is blocked after preparation")
    if state["checked"] != enabled:
        state = preferences(app, "toggle")
    require(state["checked"] == enabled and state["session_enabled"] == enabled,
            "Production mode switch did not apply")
    preferences(app, "close")


def exercise(app, asset, case, report):
    loaded = app.request("trigger_load_project2", dict(file=str(asset), discard_preset_changes=True), timeout=300)
    require(loaded["payload"]["status"] == "loaded", "Original large project did not load")
    original = app.state()
    require(original["acceleration_enabled"], "Owned fresh profile did not enable GPU painting")
    report["original_annotation"] = annotation_content(original)
    before_entry = begin(app)
    if case == "cancel-second":
        require(len(original["volumes"]) == 2, "Multipart fixture must enter as two volumes")
    deadline = time.monotonic() + 900
    observations = report["progress"] = []
    while time.monotonic() < deadline:
        app.op("render")
        state = app.state()
        painter = state.get("painter", {})
        progress = painter.get("conversion", {})
        workers = progress.get("workers", [])
        observations.append(dict(elapsed=round(900 - (deadline-time.monotonic()), 3), **progress))
        wanted = [w for w in workers if w["legacy"] and w["validating"] == (case == "cancel-validation")]
        changed = sum(a != b for a, b in zip(annotation_content(state), annotation_content(original)))
        cancel_ready = (case == "cancel-residency" and any(m.get("index_worker_pending") for m in painter.get("meshes", []))) or (case == "cancel-second" and changed == 1 and any(w["legacy"] and w["nodes"] > 0 for w in workers)) or (case == "cancel-adopted" and annotation_content(state) != annotation_content(original)) or (case in ("cancel-conversion", "cancel-validation") and wanted and (case == "cancel-validation" or wanted[0]["nodes"] > 0))
        if cancel_ready:
            require(progress.get("active"), "Worker escaped the modal editing barrier")
            app.op("preparation", action="cancel")
            closed = wait_closed(app)
            require(annotation_content(closed) == annotation_content(original),
                    "Cancelling preparation changed original painting")
            require(closed["gpu_paint_native_owners"] == 0, "Cancelled unadopted conversion retained native authority")
            require(closed["application_history"] == before_entry["application_history"] and
                    closed["can_redo"] == before_entry["can_redo"],
                    "Cancelled conversion changed Undo/Redo history")
            report["cancelled_annotation_preserved"] = True
            report["cancelled_state"] = closed
            switch(app, False)
            begin(app)
            cpu = app.settled(paint=True)
            require(not cpu["acceleration_enabled"] and cpu["painter"]["selectors"] and
                    all(not s["source_geometry_deferred"] and not s["paint_state_deferred"]
                        for s in cpu["painter"]["selectors"]), "Original CPU workflow is not available after cancellation")
            require(annotation_content(cpu) == annotation_content(original), "CPU recovery changed the original painting")
            report["cpu_recovery"] = cpu
            if case == "cancel-second":
                # The generated geometry-only project has one configured
                # filament. Repaint its encoded second color from the top.
                app.op("view", direction="top", fit="selection")
                app.op("render")
                cabbage.actual_stroke(app, False, palettes=("palette.1",))
            else:
                cabbage.actual_stroke(app, False)
            report["cpu_brush_after_cancel"] = True
            app.op("gizmo", target="none")
            app.settled(painter=False, logical_closed=True)
            return
        if state.get("paint_on") and painter.get("can_begin") and not progress.get("active"):
            require(case == "complete", "Conversion finished before the requested cancellation phase was observed")
            require(any(m.get("page_native") and m.get("residency_semantic_valid")
                        for m in painter["meshes"]), "Large model did not reach actual native GPU painting")
            report["converted"] = dict(state=state, adoption_receipts=conversion_receipts(profile_rows(app), 0))
            cancelled_undo = app.op("undo", cancel_conversion=True)
            unchanged = app.settled(paint=True)
            require(cancelled_undo.get("conversion_cancel_clicked") and
                    annotation_content(unchanged) == annotation_content(state) and
                    unchanged["application_history"] == state["application_history"],
                    "Cancelling conversion Undo changed painting or history")
            report["cancelled_undo_preserved"] = True
            history_phase(app, original, state, report)
            app.op("gizmo", target="none")
            closed = app.settled(painter=False, logical_closed=True)
            expected = annotations(closed)
            report["switches"] = []
            for enabled in (False, True):
                switch(app, enabled)
                current = app.state()
                require(annotations(current) == expected, "Mode switch changed latest painting")
                if not enabled:
                    require(current["gpu_paint_native_owners"] == 0, "CPU mode retained native painting owners")
                report["switches"].append(current)
            # Exercise the complete conversion history after native owners
            # were retired by Preferences, including the original CPU value.
            history = report["history_after_switch"] = []
            start_seq = max((int(r.get("seq", 0)) for r in profile_rows(app)), default=0)
            for _ in range(12):
                app.op("undo")
                restored = app.settled()
                history.append(restored)
                if annotation_content(restored) == annotation_content(original):
                    break
            require(history and annotation_content(history[-1]) == annotation_content(original),
                    "Mode roundtrip lost exact original conversion Undo")
            for _ in history:
                app.op("redo")
                app.settled()
            app.op("gizmo", target="none")
            closed = app.settled(painter=False, logical_closed=True)
            require(annotations(closed) == expected and not conversion_receipts(profile_rows(app), start_seq),
                    "Mode roundtrip lost latest Redo or created another conversion")
            switch(app, False)
            begin(app)
            cpu = app.settled(paint=True)
            require(annotations(cpu) == expected and not cpu["acceleration_enabled"],
                    "Final CPU painter lost the latest GPU edits")
            report["final_cpu"] = cpu
            cabbage.actual_stroke(app, False)
            app.op("gizmo", target="none")
            app.settled(painter=False, logical_closed=True)
            return
        require(state.get("paint_on") or progress.get("active"), "Preparation rejected the large painted model")
        time.sleep(.1)
    raise RuntimeError("Large preparation did not finish within the owned diagnostic deadline")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--application", type=Path, required=True)
    parser.add_argument("--asset", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--case", choices=("cancel-conversion", "cancel-validation", "cancel-adopted", "cancel-residency", "cancel-second", "complete"), required=True)
    args = parser.parse_args()
    asset, exe, output = args.asset.resolve(), args.application.resolve(), args.output.resolve()
    root = HERE.parents[2]
    require(asset.is_file() and exe.is_file(), "Application or input missing")
    require(output.is_relative_to(root / "out") and not output.exists(), "Fresh output inside workspace out required")
    output.mkdir(parents=True)
    report = dict(status="failed", id=args.case, case=args.case, input=str(asset), input_sha256=sha256(asset), requires_gpu_lifetime_evidence=args.case == "complete")
    app = LargeApplication.__new__(LargeApplication)
    try:
        with gpu_exclusive():
            require(not active_gui_processes(), "Existing user GUI must be closed")
            try:
                app.__init__(exe, output / "app", report, timeout_seconds=2400)
                exercise_asset = asset
                if args.case == "cancel-second":
                    exercise_asset = output / "two-volume.3mf"
                    two_volume_fixture(exercise_asset)
                    report["generated_fixture"] = str(exercise_asset)
                exercise(app, exercise_asset, args.case, report)
                report["status"] = "passed"
            finally:
                cabbage.finish_case(app, output / "app", report)
    except Exception:
        report["error"] = traceback.format_exc()
    require(sha256(asset) == report["input_sha256"], "Original asset was changed")
    write_json(output / "report.json", report)
    print(report["status"], output / "report.json")
    if report.get("error"): print(report["error"])
    return 0 if report["status"] == "passed" and not report.get("cleanup_error") else 1


if __name__ == "__main__":
    raise SystemExit(main())
