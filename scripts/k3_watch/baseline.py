"""Replay the saved wristwatch samples with Python 3.7+ (standard library).

python scripts/k3_watch/baseline.py --root <watch directory>
python scripts/k3_watch/baseline.py --gcode <export.gcode or sliced.gcode.3mf> --output report.json
python scripts/k3_watch/baseline.py --gcode A.gcode --compare-with B.gcode --output comparison.json
"""

import argparse
from collections import Counter, defaultdict
import hashlib
from contextlib import contextmanager
from itertools import zip_longest
import json
import math
from pathlib import Path
import re
import sys
import zipfile


MANIFEST = Path(__file__).with_name("baseline.json")
GCODE_MEMBER = "Metadata/plate_1.gcode"
FIELDS = re.compile(rb"([a-zA-Z_0-9]+)=([^ ]+)")
PARAMS = re.compile(rb"(?:^|\s)([XYZE])\s*([-+]?(?:[0-9]+(?:\.[0-9]*)?|\.[0-9]+))")
TOWER = b"; WIPE_TOWER_START"
END_TOWER = b"; WIPE_TOWER_END"
MOTION = (b"G0", b"G1", b"G2", b"G3")


def identity(stream):
    digest = hashlib.sha256()
    size = 0
    for block in iter(lambda: stream.read(1024 * 1024), b""):
        size += len(block)
        digest.update(block)
    return {"bytes": size, "sha256": digest.hexdigest()}


def extents(box):
    return [round(v, 4) for v in (box[0], box[1], box[2], box[3])]


def update_box(box, old, new, radius):
    box[0] = min(box[0], old[0] - radius, new[0] - radius)
    box[1] = min(box[1], old[1] - radius, new[1] - radius)
    box[2] = max(box[2], old[0] + radius, new[0] + radius)
    box[3] = max(box[3], old[1] + radius, new[1] + radius)


def merged_y_ranges(ranges):
    """Connected Y intervals of the swept tower strokes (only the aligned K3 layout)."""
    result = []
    for y0, y1 in sorted(ranges):
        if result and y0 <= result[-1][1] + 1.e-7:
            result[-1][1] = max(result[-1][1], y1)
        else:
            result.append([y0, y1])
    return [[round(y0, 4), round(y1, 4)] for y0, y1 in result]


def replay_tower(stream, emit_strokes=False):
    """Optionally yield the individual strokes, then yield (None, complete report)."""
    xyze = dict.fromkeys((b"X", b"Y", b"Z", b"E"), 0.)
    relative_xyz = relative_e = False
    in_tower = in_macro = wiping = False
    k3 = False
    saw_tower_block = tower_disabled = executable_complete = False
    material = None
    diameters, densities = [], []
    width = 0.
    center = [math.inf, math.inf, -math.inf, -math.inf]
    swept = center.copy()
    y_ranges = []
    model_z, tower_z = set(), set()
    material_e = defaultdict(float)
    segments = 0
    bound = None
    tx_count = 0
    sums = Counter()
    transaction = None
    candidate_paths = defaultdict(list)
    current_demand = None
    commands = hashlib.sha256()
    command_count = 0
    paths, transactions, strokes = (hashlib.sha256() for _ in range(3))
    path_count = 0
    feed = None
    for line_no, raw in enumerate(stream, 1):
        line = raw.strip()
        if line.startswith(b";"):
            if line == TOWER:
                if in_tower:
                    raise ValueError("nested tower block at line %d" % line_no)
                in_tower = True
                saw_tower_block = True
            elif line == END_TOWER:
                if not in_tower:
                    raise ValueError("unmatched tower end at line %d" % line_no)
                in_tower = False
                current_demand = None
            elif line == b"; K3_PREPARED_EXECUTION_PLAN":
                k3 = True
            elif line == b"; K3_EXECUTION_TOWER:none":
                tower_disabled = True
            elif line == b"; EXECUTABLE_BLOCK_END":
                executable_complete = True
            elif line.startswith(b"; filament_diameter:"):
                diameters = [float(v) for v in line.split(b":", 1)[1].split(b",")]
            elif line.startswith(b"; filament_density:"):
                densities = [float(v) for v in line.split(b":", 1)[1].split(b",")]
            elif line.startswith(b"; WIPE_TOWER_BOUNDING ="):
                bound = [float(v) for v in line.split(b"=")[1].split(b",")]
            elif line.startswith((b";WIDTH:", b"; LINE_WIDTH:")):
                width = float(line.split(b":", 1)[1])
            elif line in (b";WIPE_START", b"; WIPE_START"):
                wiping = True
            elif line in (b";WIPE_END", b"; WIPE_END"):
                wiping = False
            elif line == b"; FilamentChangeGCodeStart":
                in_macro = True
            elif line == b"; FilamentChangeGCodeEnd":
                in_macro = False
            elif line.startswith(b";K3_EXECUTION_TRANSACTION "):
                transactions.update(raw.rstrip(b"\r\n") + b"\n")
                transaction = dict(FIELDS.findall(line))
                tx_count += 1
                for key in (b"required_mm3", b"device_mm3", b"tower_total_mm3",
                            b"tower_purge_mm3", b"tower_credit_mm3"):
                    sums[key.decode()] += float(transaction[key])
            elif line.startswith(b";K3_EXECUTION_PATH "):
                paths.update(raw.rstrip(b"\r\n") + b"\n")
                path_count += 1
                path = dict(FIELDS.findall(line))
                material = int(path[b"material"])
                z = round(float(path[b"top"]), 6)
                if b"tower_band" not in path:
                    model_z.add(z)
                # Both purge and structural bands can contain a path numbered 0.
                # Save every candidate and check measured extrusion after the block.
                elif (z == 0.25 and path[b"tower_path"] == b"0" and material < 3
                      and transaction and float(transaction[b"tower_purge_mm3"]) > 0):
                    current_demand = {
                        "line": line_no, "band": int(path[b"tower_band"]),
                        "material_1based": material + 1, "bottom_mm": float(path[b"bottom"]),
                        "height_mm": float(path[b"height"]), "path_volume_mm3": 0.,
                        "centerline_y_range_mm": [math.inf, -math.inf],
                        "transaction_id": int(transaction[b"id"]),
                        "transaction_purge_mm3": float(transaction[b"tower_purge_mm3"]),
                    }
                    candidate_paths[current_demand["transaction_id"]].append(current_demand)
            continue

        command = line.split(b";", 1)[0].rstrip()
        if not command:
            continue
        commands.update(command + b"\n")
        command_count += 1
        words = command.split(None, 1)
        op = words[0]
        if op.startswith(b"T") and op[1:].isdigit() and not k3:
            material = int(op[1:])
        if op in (b"M82", b"M83"):
            relative_e = op == b"M83"
        if op in (b"G90", b"G91"):
            relative_xyz = op == b"G91"
        if op not in (b"G0", b"G1", b"G2", b"G3", b"G92") or len(words) < 2:
            continue
        fields = {k: float(v) for k, v in PARAMS.findall(words[1])}
        if op == b"G92":
            xyze.update(fields)
            continue
        speed = re.search(rb"(?:^|\s)F([-+.0-9]+)", words[1])
        if speed:
            feed = float(speed[1])
        old_z = xyze[b"Z"]
        old = (xyze[b"X"], xyze[b"Y"])
        e = fields.get(b"E", 0.)
        if b"E" in fields and not relative_e:
            e -= xyze[b"E"]
        for axis, v in fields.items():
            relative = relative_e if axis == b"E" else relative_xyz
            xyze[axis] = xyze[axis] + v if relative else v
        new = (xyze[b"X"], xyze[b"Y"])
        if not in_tower or in_macro or wiping or e <= 0:
            continue
        if op in (b"G2", b"G3"):
            raise ValueError("extruding tower arc at line %d requires arc bounds" % line_no)
        if old == new:
            continue
        if material is None or material >= len(diameters) or width <= 0:
            raise ValueError("unknown tower material or width at line %d" % line_no)
        # Include the raw executable command and its resolved modal state. The
        # same G1 line can start at a different point after a changed travel.
        state = (material + 1, old[0], old[1], old_z, new[0], new[1], xyze[b"Z"], e, width, feed)
        stroke = command + b" | " + repr(state).encode("ascii")
        strokes.update(stroke + b"\n")
        if emit_strokes:
            yield line_no, stroke
        segments += 1
        material_e[material] += e
        tower_z.add(round(xyze[b"Z"], 6))
        radius = width / 2
        update_box(center, old, new, 0.)
        update_box(swept, old, new, radius)
        if k3:
            y_ranges.append((min(old[1], new[1]) - radius, max(old[1], new[1]) + radius))
        if current_demand is not None:
            current_demand["path_volume_mm3"] += e * math.pi * (diameters[material] / 2)**2
            yr = current_demand["centerline_y_range_mm"]
            yr[0] = min(yr[0], old[1], new[1])
            yr[1] = max(yr[1], old[1], new[1])

    if in_tower or in_macro or wiping:
        raise ValueError("incomplete tower, change or wipe block")
    if (emit_strokes and not segments and not saw_tower_block and executable_complete
            and (not k3 or (tower_disabled and not sums["tower_total_mm3"]))):
        return
    if not segments:
        raise ValueError("missing or incomplete tower output")
    if len(densities) != len(diameters):
        raise ValueError("missing filament densities or diameters in G-code header")
    volumes = [material_e[i] * math.pi * (d / 2)**2 for i, d in enumerate(diameters)]
    total = sum(volumes)
    report = {
        "whole_plate_command_count": command_count,
        "whole_plate_command_sha256": commands.hexdigest(),
        "tower_stroke_sha256": strokes.hexdigest(),
        "segments": segments, "tower_z_count": len(tower_z),
        "tower_z_range_mm": [min(tower_z), max(tower_z)],
        "centerline_bbox_xyxy_mm": extents(center), "swept_bbox_xyxy_mm": extents(swept),
        "swept_width_depth_mm": [round(swept[2] - swept[0], 4), round(swept[3] - swept[1], 4)],
        "filament_diameter_mm": diameters, "filament_density_g_cm3": densities,
        "per_material_volume_mm3": [round(v, 4) for v in volumes],
        "volume_mm3": round(total, 4),
        "mass_g": round(sum(v * d / 1000 for v, d in zip(volumes, densities)), 5),
    }
    if k3:
        demands = []
        # Printed E is decimal-rounded. Compare the complete path to the booked
        # purge with a 0.01 mm³ allowance. Report ambiguous cases explicitly.
        for transaction_id, candidates in list(candidate_paths.items())[:3]:
            matches = [p for p in candidates if abs(
                p["path_volume_mm3"] - p["transaction_purge_mm3"]) <= 0.01]
            if len(matches) != 1:
                demands.append({"transaction_id": transaction_id, "matching_paths": len(matches)})
                continue
            match = matches[0]
            match["path_volume_mm3"] = round(match["path_volume_mm3"], 4)
            demands.append(match)
        intervals = merged_y_ranges(y_ranges)
        report["k3"] = {
            "header_bbox_xyzxyz_mm": bound, "printed_slot_y_intervals_mm": intervals,
            "printed_slot_count": len(intervals), "source_path_z_count": len(model_z),
            "tower_only_z_count": len(tower_z - model_z),
            "transactions": tx_count, "transaction_totals_mm3": {k: round(v, 4) for k, v in sums.items()},
            "transaction_marker_sha256": transactions.hexdigest(),
            "path_markers": path_count, "path_marker_sha256": paths.hexdigest(),
            "transaction_minus_gcode_mm3": round(sums["tower_total_mm3"] - total, 4),
            "first_three_fine_demands_z0250": demands,
        }
    yield None, report


def tower_report(stream):
    return next(replay_tower(stream))[1]


@contextmanager
def gcode_stream(path):
    if path.suffix.lower() == ".3mf":
        with zipfile.ZipFile(path) as archive, archive.open(GCODE_MEMBER) as stream:
            yield stream
    else:
        with path.open("rb") as stream:
            yield stream


def records(path, kind):
    """Streams are filtered separately so insertions in one category cannot shift another."""
    with gcode_stream(path) as stream:
        if kind == "tower_strokes":
            for number, stroke in replay_tower(stream, emit_strokes=True):
                if number is not None:
                    yield number, stroke
            return
        prefix = {"k3_transactions": b";K3_EXECUTION_TRANSACTION ",
                  "k3_paths": b";K3_EXECUTION_PATH "}.get(kind)
        for number, raw in enumerate(stream, 1):
            if prefix is not None:
                if raw.lstrip().startswith(prefix):
                    yield number, raw.rstrip(b"\r\n")
                continue
            command = raw.split(b";", 1)[0].strip()
            if not command:
                continue
            if kind in ("g0_to_g3", "other_commands"):
                is_motion = command.split(None, 1)[0] in MOTION
                if (kind == "g0_to_g3") != is_motion:
                    continue
            yield number, command


def compare_records(left, right, kind):
    counts = [0, 0]
    hashes = [hashlib.sha256(), hashlib.sha256()]
    differences = 0
    first = None
    command_pairs = Counter()
    marker_fields = Counter()
    for ordinal, pair in enumerate(zip_longest(records(left, kind), records(right, kind)), 1):
        a, b = pair
        for i, entry in enumerate(pair):
            if entry is not None:
                counts[i] += 1
                hashes[i].update(entry[1] + b"\n")
        if a is not None and b is not None and a[1] == b[1]:
            continue
        differences += 1
        if first is None:
            first = {"ordinal": ordinal}
            for side, entry in zip(("left", "right"), pair):
                first[side] = ({"line": entry[0], "text": entry[1].decode("utf-8", "replace")}
                               if entry is not None else None)
        if kind in ("whole_plate_commands", "g0_to_g3", "other_commands"):
            labels = [entry[1].split(None, 1)[0].decode("utf-8", "replace")
                      if entry is not None else "EOF" for entry in pair]
            command_pairs[" -> ".join(labels)] += 1
        elif kind in ("k3_transactions", "k3_paths"):
            if a is None or b is None:
                marker_fields["missing_record"] += 1
            else:
                fields_a, fields_b = (dict(FIELDS.findall(entry[1])) for entry in pair)
                changed = [key.decode("ascii") for key in fields_a.keys() | fields_b.keys()
                           if fields_a.get(key) != fields_b.get(key)]
                marker_fields.update(changed or ["text_outside_fields_or_field_order"])
    result = {"left_count": counts[0], "right_count": counts[1],
              "left_sha256": hashes[0].hexdigest(), "right_sha256": hashes[1].hexdigest(),
              "identical": differences == 0, "differing_ordinals": differences,
              "first_difference": first}
    if kind in ("whole_plate_commands", "g0_to_g3", "other_commands"):
        result["different_opcode_pairs"] = dict(command_pairs)
    if kind in ("k3_transactions", "k3_paths"):
        result["differing_field_counts"] = dict(sorted(marker_fields.items()))
    return result


def compare_gcodes(left, right):
    results = {kind: compare_records(left, right, kind) for kind in (
        "whole_plate_commands", "g0_to_g3", "other_commands", "k3_transactions", "k3_paths", "tower_strokes")}
    return {"left": str(left), "right": str(right),
            "comparison": "Exact by ordinal within each stream. An insertion can shift later ordinals.",
            "stroke_state": "material (1-based), start XYZ, end XYZ, delta E, width, modal F",
            "all_streams_identical": all(r["identical"] for r in results.values()), "streams": results}


def measure_file(path):
    with path.open("rb") as stream:
        result = identity(stream)
    if path.suffix.lower() == ".gcode":
        with path.open("rb") as stream:
            result["tower"] = tower_report(stream)
    elif path.suffix.lower() == ".3mf":
        with zipfile.ZipFile(path) as archive:
            members = [name for name in archive.namelist() if name.lower().endswith(".gcode")]
            result["gcode_members"] = {}
            for name in members:
                with archive.open(name) as stream:
                    result["gcode_members"][name] = identity(stream)
            if GCODE_MEMBER in members:
                with archive.open(GCODE_MEMBER) as stream:
                    result["tower"] = tower_report(stream)
            plate = "Metadata/plate_1.json"
            if plate in archive.namelist():
                for obj in json.loads(archive.read(plate)).get("bbox_objects", []):
                    if obj.get("name") == "wipe_tower":
                        result["plate_tower_bbox_xyxy_mm"] = extents(obj["bbox"])
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--root", type=Path, default=Path.home() / "Desktop" / "watch")
    mode.add_argument("--gcode", type=Path, help="measure one new export, independently of baseline hashes")
    parser.add_argument("--compare-with", type=Path,
                        help="compare two exports exactly, exit 1 if a stream differs")
    parser.add_argument("--output", type=Path, help="write actual measurements as UTF-8 JSON")
    args = parser.parse_args()
    if args.compare_with:
        if not args.gcode:
            parser.error("--compare-with requires --gcode")
        actual = compare_gcodes(args.gcode, args.compare_with)
        failures = [kind for kind, report in actual["streams"].items() if not report["identical"]]
    elif args.gcode:
        actual = measure_file(args.gcode)
        if "tower" not in actual:
            raise ValueError("expected G-code or an archive containing " + GCODE_MEMBER)
        failures = []
    else:
        baseline = json.loads(MANIFEST.read_text(encoding="utf-8"))
        actual = {}
        failures = []
        for key, sample in baseline["files"].items():
            path = args.root / sample["path"]
            if not path.is_file():
                failures.append(key + " (missing: " + str(path) + ")")
                continue
            actual[key] = measure_file(path)
            for field in sorted(set(actual[key]) | set(sample["expected"])):
                if actual[key].get(field) != sample["expected"].get(field):
                    failures.append(key + "." + field)
    encoded = json.dumps(actual, indent=2, ensure_ascii=False) + "\n"
    if args.output:
        args.output.write_text(encoded, encoding="utf-8")
    elif args.gcode or failures:
        print(encoded)
    if failures:
        sys.exit("Baseline differences: " + ", ".join(failures))
    if not args.gcode:
        print("Matched %d wristwatch artifacts and their stored measurements." % len(actual))


if __name__ == "__main__":
    main()
