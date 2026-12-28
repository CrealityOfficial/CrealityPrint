"""Capture one verified K3 plate's tower selection and exported execution ledger.

summary.json names a hash-identified JSON Lines ledger. Each line pairs one
G-code marker (original field strings and 1-based line number) with its full
diagnostic record. Materials and physical nozzles in the ledger are zero-based.
The input hashes and JSON pointers allow recovery of the remaining source data.
"""

import argparse
from collections import Counter
import hashlib
import json
import math
from pathlib import Path
from tempfile import TemporaryDirectory

from baseline import identity
from verify_trace import read_json, verify


HEADER_FIELDS = (
    "filament_map", "filament_map_2", "filament_diameter_map",
    "filament_minimal_purge_on_wipe_tower", "prime_volume", "purge_in_prime_tower",
    "prime_tower_width", "prime_tower_enhance_type", "prime_tower_rib_wall",
    "WIPE_TOWER_BOUNDING", "total filament change", "estimated printing time (normal mode)",
)
HEADER_PREFIXES = tuple(("; " + key + " = ").encode("ascii") for key in HEADER_FIELDS)
MARKERS = {b";K3_EXECUTION_PATH": "path", b";K3_EXECUTION_TRANSACTION": "transaction"}


def file_reference(path):
    with path.open("rb") as stream:
        return {"path": str(path.resolve()), **identity(stream)}


def model_reference(path):
    model = read_json(path)
    return {**file_reference(path), **{key: model.get(key) for key in
                                      ("print_object_id", "model_object_id", "object_name", "instances")}}


def final_cost(selection):
    """Locate an explicitly recorded cost for the *final* order and width."""
    route = selection.get("tower_travel")
    if route:
        key = "final_cost" if route["result"] == "selected" else "before"
        return route[key], "/order_selection/tower_travel/" + key
    interior = selection.get("interior_width", {})
    if interior.get("result") == "selected":
        return interior["final_cost"], "/order_selection/interior_width/final_cost"
    sparse = selection.get("sparse_structure", {})
    if sparse.get("result") == "selected" and "final_cost" in sparse:
        return sparse["final_cost"], "/order_selection/sparse_structure/final_cost"
    grid = selection.get("purge_grid", {})
    if grid.get("result") == "selected":
        return grid["final_cost"], "/order_selection/purge_grid/final_cost"
    for stage in ("structure_layers", "same_layer_support"):
        grouping = selection.get(stage)
        if grouping:
            key = "candidate_cost" if grouping["result"] == "selected" else "original_cost"
            return grouping[key], f"/order_selection/{stage}/" + key
    shape = selection.get("width_selection")
    if shape:
        key = "candidate_cost" if shape["result"] == "selected" else "configured_cost"
        cost = shape.get(key)
        return cost, "/order_selection/width_selection/" + key if cost is not None else None
    order = selection.get("selected")
    if order == "existing" and "baseline" in selection:
        return selection["baseline"], "/order_selection/baseline"
    for index, row in enumerate(selection.get("candidates", [])):
        if row.get("result") == "selected" and row.get("order") == order and "cost" in row:
            return row["cost"], f"/order_selection/candidates/{index}/cost"
    return None, None


def transaction_totals(rows):
    totals = {}
    for field in ("required_flush_mm3", "device_flush_mm3", "tower_mm3", "purge_mm3", "credit_mm3", "structure_mm3"):
        totals[field] = math.fsum(row[field] for row in rows) if all(field in row for row in rows) else None
    return totals


def order_fingerprint(rows):
    digest = hashlib.sha256()
    for row in rows:
        if "id" not in row:
            return None
        digest.update((str(row["id"]) + "\n").encode("ascii"))
    return digest.hexdigest()


def decision_references(selection, order, stage):
    """Point to order-level decisions without attributing them to an individual retry."""
    prefix = "/order_selection"
    if order == "layer_nozzle_order" and selection.get("selected") == order:
        return [prefix + "/selected"]
    if stage == "automatic_width":
        if selection.get("selected") == order and "width_selection" in selection:
            return [prefix + "/width_selection"]
        return []
    if stage == "configured_width" and "configured_width_orders" in selection:
        selection = selection["configured_width_orders"]
        prefix += "/configured_width_orders"
    if order == "existing":
        return [prefix + "/" + key for key in ("baseline", "baseline_failure", "selected") if key in selection]
    return [f"{prefix}/candidates/{i}" for i, row in enumerate(selection.get("candidates", []))
            if row.get("order") == order]


def trial_evidence(directory, tower):
    trials = []
    excluded = []
    reference = {row["id"]: row for row in tower["events"] if "path" in row and row["source"] != "tower"}
    for path in sorted(directory.glob("trial-*.json")):
        trial = read_json(path)
        ref = file_reference(path)
        if trial.get("schema_version") != 1 or trial.get("kind") != "tower_trial":
            raise ValueError(f"unsupported trial snapshot: {path}")
        if (any(trial[k] != tower[k] for k in ("owner_id", "revision")) or
                ("plate_index" in trial and trial["plate_index"] != tower["plate_index"])):
            excluded.append({"snapshot": ref, "owner_id": trial["owner_id"], "revision": trial["revision"]})
            continue
        item = {k: v for k, v in trial.items() if k not in ("tower", "source_events")}
        item["snapshot"] = ref
        item["decision_pointers_in_final_tower"] = decision_references(
            tower.get("order_selection", {}), trial["order"], trial["stage"])
        if trial["result"] == "built":
            built = trial["tower"]
            if any(built[k] != tower[k] for k in ("plate_index", "owner_id", "revision")):
                raise ValueError(f"trial's nested tower belongs to another plate or revision: {path}")
            sources = [row for row in built["events"] if "path" in row and row["source"] != "tower"]
            tx = built["transactions"]
            item.update({
                "layout": built["layout"],
                "initial_residents": built["initial_residents"],
                "coordination_attempts": built.get("coordination_attempts"),
                "same_frozen_plan_as_final": all(built[k] == tower[k] for k in
                                                 ("layout", "initial_residents", "slots", "bands", "reservations",
                                                  "events", "transactions")),
                "transactions": len(tx),
                "ledger_totals_mm3": transaction_totals(tx),
                "transaction_actions": {k: sum(row[k] for row in tx) if all(k in row for row in tx) else None
                                        for k in ("cross_nozzle", "same_nozzle_replacement", "initialization")},
                "record_pointers": ["/tower/events", "/tower/transactions", "/tower/bands",
                                    "/tower/reservations", "/tower/slots"],
            })
        elif trial["result"] == "failed":
            sources = [row for row in trial["source_events"] if "path" in row]
            item["record_pointers"] = ["/source_events", "/error"]
        else:
            raise ValueError(f"unknown result in {path}: {trial['result']}")
        # CLI invocations can reuse an owner/revision. An order trial must still
        # contain the very same source depositions and start with the same residents.
        if len(sources) != len(reference) or {row["id"] for row in sources} != reference.keys():
            raise ValueError(f"trial has different source events: {path}")
        residents = item.get("initial_residents")
        if trial["result"] == "failed" and not residents:
            # The input can still be uncommitted; freeze_output fills this array only on success.
            item["initial_residents_state"] = "unavailable_before_freeze"
        elif residents != tower["initial_residents"]:
            raise ValueError(f"trial starts with different nozzle residents: {path}")
        for row in sources:
            original = reference[row["id"]]
            if any(row[k] != original[k] for k in ("path", "material", "nozzle", "height_mm", "z_mm")):
                raise ValueError(f"trial differs from the frozen source at event {row['id']}: {path}")
        item["source_event_count"] = len(sources)
        item["source_event_ids_sha256"] = order_fingerprint(sources)
        trials.append(item)
    built_combinations = {(row["order"], row["stage"], row["requested_width_mm"])
                          for row in trials if row["result"] == "built"}
    for row in trials:
        if row["result"] == "failed":
            combination = row["order"], row["stage"], row["requested_width_mm"]
            row["built_attempt_observed_at_same_order_stage_width"] = combination in built_combinations
    return {"captured": trials, "excluded_other_owner_or_revision": excluded}


def write_ledger(gcode, tower, destination):
    ordered = {
        "path": iter(row for row in tower["events"] if "path" in row),
        "transaction": iter(tower["transactions"]),
    }
    headers = {}
    source_ids = hashlib.sha256()
    counts = Counter()
    with gcode.open("rb") as stream, destination.open("w", encoding="utf-8", newline="\n") as ledger:
        for line_number, line in enumerate(stream, 1):
            if line.startswith(HEADER_PREFIXES):
                key, value = line[2:].rstrip(b"\r\n").split(b" = ", 1)
                headers[key.decode("ascii")] = value.decode("utf-8")
            if not line.startswith((b";K3_EXECUTION_PATH ", b";K3_EXECUTION_TRANSACTION ")):
                continue
            tag, *pairs = line.split()
            kind = MARKERS[tag]
            fields = dict(pair.decode("ascii").split("=", 1) for pair in pairs)
            row = next(ordered[kind], None)
            if row is None or row["id"] != int(fields["id"]):
                raise ValueError(f"G-code line {line_number}: {kind} order differs from the snapshot")
            if kind == "transaction":
                if "initialization_3x90" in fields and "initialization" in row:
                    if int(fields["initialization_3x90"]) != row["initialization"]:
                        raise ValueError(f"G-code line {line_number}: initialization differs from the snapshot")
            elif row["source"] != "tower":
                source_ids.update((str(row["id"]) + "\n").encode("ascii"))
            record = {"kind": kind, "gcode_line": line_number, "marker": fields, "diagnostic": row}
            ledger.write(json.dumps(record, ensure_ascii=False, separators=(",", ":"), allow_nan=False) + "\n")
            counts[kind] += 1
    if any(next(rows, None) is not None for rows in ordered.values()):
        raise ValueError("the G-code ends before the snapshot's last marker")
    return headers, dict(counts), source_ids.hexdigest()


def capture(directory, gcode, output_dir):
    verified = verify(directory, gcode)
    tower_path, = directory.glob("tower-*.json")
    tower = read_json(tower_path)
    selection = tower.get("order_selection", {})
    layout = tower["layout"]
    cost, pointer = final_cost(selection)
    events = tower["events"]
    transactions = tower["transactions"]
    trials = trial_evidence(directory, tower)
    matching = [row for row in trials["captured"] if row.get("same_frozen_plan_as_final")]
    structure = {"compact_structure": layout.get("compact_structure")}
    for key in ("allow_shared_primary_slots", "individual_slot_groups"):
        value = matching[0].get(key) if matching else None
        structure[key] = value if all(row.get(key) == value for row in matching) else None
    source_counts = Counter(row["source"] for row in events if "path" in row)
    inputs = {
        "gcode": file_reference(gcode),
        "tower_snapshot": file_reference(tower_path),
        "model_snapshots": [model_reference(p) for p in sorted(directory.glob("model-*.json"))],
    }
    output_dir.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(dir=output_dir) as work:
        stage = Path(work)
        ledger = stage / "ledger.jsonl"
        headers, counts, source_digest = write_ledger(gcode, tower, ledger)
        with ledger.open("rb") as stream:
            ledger_id = identity(stream)
        ledger_name = f"ledger-{ledger_id['sha256']}.jsonl"
        missing = []
        for key in ("automatic_width", "configured_width_mm", "compact_structure"):
            if key not in layout:
                missing.append("/layout/" + key)
        if "order_selection" not in tower:
            missing.append("/order_selection")
        else:
            for key in ("selected", "candidates"):
                if key not in selection:
                    missing.append("/order_selection/" + key)
        summary = {
            "schema_version": 1,
            "inputs": inputs,
            "tower_identity": {key: tower[key] for key in ("schema_version", "kind", "plate_index", "owner_id", "revision")},
            "verification": verified,
            "gcode_header": {key: headers.get(key) for key in HEADER_FIELDS},
            "recorded_order_selection": tower.get("order_selection"),
            "trial_snapshots": trials,
            "final": {
                "order": selection.get("selected"),
                "layout": layout,
                "structure": structure,
                "enabled": tower["enabled"],
                "initial_residents": tower["initial_residents"],
                "coordination_attempts": tower.get("coordination_attempts"),
                "slots": tower["slots"],
                "cost": cost,
                "cost_pointer_in_tower_snapshot": pointer,
                "ledger_totals_mm3": transaction_totals(transactions),
                "path_counts_by_source": dict(source_counts),
                "source_event_ids_sha256": source_digest,
                "events_without_path_marker": [row for row in events if "path" not in row],
            },
            "ledger": {"path": ledger_name, **ledger_id, "records": counts},
            "evidence": {
                "missing_optional_snapshot_fields": missing,
                "null": "No value recorded in this input. Absence of a trial report does not establish its outcome.",
                "source_event_ids_sha256": "Non-tower path event IDs, in G-code order, one decimal integer and LF per ID.",
                "model_path_geometry": "Match event.object_id to model_snapshot.print_object_id; in /records select all "
                "native_path segments matching carrier_patch_id, path_kind and leaf_index for that event's patch.",
                "final_geometry_in_tower_snapshot": ["/slots", "/bands", "/reservations", "/events", "/transactions"],
                "alternative_details": "The selection report is copied verbatim, including nested placement retries when present. "
                "A built trial snapshot records the intermediate paths, ledger and geometry at its record_pointers. "
                "Without that sidecar an alternative's cost cannot recover its path order, transactions or per-band geometry. "
                "A failed trial stores the source schedule and error for its own layout attempt. Other layouts at that width "
                "can succeed. Build success alone is not final selection or G-code verification.",
            },
        }
        manifest = stage / "summary.json"
        with manifest.open("w", encoding="utf-8", newline="\n") as out:
            json.dump(summary, out, indent=2, ensure_ascii=False, allow_nan=False)
            out.write("\n")
        # Publish the complete ledger before switching readers to the new summary.
        ledger.replace(output_dir / ledger_name)
        manifest.replace(output_dir / "summary.json")
    return output_dir / "summary.json"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("diagnostics_directory", type=Path)
    parser.add_argument("gcode", type=Path)
    parser.add_argument("--output-dir", type=Path, required=True)
    args = parser.parse_args()
    try:
        print(capture(args.diagnostics_directory, args.gcode, args.output_dir))
    except (OSError, ValueError, KeyError) as error:
        parser.exit(1, f"Tower baseline capture failed: {error}\n")


if __name__ == "__main__":
    main()
