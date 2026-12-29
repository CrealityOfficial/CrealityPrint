"""Cross-check one K3 plate's diagnostic snapshots against its exported G-code."""

import argparse
import json
import math
from pathlib import Path


BUDGET_FIELDS = {
    "required_mm3": "required_flush_mm3",
    "device_mm3": "device_flush_mm3",
    "tower_total_mm3": "tower_mm3",
    "tower_purge_mm3": "purge_mm3",
    "tower_credit_mm3": "credit_mm3",
}


def indexed(rows, key):
    result = {}
    for row in rows:
        value = row[key]
        if value in result:
            raise ValueError(f"duplicate {key} {value}")
        result[value] = row
    return result


def read_json(path):
    with path.open(encoding="utf-8") as stream:
        return json.load(stream)


def verify_slots(tower, bands):
    layout, slots = tower["layout"], tower["slots"]
    required = {slot["slot"]: layout["minimum_slot_depth_mm"] for slot in slots}
    inner_depths = {slot["slot"]: slot["depth_mm"] - 2 * slot["wall_width_mm"] for slot in slots}
    shell_slot = layout.get("shell_slot") if layout.get("common_shell") else None
    shell_category = layout.get("shell_adhesion_category")
    fixed_shell = layout.get("fixed_shell", False)
    if fixed_shell and (slots or bands) and shell_slot is None:
        raise ValueError("fixed tower has no perimeter")
    if layout.get("common_shell"):
        if type(shell_slot) is not int or shell_slot not in required or (len(slots) < 2 and not fixed_shell):
            raise ValueError("invalid shared tower wall owner")
        if not fixed_shell and shell_category is not None and slots[shell_slot]["adhesion_category"] != shell_category:
            raise ValueError("mixed tower wall owner has an incompatible material")
        shell_width = slots[shell_slot]["wall_width_mm"]
        for i, slot in enumerate(slots):
            # Internal boundaries touch. Only the two end strips reserve a wall on their Y edge.
            end_walls = int(i == 0) + int(i == len(slots) - 1)
            inner_depths[i] = slot["depth_mm"] - end_walls * shell_width
        wall = sorted((b for b in bands.values() if b["kind"] == "outer_wall"),
                      key=lambda b: b["top_mm"])
        inner_depth = slots[-1]["max_y_mm"] - slots[0]["min_y_mm"] - 2 * shell_width
        last_top = 0.
        for band in wall:
            if (band["slot"] != shell_slot or not math.isclose(band["bottom_mm"], last_top, abs_tol=1.e-6)
                    or band["top_mm"] <= last_top
                    or not math.isclose(band["wall_inner_y_end_mm"], inner_depth, abs_tol=1.e-6)):
                raise ValueError(f"band {band['id']}: incomplete or duplicate shared tower wall")
            last_top = band["top_mm"]
        if not wall or not math.isclose(last_top, max(b["top_mm"] for b in bands.values()), abs_tol=1.e-6):
            raise ValueError("shared tower wall does not reach the top of the tower")
    spans = {}
    for band in bands.values():
        slot = band["slot"]
        if shell_category is not None:
            expected = shell_category if fixed_shell and band["kind"] == "outer_wall" else slots[slot]["adhesion_category"]
            if band["adhesion_category"] != expected:
                raise ValueError(f"band {band['id']}: incompatible material for its wall or interior")
            if band["kind"] == "outer_wall" and band["adhesion_category"] != shell_category:
                raise ValueError(f"band {band['id']}: incompatible perimeter material")
            if band["sparse_structure"] and not band.get("auto_sparse_support"):
                span = band.get("qualified_bridge_span_mm", 0.)
                if layout.get("use_purge_as_support", layout.get("route_purge_on_support")):
                    if band["max_unsupported_mm"] > span + 1.e-6:
                        raise ValueError(f"band {band['id']}: unverified bridge span")
                elif band["adhesion_category"] != shell_category:
                    raise ValueError(f"band {band['id']}: unqualified sparse partition")
        offset = band.get("inner_y_begin_mm", 0.)
        extent = offset + band["required_depth_mm"]
        if shell_slot is not None and band["kind"] == "outer_wall" and "demand_id" in band:
            other_depth = slots[-1]["max_y_mm"] - slots[0]["min_y_mm"] - slots[shell_slot]["depth_mm"]
            extent = max(0., band["required_depth_mm"] - other_depth)
        if not math.isclose(extent, band.get("required_slot_depth_mm", extent)):
            raise ValueError(f"band {band['id']}: incorrect slot capacity")
        required[slot] = max(required[slot], extent)
        if "inner_y_end_mm" in band:
            spans.setdefault((slot, band["bottom_mm"], band["top_mm"]), []).append(
                (offset, band["inner_y_end_mm"], band["id"]))
        if "filled_y_end_mm" in band:
            filled, reserved = band["filled_y_end_mm"], band["inner_y_end_mm"]
            if not offset < filled <= reserved + 1.e-6:
                raise ValueError(f"band {band['id']}: fill leaves its reservation")
            if band["bottom_mm"] == 0. and not math.isclose(filled, reserved, abs_tol=1.e-6):
                raise ValueError(f"band {band['id']}: first layer is incomplete")
        if "supporting_bands" in band:
            support = band["supporting_bands"]
            if bool(support) != (band["bottom_mm"] > 1.e-6) or len(set(support)) != len(support):
                raise ValueError(f"band {band['id']}: invalid first layer or duplicate support")
            for lower_id in support:
                lower = bands.get(lower_id)
                if (not lower or lower["slot"] != slot
                        or (shell_category is not None and lower["adhesion_category"] != band["adhesion_category"])
                        or not math.isclose(lower["top_mm"], band["bottom_mm"], abs_tol=1.e-6)):
                    raise ValueError(f"band {band['id']}: missing support at the actual bottom height")
    for (slot, bottom, top), stripes in spans.items():
        cursor = 0.
        for begin, end, band_id in sorted(stripes):
            if abs(begin - cursor) > 1.e-6 or end <= begin:
                raise ValueError(f"band {band_id}: overlap or uncovered slot interior")
            cursor = end
        if abs(cursor - inner_depths[slot]) > 1.e-6:
            raise ValueError(f"slot {slot} at {bottom}..{top}: incomplete interior coverage")
    for slot in tower["slots"]:
        key, peak = slot["slot"], slot["peak_band_id"]
        depth = required[key]
        if (not math.isclose(depth, slot["initial_required_depth_mm"])
                or slot["depth_mm"] + 1.e-6 < depth):
            raise ValueError(f"slot {key}: peak depth differs from the bands")
        if peak:
            band = bands[peak]
            if band["slot"] != key or not math.isclose(depth, band.get("required_slot_depth_mm", band["required_depth_mm"])):
                raise ValueError(f"slot {key}: incorrect peak band {peak}")
        if not peak and not math.isclose(depth, tower["layout"]["minimum_slot_depth_mm"]):
            raise ValueError(f"slot {key}: missing peak band")


def selected_order_cost(tower):
    search = tower.get("order_selection", {})
    baseline = search.get("baseline")
    fallback = "baseline_failure" in search
    name = search.get("selected", "existing")
    if name == "layer_nozzle_order":
        if not search.get("enabled") or fallback or baseline or search.get("candidates"):
            raise ValueError("per-layer nozzle order must be fixed before building the tower")
        return None
    if fallback:
        failure = search["baseline_failure"]
        if ("baseline" in search or search.get("enabled") is not True or tower.get("enabled") is not True
                or name not in ("fewer_visits", "loaded_nozzle") or not isinstance(failure, dict)
                or failure.get("kind") not in ("capacity", "bed_boundary", "obstacle")
                or type(failure.get("code")) is not int or not isinstance(failure.get("reason"), str)
                or not failure["reason"].strip()):
            raise ValueError("a fallback order requires a documented tower layout or capacity failure")
    elif not baseline:
        if name != "existing" or any(row.get("result") == "selected" for row in search.get("candidates", [])):
            raise ValueError("a selected alternative requires a frozen baseline or a documented tower failure")
        return
    if "selected" not in search:
        raise ValueError("the order report is missing its selection")
    candidates = indexed(search["candidates"], "order")
    winners = [key for key, row in candidates.items() if row["result"] == "selected"]
    if winners != ([] if name == "existing" else [name]):
        raise ValueError("the published order disagrees with its candidate table")
    if name == "existing":
        cost = baseline
    else:
        winner = candidates[name]
        if "cost_unavailable" in winner:
            if not fallback or winner["cost_unavailable"] is not True or "cost" in winner:
                raise ValueError("the selected order has inconsistent cost evidence")
            return  # The caller still verifies every exported event and transaction.
        cost = winner.get("cost")
        if not isinstance(cost, dict):
            raise ValueError("the selected order is missing its cost evidence")
    if not fallback and name != "existing" and cost["extra_material_mm3"] + 0.01 >= baseline["extra_material_mm3"]:
        raise ValueError("selected order did not improve the final device and tower cost")
    return cost


def width_cost(shape, key):
    unavailable = key + "_unavailable"
    if isinstance(shape.get(key), dict) and unavailable not in shape:
        return shape[key]
    if key not in shape and shape.get(unavailable) is True:
        return None
    raise ValueError(f"width trial: inconsistent {key} evidence")


def verify_fill_cost(record, prior, recut_bands=0):
    """Check the transition from the selected plan to a fill refinement."""
    final = record.get("final_cost")
    # Earlier contact reports only stored the resulting cost. An earlier
    # selected order can still supply the cost before the contact change.
    before = record.get("before", prior)
    if (not isinstance(final, dict) or (recut_bands and "before" not in record)
            or ("before" in record and not isinstance(before, dict))):
        raise ValueError("missing tower fill cost evidence")
    saved = record["saved_structure_mm3"]
    if not math.isfinite(saved) or saved <= 0.:
        raise ValueError("selected tower fill did not save material")
    for cost in (before, final):
        if cost is not None and not math.isclose(cost["extra_material_mm3"], cost["tower_mm3"] + cost["device_mm3"], abs_tol=1.e-6):
            raise ValueError("inconsistent tower fill material total")
    if before is not None:
        if prior is not None and any(not math.isclose(before[k], prior[k], abs_tol=1.e-6) for k in before):
            raise ValueError("tower fill did not start from the selected cost")
        for key in ("transactions", "tower_visits", "physical_switches", "resident_replacements",
                    "initializations", "tower_depth_mm", "credit_mm3", "purge_mm3", "device_mm3"):
            tolerance = 1.e-6
            if recut_bands and key in ("credit_mm3", "purge_mm3", "device_mm3"):
                tolerance = 1.e-4 * recut_bands
            if not math.isclose(before[key], final[key], abs_tol=tolerance):
                raise ValueError(f"tower fill changed {key}")
        if (not math.isclose(before["tower_mm3"] - final["tower_mm3"], saved, abs_tol=1.e-6)
                or final["extra_material_mm3"] + 0.01 >= before["extra_material_mm3"]
                or final["motion_seconds"] > before["motion_seconds"] + 0.1
                or (recut_bands and final["motion_seconds"] + 0.1 >= before["motion_seconds"])):
            raise ValueError("tower fill does not meet its savings and motion budgets")
    return {**(prior or {}), **final}


def tower_visit_counts(events):
    """Count split tower groups, tower trips and material returns across all paths at each Z."""
    split = entries = returns = 0
    at_tower = False
    top = -math.inf
    previous = active = None
    material_runs = {}
    runs = {}
    for event in events:
        if "path" not in event:
            continue
        if event["z_mm"] > top:
            top = event["z_mm"] + 1.e-9
            previous = active = None
            material_runs.clear()
            runs.clear()
        key = event["material"], event["nozzle"]
        if key != active:
            # A tool returning twice at one height is still one affected group.
            material_runs[key] = material_runs.get(key, 0) + 1
            if material_runs[key] == 2:
                returns += 1
            active = key
        if event["source"] != "tower":
            at_tower = False
            previous = None
            continue
        if not at_tower:
            entries += 1
        at_tower = True
        if key != previous:
            runs[key] = runs.get(key, 0) + 1
            if runs[key] == 2:
                split += 1
        previous = key
    return split, entries, returns


def support_model_visits(events):
    """Count matching support and model by height, filament and physical nozzle."""
    groups = {}
    last = None
    top = -math.inf
    for event in events:
        if event["source"] not in ("model", "support"):
            last = None
            continue
        if event["z_mm"] > top:
            top = event["z_mm"] + 1.e-9
        key = top, event["material"], event["nozzle"]
        visit = key, event["transaction_id"]
        roles, runs = groups.setdefault(key, (set(), 0))
        roles.add(event["source"])
        groups[key] = roles, runs + (visit != last)
        last = visit
    shared = [runs for roles, runs in groups.values() if len(roles) == 2]
    return {"groups": len(shared), "continuous": shared.count(1)}


def verify_order_selection(tower):
    cost = selected_order_cost(tower)
    layout = tower["layout"]
    search = tower.get("order_selection", {})
    shape = search.get("width_selection")
    if shape is not None:
        if not layout.get("automatic_width"):
            raise ValueError("a fixed-width tower cannot have an automatic width trial")
        configured_cost = width_cost(shape, "configured_cost")
        if cost is not None and configured_cost != cost:
            raise ValueError("width trial did not start from the selected order and cost")
        cost = configured_cost
        result = shape["result"]
        if result == "selected":
            if (not math.isclose(layout["width_mm"], shape["candidate_width_mm"], abs_tol=1.e-6)
                    or not shape["candidate_long_edge_mm"] < shape["configured_long_edge_mm"]):
                raise ValueError("selected width did not shorten this tower")
            cost = width_cost(shape, "candidate_cost")
        elif result in ("retained_configured", "retained_long_edge"):
            if not math.isclose(layout["width_mm"], layout["configured_width_mm"], abs_tol=1.e-6):
                raise ValueError("retained tower differs from its configured width")
        else:
            raise ValueError("unknown width selection result")
    cleanup = search.get("steady_flow_cleanup", {})
    if cleanup.get("result") == "selected":
        if cost is not None and cleanup["incumbent_cost"] != cost:
            raise ValueError("steady-flow cleanup does not start from the selected tower")
        cost = cleanup["rebuilt_cost"]
        if cost["purge_mm3"] >= cleanup["incumbent_cost"]["purge_mm3"]:
            raise ValueError("selected steady-flow cleanup did not reduce purge")
    support = search.get("source_aligned_support", {})
    aligned = support.get("result") == "selected"
    if aligned != layout.get("source_aligned_support", False):
        raise ValueError("source support selection differs from the frozen tower")
    walls = search.get("wall_only_changes", {})
    if "selected_cost" in walls:
        if cost is not None and walls["original_cost"] != cost:
            raise ValueError("perimeter selection did not start from the selected tower")
        selected = walls["selected_cost"]
        if "selected_wall_filament" in walls:
            wall = support["original_shell_filament"] if aligned else layout.get("shell_filament")
            if walls["selected_wall_filament"] != wall:
                raise ValueError("perimeter selection disagrees with the frozen shell material")
            for key in ("transactions", "physical_switches", "resident_replacements", "initializations",
                        "purge_mm3", "device_mm3", "extra_material_mm3"):
                if selected[key] > walls["original_cost"][key] + 1.e-4:
                    raise ValueError(f"perimeter selection increased {key}")
        cost = selected
    if aligned:
        prior, chosen = support["original_cost"], support["candidate_cost"]
        if cost is not None and prior != cost:
            raise ValueError("source support did not start from the selected tower")
        if (chosen["physical_switches"] >= prior["physical_switches"]
                or chosen["extra_material_mm3"] + 0.01 >= prior["extra_material_mm3"]
                or chosen["initializations"] != prior["initializations"]
                or chosen["resident_replacements"] or chosen["transactions"] > prior["transactions"]
                or chosen["tower_depth_mm"] > prior["tower_depth_mm"] + 0.001
                or chosen["motion_seconds"] > prior["motion_seconds"] + 0.1
                or any(chosen[k] > prior[k] + 0.01 for k in ("device_mm3", "tower_mm3", "purge_mm3"))):
            raise ValueError("source support exceeded the switch, material, depth or motion budget")
        material = support["support_filament"]
        # Historic single-run reports recorded one pair of bounds directly.
        intervals = support.get("intervals", [support])
        if material != layout["shell_filament"] or not intervals:
            raise ValueError("invalid source support wall owner or missing intervals")
        if "intervals" in support:
            expected = []
            first = last_model = None
            for event in tower["events"]:
                if event["source"] == "tower":
                    continue
                if event["source"] != "model":
                    raise ValueError("source support selected for a non-model event")
                if event["material"] == material:
                    first = first or event
                    last_model = event
                elif first is not None:
                    if first["z_mm"] < last_model["z_mm"]:
                        expected.append({"bottom_mm": first["z_mm"], "top_mm": last_model["z_mm"],
                                         "target_filament": event["material"], "target_event_id": event["id"]})
                    first = None
            if intervals != expected:
                raise ValueError("source support intervals disagree with the model sequence")
        purges = {band["before_event_id"]: band for band in tower["bands"] if band.get("demand_kind") == "primary"}
        last = 0.
        for run in intervals:
            if not last <= run["bottom_mm"] < run["top_mm"]:
                raise ValueError("invalid or overlapping source support intervals")
            last = run["top_mm"]
            if "intervals" in support:
                purge = purges.get(run["target_event_id"])
                if (not purge or purge["material"] != run["target_filament"]
                        or not math.isclose(purge["bottom_mm"], last, abs_tol=1.e-6)):
                    raise ValueError("source support does not meet the next primary purge")
        index = 0
        for band in sorted(tower["bands"], key=lambda b: b["bottom_mm"]):
            while index < len(intervals) and intervals[index]["top_mm"] <= band["bottom_mm"] + 1.e-6:
                index += 1
            if index == len(intervals):
                break
            run = intervals[index]
            if band["top_mm"] > run["bottom_mm"] + 1.e-6:
                if (band["material"] != material or "demand_id" in band or band["bottom_mm"] < run["bottom_mm"] - 1.e-6
                        or band["top_mm"] > run["top_mm"] + 1.e-6):
                    raise ValueError("support interrupted the model run or consumed a purge reservation")
        cost = chosen
    # Grouping and merging replay the same source order in sequence. Only the
    # last accepted counts can be compared directly to the exported events.
    visits = None
    for stage, flag in (("same_layer_support", "same_layer_support"), ("structure_layers", "merge_structure_layers")):
        grouping = search.get(stage, {})
        grouped = grouping.get("result") == "selected"
        if grouped != layout.get(flag, False):
            raise ValueError(f"{stage} selection differs from the frozen tower")
        if not grouping:
            continue
        prior = grouping["original_cost"]
        if cost is not None and prior != cost:
            raise ValueError(f"{stage} did not start from the selected tower")
        start = grouping["split_before"], grouping["entries_before"], grouping.get("returns_before")
        if visits is not None and visits != start:
            raise ValueError("structure merging did not start from the selected visit counts")
        cost, visits = prior, start
        if grouped:
            cost = grouping["candidate_cost"]
            visits = grouping["split_after"], grouping["entries_after"], grouping.get("returns_after")
            returns = visits[2] if visits[2] is not None else start[2] or 0
            before = grouping.get("returns_before", returns)
            fewer_visits = cost["tower_visits"] < prior["tower_visits"] and cost["transactions"] < prior["transactions"]
            if (aligned or grouping["split_after"] > grouping["split_before"] or returns > before
                    or (not fewer_visits and grouping["split_after"] == grouping["split_before"] and returns == before)
                    or grouping["entries_after"] > grouping["entries_before"]
                    or (grouping.get("added_source_purges", 0) and cost["transactions"] >= prior["transactions"])
                    or cost["initializations"] != prior["initializations"]
                    or any(cost[k] > prior[k] for k in ("transactions", "physical_switches", "resident_replacements", "tower_visits"))
                    or cost["purge_mm3"] > prior["purge_mm3"] + 1.e-4
                    or cost["tower_depth_mm"] > prior["tower_depth_mm"] + 0.001
                    or cost["motion_seconds"] > prior["motion_seconds"] + 0.1
                    or any(cost[k] > prior[k] + 0.01 for k in ("device_mm3", "tower_mm3"))):
                raise ValueError(f"{stage} did not reduce tower visits within the original budgets")
            if stage == "structure_layers" and (not fewer_visits or not layout.get("fixed_shell")
                    or grouping["added_source_purges"] != 0
                    or not grouping["bands_before"] > grouping["bands_after"] == len(tower["bands"])
                    or cost["physical_switches"] >= prior["physical_switches"]
                    or cost["purge_mm3"] + 1.e-4 >= prior["purge_mm3"]
                    or cost["extra_material_mm3"] + 0.01 >= prior["extra_material_mm3"]):
                raise ValueError("merged structure did not reduce bands, switches, purge and total material")
    if visits is not None:
        actual = tower_visit_counts(tower["events"])
        if visits[:2] != actual[:2] or (visits[2] is not None and visits[2] != actual[2]):
            raise ValueError("selected visit counts differ from the exported tower")
    grid = search.get("purge_grid", {})
    selected_grid = grid.get("result") == "selected"
    grids = [b for b in tower["bands"] if b.get("structure_reason") == "purge_grid"]
    if selected_grid != layout.get("purge_grid", False) or selected_grid != bool(grids):
        raise ValueError("purge grid differs from the exported layout")
    if selected_grid:
        if (not layout.get("fixed_shell") or not layout.get("common_shell") or not layout.get("use_purge_as_support")
                or layout.get("per_layer_shell") or layout.get("source_aligned_support") or layout.get("framework")
                or layout.get("purge_spacing_ratio") != 1. or layout.get("purge_flow_ratio") != 1.
                or len(grids) != grid["grid_bands"] or any(
                    b["kind"] != "interior" or b["bottom_mm"] <= 0. or not b["sparse_structure"]
                    or not (b.get("auto_sparse_support") or b.get("qualified_bridge_span_mm", 0.) > 0.)
                    or not b["purge_mm3"] + 1.e-8 >= b["required_purge_mm3"] > 0. for b in grids)):
            raise ValueError("invalid grid support or purge budget")
        cost = verify_fill_cost(grid, cost, len(grids))
    sparse = search.get("sparse_structure", {})
    if sparse.get("result") == "planned" or "sparse_bands" in sparse:
        if sparse["sparse_bands"] != sum(band["sparse_structure"] for band in tower["bands"]):
            raise ValueError("planned sparse bands differ from the exported tower")
    if sparse.get("result") == "selected":
        if sparse.get("stage") == "material_contact" or "final_cost" in sparse:
            cost = verify_fill_cost(sparse, cost)
        elif cost is not None:
            # Older sparse routing reports recorded only the material delta.
            saved = sparse["saved_structure_mm3"]
            if not saved > 0.:
                raise ValueError("selected sparse structure did not save tower material")
            cost = dict(cost)
            cost["tower_mm3"] -= saved
            cost["extra_material_mm3"] -= saved
    interior = search.get("interior_width", {})
    fitted = interior.get("result") == "selected"
    if fitted:
        changed = [b for b in tower["bands"] if b["structure_reason"] == "fitted_purge_rows"]
        if not changed or len(changed) != interior["fitted_bands"] or any(
                b["kind"] != "interior" or b["bottom_mm"] <= 0. or b["sparse_structure"]
                or not b["purge_mm3"] > 0. or not b.get("support_profile_id") for b in changed):
            raise ValueError("fitted purge differs from the upper dense bands")
        cost = verify_fill_cost(interior, cost, len(changed))
    route = search.get("tower_travel")
    if route:
        before = route["before"]
        if cost is not None and before != cost:
            raise ValueError("tower routing did not start from the selected paths")
        cost = before
        if route["result"] == "selected":
            cost = route["final_cost"]
            reversed_ids = route["reversed_support_ids"]
            groups, reordered = route["groups"], route["reordered_groups"]
            if (not 0 <= reordered <= groups or groups <= 0 or groups > reordered + len(reversed_ids)
                    or len(set(reversed_ids)) != len(reversed_ids)):
                raise ValueError("invalid tower route changes")
            bands = indexed(tower["bands"], "id")
            protected = set()
            for band in bands.values():
                for lower in band["supporting_bands"]:
                    if bands[lower]["material"] != band["material"]:
                        protected.update((lower, band["id"]))
            pure = {b["id"] for b in bands.values() if b["kind"] == "interior" and not b.get("demand_id")
                    and b["bottom_mm"] > 1.e-4 and b["purge_mm3"] == 0.}
            paths = {k: [] for k in reversed_ids}
            for event in tower["events"]:
                if event.get("band_id") in paths:
                    paths[event["band_id"]].append(event["kind"])
            if (not set(reversed_ids).issubset(pure - protected)
                    or any(kinds != ["support_fill"] for kinds in paths.values())):
                raise ValueError("tower routing reversed a protected band")
            saved = before["travel_mm"] - cost["travel_mm"]
            if (not saved > 0.01 or not math.isclose(saved, route["saved_travel_mm"], abs_tol=1.e-6)
                    or not cost["motion_seconds"] < before["motion_seconds"]
                    or any(not math.isclose(cost[key], value, rel_tol=0., abs_tol=1.e-6)
                           for key, value in before.items() if key not in ("travel_mm", "motion_seconds"))):
                raise ValueError("tower travel did not decrease with unchanged visits, extrusion and purge")
        elif route["result"] != "retained":
            raise ValueError("unknown tower travel selection result")
    if cost is None:
        return
    # Candidate costs and bands precede the final clip. Reconstruct that
    # comparison without changing the actual transaction totals checked below.
    planned = {t["id"]: dict(t) for t in tower["transactions"]}
    seen_source = set()
    for event in tower["events"]:
        removed = event.get("purge_start", {}).get("trimmed_mm3", 0.)
        if event.get("source") != "tower" and "path" in event:
            seen_source.add(event["transaction_id"])
        if not removed:
            continue
        row = planned[event["transaction_id"]]
        row["tower_mm3"] += removed
        row["purge_mm3"] += removed
        if row["same_nozzle_replacement"] and not row["initialization"] and row["id"] not in seen_source:
            row["credit_mm3"] = min(row["required_flush_mm3"], row["purge_before_source_mm3"] + removed)
    tx = planned.values()
    fields = {
        "device_mm3": "device_flush_mm3", "tower_mm3": "tower_mm3",
        "purge_mm3": "purge_mm3", "credit_mm3": "credit_mm3",
        "physical_switches": "cross_nozzle", "resident_replacements": "same_nozzle_replacement",
        "initializations": "initialization",
    }
    purge_tolerance = 1.e-6
    if (fitted or sparse.get("result") == "selected") and layout.get("use_purge_as_support", layout.get("route_purge_on_support")):
        # A rerouted purge ends on rounded XY. The planner bounds the change per
        # visit; the order cost was recorded before routing. Audit each final
        # visit against its own deposited bands before comparing that older total.
        owner = {}
        deposited = {}
        for event in tower["events"]:
            if event["source"] == "tower":
                band, visit = event["band_id"], event["transaction_id"]
                if owner.setdefault(band, visit) != visit:
                    raise ValueError(f"band {band}: purge split across material visits")
        for band in tower["bands"]:
            visit = owner[band["id"]]
            deposited[visit] = deposited.get(visit, 0.) + band["purge_mm3"]
        for row in tx:
            if not math.isclose(row["purge_mm3"], deposited.get(row["id"], 0.), abs_tol=1.e-6):
                raise ValueError(f"visit {row['id']}: purge differs from its deposited bands")
        purge_tolerance = max(purge_tolerance, 1.e-4 * sum(row["purge_mm3"] > 0. for row in tx))
    for key, column in fields.items():
        tolerance = purge_tolerance if key == "purge_mm3" else 1.e-6
        if not math.isclose(cost[key], sum(row[column] for row in tx), abs_tol=tolerance):
            raise ValueError(f"selected order: inconsistent {key}")
    tower_visits = {e["transaction_id"] for e in tower["events"] if e["source"] == "tower"}
    if cost["transactions"] != len(tx) or cost["tower_visits"] != len(tower_visits):
        raise ValueError("selected order: inconsistent material visits")
    if not math.isclose(cost["tower_depth_mm"], tower["layout"]["planned_depth_mm"], abs_tol=1.e-6):
        raise ValueError("selected order: tower depth differs from the final layout")
    if not math.isclose(cost["extra_material_mm3"], cost["device_mm3"] + cost["tower_mm3"], abs_tol=1.e-6):
        raise ValueError("selected order: duplicate or missing purge credit")


def model_path_bands(model):
    records = model["records"]
    regions = indexed((r for r in records if r["kind"] == "region"), "region")
    patches = indexed((r for r in records if r["kind"] in ("wall_patch", "fill_patch")), "patch_id")
    bands = {}
    for patch_id, patch in patches.items():
        region = patch["region"]
        nozzle = patch["nozzle"] if patch["kind"] == "fill_patch" else regions[region]["wall_nozzle"]
        band = patch["band"]
        bands[patch_id] = (region, nozzle["filament_id_0based"], nozzle["physical_nozzle_id_0based"],
                           band["bottom_z_mm"], band["top_z_mm"], band["height_mm"])
    leaves = {}
    for path in records:
        if path["kind"] != "native_path":
            continue
        patch_id = path["carrier_patch_id"]
        leaf = patch_id, path["path_kind"], path["leaf_index"]
        # A loop may contain several width/role segments. One execution event
        # exports the complete leaf, including every segment in that loop.
        leaves[leaf] = (*bands[patch_id], path["height_mm"])
    return leaves


def verify_purge_starts(tower):
    """The first printed straight starts at entry. Only ironing may revisit it."""
    seen = set()
    for event in tower["events"]:
        start = event.get("purge_start")
        if start is None:
            continue
        tx = event["transaction_id"]
        if event["source"] != "tower" or event["kind"] != "purge" or tx in seen:
            raise ValueError(f"event {event['id']}: duplicated or misplaced purge start")
        seen.add(tx)

        def distance(a, b):
            x, y = start[a]
            u, v = start[b]
            return math.hypot(x - u, y - v)

        length = distance("from", "to")
        offset = distance("from", "entry")
        forward = distance("entry", "tip")
        back = distance("tip", "turn")
        if (not 0. < length or not 0. <= offset <= min(5., length / 2.) + 0.00002
                or not 0. <= forward <= 3.00002 or start["turn"] != start["entry"]
                or not 0. <= start["trimmed_mm3"] <= event["total_mm3"] + 0.00002
                or (offset > 0.) != (start["trimmed_mm3"] > 0.)
                or not math.isclose(length, offset + forward + distance("tip", "to"), abs_tol=0.00002)
                or not math.isclose(distance("from", "turn") + back, offset + forward, abs_tol=0.00002)
                or not math.isclose(start["offset_mm"], offset, abs_tol=1.e-6)
                or not math.isclose(start["ironing_mm"], 2. * back, abs_tol=1.e-6)
                or (start["ironing_seconds"] > 0.) != (back > 0.) or start["ironing_mm3"] != 0.):
            raise ValueError(f"event {event['id']}: invalid purge entry or ironing stroke")


def verify_brim(tower, bands, transactions):
    """Check the first-wall suffix separately from the purge prefix and structure."""
    by_band, by_visit, owners, last_path = {}, {}, {}, {}
    for event in tower["events"]:
        if event.get("source") != "tower":
            continue
        band_id = event["band_id"]
        band = bands[band_id]
        tx, index = event["transaction_id"], event["tower_path"]
        previous = last_path.get(band_id)
        last_path[band_id] = (tx, index)
        if event["kind"] != "brim":
            if band_id in by_band:
                raise ValueError(f"band {band_id}: wall follows its brim")
            continue
        key = band["slot"]
        if (band["kind"] != "outer_wall" or abs(band["bottom_mm"]) > 0.0001
                or tx not in transactions or previous != (tx, index - 1)
                or event["material"] != band["material"]
                or event["nozzle"] != band["nozzle"] or not event["total_mm3"] > 0.
                or owners.setdefault(key, (band_id, tx)) != (band_id, tx)):
            raise ValueError(f"band {band_id}: unexpected tower brim owner")
        by_band[band_id] = by_band.get(band_id, 0.) + event["total_mm3"]
        by_visit[tx] = by_visit.get(tx, 0.) + event["total_mm3"]
    for key, band in bands.items():
        if (band.get("brim_width_mm", 0.) > 0.) != (key in by_band):
            raise ValueError(f"band {key}: tower brim width and paths disagree")
    if by_band and tower["layout"].get("brim_width_mm", 0.) == 0.:
        raise ValueError("disabled tower brim has deposited paths")
    for rows, totals, field in ((bands, by_band, "total_mm3"), (transactions, by_visit, "tower_mm3")):
        for key, row in rows.items():
            adhesion = row.get("brim_mm3", 0.)
            if (not math.isclose(adhesion, totals.get(key, 0.), abs_tol=1.e-6)
                    or not math.isclose(row[field], adhesion + row["purge_mm3"] + row["structure_mm3"], abs_tol=1.e-6)):
                raise ValueError(f"{field} {key}: inconsistent tower brim volume")


def verify(directory, gcode, *, include_model_tools=False):
    towers = list(directory.glob("tower-*.json"))
    if len(towers) != 1:
        raise ValueError(f"expected one final tower snapshot in {directory}, found {len(towers)}")
    tower = read_json(towers[0])
    plate_keys = ("plate_index", "owner_id", "revision")
    if tower["schema_version"] != 1 or tower["kind"] != "tower":
        raise ValueError("unsupported tower snapshot")
    events = indexed((row for row in tower["events"] if "path" in row), "id")
    transactions = indexed(tower["transactions"], "id")
    bands = indexed(tower["bands"], "id")
    verify_slots(tower, bands)
    verify_brim(tower, bands, transactions)
    verify_purge_starts(tower)
    verify_order_selection(tower)
    model_leaves = {}
    pending = {}
    instance_tools = {}
    for path in directory.glob("model-*.json"):
        model = read_json(path)
        if any(model[k] != tower[k] for k in plate_keys):
            raise ValueError(f"snapshot from another plan: {path}")
        obj = model["print_object_id"]
        if (obj in model_leaves or model["schema_version"] != 1 or not model["complete"]
                or model["stage"] != "support_contacts"):
            raise ValueError(f"expected one completed snapshot for object {obj}: {path}")
        model_leaves[obj] = model_path_bands(model)
        for instance_index in indexed(model["instances"], "instance_index"):
            key = obj, instance_index
            pending[key] = set(model_leaves[obj])
            if include_model_tools:
                instance_tools[key] = (model["object_name"], set())
        del model

    # The exporter writes its floating-point marker values to six decimal places.
    seen_events, seen_transactions = set(), set()
    expected_order = iter(events)
    residents = list(tower["initial_residents"])
    active = None
    with gcode.open("rb") as stream:
        for number, line in enumerate(stream, 1):
            if not line.startswith((b";K3_EXECUTION_TRANSACTION ", b";K3_EXECUTION_PATH ")):
                continue
            tag, *pairs = line.decode("ascii").split()
            marker = dict(pair.split("=", 1) for pair in pairs)
            key = int(marker["id"])
            if tag == ";K3_EXECUTION_TRANSACTION":
                if key in seen_transactions or key not in transactions:
                    raise ValueError(f"line {number}: unexpected transaction {key}")
                active = key
                seen_transactions.add(key)
                visit = transactions[key]
                nozzle = visit["nozzle"]
                if not 0 <= nozzle < len(residents) or residents[nozzle] != visit["target_resident_before"]:
                    raise ValueError(f"line {number}: inconsistent resident for nozzle {nozzle}")
                residents[nozzle] = visit["target_resident_after"]
                if not math.isclose(float(marker.get("tower_brim_mm3", 0.)), visit.get("brim_mm3", 0.), abs_tol=0.00000051):
                    raise ValueError(f"line {number}: transaction {key} differs in tower_brim_mm3")
                for field, trace_field in BUDGET_FIELDS.items():
                    if not math.isclose(float(marker[field]), transactions[key][trace_field],
                                        rel_tol=0, abs_tol=0.00000051):
                        raise ValueError(f"line {number}: transaction {key} differs in {field}")
                continue
            if key in seen_events or key not in events:
                raise ValueError(f"line {number}: unexpected event {key}")
            if key != next(expected_order, None):
                raise ValueError(f"line {number}: event {key} is out of sequence")
            seen_events.add(key)
            event = events[key]
            if (event["transaction_id"] != active
                    or any(event[f] != int(marker[f]) for f in ("path", "material", "nozzle"))
                    or not math.isclose(event["height_mm"], float(marker["height"]), abs_tol=0.00000051)):
                raise ValueError(f"line {number}: inconsistent path, material, nozzle or height for event {key}")
            start = event.get("purge_start", {})
            for field, expected in (("start_offset_mm", "offset_mm"), ("ironing_mm", "ironing_mm")):
                if not math.isclose(float(marker.get(field, 0.)), start.get(expected, 0.), rel_tol=0., abs_tol=0.00000051):
                    raise ValueError(f"line {number}: wrong {field} for event {key}")
            if event["source"] == "tower" and "tower_band" not in marker:
                raise ValueError(f"line {number}: missing tower band for event {key}")
            if "tower_band" in marker:
                band = int(marker["tower_band"])
                if (band not in bands or event["source"] != "tower" or event["band_id"] != band
                        or (marker.get("tower_kind") == "brim") != (event["kind"] == "brim")
                        or event["tower_path"] != int(marker["tower_path"])):
                    raise ValueError(f"line {number}: wrong tower path for event {key}")
            elif event["source"] == "model" or int(marker["source_patch"]):
                obj, patch = int(marker["object"]), int(marker["source_patch"])
                leaf = (patch, event["path_kind"], event["leaf_index"])
                instance = obj, int(marker["instance"])
                if (event["source"] != "model" or event["object_id"] != obj or event["instance"] != instance[1]
                        or event["patch_id"] != patch or instance not in pending or leaf not in pending[instance]):
                    raise ValueError(f"line {number}: unexpected or repeated model path {instance}/{leaf}")
                pending[instance].remove(leaf)
                region, material, nozzle, bottom, top, height, native_height = model_leaves[obj][leaf]
                if marker.get("cross_section") == "round_bridge":
                    height = native_height
                if ((event["region"], event["material"], event["nozzle"]) != (region, material, nozzle)
                        or int(marker["region"]) != region
                        or not all(math.isclose(actual, expected, rel_tol=0., abs_tol=0.00000051)
                                   for actual, expected in ((float(marker["bottom"]), bottom),
                                                            (float(marker["top"]), top), (event["z_mm"], top),
                                                            (float(marker["height"]), height)))):
                    raise ValueError(f"line {number}: model path {instance}/{leaf} differs from its source band or nozzle")
                if include_model_tools:
                    instance_tools[instance][1].add((material, nozzle))
            elif event["source"] in ("support", "adhesion"):
                if int(marker[event["source"] + "_task"]) != event["task_id"]:
                    raise ValueError(f"line {number}: incorrect source task for event {key}")
    for instance, leaves in pending.items():
        if leaves:
            raise ValueError(f"model instance {instance} is missing {len(leaves)} native paths, including {min(leaves)}")
    if not seen_events or seen_events != events.keys() or seen_transactions != transactions.keys():
        raise ValueError("the exported events or transactions do not cover the complete snapshot")
    result = {"objects": len(model_leaves), "events": len(events), "transactions": len(transactions),
              "slots": len(tower["slots"]), "bands": len(bands),
              "planned_depth_mm": tower["layout"]["planned_depth_mm"],
              "support_model_visits": support_model_visits(events.values()),
              "tower_mm3": sum(row["tower_mm3"] for row in transactions.values())}
    if include_model_tools:
        if not instance_tools or any(not tools for _, tools in instance_tools.values()):
            raise ValueError("expected model extrusion on every instance")
        result["model_tools"] = sorted((name, sorted(tools)) for name, tools in instance_tools.values())
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path, help="diagnostics from one fresh, single-plate run")
    parser.add_argument("gcode", type=Path, help="standalone G-code from the same run")
    args = parser.parse_args()
    try:
        print(json.dumps(verify(args.directory, args.gcode), indent=2))
    except (KeyError, ValueError, OSError) as error:
        parser.exit(1, f"Trace verification failed: {error}\n")


if __name__ == "__main__":
    main()
