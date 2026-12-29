#!/usr/bin/env python3
"""Run a manifest case, sample its process, and write resource/stage tables."""

from __future__ import annotations

import argparse
import csv
import html
import math
import os
from pathlib import Path
import re
import statistics
import subprocess
import sys
import time
import uuid

sys.dont_write_bytecode = True
import common
from resource_windows import Sampler

METRICS = ("cpu_pct", "working_set_mib", "private_mib", "gpu_pct")
CLOCK = "windows_qpc_seconds"


def stages(path, meta):
    """Structured anchor contract, supplied later by the PerformanceScope adapter."""
    if not path.is_file():
        return []
    data = common.read_json(path)
    if (not isinstance(data, dict) or data.get("schema") != 1 or data.get("clock") != CLOCK or
            data.get("run_id") != meta["run_id"] or data.get("pid") != meta["pid"]):
        raise ValueError("Anchor schema, clock, run_id or PID mismatch")
    if not isinstance(data.get("stages"), list):
        raise ValueError("anchors.stages must be an array")
    found = []
    for item in data["stages"]:
        if not isinstance(item, dict):
            raise ValueError("Each stage must be an object")
        start, end = float(item["start"]), float(item["end"])
        if (not isinstance(item.get("stage"), str) or not item["stage"] or
                not math.isfinite(start) or not math.isfinite(end) or
                not meta["start_clock"] <= start <= end <= meta["end_clock"]):
            raise ValueError("Invalid anchor name or interval outside this run")
        found.append(dict(item, start=start, end=end, elapsed_ms=(end - start) * 1000))
    return found


def summarize(case, phase, samples, run_start, run_end):
    start, end = phase["start"], phase["end"]
    valid_window = (start is not None and end is not None and
                    run_start <= start <= end <= run_end)
    selected = sorted((s for s in samples if start <= s["time"] <= end),
                      key=lambda s: s['time']) if valid_window else []
    row = {"case": case, "stage": phase["stage"], "elapsed_ms": phase["elapsed_ms"],
           "progress": phase.get("progress", ""), "scope": phase.get("scope", ""),
           "samples": len(selected), "alignment": CLOCK if valid_window else "unavailable"}
    for metric in METRICS:
        # Interval counters straddling a stage boundary cannot be attributed to it.
        if metric in ("cpu_pct", "gpu_pct"):
            prefix = metric.split("_")[0]
            usable = [s for s in samples if valid_window and s[metric] is not None and
                      s[prefix + "_start"] is not None and s[prefix + "_end"] is not None and
                      start <= s[prefix + "_start"] < s[prefix + "_end"] <= end]
        else:
            usable = selected
        valid = [s for s in usable if s[metric] is not None and math.isfinite(s[metric]) and s[metric] >= 0]
        values = [s[metric] for s in valid]
        row[metric + "_n"] = len(values)
        for suffix, fn in (("min", min), ("max", max)):
            row[metric + "_" + suffix] = fn(values) if values else None
        if metric in ('cpu_pct', 'gpu_pct'):
            weighted = [(s[metric], s[prefix + '_end'] - s[prefix + '_start']) for s in valid]
        else:
            # Hold each observation until the next observation or window end.
            # Invalid observations break coverage; do not bridge missing data.
            weighted = [(s[metric], (selected[i+1]['time'] if i+1 < len(selected) else end) - s['time'])
                        for i, s in enumerate(selected)
                        if s[metric] is not None and math.isfinite(s[metric]) and s[metric] >= 0]
        weight = sum(w for _, w in weighted)
        row[metric + '_weight_seconds'] = weight
        row[metric + '_mean'] = sum(v*w for v, w in weighted)/weight if weight > 0 else None
    return row


def csv_file(path, rows):
    if not rows:
        return
    with path.open("w", encoding="utf-8-sig", newline="") as output:
        writer = csv.DictWriter(output, fieldnames=list(rows[0]))
        writer.writeheader()
        writer.writerows(rows)


def reports(root, rows, metadata):
    csv_file(root / "summary.csv", rows)
    common.write_json(root / "report.json", {"runs": metadata, "summary": rows})
    def cell(value):
        return "不可用" if value is None else f"{value:.3f}" if isinstance(value, float) else str(value)
    headings = ("案例", "阶段", "进度", "对象/盘", "耗时(ms)", "样本数", "时间对齐",
                "CPU %(最小/最大/平均)", "工作集 MiB(最小/最大/平均)",
                "私有提交 MiB(最小/最大/平均)", "GPU %(最小/最大/平均)")
    body = []
    for row in rows:
        values = [row[k] for k in ("case", "stage", "progress", "scope", "elapsed_ms", "samples", "alignment")]
        values += [" / ".join(cell(row[m + "_" + s]) for s in ("min", "max", "mean"))
                   + f" (n={row[m + '_n']})" for m in METRICS]
        body.append("<tr>" + "".join("<td>" + html.escape(cell(v)) + "</td>" for v in values) + "</tr>")
    status = "；".join(f"{m['case']}: {m['status']}，阶段锚点 {m.get('anchor_status', 'pending')}" for m in metadata)
    (root / "report.html").write_text(
        '<!doctype html><meta charset="utf-8"><title>切片资源统计</title>'
        '<style>body{font:14px sans-serif;padding:24px}table{border-collapse:collapse}'
        'td,th{padding:8px;border:1px solid #ccc}th{background:#eef3f8}</style>'
        '<h1>切片资源统计</h1><p>' + html.escape(status) + '</p>'
        '<p>仅统计被启动的切片进程。CPU按整机逻辑核心归一化；GPU取该进程最忙引擎。'
        '均值为有效样本算术平均；极值为采样极值。阶段可能重叠，不能相加。'
        '无有效样本或无GPU计数器均标为不可用。未接锚点时只展示全程资源。进程全程包括加载及退出。</p>'
        '<table><thead><tr>' + ''.join('<th>' + h + '</th>' for h in headings) +
        '</tr></thead><tbody>' + ''.join(body) + '</tbody></table>', encoding="utf-8")


def run(args, case, root):
    folder = root / case["name"]
    folder.mkdir()
    output = folder / "artifacts"
    output.mkdir()
    model = common.resolve_from(args.manifest.parent, case["input"])
    command = [str(args.slicer), "--cli",
               "--slice", str(case.get("plate", 0)), "--outputdir", str(output), "--need-gcode-file"]
    command.extend(str(a) for a in case.get("args", []))
    command.append(str(model))
    meta = {"schema": 1, "clock": CLOCK, "run_id": str(uuid.uuid4()),
            "case": case["name"], "model": str(model), "command": command,
            "conditions": common.input_conditions(case, model), "status": "starting",
            "sample_interval_ms": args.interval_ms, "scope": "launched PID only"}
    common.write_json(folder / "run.json", meta)
    samples, sampler, process = [], None, None
    start, tick = time.time(), time.perf_counter()
    try:
        with (folder / "console.log").open("wb") as console:
            # Contract only: no producer is installed until stage anchors are agreed.
            environment = dict(os.environ, C3D_RESOURCE_RUN_ID=meta["run_id"],
                               C3D_RESOURCE_ANCHORS_PATH=str(folder / "anchors.json"))
            process = subprocess.Popen(command, stdout=console, stderr=subprocess.STDOUT, env=environment,
                                       cwd=args.slicer.parent, creationflags=subprocess.CREATE_NO_WINDOW)
            meta["pid"] = process.pid
            sampler = Sampler(process.pid)
            while process.poll() is None:
                sample = sampler.sample()
                samples.append(sample)
                remaining = args.timeout - (time.perf_counter() - tick)
                if remaining <= 0:
                    meta["status"] = "timeout"
                    break
                try:
                    process.wait(timeout=min(args.interval_ms / 1000, remaining))
                except subprocess.TimeoutExpired:
                    pass
            if meta["status"] != "timeout":
                meta["status"] = "completed" if process.returncode == 0 else "failed"
    except (OSError, KeyboardInterrupt) as error:
        meta["status"] = "interrupted" if isinstance(error, KeyboardInterrupt) else "error"
        meta["error"] = str(error)
    finally:
        if process is not None and process.poll() is None:
            process.kill()
            process.wait()
        end = time.time()
        meta["exit_code"] = process.returncode if process else None
        meta["start_clock"], meta["end_clock"] = tick, time.perf_counter()
        meta["elapsed_ms"] = (meta["end_clock"] - tick) * 1000
        meta["start_epoch"], meta["end_epoch"] = start, end
        if sampler:
            meta["gpu_unavailable_reason"] = sampler.gpu_error
            meta["sampling_errors"] = sorted(sampler.errors)
            meta["logical_cpu_count"] = sampler.cpus
            sampler.close()
    csv_file(folder / "samples.csv", samples)
    common.write_json(folder / "samples.json", {"schema": 1, "run_id": meta["run_id"],
                                               "clock": CLOCK, "samples": samples})
    rows = case_rows(folder, meta, samples)
    common.write_json(folder / "run.json", meta)
    return rows, meta


def case_rows(folder, meta, samples):
    try:
        phases = stages(folder / "anchors.json", meta)
        meta["anchor_status"] = "available" if phases else "pending"
        meta.pop("anchor_error", None)
    except (ValueError, KeyError, TypeError, OSError) as error:
        phases = []
        meta["anchor_status"], meta["anchor_error"] = "invalid", str(error)
    whole = {"stage": "进程全程（加载至退出）", "start": meta["start_clock"],
             "end": meta["end_clock"], "elapsed_ms": meta["elapsed_ms"]}
    return [summarize(meta["case"], p, samples, meta["start_clock"], meta["end_clock"])
            for p in [whole] + phases]


def rebuild(root):
    """Recompute tables with saved samples and newly connected anchors; no slicing."""
    rows, runs = [], []
    for path in sorted(root.glob("*/run.json")):
        meta = common.read_json(path)
        data = common.read_json(path.parent / "samples.json")
        if (data.get("schema") != 1 or meta.get("schema") != 1 or
                data.get("clock") != CLOCK or meta.get("clock") != CLOCK or
                data.get("run_id") != meta.get("run_id")):
            raise ValueError(f"Sample identity mismatch: {path}")
        rows.extend(case_rows(path.parent, meta, data["samples"]))
        runs.append(meta)
    if not runs:
        raise ValueError("No saved resource runs found")
    reports(root, rows, runs)
    return 1 if any(m["anchor_status"] == "invalid" or m["status"] != "completed" for m in runs) else 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--slicer", type=Path)
    parser.add_argument("--manifest", type=Path, default=common.DEFAULT_MANIFEST)
    parser.add_argument("--case", action="append")
    parser.add_argument("--report-only", action="store_true", help="Rebuild existing reports without launching a process")
    parser.add_argument("--work-dir", type=Path, required=True,
                        help="New directory for sampling; existing directory for --report-only")
    parser.add_argument("--interval-ms", type=int, default=500)
    parser.add_argument("--timeout", type=float, default=1800)
    args = parser.parse_args()
    if args.report_only:
        return rebuild(args.work_dir.resolve())
    if args.slicer is None or not args.case:
        parser.error("Sampling requires --slicer and --case")
    args.slicer, args.manifest, args.work_dir = (p.resolve() for p in
                                                (args.slicer, args.manifest, args.work_dir))
    if os.name != "nt" or args.interval_ms < 100 or not math.isfinite(args.timeout) or args.timeout <= 0:
        parser.error("Requires Windows, interval >= 100 ms, timeout > 0")
    if not args.slicer.is_file():
        parser.error(f"Slicer not found: {args.slicer}")
    manifest = common.load_manifest(args.manifest)
    names = [c["name"] for c in manifest["cases"]]
    if len(set(names)) != len(names) or set(args.case) - set(names):
        parser.error("Duplicate manifest case names or unknown --case")
    cases = common.select_cases(manifest, args.case)
    for case in cases:
        if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9_-]*", case["name"]):
            parser.error("Case names must be safe alphanumeric directory names")
        if not common.resolve_from(args.manifest.parent, case["input"]).is_file():
            parser.error(f"Missing model: {case['input']}")
        reserved = {"cli", "slice", "outputdir", "logfile", "debug", "diagnostics", "need-gcode-file"}
        if any(str(a).lstrip("-").split("=")[0].replace("_", "-") in reserved for a in case.get("args", [])):
            parser.error("Case args override resource runner options")
    if args.work_dir.exists():
        parser.error("--work-dir already exists; choose a new directory")
    binary_hash = common.sha256_file(args.slicer)
    args.work_dir.mkdir(parents=True)
    rows, runs = [], []
    for case in cases:
        current, meta = run(args, case, args.work_dir)
        meta["slicer_sha256"] = binary_hash
        common.write_json(args.work_dir / case["name"] / "run.json", meta)
        rows.extend(current)
        runs.append(meta)
        reports(args.work_dir, rows, runs)
        print(f"{case['name']}: {meta['status']}; {meta['elapsed_ms']:.0f} ms")
        if meta["status"] == "interrupted":
            break
    print(args.work_dir / "report.html")
    return 0 if all(m["status"] == "completed" and m["anchor_status"] != "invalid" for m in runs) else 1


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (OSError, ValueError, KeyError) as error:
        print(f"Resource runner error: {error}", file=sys.stderr)
        raise SystemExit(2)
