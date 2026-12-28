"""Re-slice a mixed-diameter K3 plate at selected heights and object orientations."""

import argparse
from collections import Counter
import concurrent.futures
import copy
import functools
import itertools
import json
import math
import os
from pathlib import Path
import posixpath
import re
import shutil
import subprocess
import xml.etree.ElementTree as ET
from xml.dom import minidom
import zipfile

from baseline import identity
from verify_trace import verify


MODEL = "3D/3dmodel.model"
SETTINGS = "Metadata/project_settings.config"
CORE = "http://schemas.microsoft.com/3dmanufacturing/core/2015/02"
PRODUCTION = "http://schemas.microsoft.com/3dmanufacturing/production/2015/06"
IDENTITY = "1 0 0 0 1 0 0 0 1 0 0 0"


def file_identity(path):
    with path.open("rb") as stream:
        return identity(stream)


def transform(point, matrix):
    return tuple(sum(point[row] * matrix[3 * row + col] for row in range(3)) + matrix[9 + col]
                 for col in range(3))


def instance_vertices(archive, object_id):
    @functools.lru_cache(maxsize=None)
    def resources(name):
        root = ET.fromstring(archive.read(name))
        return {obj.get("id"): obj for obj in root.findall(f"{{{CORE}}}resources/{{{CORE}}}object")}

    def vertices(name, oid):
        obj = resources(name)[oid]
        for vertex in obj.findall(f"{{{CORE}}}mesh/{{{CORE}}}vertices/{{{CORE}}}vertex"):
            yield tuple(float(vertex.attrib[axis]) for axis in "xyz")
        for part in obj.findall(f"{{{CORE}}}components/{{{CORE}}}component"):
            path = part.get(f"{{{PRODUCTION}}}path")
            target = posixpath.normpath(posixpath.join(posixpath.dirname(name), path)).lstrip("/") if path else name
            matrix = list(map(float, part.get("transform", IDENTITY).split()))
            for point in vertices(target, part.attrib["objectid"]):
                yield transform(point, matrix)

    yield from vertices(MODEL, object_id)


def rotated_model(archive, object_name, degrees):
    settings = ET.fromstring(archive.read("Metadata/model_settings.config"))
    ids = [obj.attrib["id"] for obj in settings.findall("object")
           if any(m.get("key") == "name" and m.get("value") == object_name for m in obj.findall("metadata"))]
    if len(ids) != 1:
        raise ValueError(f"expected one object named {object_name!r}, found {len(ids)}")
    # Keep the input namespace prefixes, including those named in requiredextensions.
    doc = minidom.parseString(archive.read(MODEL))
    items = [item for item in doc.getElementsByTagNameNS(CORE, "item") if item.getAttribute("objectid") == ids[0]]
    if len(items) != 1:
        raise ValueError(f"expected one build instance of {object_name!r}, found {len(items)}")
    item = items[0]
    before = list(map(float, (item.getAttribute("transform") or IDENTITY).split()))
    after = list(before)
    radians = math.radians(degrees)
    c, s = math.cos(radians), math.sin(radians)
    for start in (0, 3, 6):
        x, y = before[start:start + 2]
        after[start:start + 2] = (x * c - y * s, x * s + y * c)

    low, high = [math.inf] * 4, [-math.inf] * 4
    for point in instance_vertices(archive, ids[0]):
        xy = transform(point, before)[:2] + transform(point, after)[:2]
        for i, value in enumerate(xy):
            low[i], high[i] = min(low[i], value), max(high[i], value)
    if not all(math.isfinite(value) for value in low + high):
        raise ValueError(f"no finite mesh bounds for {object_name!r}")
    # Keep the printed bounding-box centre in bed coordinates even for off-centre components.
    for i in (0, 1):
        after[9 + i] += (low[i] + high[i] - low[i + 2] - high[i + 2]) / 2
    item.setAttribute("transform", " ".join(format(value, ".16g") for value in after))
    return doc.toxml(encoding="utf-8")


def variant(source, destination, changes):
    if not changes:
        return source
    with zipfile.ZipFile(source) as src, zipfile.ZipFile(destination, "x") as dst:
        dst.comment = src.comment
        for entry in src.infolist():
            with dst.open(copy.copy(entry), "w") as output:
                if entry.filename in changes:
                    output.write(changes[entry.filename])
                else:
                    with src.open(entry) as original:
                        shutil.copyfileobj(original, output, length=1024 * 1024)
    return destination


def printable_instances(archive):
    settings = ET.fromstring(archive.read("Metadata/model_settings.config"))
    if len(settings.findall("plate")) != 1:
        raise ValueError("expected a single-plate project")
    names = {obj.attrib["id"]: obj.find("metadata[@key='name']").attrib["value"]
             for obj in settings.findall("object")}
    model = ET.fromstring(archive.read(MODEL))
    return Counter(names[item.attrib["objectid"]] for item in model.findall(f"{{{CORE}}}build/{{{CORE}}}item")
                   if item.get("printable", "1") not in ("0", "false"))


def verify_conflict(diag, gcode, failure, expected, instances):
    def placed(name):
        return re.escape(name) + r" \(instance \d+, [^\r\n]+?\)"

    first, second = map(placed, expected)
    pair = rf"(?:{first} and {second}|{second} and {first})"
    if not re.fullmatch(rf"G-code path conflict between {pair} at plate XY \(.+\), common Z \[.+\] mm\.", failure):
        raise ValueError(f"expected a placed-path conflict between {expected}, got {failure}")
    if gcode.exists():
        raise ValueError("a conflicting plate exported G-code")
    completed = Counter()
    stamps = set()
    for path in diag.glob("model-*.json"):
        model = json.loads(path.read_bytes())
        if model["schema_version"] != 1 or not model["complete"] or model["stage"] != "support_contacts":
            raise ValueError(f"placed-path conflict preceded completed model geometry: {path}")
        completed[model["object_name"]] += len(model["instances"])
        stamps.add(tuple(model[key] for key in ("plate_index", "owner_id", "revision")))
    if completed != instances or len(stamps) != 1:
        raise ValueError(f"incomplete or mixed model snapshots, expected {instances}, found {completed}")
    return {"error_message": failure, "completed_instances": dict(completed)}


def run_case(args, settings, pose, case):
    height, angle = case
    directory = args.output / f"h{height}_zrot{angle}"
    directory.mkdir()
    result = {"height_mm": height, "turn_degrees": angle, "directory": directory.name}
    try:
        changes = {}
        if height != float(settings["layer_height"]):
            config = dict(settings, layer_height=str(height))
            changes[SETTINGS] = json.dumps(config, ensure_ascii=False).encode("utf-8")
        if angle:
            changes[MODEL] = pose
        project = variant(args.project, directory / "input.3mf", changes)
        diag = directory / "diag"
        out = directory / "out"
        tmp = directory / "tmp"
        for path in (diag, out, tmp):
            path.mkdir()
        env = {k: v for k, v in os.environ.items() if not k.startswith("CREALITY_K3_")}
        env.update(CREALITY_K3_DIAGNOSTICS_DIR=str(diag), TMP=str(tmp), TEMP=str(tmp), TMPDIR=str(tmp))
        command = [str(args.executable), "--cli", "--debug", "3", "--need-gcode-file",
                   "--slice", "1", "--outputdir", str(out), str(project)]
        with (directory / "slice.log").open("wb") as log:
            rc = subprocess.run(command, env=env, stdout=log, stderr=subprocess.STDOUT).returncode
            # A concurrent Windows CLI can exit with STATUS_SHARING_VIOLATION before entering main.
            if (os.name == "nt" and rc == 0xC0000043 and log.tell() == 0
                    and not any(diag.iterdir()) and not any(out.iterdir())):
                result["startup_exit_code"] = rc
                rc = subprocess.run(command, env=env, stdout=log, stderr=subprocess.STDOUT).returncode
        result["exit_code"] = rc
        gcode = out / "plate_1.gcode"
        if rc != 0:
            with (directory / "slice.log").open(encoding="utf-8", errors="replace") as log:
                failure = next((line.strip() for line in log if line.startswith(("K3 multi-diameter:",
                                                                                 "G-code path conflict between "))), "")
            if args.expect_conflict:
                result["rejected_conflict"] = verify_conflict(diag, gcode, failure, args.expect_conflict, args.instances)
                print(directory.name, "verified conflict", flush=True)
                return result
            raise ValueError(failure or f"slice failed; see {directory / 'slice.log'}")
        if args.expect_conflict:
            raise ValueError("a placed-path conflict was expected but the slice succeeded")
        with gcode.open("rb") as lines:
            actual_height = next((float(line.split(b"=", 1)[1]) for line in lines
                                  if line.startswith(b"; layer_height = ")), None)
        if actual_height is None or not math.isclose(height, actual_height):
            raise ValueError(f"expected authored layer_height {height} in the export, found {actual_height}")
        result["trace"] = verify(diag, gcode, include_model_tools=True)
    except (OSError, ValueError, KeyError, zipfile.BadZipFile) as error:
        result["error"] = str(error)
    print(directory.name, result.get("error", "verified"), flush=True)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("project", type=Path, help="single-plate mixed-diameter K3 project with a tower")
    parser.add_argument("output", type=Path, help="new directory for cases, logs, exports and summary.json")
    parser.add_argument("--heights", nargs="+", type=float, help="ordinary process heights in mm; default: project value")
    parser.add_argument("--rotate-object", help="exact object name; test its saved pose and an additional Z rotation")
    parser.add_argument("--turn", type=float, default=-45.0, help="relative rotation in degrees (default: -45)")
    parser.add_argument("--jobs", default=1, type=int, help="maximum concurrent slices")
    parser.add_argument("--expect-conflict", nargs=2, metavar=("OBJECT_A", "OBJECT_B"),
                        help="negative case: require completed model geometry and a placed-path conflict between these objects")
    args = parser.parse_args()
    args.executable, args.project, args.output = (p.resolve() for p in (args.executable, args.project, args.output))
    if not args.executable.is_file() or not args.project.is_file():
        parser.error("both the executable and project must exist")
    if args.jobs < 1 or not math.isfinite(args.turn):
        parser.error("expected a positive job count and finite rotation")
    engine = args.executable.with_name("CrealityPrint_Slicer.dll")
    if not engine.is_file():
        engine = args.executable
    source_identity, engine_identity = file_identity(args.project), file_identity(engine)
    with zipfile.ZipFile(args.project) as archive:
        settings = json.loads(archive.read(SETTINGS))
        args.instances = printable_instances(archive) if args.expect_conflict else None
        if args.expect_conflict and any(name not in args.instances for name in args.expect_conflict):
            parser.error("expected conflict objects must be printable instances in the supplied project")
        heights = list(dict.fromkeys(args.heights or [float(settings["layer_height"])]))
        if any(not math.isfinite(h) or h <= 0 for h in heights):
            parser.error("heights must be positive finite numbers")
        angles = [0.]
        pose = None
        if args.rotate_object and args.turn % 360:
            angles.append(args.turn)
            pose = rotated_model(archive, args.rotate_object, args.turn)
    args.output.mkdir(parents=True, exist_ok=False)
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        results = list(pool.map(functools.partial(run_case, args, settings, pose), itertools.product(heights, angles)))
    passed = [case for case in results if "trace" in case]
    for case in passed[1:]:
        if case["trace"]["model_tools"] != passed[0]["trace"]["model_tools"]:
            case["error"] = f"model instance material/nozzle usage differs from {passed[0]['directory']}"
            print(case["directory"], case["error"], flush=True)
    report = {"source": str(args.project), "source_identity": source_identity, "executable": str(args.executable),
              "engine_identity": engine_identity, "rotated_object": args.rotate_object, "cases": results}
    if args.expect_conflict:
        report["expected_conflict_objects"] = args.expect_conflict
    if file_identity(args.project) != source_identity or file_identity(engine) != engine_identity:
        report["error"] = "source project or slicing engine changed during the run"
    summary = args.output / "summary.json"
    summary.write_text(json.dumps(report, indent=2, ensure_ascii=False), encoding="utf-8")
    print(summary, flush=True)
    return int("error" in report or any("error" in case for case in results))


if __name__ == "__main__":
    raise SystemExit(main())
