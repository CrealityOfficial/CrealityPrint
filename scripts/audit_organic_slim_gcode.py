"""Independently audit saved Organic/Slim fixture G-code; never reslice/build.

Fixture scope: millimetres, Klipper extrusion-mode semantics, diameter 1.75 mm,
explicit declared-tool T commands. Parse executed motion separately from receipt
comments, preserve G92 retraction debt, then reconcile every event ledger.
"""
from pathlib import Path
import argparse
import hashlib
import json
import math
import re

FIELDS = re.compile(r"(\w+)=([^\s]+)")
PARAMETERS = re.compile(r"([XYZESFIJK])\s*([-+]?(?:\d*\.\d+|\d+\.?\d*)(?:[eE][-+]?\d+)?)")
EVENT_FIELDS = ("z_key", "old", "new", "occurrence")
VOLUMES = ("required_mm3", "floor_mm3", "credit_mm3", "actual_external_mm3", "actual_internal_mm3")
TOLERANCE = 0.0001
AREA = math.pi * 1.75 ** 2 / 4.
SAFE_OTHER = {"G17", "G4", "M104", "M106", "M140", "M400", "M73", "SET_VELOCITY_LIMIT", "SET_PRESSURE_ADVANCE"}


def require(condition, message):
    if not condition:
        raise ValueError(message)


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def scan(path, expected_q, *, literal_text=None):
    text = path.read_text(encoding="utf-8-sig") if literal_text is None else literal_text
    require(re.search(r"^; gcode_flavor = klipper\s*$", text, re.M), f"{path}: not explicit Klipper fixture")
    diameters = re.search(r"^; filament_diameter = ([^\r\n]+)$", text, re.M)
    require(diameters is not None, f"{path}: missing filament diameters")
    diameters = [float(value) for value in diameters.group(1).split(",")]
    require(len(diameters) >= 2 and all(math.isfinite(value) and abs(value - 1.75) < 1e-10
                                      for value in diameters), f"{path}: unsupported diameter")
    bed_bounds = None
    bed = re.search(r"^; bed_shape = ([^\r\n]+)$", text, re.M)
    if bed is not None:
        points = [tuple(map(float, point.strip().split("x"))) for point in bed.group(1).split(",")]
        if len(points) == 4 and all(len(point) == 2 and all(math.isfinite(v) for v in point) for point in points):
            xs, ys = sorted({p[0] for p in points}), sorted({p[1] for p in points})
            if len(xs) == len(ys) == 2 and set(points) == {(x, y) for x in xs for y in ys}:
                bed_bounds = (xs[0], xs[1], ys[0], ys[1])
    xyz = {axis: 0. for axis in "XYZ"}
    known_xy = set()
    bed_exit_endpoints = bed_return_endpoints = 0
    visible_bed_exits = visible_bed_returns = 0
    e_position, debt = 0., 0.
    relative_e = relative_xyz = False
    tool = None
    pending = None
    external = internal = template_scope = False
    events, event_keys = [], set()
    real_t_count, target_t_count, station_entries = 0, 0, 0
    receiver_starts, external_blocks, g92_count, retract_commands = 0, 0, 0, 0
    member_keys = set()
    for line_number, line in enumerate(text.splitlines(), 1):
        label = f"{path.name}:{line_number}"
        if line.startswith("; FLUSH_RECEIVER_EXECUTION "):
            require(not template_scope and pending is None and not external and not internal,
                    label + ": nested execution template")
            template_scope = True
        if line.startswith("; FLUSH_START"):
            require(not external and not internal, label + ": nested FLUSH block")
            external = True
            if pending is not None:
                pending["external_flush_blocks"] += 1
                external_blocks += 1
        elif line.startswith("; FLUSH_END"):
            require(external, label + ": FLUSH_END without start")
            external = False
        elif line.startswith("; FLUSH_RECEIVER_START "):
            require(not internal and not external and pending is not None, label + ": receiver outside real T window")
            internal = True
            pending["member_start_e_mm"] = pending["internal_e_mm"]
            receiver_starts += 1
        elif line.startswith("; FLUSH_RECEIVER_END"):
            require(internal, label + ": unbalanced receiver end")
            internal = False
        elif line.startswith(("; TREE_PROGRAM_MEMBER_COMPLETE ", "; ORGANIC_SUPPORT_PROGRAM_MEMBER_COMPLETE ",
                              "; ORDINARY_SUPPORT_PROGRAM_MEMBER_COMPLETE ")):
            f = dict(FIELDS.findall(line))
            require(internal and pending is not None and int(f["tool"]) == tool == pending["new"],
                    label + ": member not on incoming real tool")
            physical = tuple(int(f[k]) for k in ("object", "instance", "layer", "root", "gen"))
            require(physical not in member_keys, label + ": duplicate claimed physical member")
            member_keys.add(physical)
            require(f.get("density_added", "0") == "0", label + ": retired supplemental support member")
            if "credit_mm3" in f or "motion_mm3" in f:
                require("credit_mm3" in f and "motion_mm3" in f, label + ": incomplete member motion receipt")
                member_credit, reported_motion = float(f["credit_mm3"]), float(f["motion_mm3"])
                member_motion = (pending["internal_e_mm"] - pending["member_start_e_mm"]) * AREA
                require(math.isfinite(member_credit) and member_credit >= 0. and
                        math.isfinite(reported_motion) and reported_motion >= 0. and
                        member_credit <= reported_motion + TOLERANCE and
                        abs(member_motion - reported_motion) <= TOLERANCE,
                        label + ": member credit/motion differs from executed E")
                if line.startswith("; TREE_PROGRAM_MEMBER_COMPLETE "):
                    pending["native_tree_member_credit_mm3"] = pending.get("native_tree_member_credit_mm3", 0.) + member_credit
            pending["member_start_e_mm"] = pending["internal_e_mm"]
        elif line.startswith("; FLUSH_RECEIVER_EVENT "):
            require(pending is not None and template_scope and not external and not internal, label + ": receipt outside completed real window")
            f = dict(FIELDS.findall(line))
            key = tuple(int(f[k]) for k in EVENT_FIELDS)
            require(key not in event_keys, label + ": duplicate event key")
            event_keys.add(key)
            require((pending["old"], pending["new"]) == key[1:3] and tool == key[2],
                    label + ": real T order does not match receipt")
            values = {k: float(f[k]) for k in VOLUMES}
            require(all(math.isfinite(v) and v >= 0. for v in values.values()), label + ": invalid volume")
            q, floor, credit = (values[k] for k in ("required_mm3", "floor_mm3", "credit_mm3"))
            require(abs(q - expected_q) <= 1e-10, label + ": Q differs from production configuration")
            require(floor <= q + 1e-5 and credit <= q - floor + TOLERANCE, label + ": credit exceeds Q/floor")
            retired_credit = float(f.get("added_tree_credit_mm3", "0"))
            require(math.isfinite(retired_credit) and retired_credit == 0., label + ": retired supplemental support credit")
            categories = ("native_tree_credit_mm3", "model_credit_mm3", "other_support_credit_mm3")
            if any(key in f for key in categories):
                require(all(key in f for key in categories), label + ": incomplete credit decomposition")
                breakdown = {key: float(f[key]) for key in categories}
                require(all(math.isfinite(value) and value >= 0. for value in breakdown.values()),
                        label + ": invalid credit category")
                require(abs(sum(breakdown.values()) - credit) <= TOLERANCE,
                        label + ": resource credits do not sum to the single event ledger")
                require(breakdown["native_tree_credit_mm3"] + TOLERANCE >= pending.get("native_tree_member_credit_mm3", 0.),
                        label + ": native tree member credit relabelled as another resource")
                pending["credit_by_source"] = breakdown
            actual_external = pending["external_e_mm"] * AREA
            actual_internal = pending["internal_e_mm"] * AREA
            err = max(abs(actual_external - values["actual_external_mm3"]),
                      abs(actual_internal - values["actual_internal_mm3"]))
            require(err <= TOLERANCE, label + f": executed E differs from receipt by {err}")
            require(actual_internal + TOLERANCE >= credit, label + ": credit exceeds executed internal E")
            require(actual_external + credit + TOLERANCE >= q, label + ": executed E does not cover Q")
            # Native-only references have no density target coverage receipt.
            # Keep E/Q checks mandatory and make no complete-target claim.
            if "executed_target_covered" not in f:
                require(f.get("density_target") == "0", label + ": missing target coverage receipt")
                executed_full = 0
            else:
                executed_full = int(f["executed_target_covered"])
            require(executed_full in (0, 1), label + ": non-boolean full-event flag")
            if executed_full:
                require(credit + TOLERANCE >= q - floor, label + ": false complete credit")
                if floor == 0.:
                    require(actual_external <= TOLERANCE and pending["external_flush_blocks"] == 0,
                            label + ": full event still externally flushes")
            pending.update(key=key, receipt_line=line_number, receipt=values, full=executed_full,
                           integrated_external_mm3=actual_external, integrated_internal_mm3=actual_internal,
                           receipt_E_error_mm3=err)
            events.append(pending)
            pending = None
            template_scope = False
        code = line.split(";", 1)[0].strip()
        if not code:
            continue
        if re.fullmatch(r"T\d+", code):
            incoming = int(code[1:])
            require(0 <= incoming < len(diameters), label + ": foreign real T command")
            require(pending is None and not external and not internal, label + ": T interrupts an active event")
            real_t_count += 1
            if tool is not None:
                require(incoming != tool, label + ": duplicate real tool loading")
                pending = dict(old=tool, new=incoming, tool_line=line_number, external_e_mm=0.,
                               internal_e_mm=0., external_flush_blocks=0)
                target_t_count += 1
            tool = incoming
            # The fixture's explicit complete incoming loading ABI starts a new
            # physical filament. G92 by itself never clears recovery debt.
            debt = 0.
            continue
        command = code.split()[0]
        params = {k: float(v) for k, v in PARAMETERS.findall(code[len(command):])}
        require(all(math.isfinite(v) for v in params.values()), label + ": non-finite motion")
        if command == "M82":
            relative_e = False
        elif command == "M83":
            relative_e = True
        elif command == "G90":
            relative_xyz = False  # Klipper: does not change the E mode.
        elif command == "G91":
            relative_xyz = True
        elif command == "G92":
            g92_count += 1
            if "E" in params:
                e_position = params["E"]
            for axis in "XYZ":
                if axis in params:
                    xyz[axis] = params[axis]
            if "X" in params or "Y" in params:
                bed_bounds = None  # Logical XY resets need a separate machine-coordinate proof.
        elif command == "G21":
            pass
        elif command == "M221":
            require(params.get("S") == 100., label + ": unsupported firmware flow scaling")
        elif command in ("G0", "G1", "G2", "G3"):
            before = dict(xyz)
            for axis in "XYZ":
                if axis in params:
                    xyz[axis] = xyz[axis] + params[axis] if relative_xyz else params[axis]
            if bed_bounds is not None and len(known_xy) == 2:
                x0, x1, y0, y1 = bed_bounds
                was_inside = x0 <= before["X"] <= x1 and y0 <= before["Y"] <= y1
                is_inside = x0 <= xyz["X"] <= x1 and y0 <= xyz["Y"] <= y1
                visible_bed_exits += int(was_inside and not is_inside)
                visible_bed_returns += int(not was_inside and is_inside)
                if template_scope:
                    bed_exit_endpoints += int(was_inside and not is_inside)
                    bed_return_endpoints += int(not was_inside and is_inside)
            if not relative_xyz:
                known_xy.update(axis for axis in "XY" if axis in params)
            xy_motion = any(abs(xyz[a] - before[a]) > 1e-10 for a in "XY")
            if command in ("G2", "G3"):
                # G17 and relative I/J centres: full circles may end where
                # they started while still depositing along real XY motion.
                xy_motion = xy_motion or abs(params.get("I", 0.)) > 1e-10 or abs(params.get("J", 0.)) > 1e-10
            if template_scope and "X" in params and abs(xyz["X"] - 277.) < 1e-6 and abs(before["X"] - 277.) > 1e-6:
                station_entries += 1
            if "E" in params:
                delta = params["E"] if relative_e else params["E"] - e_position
                e_position = e_position + params["E"] if relative_e else params["E"]
                if delta < 0.:
                    retract_commands += 1
                    debt -= delta
                elif delta > 0.:
                    recovered = min(debt, delta)
                    debt -= recovered
                    physical = delta - recovered
                    if pending is not None:
                        if external:
                            pending["external_e_mm"] += physical
                        if internal and xy_motion:
                            pending["internal_e_mm"] += physical
        elif command == "START_PRINT":
            # Stock startup is outside the explicit-T loading/event ABI. Its
            # hidden motion is not claimed as flushing or physical station work.
            require(tool is None and not events and pending is None and not template_scope,
                    label + ": startup macro inside an audited tool window")
        elif command == "END_PRINT":
            require(events and pending is None and not template_scope and not internal and not external,
                    label + ": end macro interrupts an audited event")
            trailing = [l.split(";", 1)[0].strip() for l in text.splitlines()[line_number:]]
            require(all(not l or re.fullmatch(r"M73(?:\s+[PR]\d+(?:\.\d+)?)+", l) for l in trailing),
                    label + ": executable work after end macro")
        else:
            require(command in SAFE_OTHER, label + ": unsupported command could alter audit semantics: " + command)
    require(not external and not internal and not template_scope and pending is None,
            f"{path}: unfinished block or transition")
    require(len(events) == target_t_count and events, f"{path}: missing real events")
    return dict(path=str(path.resolve()), sha256=sha(path) if literal_text is None else hashlib.sha256(text.encode("utf-8")).hexdigest(), events=len(events), real_T_commands=real_t_count,
                target_T_commands=target_t_count, foreign_T_commands=0, initial_T_excluded=1,
                max_receipt_E_error_mm3=max(e["receipt_E_error_mm3"] for e in events),
                integrated_external_mm3=sum(e["integrated_external_mm3"] for e in events),
                integrated_internal_mm3=sum(e["integrated_internal_mm3"] for e in events),
                receipt_external_mm3=sum(e["receipt"]["actual_external_mm3"] for e in events),
                receipt_credit_mm3=sum(e["receipt"]["credit_mm3"] for e in events),
                complete_internal_events=sum(e["full"] for e in events), station_entries=station_entries,
                station_entry_definition="Explicit X277 arrivals; not physical round trips or hidden firmware motion",
                template_bed_exit_endpoints=bed_exit_endpoints if bed_bounds is not None else None,
                template_bed_return_endpoints=bed_return_endpoints if bed_bounds is not None else None,
                visible_bed_exit_endpoints=visible_bed_exits if bed_bounds is not None else None,
                visible_bed_return_endpoints=visible_bed_returns if bed_bounds is not None else None,
                bed_crossing_scope="Visible template XY endpoint crossings of a declared rectangular bed; arcs and hidden macro motion are not reconstructed",
                external_flush_blocks=external_blocks, receiver_blocks=receiver_starts,
                claimed_complete_members_unique=len(member_keys), G92_commands=g92_count,
                retraction_commands=retract_commands, all_E_T_Q_assertions_passed=True), events


def self_test():
    # Independent literal oracle: external 2 mm of deposited filament and
    # internal 4 mm. The first 2 mm of positive E recover external debt;
    # the next internal 1 mm recovers debt across G92. G90 preserves M83.
    q, external, internal = 6. * AREA, 2. * AREA, 4. * AREA
    receipt = (f"; FLUSH_RECEIVER_EVENT z_key=40000 old=0 new=1 occurrence=0 required_mm3={q:.17g} "
               f"floor_mm3=0 credit_mm3={internal:.17g} actual_external_mm3={external:.17g} "
               f"actual_internal_mm3={internal:.17g} executed_target_covered=0")
    literal = "\n".join(("; gcode_flavor = klipper", "; filament_diameter = 1.75,1.75",
        "G21", "G90", "M83", "T0", "G92 E0",
        "; FLUSH_RECEIVER_EXECUTION route=full_template_partial old=0 new=1 occurrence=0 state_audit=strict",
        "T1", "M83", "; FLUSH_START", "G1 E-2", "G92 E100", "M82", "G1 E101", "G1 E104",
        "; FLUSH_END", "G91", "; FLUSH_RECEIVER_START SUPPORT_BODY", "M83", "G1 X1 E-1", "G92 E20",
        "G90", "G1 X2 E2", "M82", "G1 X3 E25", "; FLUSH_RECEIVER_END", receipt, ""))
    facts, events = scan(Path("literal-oracle.gcode"), q, literal_text=literal)
    require(abs(facts["integrated_external_mm3"] - external) < 1e-12 and
            abs(facts["integrated_internal_mm3"] - internal) < 1e-12 and
            facts["events"] == facts["target_T_commands"] == 1 and facts["G92_commands"] == 3 and
            facts["retraction_commands"] == 2, "Literal E/G92/M82/M83 oracle failed")
    cases = [dict(name="literal_known_E_G92_debt_M82_M83_Klipper_G90", status="passed",
                  expected_external_filament_mm=2, expected_internal_filament_mm=4,
                  observed_external_mm3=facts["integrated_external_mm3"], observed_internal_mm3=facts["integrated_internal_mm3"])]
    # Organic completions use the same physical root namespace as TREE.
    # Group program/member IDs cannot make a second use of one root legal.
    organic_member = ("; ORGANIC_SUPPORT_PROGRAM_MEMBER_COMPLETE object=0 instance=0 layer=1 "
                      "program=7 member=0 root=9 gen=1 tool=1 source=organic_base_cohort")
    organic_literal = literal.replace("G1 X3 E25\n", "G1 X3 E25\n" + organic_member + "\n")
    organic_facts, _ = scan(Path("organic-member-literal.gcode"), q, literal_text=organic_literal)
    require(organic_facts["claimed_complete_members_unique"] == 1,
            "Valid Organic completion was not counted")
    cases.append(dict(name="organic_single_incoming_member", status="passed", expected_unique_members=1))
    # A distinct physical root in a later real incoming-tool window remains legal.
    second_member = organic_member.replace("program=7", "program=8").replace("root=9", "root=10").replace("tool=1", "tool=0")
    second_event = organic_literal[organic_literal.index("; FLUSH_RECEIVER_EXECUTION "):].replace(
        "old=0 new=1 occurrence=0", "old=1 new=0 occurrence=1").replace("\nT1\n", "\nT0\n").replace(organic_member, second_member)
    distinct_facts, _ = scan(Path("organic-distinct-members.gcode"), q,
                            literal_text=organic_literal + second_event)
    require(distinct_facts["claimed_complete_members_unique"] == 2 and distinct_facts["events"] == 2,
            "Distinct Organic roots in separate event windows were rejected")
    cases.append(dict(name="organic_distinct_roots_across_events", status="passed", expected_unique_members=2))
    mutants = {
        "organic_duplicate_same_event": organic_literal.replace(organic_member, organic_member + "\n" + organic_member),
        "organic_duplicate_across_events": organic_literal + second_event.replace("root=10", "root=9"),
        "organic_tree_physical_alias": organic_literal.replace(organic_member, organic_member + "\n" +
            organic_member.replace("ORGANIC_SUPPORT_PROGRAM_MEMBER_COMPLETE", "TREE_PROGRAM_MEMBER_COMPLETE")),
        "organic_wrong_incoming_tool": organic_literal.replace(organic_member, organic_member.replace("tool=1", "tool=0")),
        "organic_completion_outside_window": literal + organic_member + "\n",
        "missing_real_T": literal.replace("\nT1\n", "\n"),
        "wrong_foreign_real_T": literal.replace("\nT1\n", "\nT2\n"),
        "wrong_same_tool_T": literal.replace("\nT1\n", "\nT0\n"),
        "damaged_external_E": literal.replace("G1 E104", "G1 E105"),
        "damaged_internal_E": literal.replace("G1 X3 E25", "G1 X3 E26"),
        "duplicate_event": literal + receipt + "\n",
        "unclosed_receiver": literal.replace("; FLUSH_RECEIVER_END\n", ""),
        "unclosed_external_flush": literal.replace("; FLUSH_END\n", ""),
        "missing_execution_marker": literal.replace("; FLUSH_RECEIVER_EXECUTION route=full_template_partial old=0 new=1 occurrence=0 state_audit=strict\n", ""),
        "receipt_wrong_incoming_tool": literal.replace("z_key=40000 old=0 new=1", "z_key=40000 old=1 new=0"),
        "wrong_Q": literal.replace(f"required_mm3={q:.17g}", f"required_mm3={q+1:.17g}"),
        "unsupported_E_flow_scaling": literal.replace("G21", "G21\nM221 S50"),
    }
    for name, text in mutants.items():
        try:
            scan(Path(name + ".gcode"), q, literal_text=text)
        except (ValueError, KeyError) as exc:
            cases.append(dict(name=name, status="passed", expected="reject", rejection=str(exc)))
        else:
            raise ValueError("Mutated literal unexpectedly passed: " + name)
    return dict(schema="organic_slim_gcode_auditor_literal_selftest_v1", status="passed",
                source="Independent hand-written modal G-code and known filament lengths; no slicer or production auditor oracle",
                auditor=dict(path=str(Path(__file__).resolve()),sha256=sha(Path(__file__))), cases=cases)


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output",type=Path)
    parser.add_argument("--self-test",action="store_true")
    parser.add_argument("--gcode",type=Path,help="Audit one supplied file with the same modal E/T/Q scanner")
    parser.add_argument("--expected-q",type=float,help="Required uniform event demand in mm3 for --gcode")
    args=parser.parse_args()
    if args.self_test:
        destination=args.output or Path.cwd()/"gcode-auditor-selftest.json"
        report=self_test()
        destination.write_text(json.dumps(report,indent=2)+"\n",encoding="utf-8")
        print(json.dumps(dict(status=report["status"],output=str(destination),literal_cases=len(report["cases"])),indent=2))
        return
    if args.gcode is not None:
        if args.expected_q is None or not math.isfinite(args.expected_q) or args.expected_q < 0.:
            parser.error("--gcode requires finite nonnegative --expected-q")
        destination = args.output or args.gcode.with_suffix(".audit.json")
        try:
            facts, events = scan(args.gcode.resolve(), args.expected_q)
        except (ValueError, KeyError, OSError) as exc:
            report = dict(schema="tree_first_single_gcode_audit_v1", status="failed", error=str(exc),
                          physical_print_verified=False, input=str(args.gcode.resolve()))
            destination.write_text(json.dumps(report,indent=2)+"\n",encoding="utf-8")
            raise SystemExit(str(exc))
        report = dict(schema="tree_first_single_gcode_audit_v1", status="passed",
                      physical_print_verified=False, facts=facts, events=events,
                      scope="Existing explicit-T Klipper modal E/Q scanner, uniform 1.75mm filaments; not firmware or printed quality")
        destination.write_text(json.dumps(report,indent=2)+"\n",encoding="utf-8")
        print(json.dumps(dict(status="passed",output=str(destination),**facts),indent=2))
        return
    parser.error("--gcode is required unless --self-test is used")


if __name__=="__main__":
    main()
