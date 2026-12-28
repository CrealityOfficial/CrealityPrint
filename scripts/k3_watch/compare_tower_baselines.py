"""Compare two K3 tower measurements from the same 3MF, reporting candidate minus baseline.

Use the project paths from each run's launch record. The G-code and tower diagnostic
hashes in each measurement must still match the files being compared.
"""

import argparse
import json
from pathlib import Path
from zipfile import BadZipFile, ZipFile

from baseline import compare_records, gcode_stream, identity


def file_id(path):
    with path.open("rb") as stream:
        return identity(stream)["sha256"]


def run_values(report_path, project):
    report = json.loads(report_path.read_bytes())
    if report.get("schema_version") != 1 or not report["checks"]["trace_matched"]:
        raise ValueError(f"{report_path}: expected a verified tower measurement")
    inputs = report["inputs"]
    gcode = Path(inputs["gcode"])
    with gcode_stream(gcode) as stream:
        if identity(stream)["sha256"] != inputs["gcode_member_sha256"]:
            raise ValueError(f"{gcode}: exported G-code changed since measurement")
    if file_id(Path(inputs["tower_diagnostic"])) != inputs["tower_diagnostic_sha256"]:
        raise ValueError(f"{report_path}: tower diagnostic changed since measurement")
    header = report["header"]
    with ZipFile(project) as archive:
        settings = json.loads(archive.read("Metadata/project_settings.config"))
    saved_map = [int(value) for value in settings["filament_map"]]
    if saved_map != header["filament_map_1based"]:
        raise ValueError(f"{project}: saved filament mapping differs from the measured G-code")
    tower = report["tower"]
    values = dict(report["summary"])
    values.update(tower_mm3=tower["volume_mm3"], purge_mm3=tower["purge_mm3"],
                  structure_mm3=tower["structure_mm3"], brim_mm3=tower.get("brim_mm3", 0.),
                  device_mm3=report["ledger"]["device_flush_mm3"],
                  credit_mm3=report["ledger"]["credit_mm3"], first_tower_z_mm=tower["first_z_mm"],
                  bed_axis_width_mm=tower["swept_width_depth_mm"][0],
                  bed_axis_depth_mm=tower["swept_width_depth_mm"][1],
                  estimated_seconds=header["estimated_printing_seconds"])
    return {"measurement": str(report_path.resolve()), "measurement_sha256": file_id(report_path),
            "gcode": inputs["gcode"], "gcode_sha256": inputs["gcode_member_sha256"],
            "tower_diagnostic": inputs["tower_diagnostic"], "project": str(project.resolve()),
            "mapping": saved_map, "values": values}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("baseline", type=Path)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--baseline-project", type=Path, required=True)
    parser.add_argument("--candidate-project", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--expect-same-commands", action="store_true",
                        help="fail when any normalized machine command differs")
    args = parser.parse_args()
    try:
        project_hash = file_id(args.baseline_project)
        if file_id(args.candidate_project) != project_hash:
            raise ValueError("the input 3MF files have different SHA-256 hashes")
        base = run_values(args.baseline, args.baseline_project)
        new = run_values(args.candidate, args.candidate_project)
        sources = [args.baseline, args.candidate, args.baseline_project, args.candidate_project]
        for side in (base, new):
            sources.extend((Path(side["gcode"]), Path(side["tower_diagnostic"])))
        if args.output.resolve() in {path.resolve() for path in sources}:
            raise ValueError("output path collides with an input")
        commands = compare_records(Path(base["gcode"]), Path(new["gcode"]), "whole_plate_commands")
        result = {"schema_version": 1, "input_3mf_sha256": project_hash, "baseline": base, "candidate": new,
                  "delta_candidate_minus_baseline": {k: v - base["values"][k] for k, v in new["values"].items()},
                  "whole_plate_commands": commands}
        args.output.parent.mkdir(exist_ok=True, parents=True)
        args.output.write_text(json.dumps(result, ensure_ascii=False, indent=2, allow_nan=False) + "\n", encoding="utf-8")
        if args.expect_same_commands and not commands["identical"]:
            parser.exit(1, f"Machine commands differ; see {args.output}\n")
    except (OSError, ValueError, KeyError, BadZipFile) as error:
        parser.exit(1, f"Tower baseline comparison failed: {error}\n")


if __name__ == "__main__":
    main()
