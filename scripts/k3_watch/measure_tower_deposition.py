"""Measure a K3 tower's emitted XY extrusion against its matching plate diagnostic.

Usage: python measure_tower_deposition.py GCODE TOWER_DIAGNOSTIC --output REPORT
Coordinates are in mm, material and physical nozzle IDs are zero-based. Device
flush is a separate transaction ledger, not measured deposition on the tower.
"""

import argparse
from collections import Counter, defaultdict
import hashlib
import json
import math
from pathlib import Path
import re
from zipfile import BadZipFile

from baseline import END_TOWER, FIELDS, MOTION, PARAMS, TOWER, extents, gcode_stream, update_box
from verify_trace import BUDGET_FIELDS, indexed


def require(condition, message):
    if not condition:
        raise ValueError(message)


class Motion:
    """Resolve Klipper's independent XYZ and extrusion modes across the whole file."""

    def __init__(self):
        self.pos = dict.fromkeys((b"X", b"Y", b"Z", b"E"), 0.)
        self.relative_xyz = self.relative_e = False

    def move(self, command):
        words = command.split(None, 1)
        op = words[0]
        if op in (b"G90", b"G91"):
            self.relative_xyz = op == b"G91"
        elif op in (b"M82", b"M83"):
            self.relative_e = op == b"M83"
        elif op in (b"G20", b"M200"):
            settings = dict((arg[:1], arg[1:]) for arg in command.split()[1:])
            if op == b"G20" or float(settings.get(b"D", b"nan")) != 0.:
                raise ValueError("inch units or volumetric E require a different extrusion conversion")
        elif op in MOTION or op == b"G92":
            axes = {k: float(v) for k, v in PARAMS.findall(words[1] if len(words) > 1 else b"")}
            if op == b"G92":
                self.pos.update(axes if axes else dict.fromkeys(self.pos, 0.))
                return None
            old = self.pos.copy()
            for axis, value in axes.items():
                relative = self.relative_e if axis == b"E" else self.relative_xyz
                self.pos[axis] = old[axis] + value if relative else value
            de = self.pos[b"E"] - old[b"E"] if not self.relative_e else axes.get(b"E", 0.)
            return op, (old[b"X"], old[b"Y"]), (self.pos[b"X"], self.pos[b"Y"]), old[b"Z"], self.pos[b"Z"], de
        return None


def new_box():
    return [math.inf, math.inf, -math.inf, -math.inf]


def matches_leg(start, a, b, old, new):
    # Compare deltas so a nozzle / plate XY offset cancels. G-code rounds XY to 0.001 mm.
    return all(abs((end - begin) - (v - u)) <= 0.0011
               for begin, end, u, v in zip(old, new, start[a], start[b]))


def read_plate(gcode, trace):
    events = indexed((e for e in trace["events"] if "path" in e), "id")
    bands = indexed(trace["bands"], "id")
    transactions = indexed(trace["transactions"], "id")
    event_ids = iter(events)
    seen_tx = set()
    paths, excluded, header = {}, Counter(), {}
    center, swept = new_box(), new_box()
    motion = Motion()
    tx = event = start = None
    ironing = None
    ironed = False
    block = macro = wiping = complete = prepared = False
    width = None
    digest = hashlib.sha256()
    with gcode_stream(gcode) as stream:
        for number, raw in enumerate(stream, 1):
            digest.update(raw)
            line = raw.strip()
            if not line:
                continue
            if line.startswith(b";"):
                if line.startswith(b";K3_EXECUTION_TRANSACTION "):
                    fields = dict(FIELDS.findall(line))
                    tx = int(fields[b"id"])
                    require(not block and event is None and tx in transactions and tx not in seen_tx,
                            f"line {number}: unexpected transaction {tx}")
                    seen_tx.add(tx)
                    require(abs(float(fields.get(b"tower_brim_mm3", 0.)) - transactions[tx].get("brim_mm3", 0.)) <= 0.000001,
                            f"line {number}: brim does not match transaction {tx}")
                    for key, column in BUDGET_FIELDS.items():
                        require(abs(float(fields[key.encode()]) - transactions[tx][column]) <= 0.000001,
                                f"line {number}: {key} does not match transaction {tx}")
                elif line.startswith(b";K3_EXECUTION_PATH "):
                    fields = dict(FIELDS.findall(line))
                    key = int(fields[b"id"])
                    require(not block and event is None and key == next(event_ids, None),
                            f"line {number}: unexpected path {key}")
                    row = events[key]
                    require(tx == row["transaction_id"] and int(fields[b"material"]) == row["material"]
                            and int(fields[b"nozzle"]) == row["nozzle"] and int(fields[b"path"]) == row["path"],
                            f"line {number}: transaction or tool/path mismatch for {key}")
                    tower = row["source"] == "tower"
                    require(tower == (b"tower_band" in fields), f"line {number}: wrong source for {key}")
                    if tower:
                        band = bands[row["band_id"]]
                        require(int(fields[b"tower_band"]) == row["band_id"]
                                and int(fields[b"tower_path"]) == row["tower_path"]
                                and (fields.get(b"tower_kind") == b"brim") == (row["kind"] == "brim")
                                and abs(float(fields[b"top"]) - band["top_mm"]) <= 0.000001
                                and abs(float(fields[b"bottom"]) - band["bottom_mm"]) <= 0.000001,
                                f"line {number}: incorrect tower band or height for {key}")
                        event = key
                        start = row.get("purge_start")
                        ironed = False
                        paths[key] = {"lengths": Counter(), "segments": 0, "z": None}
                elif line == TOWER:
                    require(event is not None and not block, f"line {number}: unbound tower start")
                    block = True
                elif line == b";K3_TOWER_IRONING_BEGIN":
                    require(block and start and start["ironing_mm"] > 0. and not ironed and ironing is None
                            and paths[event]["segments"], f"line {number}: unexpected ironing start")
                    ironing = []
                elif line == b";K3_TOWER_IRONING_END":
                    require(ironing is not None, f"line {number}: unmatched ironing end")
                    xy = [(old, new) for old, new, de in ironing if old != new]
                    retract = [de for old, new, de in ironing if de]
                    expected = [-start["retract_mm"], start["retract_mm"]] if start["retract_mm"] else []
                    require(len(xy) == 2 and matches_leg(start, "tip", "turn", *xy[0])
                            and matches_leg(start, "turn", "tip", *xy[1])
                            and len(retract) == len(expected)
                            and all(abs(a - b) <= 0.000011 for a, b in zip(retract, expected))
                            and abs(sum(retract)) <= 0.000011, f"line {number}: ironing motion or net E differs")
                    ironed = True
                    ironing = None
                elif line == END_TOWER:
                    require(block and paths[event]["segments"], f"line {number}: empty or unmatched tower end")
                    require(ironing is None and ironed == bool(start and start["ironing_mm"]),
                            f"line {number}: missing or unfinished ironing")
                    block = False
                    event = None
                elif line in (b"; FilamentChangeGCodeStart", b"; FilamentChangeGCodeEnd"):
                    macro = line.endswith(b"Start")
                elif line in (b";WIPE_START", b"; WIPE_START", b";WIPE_END", b"; WIPE_END"):
                    wiping = line.endswith(b"START")
                elif line.startswith((b";WIDTH:", b"; LINE_WIDTH:")):
                    width = float(line.split(b":", 1)[1])
                elif line.startswith((b"; filament_diameter:", b"; filament_density:")):
                    name, values = line[2:].split(b":", 1)
                    header[name.decode()] = [float(x) for x in values.split(b",")]
                elif line.startswith(b"; nozzle_diameter = "):
                    header["nozzle_diameter"] = [float(x) for x in line.split(b"=", 1)[1].split(b",")]
                elif line.startswith(b"; filament_map = "):
                    header["filament_map_1based"] = [int(x) for x in line.split(b"=", 1)[1].split(b",")]
                elif line.startswith(b"; WIPE_TOWER_BOUNDING = "):
                    header["preview_bbox_xyzxyz_mm"] = [float(x) for x in line.split(b"=", 1)[1].split(b",")]
                elif line.startswith(b"; estimated printing time (normal mode) = "):
                    time_text = line.split(b"=", 1)[1].strip().decode("ascii")
                    header["estimated_printing_time"] = time_text
                    if re.fullmatch(r"(?:\d+[dhms]\s*)+", time_text):
                        seconds = {"d": 86400, "h": 3600, "m": 60, "s": 1}
                        header["estimated_printing_seconds"] = sum(int(n) * seconds[u] for n, u in re.findall(r"(\d+)([dhms])", time_text))
                elif line == b"; K3_PREPARED_EXECUTION_PLAN":
                    prepared = True
                elif line == b"; EXECUTABLE_BLOCK_END":
                    complete = True
                continue

            move = motion.move(line.split(b";", 1)[0].strip())
            if not move:
                continue
            op, old, new, z0, z, de = move
            if ironing is not None:
                require(op in (b"G0", b"G1") and z0 == z and (old == new or not de),
                        f"line {number}: ironing must stay on the line without extruding")
                ironing.append((old, new, de))
            if de <= 0:
                continue
            if macro or wiping:
                excluded["macro_or_wipe_positive_e_commands"] += 1
                continue
            if not block:
                excluded["outside_tower_positive_e_commands"] += 1
                continue
            require(op not in (b"G2", b"G3"), f"line {number}: extruding arc requires arc bounds")
            if old == new:
                excluded["tower_positive_e_without_xy_commands"] += 1
                excluded["tower_positive_e_without_xy_filament_mm"] += de
                continue
            require(width is not None and math.isfinite(width) and width > 0,
                    f"line {number}: missing or invalid line width")
            require(z0 == z and abs(z - bands[events[event]["band_id"]]["top_mm"]) <= 0.000501,
                    f"line {number}: nonplanar or wrong-Z tower extrusion")
            path = paths[event]
            if start and not path["segments"]:
                end = "tip" if start["ironing_mm"] else "to"
                require(matches_leg(start, "entry", end, old, new),
                        f"line {number}: first extrusion differs from the planned purge entry")
            path["z"] = z
            path["segments"] += 1
            path["lengths"][width] += de
            update_box(center, old, new, 0.)
            update_box(swept, old, new, width / 2.)
    require(not (block or macro or wiping) and event is None and prepared and complete,
            "incomplete or missing K3 executable section")
    require(next(event_ids, None) is None and seen_tx == transactions.keys(), "incomplete path or transaction markers")
    return paths, header, dict(excluded), center, swept, digest.hexdigest()


def measure(gcode, diagnostic):
    source = diagnostic.read_bytes()
    trace = json.loads(source)
    require(trace["kind"] == "tower" and trace["schema_version"] == 1, "unsupported tower diagnostic")
    paths, header, excluded, center, swept, digest = read_plate(gcode, trace)
    bands = indexed(trace["bands"], "id")
    diameters = header.get("filament_diameter", [])
    densities = header.get("filament_density", [])
    require(len(diameters) == len(densities) and diameters and
            all(math.isfinite(v) and v > 0 for v in diameters + densities), "missing or invalid filament specifications")
    area = [math.pi * (d / 2.) ** 2 for d in diameters]
    groups = defaultdict(Counter)
    measured = defaultdict(Counter)
    source_seen = set()
    first_source = {}
    source_changes = 0
    last_material = None
    total = Counter()
    error_max = 0.
    for e in trace["events"]:
        if "path" not in e:
            continue
        tx = e["transaction_id"]
        if e["source"] != "tower":
            source_seen.add(tx)
            first_source.setdefault(tx, e["id"])
            source_changes += last_material is not None and last_material != e["material"]
            last_material = e["material"]
            continue
        path = paths[e["id"]]
        material = e["material"]
        require(0 <= material < len(area), f"event {e['id']}: missing filament {material} specification")
        band = bands[e["band_id"]]
        z = path["z"]
        length = sum(path["lengths"].values())
        volume = length * area[material]
        # K3 G-code rounds filament E to five decimals. An absolute-mode delta
        # may accumulate both endpoint roundoffs. Keep each check local to its path.
        tolerance = area[material] * path["segments"] * 1.e-5 + 1.e-6
        error = abs(volume - e["total_mm3"])
        error_max = max(error, error_max)
        require(error <= tolerance, f"event {e['id']}: measured {volume:.6f} vs planned {e['total_mm3']:.6f} mm3")
        row = measured[tx]
        category = {"purge": "purge_mm3", "brim": "brim_mm3"}.get(e["kind"], "structure_mm3")
        if category == "brim_mm3":
            require(band["kind"] == "outer_wall" and abs(band["bottom_mm"]) <= 0.0001,
                    f"event {e['id']}: brim is not on a first wall")
        row["volume_mm3"] += volume
        row[category] += volume
        row["tolerance_mm3"] += tolerance
        if category == "purge_mm3" and tx not in source_seen:
            row["purge_before_source_mm3"] += volume
            row["trimmed_before_source_mm3"] += e.get("purge_start", {}).get("trimmed_mm3", 0.)
            row["purge_before_source_tolerance_mm3"] += tolerance
        for name, key in (("by_kind_mm3", e["kind"]), ("by_material_mm3", material), ("by_nozzle_mm3", e["nozzle"]),
                          ("by_slot_mm3", band["slot"]), ("by_z_mm3", z)):
            groups[name][key] += volume
        for width, filament_mm in path["lengths"].items():
            groups["by_line_width_mm3"][width] += filament_mm * area[material]
        if band["bottom_mm"] == 0:
            total["bed_contact_mm3"] += volume
        total["volume_mm3"] += volume
        total[category] += volume
        total["mass_g"] += volume * densities[material] / 1000.
        total["segments"] += path["segments"]

    ledger = Counter()
    transactions = []
    for tx in trace["transactions"]:
        key = tx["id"]
        row = measured[key]
        require(first_source.get(key, 0) == tx["first_source_id"], f"transaction {key}: first source mismatch")
        for actual, planned in (("volume_mm3", "tower_mm3"), ("purge_mm3", "purge_mm3"),
                                ("structure_mm3", "structure_mm3"), ("purge_before_source_mm3", "purge_before_source_mm3")):
            rounding = row["purge_before_source_tolerance_mm3" if actual == "purge_before_source_mm3" else "tolerance_mm3"]
            require(abs(row[actual] - tx[planned]) <= rounding + 1.e-6,
                    f"transaction {key}: measured {actual} differs from diagnostic")
        require(abs(row["brim_mm3"] - tx.get("brim_mm3", 0.)) <= row["tolerance_mm3"] + 1.e-6,
                f"transaction {key}: measured brim differs from diagnostic")
        # Only the planned prefix can be absent. It contributes no material or device credit.
        require(row["purge_before_source_mm3"] + row["trimmed_before_source_mm3"]
                + row["purge_before_source_tolerance_mm3"] + 1.e-6 >= tx["requested_tower_mm3"],
                f"transaction {key}: insufficient purge before the first source path")
        require(tx["credit_mm3"] <= row["purge_before_source_mm3"] + row["purge_before_source_tolerance_mm3"] + 1.e-6,
                f"transaction {key}: credited more purge than was printed")
        budget = {k: v for k, v in tx.items() if k.endswith("_mm3")}
        ledger.update(budget)
        transactions.append({"id": key, "nozzle": tx["nozzle"], "target_resident_before": tx["target_resident_before"],
                             "target_resident_after": tx["target_resident_after"], "first_source_id": tx["first_source_id"],
                             "ledger": budget, "measured": {k: row[k] for k in ("volume_mm3", "purge_mm3",
                                                            "structure_mm3", "brim_mm3", "purge_before_source_mm3")}})
    z_values = groups["by_z_mm3"]
    tower = {key: total[key] for key in ("volume_mm3", "purge_mm3", "structure_mm3", "brim_mm3", "mass_g", "segments", "bed_contact_mm3")}
    starts = [e["purge_start"] for e in trace["events"] if "purge_start" in e]
    tower.update(purge_starts=len(starts), ironing_passes=sum(s["ironing_mm"] > 0. for s in starts),
                 ironing_mm=sum(s["ironing_mm"] for s in starts), ironing_mm3=sum(s["ironing_mm3"] for s in starts),
                 planned_ironing_seconds=sum(s["ironing_seconds"] for s in starts))
    tower.update(paths=len(paths), first_z_mm=min(z_values, default=None), last_z_mm=max(z_values, default=None),
                 swept_bbox_xyxy_mm=extents(swept) if paths else None, centerline_bbox_xyxy_mm=extents(center) if paths else None,
                 swept_width_depth_mm=[swept[2] - swept[0], swept[3] - swept[1]] if paths else None)
    tower.update({name: dict(sorted(values.items())) for name, values in groups.items()})
    summary = {"source_material_switches": source_changes, "transactions_including_start": len(transactions),
               "physical_nozzle_switches": sum(t["cross_nozzle"] for t in trace["transactions"]),
               "resident_replacements": sum(t["same_nozzle_replacement"] for t in trace["transactions"]),
               "initializations": sum(t["initialization"] for t in trace["transactions"]),
               "extra_material_mm3": total["volume_mm3"] + ledger["device_flush_mm3"]}
    inputs = {"gcode": str(gcode.resolve()), "gcode_member_sha256": digest,
              "tower_diagnostic": str(diagnostic.resolve()), "tower_diagnostic_sha256": hashlib.sha256(source).hexdigest()}
    return {"schema_version": 1, "inputs": inputs, "summary": summary, "header": header,
            "tower": tower, "ledger": dict(ledger), "transactions": transactions, "excluded": excluded,
            "checks": {"trace_matched": True, "max_abs_path_error_mm3": error_max,
                       "actual_minus_ledger_tower_mm3": total["volume_mm3"] - ledger["tower_mm3"]}}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("gcode", type=Path)
    parser.add_argument("tower_diagnostic_json", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    try:
        require(args.output.resolve() not in (args.gcode.resolve(), args.tower_diagnostic_json.resolve()),
                "the report path must differ from both inputs")
        report = measure(args.gcode, args.tower_diagnostic_json)
        encoded = json.dumps(report, indent=2, ensure_ascii=False, allow_nan=False)
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(encoded + "\n", encoding="utf-8")
    except (OSError, ValueError, KeyError, BadZipFile) as error:
        parser.exit(1, f"Tower deposition measurement failed: {error}\n")


if __name__ == "__main__":
    main()
