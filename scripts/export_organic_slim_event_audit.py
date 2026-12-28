"""Export native-support/model event receipts to CSV, without slicing or replanning.

This validates receipt volume bounds; it does not independently integrate motion.
Use audit_organic_slim_gcode.py for fixture-specific executed E/T/Q reconciliation.
"""
from pathlib import Path
import argparse
import csv
import json
import math

EVENT_FIELDS = ("z_key", "old", "new", "occurrence")
VOLUME_FIELDS = ("required_mm3", "floor_mm3", "credit_mm3", "actual_external_mm3", "actual_internal_mm3")


def events(path):
    rows = {}
    for line in path.read_text(encoding="utf-8-sig", errors="replace").splitlines():
        if not line.startswith("; FLUSH_RECEIVER_EVENT "):
            continue
        row = dict(word.split("=", 1) for word in line.split()[2:])
        key = tuple(int(row[k]) for k in EVENT_FIELDS)
        if key in rows:
            raise ValueError(f"Duplicate event {key}: {path}")
        numbers = {k: float(row[k]) for k in VOLUME_FIELDS}
        if not all(math.isfinite(v) and v >= 0 for v in numbers.values()):
            raise ValueError(f"Non-finite/negative event volume {key}: {path}")
        q, floor, credit = (numbers[k] for k in ("required_mm3", "floor_mm3", "credit_mm3"))
        if floor > q + 1e-5 or credit > q - floor + 1e-4:
            raise ValueError(f"Event credit exceeds its demand {key}: {path}")
        if numbers["actual_internal_mm3"] + 1e-4 < credit or numbers["actual_external_mm3"] + credit + 1e-4 < q:
            raise ValueError(f"Actual extrusion does not cover credited/demand volume {key}: {path}")
        retired_credit = float(row.get("added_tree_credit_mm3", "0"))
        if not math.isfinite(retired_credit) or retired_credit != 0.:
            raise ValueError(f"Retired supplemental support credit {key}: {path}")
        full = int(row.get("executed_target_covered", "0"))
        if ("executed_target_covered" not in row and row.get("density_target") != "0") or full not in (0, 1):
            raise ValueError(f"Invalid target coverage receipt {key}: {path}")
        if full and credit + 1e-4 < q - floor:
            raise ValueError(f"False complete event {key}: {path}")
        rows[key] = numbers | {"full": full}
    if not rows:
        raise ValueError(f"No exported receiver events: {path}")
    return rows


def export(directory):
    summaries = []
    for path in sorted(directory.glob("*.gcode")):
        receipt_rows = events(path)
        rows = [dict(zip(EVENT_FIELDS, key)) | values for key, values in receipt_rows.items()]
        destination = path.with_name(path.stem + "_events.csv")
        with destination.open("w", encoding="utf-8-sig", newline="") as output:
            writer = csv.DictWriter(output, fieldnames=list(rows[0]))
            writer.writeheader()
            writer.writerows(rows)
        summaries.append({"gcode": str(path), "events": len(rows), "csv": str(destination),
            "credit_mm3": sum(row["credit_mm3"] for row in rows),
            "actual_external_mm3": sum(row["actual_external_mm3"] for row in rows),
            "event_receipts_pass_volume_bounds": True})
    if not summaries:
        raise ValueError(f"No G-code files in {directory}")
    return summaries


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path, help="Directory containing native-support/model G-code files.")
    args = parser.parse_args()
    print(json.dumps(export(args.directory), ensure_ascii=False, indent=2))
