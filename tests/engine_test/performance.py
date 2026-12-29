#!/usr/bin/env python3
"""基于 Tracy 捕获数据执行切片引擎性能回归。"""

from __future__ import annotations

import csv
import math
import os
import platform
import socket
import statistics
import subprocess
import time
from pathlib import Path

import common
import fingerprint


SCHEMA_VERSION = 1
PERFORMANCE_PATH_PREFIX = "path."
WARMUP_COUNT = 1
CAPTURE_ATTEMPTS = 3
SUMMARY_PATHS = (
    "path.slice.process",
    "path.gcode.export",
    "path.support.total",
    "path.wall.total",
    "path.infill.total",
)
DISPLAY_PATHS = ("path.engine.total",) + SUMMARY_PATHS
INFILL_PHASE_PATHS = ("path.infill.prepare", "path.infill.generate", "path.infill.ironing", "path.infill.rebuild")


def environment_info(diagnostic_thread_count: int | None = None) -> dict:
    result = {
        "platform": platform.platform(),
        "processor": os.environ.get("PROCESSOR_IDENTIFIER") or platform.processor(),
        "logical_cpu_count": os.cpu_count(),
        "capture_protocol": "tracy-cli-handshake-drain-v1",
        "system_tracing": False,
    }
    if diagnostic_thread_count is not None:
        result["diagnostic_thread_count"] = diagnostic_thread_count
    return result


def slicer_command(executable: Path, case: dict, model: Path, output_dir: Path,
                   diagnostic_thread_count: int | None = None) -> list[str]:
    command = [
        str(executable), "--cli",
        "--diagnostics", "performance",
        "--slice", str(case.get("plate", 0)),
        "--outputdir", str(output_dir),
    ]
    if diagnostic_thread_count is not None:
        command.extend(["--diagnostics-threads", str(diagnostic_thread_count)])
    command.extend(str(value) for value in case.get("args", []))
    command.append(str(model))
    return command


def stop_process(process: subprocess.Popen | None) -> None:
    if process is None or process.poll() is not None:
        return
    process.terminate()
    try:
        process.wait(timeout=5)
    except subprocess.TimeoutExpired:
        process.kill()
        process.wait(timeout=5)


def run_slicer(command: list[str], timeout: int, *,
               capture_environment: dict | None = None, log_dir: Path | None = None) -> None:
    # Keep startup symbol discovery from competing with the measured stages.
    # This environment belongs only to the performance slicer child process.
    environment = os.environ.copy()
    environment["TRACY_NO_DBGHELP_INIT_LOAD"] = "1"
    environment["TRACY_NO_EXIT"] = "0"
    # Main-stage timings need zones, not ETW CPU/context-switch sampling.
    # Its background teardown can delay the CLI transport shutdown.
    environment["TRACY_NO_SYS_TRACE"] = "1"
    environment["CP_DIAGNOSTICS_TRACY_CAPTURE"] = "0"
    if capture_environment:
        environment.update(capture_environment)
    def save_logs(stdout, stderr, status):
        if log_dir is None:
            return
        log_dir.mkdir(parents=True, exist_ok=True)
        def text(value):
            return value.decode("utf-8", errors="replace") if isinstance(value, bytes) else (value or "")
        (log_dir / "slicer.stdout.log").write_text(text(stdout), encoding="utf-8")
        (log_dir / "slicer.stderr.log").write_text(text(stderr), encoding="utf-8")
        common.write_json(log_dir / "execution.json", dict(command=command, status=status,
                          capture_environment=capture_environment or {}))
    try:
        process = subprocess.run(
            command, capture_output=True, text=True, errors="replace", timeout=timeout,
            env=environment,
        )
    except subprocess.TimeoutExpired as error:
        save_logs(error.stdout, error.stderr, "timeout")
        raise
    save_logs(process.stdout, process.stderr, process.returncode)
    if process.returncode != 0:
        tail = "\n".join((process.stdout + "\n" + process.stderr).splitlines()[-40:])
        raise RuntimeError(f"切片程序退出码为 {process.returncode}\n{tail}")
    if capture_environment and capture_environment.get("CP_DIAGNOSTICS_TRACY_CAPTURE") == "1":
        if not all(marker in process.stderr for marker in
                   ("DIAGNOSTICS_TRACY_CONNECTED", "DIAGNOSTICS_TRACY_CLOSED")):
            raise RuntimeError("诊断构建未确认 Tracy 连接及排空关闭；请使用包含采集链路修复的新构建，不能将旧构建采样视为有效")


def capture_port() -> int:
    # Do not connect a probe to Tracy's socket: that consumes its handshake.
    # A per-run port also avoids attaching to an unrelated GUI profiler.
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as reservation:
        reservation.bind(("127.0.0.1", 0))
        return reservation.getsockname()[1]


def capture_run(command: list[str], output_dir: Path, capture_tool: Path,
                timeout: int) -> Path:
    trace_path = output_dir / "performance.tracy"
    capture_log_path = output_dir / "tracy-capture.log"
    if trace_path.exists():
        trace_path.unlink()

    creation_flags = subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0
    capture_process = None
    port = capture_port()
    with capture_log_path.open("w", encoding="utf-8", errors="replace") as capture_log:
        try:
            capture_process = subprocess.Popen(
                [str(capture_tool), "-o", str(trace_path), "-f", "-p", str(port)],
                stdout=capture_log,
                stderr=subprocess.STDOUT,
                text=True,
                creationflags=creation_flags,
            )
            # The CLI gates slicing on the actual Tracy handshake, not on
            # elapsed startup time. The collector may connect after launch.
            if capture_process.poll() is not None:
                raise RuntimeError(
                    f"Tracy Capture 提前退出，退出码 {capture_process.returncode}；"
                    f"请查看 {capture_log_path}"
                )

            run_slicer(command, timeout + 20,
                       capture_environment={"CP_DIAGNOSTICS_TRACY_CAPTURE": "1", "TRACY_PORT": str(port)},
                       log_dir=output_dir)
            try:
                capture_process.wait(timeout=60)
            except subprocess.TimeoutExpired as error:
                raise RuntimeError("切片已结束，但 Tracy Capture 未能在 60 秒内保存数据") from error
            if capture_process.returncode != 0:
                raise RuntimeError(
                    f"Tracy Capture 退出码为 {capture_process.returncode}；"
                    f"请查看 {capture_log_path}"
                )
        finally:
            stop_process(capture_process)

    if not trace_path.is_file() or trace_path.stat().st_size == 0:
        raise RuntimeError(f"Tracy Capture 未生成有效文件：{trace_path}")
    return trace_path


def export_trace(trace_path: Path, csvexport_tool: Path) -> Path:
    csv_path = trace_path.with_suffix(".csv")
    error_path = trace_path.with_name("tracy-csvexport.log")
    with csv_path.open("w", encoding="utf-8", newline="") as output, \
            error_path.open("w", encoding="utf-8", errors="replace") as errors:
        process = subprocess.run(
            [
                str(csvexport_tool),
                "--unwrap",
                f"--filter={PERFORMANCE_PATH_PREFIX}",
                str(trace_path),
            ],
            stdout=output,
            stderr=errors,
            text=True,
            errors="replace",
        )
    if process.returncode != 0:
        raise RuntimeError(
            f"Tracy CSV 导出失败，退出码 {process.returncode}；请查看 {error_path}"
        )
    if not csv_path.is_file() or csv_path.stat().st_size == 0:
        raise RuntimeError(f"Tracy CSV 导出结果为空：{csv_path}")
    return csv_path


def parse_scope(value: str) -> dict:
    scope = {}
    for item in value.split(";"):
        key, separator, raw_value = item.partition("=")
        if not separator or key not in {"plate_id", "object_id", "sample_id"}:
            continue
        try:
            scope[key] = int(raw_value)
        except ValueError:
            continue
    return scope


def parse_trace_csv(csv_path: Path) -> list[dict]:
    samples_by_path: dict[str, list[dict]] = {}
    with csv_path.open("r", encoding="utf-8-sig", newline="") as source:
        reader = csv.DictReader(source)
        required = {"name", "ns_since_start", "exec_time_ns", "thread", "value"}
        if reader.fieldnames is None or not required.issubset(reader.fieldnames):
            raise RuntimeError(f"Tracy CSV 字段不完整：{reader.fieldnames}")
        for row in reader:
            path = row.get("name", "")
            if not path.startswith(PERFORMANCE_PATH_PREFIX):
                continue
            try:
                start_ns = int(row["ns_since_start"])
                elapsed_ns = int(row["exec_time_ns"])
                thread_id = int(row["thread"])
            except (TypeError, ValueError) as error:
                raise RuntimeError(f"Tracy CSV 中存在无效耗时数据：{row}") from error
            sample = {
                "start_ns": start_ns,
                "elapsed_ns": elapsed_ns,
                "thread_id": thread_id,
            }
            sample.update(parse_scope(row.get("value", "")))
            samples_by_path.setdefault(path, []).append(sample)

    measurements = []
    for path, samples in sorted(samples_by_path.items()):
        samples.sort(key=lambda item: (item["start_ns"], item["thread_id"]))
        samples_by_plate: dict[int | None, list[dict]] = {}
        for sample in samples:
            samples_by_plate.setdefault(sample.get("plate_id"), []).append(sample)
        plate_spans = []
        for plate_id, plate_samples in sorted(
                samples_by_plate.items(), key=lambda item: (-1 if item[0] is None else item[0])):
            first = min(item["start_ns"] for item in plate_samples)
            last = max(item["start_ns"] + item["elapsed_ns"] for item in plate_samples)
            plate_spans.append({
                "plate_id": plate_id,
                "call_count": len(plate_samples),
                "span_ns": last - first,
            })
        measurements.append({
            "path": path,
            "call_count": len(samples),
            "span_ns": sum(item["span_ns"] for item in plate_spans),
            "sum_ns": sum(item["elapsed_ns"] for item in samples),
            "plate_spans": plate_spans,
            "samples": samples,
        })
    if not measurements:
        raise RuntimeError(
            "Tracy 捕获中没有 path.* 性能观察点；请确认已重新编译 RelWithDebInfo"
        )
    infill = infill_phase_measurement(measurements)
    if infill is not None:
        measurements.append(infill)
    return measurements


def infill_phase_measurement(measurements: list[dict]) -> dict | None:
    """Union real phase intervals per plate; exclude idle gaps and double counts.

    Keep all raw phase events in the run evidence, but persist only the major
    module metric in compact baselines. Rebuild is optional; the other three
    phases must cover the same objects or this capture is incomplete.
    """
    phases = {m['path']: m for m in measurements if m['path'] in INFILL_PHASE_PATHS}
    if not phases:
        return None
    required = INFILL_PHASE_PATHS[:3]
    if not all(path in phases for path in required):
        return None
    key = lambda s: (s.get('plate_id'), s.get('object_id'))
    objects = [{key(s) for s in phases[path]['samples']} for path in required]
    if not objects[0] or any(observed != objects[0] for observed in objects[1:]):
        return None
    events = [{**sample, 'phase': path} for path, metric in phases.items() for sample in metric['samples']]
    by_plate = {}
    for sample in events:
        if sample['elapsed_ns'] < 0:
            raise ValueError('填充阶段出现负耗时')
        by_plate.setdefault(sample.get('plate_id'), []).append(sample)
    plates = []
    for plate, samples in sorted(by_plate.items(), key=lambda item: (-1 if item[0] is None else item[0])):
        intervals = sorted((s['start_ns'], s['start_ns'] + s['elapsed_ns']) for s in samples)
        first, last = intervals[0]
        total = 0
        for begin, end in intervals[1:]:
            if begin > last:
                total += last - first
                first, last = begin, end
            else:
                last = max(last, end)
        total += last - first
        plates.append(dict(plate_id=plate, call_count=len(samples), span_ns=total))
    return dict(path='path.infill.total', call_count=len(events),
                span_ns=sum(p['span_ns'] for p in plates), sum_ns=sum(s['elapsed_ns'] for s in events),
                plate_spans=plates, samples=events, aggregation='phase_interval_union')


def write_run_report(path: Path, trace_path: Path, measurements: list[dict]) -> None:
    common.write_json(path, {
        "schema_version": SCHEMA_VERSION,
        "source": "tracy",
        "trace_file": trace_path.name,
        "measurements": measurements,
    })


def summarize(case: dict, model: Path, executable: Path, module: str | None,
              module_snapshot: dict | None, run_reports: list[dict],
              diagnostic_thread_count: int | None = None, *,
              include_details: bool = False) -> dict:
    paths = sorted({
        item["path"]
        for report in run_reports
        for item in report["measurements"]
        if item["path"] != "path.engine.total" and
        (include_details or item["path"] in SUMMARY_PATHS)
    })
    measurements = []
    for path in paths:
        spans_ms = []
        sums_ms = []
        call_counts = []
        for report in run_reports:
            matches = [item for item in report["measurements"] if item["path"] == path]
            if len(matches) != 1:
                continue
            spans_ms.append(matches[0]["span_ns"] / 1_000_000.0)
            sums_ms.append(matches[0]["sum_ns"] / 1_000_000.0)
            call_counts.append(matches[0]["call_count"])
        if not spans_ms:
            continue
        median_ms = statistics.median(spans_ms)
        mad_ms = statistics.median(abs(value - median_ms) for value in spans_ms)
        sum_median_ms = statistics.median(sums_ms)
        sum_mad_ms = statistics.median(abs(value - sum_median_ms) for value in sums_ms)
        measurements.append({
            "path": path,
            "run_count": len(spans_ms),
            "call_counts": call_counts,
            "samples_ms": [round(value, 6) for value in spans_ms],
            "median_ms": round(median_ms, 6),
            "mad_ms": round(mad_ms, 6),
            "min_ms": round(min(spans_ms), 6),
            "max_ms": round(max(spans_ms), 6),
            "sum_samples_ms": [round(value, 6) for value in sums_ms],
            "sum_median_ms": round(sum_median_ms, 6),
            "sum_mad_ms": round(sum_mad_ms, 6),
            "sum_min_ms": round(min(sums_ms), 6),
            "sum_max_ms": round(max(sums_ms), 6),
        })
        if path == 'path.infill.total':
            measurements[-1]['aggregation'] = 'per-plate-union-of-prepare-generate-ironing-rebuild'

    build = {
        "configuration": executable.parent.name,
        "executable_sha256": common.sha256_file(executable),
    }
    slicer_library = executable.with_name("CrealityPrint_Slicer.dll")
    if slicer_library.is_file():
        build["slicer_library_sha256"] = common.sha256_file(slicer_library)

    summary = common.input_conditions(case, model)
    summary.pop("schema", None)
    summary.update({
        "schema_version": SCHEMA_VERSION,
        "source": "tracy",
        "module": module,
        "build": build,
        "environment": environment_info(diagnostic_thread_count),
        "sample_count": len(run_reports),
        "measurements": measurements,
    })
    if module is not None:
        if module_snapshot is None:
            raise ValueError("模块性能基线缺少模块输入预检")
        summary["input_fingerprints"] = module_snapshot["input_fingerprints"]
    return summary


def derived_engine_total(metrics: dict[str, dict], sample_count: int | None) -> dict | None:
    """Derive from paired runs; never add independent stage medians."""
    process = metrics.get("path.slice.process")
    export = metrics.get("path.gcode.export")
    if process is None or export is None:
        return None
    samples = process.get("samples_ms")
    exports = export.get("samples_ms")
    if not isinstance(samples, list) or not isinstance(exports, list) or not samples or len(samples) != len(exports):
        raise ValueError("引擎总耗时需要同轮对齐的process/export采样数组")
    count = len(samples)
    if sample_count is not None and sample_count != count:
        raise ValueError("引擎总耗时采样数与报告不一致")
    if any(metric.get("run_count") != count for metric in (process, export)):
        raise ValueError("引擎总耗时不能合并缺轮的阶段采样")
    sums = []
    for field in ("samples_ms", "sum_samples_ms"):
        left, right = process.get(field), export.get(field)
        if not isinstance(left, list) or not isinstance(right, list) or len(left) != count or len(right) != count:
            raise ValueError("引擎总耗时累计采样不完整")
        values = [a + b for a, b in zip(left, right)]
        if any(not math.isfinite(v) or v < 0 for v in values):
            raise ValueError("引擎总耗时采样无效")
        sums.append(values)
    result = {"path": "path.engine.total", "run_count": count, "call_counts": [1] * count}
    for prefix, values in zip(("", "sum_"), sums):
        median = statistics.median(values)
        result.update({prefix + "samples_ms": [round(v, 6) for v in values],
                       prefix + "median_ms": round(median, 6),
                       prefix + "mad_ms": round(statistics.median(abs(v - median) for v in values), 6),
                       prefix + "min_ms": round(min(values), 6),
                       prefix + "max_ms": round(max(values), 6)})
    return result


def measurement_map(report: dict) -> dict[str, dict]:
    if report.get("schema_version") != SCHEMA_VERSION:
        raise ValueError("性能报告 schema_version 不受支持")
    measurements = report.get("measurements")
    if not isinstance(measurements, list):
        raise ValueError("性能报告缺少 measurements")
    result = {}
    for item in measurements:
        path = item.get("path") if isinstance(item, dict) else None
        if not isinstance(path, str) or not path or path in result:
            raise ValueError(f"性能报告包含无效或重复路径：{path!r}")
        result[path] = item
    # Old reports may persist a total. Recompute it rather than trusting a
    # potentially stale redundant field; new reports store only the stage data.
    result.pop("path.engine.total", None)
    total = derived_engine_total(result, report.get("sample_count"))
    if total is not None:
        result["path.engine.total"] = total
    return result


def compare_performance_context(expected: dict, actual: dict) -> list[str]:
    differences = common.compare_conditions(expected, actual)
    if expected.get("module") != actual.get("module"):
        differences.append(
            f"module: 基线 {expected.get('module')!r}，当前 {actual.get('module')!r}"
        )
    if expected.get("module") is not None or actual.get("module") is not None:
        differences.extend(fingerprint.compare_fingerprint_baseline(
            expected.get("input_fingerprints", {}),
            actual.get("input_fingerprints", {}),
        ))
    old_configuration = (expected.get("build") or {}).get("configuration")
    new_configuration = (actual.get("build") or {}).get("configuration")
    if old_configuration != new_configuration:
        differences.append(
            f"构建配置不一致：基线 {old_configuration!r}，当前 {new_configuration!r}"
        )
    for field in ("processor", "logical_cpu_count", "diagnostic_thread_count", "capture_protocol", "system_tracing"):
        old = (expected.get("environment") or {}).get(field)
        new = (actual.get("environment") or {}).get(field)
        if old != new:
            differences.append(f"运行环境 {field} 不一致：基线 {old!r}，当前 {new!r}")
    return differences


def compare_performance_metrics(expected: dict, actual: dict,
                                case: dict) -> list[str]:
    differences = []
    expected_metrics = measurement_map(expected)
    actual_metrics = measurement_map(actual)
    configured = (case.get("performance") or {}).get("metrics") or {}
    for path, tolerance in configured.items():
        if path not in expected_metrics:
            differences.append(f"性能基线缺少指标：{path}")
            continue
        if path not in actual_metrics:
            differences.append(f"当前性能报告缺少指标：{path}")
            continue
        baseline_ms = float(expected_metrics[path]["median_ms"])
        current_ms = float(actual_metrics[path]["median_ms"])
        delta_ms = current_ms - baseline_ms
        relative = float(tolerance.get("relative", 0.05))
        absolute_ms = float(tolerance.get("absolute_ms", 50.0))
        allowed_ms = max(absolute_ms, baseline_ms * relative)
        if delta_ms > allowed_ms:
            differences.append(
                f"{path}: 基线中位数 {baseline_ms:.3f} ms，当前 {current_ms:.3f} ms，"
                f"增加 {delta_ms:.3f} ms（允许 {allowed_ms:.3f} ms）"
            )
    return differences


def print_metric_summary(report: dict, case: dict) -> None:
    metrics = measurement_map(report)
    paths = list(DISPLAY_PATHS)
    for path in dict.fromkeys(paths):
        metric = metrics.get(path)
        if metric is None:
            continue
        print(
            f"  {path}：中位数 {metric['median_ms']:.3f} ms，"
            f"MAD {metric['mad_ms']:.3f} ms，"
            f"范围 {metric['min_ms']:.3f}～{metric['max_ms']:.3f} ms"
        )


def run(args, manifest_path: Path, executable: Path, baseline_dir: Path,
        cases: list[dict], work_root: Path) -> int:
    capture_tool = (common.DEFAULT_TRACY_TOOLS / "tracy-capture.exe").resolve()
    csvexport_tool = (common.DEFAULT_TRACY_TOOLS / "tracy-csvexport.exe").resolve()
    if not capture_tool.is_file():
        raise ValueError(f"找不到 Tracy Capture：{capture_tool}")
    if not csvexport_tool.is_file():
        raise ValueError(f"找不到 Tracy CSV Export：{csvexport_tool}")

    selected_explicitly = bool(args.selected_cases)
    performance_cases = [case for case in cases if case.get("performance")]
    if selected_explicitly and len(performance_cases) != len(cases):
        missing = [case["name"] for case in cases if not case.get("performance")]
        raise ValueError(f"案例没有配置 performance 指标：{', '.join(missing)}")
    if not performance_cases:
        raise ValueError("没有配置性能测试案例")
    if args.mode != "collect":
        unsupported = sorted({
            path for case in performance_cases
            for path in case["performance"]["metrics"] if path not in DISPLAY_PATHS
        })
        if unsupported:
            raise ValueError("正式性能基线仅支持主要阶段指标；细项请使用开发分析入口：" + ", ".join(unsupported))

    actions = {
        "record": "更新性能基线",
        "check": "性能回归测试",
        "collect": "采集性能数据",
    }
    action = actions[args.mode]
    print("=" * 68)
    print(f"切片引擎性能：{action}（{args.module or '全部案例'}）")
    print(f"案例数量：{len(performance_cases)}")
    print(f"采样次数：{args.count}")
    print(f"TBB 并行度：{args.threads if args.threads is not None else '不限制'}")
    print(f"工作目录：{work_root}")
    print(f"基线目录：{baseline_dir}")
    print("=" * 68, flush=True)

    failures = 0
    for case_index, case in enumerate(performance_cases, start=1):
        name = case["name"]
        model = common.resolve_from(manifest_path.parent, case["input"])
        performance_baseline_path = (
            baseline_dir / f"{name}.performance-baseline.json"
        )
        case_root = work_root / name
        case_root.mkdir(parents=True, exist_ok=True)
        print(f"\n[{case_index}/{len(performance_cases)}] {name}（盘 {case.get('plate', 0)}）")

        try:
            if not model.is_file():
                raise FileNotFoundError(f"输入文件不存在：{model}")
            module = args.module or ("support" if "support" in case.get("modules", []) else None)
            module_snapshot = None
            if module is not None:
                input_check_dir = case_root / "module-input-check"
                input_check_dir.mkdir(parents=True, exist_ok=True)
                print("  检查模块输入条件……", flush=True)
                _, fingerprint_report, _ = fingerprint.run_case(
                    executable, case, manifest_path.parent, input_check_dir,
                    args.timeout, need_gcode=False, require_report=True,
                )
                assert fingerprint_report is not None
                module_snapshot = fingerprint.create_module_input_snapshot(
                    case, model, module, fingerprint_report
                )
            for warmup_index in range(1, WARMUP_COUNT + 1):
                output_dir = case_root / f"warmup-{warmup_index:02d}"
                output_dir.mkdir(parents=True, exist_ok=True)
                print(f"  自动预热 {warmup_index}/{WARMUP_COUNT}……", flush=True)
                run_slicer(
                    slicer_command(executable, case, model, output_dir, args.threads),
                    args.timeout,
                    log_dir=output_dir,
                )

            run_reports = []
            for run_index in range(1, args.count + 1):
                output_dir = case_root / f"run-{run_index:02d}"
                output_dir.mkdir(parents=True, exist_ok=True)
                required_paths = {
                    "path.slice.process",
                }
                if module == 'wall' or 'wall' in case.get('modules', []):
                    required_paths.add('path.wall.total')
                if module == 'infill' or 'infill' in case.get('modules', []):
                    required_paths.add('path.infill.total')
                if args.mode != "collect":
                    required_paths.add("path.gcode.export")
                # engine.total is derived from the two required stage spans,
                # not an independently emitted Tracy zone.
                required_paths.update(path for path in case["performance"]["metrics"]
                                      if path != "path.engine.total")
                existing_report_path = output_dir / "performance-report.json"
                if args.mode == "collect" and existing_report_path.is_file():
                    existing_report = common.read_json(existing_report_path)
                    existing_measurements = existing_report.get("measurements", [])
                    observed_paths = {
                        item.get("path") for item in existing_measurements
                        if isinstance(item, dict)
                    }
                    if required_paths.issubset(observed_paths):
                        print(
                            f"  采样 {run_index}/{args.count}：复用已有结果",
                            flush=True,
                        )
                        run_reports.append({
                            "schema_version": SCHEMA_VERSION,
                            "source": "tracy",
                            "measurements": existing_measurements,
                        })
                        continue

                print(f"  采样 {run_index}/{args.count}：正在切片和捕获……", flush=True)
                for attempt in range(1, CAPTURE_ATTEMPTS + 1):
                    attempt_dir = output_dir / f"attempt-{attempt:02d}"
                    attempt_dir.mkdir(parents=True, exist_ok=False)
                    attempt_command = slicer_command(executable, case, model, attempt_dir, args.threads)
                    trace_path = capture_run(attempt_command, attempt_dir, capture_tool, args.timeout)
                    csv_path = export_trace(trace_path, csvexport_tool)
                    measurements = parse_trace_csv(csv_path)
                    observed_paths = {item["path"] for item in measurements}
                    missing_paths = sorted(required_paths - observed_paths)
                    if not missing_paths:
                        break
                    if attempt == CAPTURE_ATTEMPTS:
                        raise RuntimeError(
                            "Tracy 捕获连续缺少必需指标：" + ", ".join(missing_paths)
                        )
                    print(
                        f"    捕获缺少 {', '.join(missing_paths)}，"
                        f"自动重试 {attempt}/{CAPTURE_ATTEMPTS - 1}……",
                        flush=True,
                    )
                run_report = {
                    "schema_version": SCHEMA_VERSION,
                    "source": "tracy",
                    "measurements": measurements,
                }
                write_run_report(output_dir / "performance-report.json", trace_path, measurements)
                run_reports.append(run_report)

            report = summarize(
                case, model, executable, module,
                module_snapshot, run_reports, args.threads,
                include_details=args.mode == "collect",
            )
            report_path = case_root / "performance-report.json"
            common.write_json(report_path, report)
            print_metric_summary(report, case)
            if args.mode == "record":
                common.write_json(performance_baseline_path, report)
                print(f"  RECORDED {name}: {performance_baseline_path.name}")
            elif args.mode == "check":
                if not performance_baseline_path.is_file():
                    raise RuntimeError(f"缺少性能基线：{performance_baseline_path}")
                expected = common.read_json(performance_baseline_path)
                context_differences = compare_performance_context(expected, report)
                if context_differences:
                    failures += 1
                    print(f"  INCOMPARABLE {name}: 性能测试条件发生变化")
                    for item in context_differences:
                        print(f"    {item}")
                else:
                    metric_differences = compare_performance_metrics(
                        expected, report, case
                    )
                    if metric_differences:
                        failures += 1
                        print(f"  FAIL {name}: 性能回退")
                        for item in metric_differences:
                            print(f"    {item}")
                    else:
                        print(f"  PASS {name}")
            else:
                print(f"  COLLECTED {name}")
            print(f"  性能报告：{report_path}")
        except (OSError, subprocess.SubprocessError, ValueError, RuntimeError) as error:
            failures += 1
            print(f"  FAIL {name}: {error}")

        progress = case_index * 100 // len(performance_cases)
        print(f"  总进度：{case_index}/{len(performance_cases)}（{progress}%）", flush=True)

    succeeded = len(performance_cases) - failures
    print("\n" + "=" * 68)
    print(f"性能任务完成：{succeeded} 个成功，{failures} 个失败")
    print("=" * 68)
    return 1 if failures else 0
