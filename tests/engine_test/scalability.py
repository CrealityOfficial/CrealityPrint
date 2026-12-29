#!/usr/bin/env python3
"""采集不同 TBB 并行度下的切片引擎性能，生成多核扩展性报告。"""

from __future__ import annotations

import argparse
import copy
import json
import sys
from pathlib import Path

sys.dont_write_bytecode = True

import common
import performance


SCHEMA_VERSION = 1
DEFAULT_THREAD_COUNTS = (1, 2, 4, 8, 16)
SUMMARY_PATHS = performance.DISPLAY_PATHS


def configure_console() -> None:
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    if hasattr(sys.stderr, "reconfigure"):
        sys.stderr.reconfigure(encoding="utf-8", errors="replace")


def create_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    common.add_case_pack_option(parser)
    parser.add_argument(
        "--slicer", type=Path, default=common.DEFAULT_SLICER,
        help="要测试的 CrealityPrint.exe，默认使用 RelWithDebInfo 构建",
    )
    parser.add_argument(
        "--work-dir", type=Path, required=True,
        help="保存各并行度原始采样与扩展性报告的目录",
    )
    parser.add_argument(
        "--case", action="append", dest="selected_cases",
        help="只处理指定案例，可重复传入",
    )
    parser.add_argument(
        "--module", choices=("support", "wall", "infill"), default="support",
        help="要分析的模块，默认 support",
    )
    parser.add_argument(
        "--threads", type=int, nargs="+", default=list(DEFAULT_THREAD_COUNTS),
        help="要测试的 TBB 并行度，默认 1 2 4 8 16",
    )
    parser.add_argument(
        "--count", type=int, default=3,
        help="每个并行度的正式采样次数，默认 3",
    )
    parser.add_argument(
        "--timeout", type=int, default=900,
        help="单个案例的一次切片超时秒数，默认 900",
    )
    return parser


def validate_arguments(parser: argparse.ArgumentParser,
                       args: argparse.Namespace) -> list[int]:
    if args.count <= 0:
        parser.error("--count 必须大于 0")
    if args.timeout <= 0:
        parser.error("--timeout 必须大于 0")
    if any(value <= 0 for value in args.threads):
        parser.error("--threads 中的值必须全部大于 0")
    thread_counts = sorted(set(args.threads))
    if 1 not in thread_counts:
        parser.error("--threads 必须包含 1，作为加速比参考")
    return thread_counts


def read_measurements(path: Path) -> dict[str, dict]:
    report = common.read_json(path)
    return performance.measurement_map(report)


def build_report(module: str, cases: list[dict], thread_counts: list[int],
                 work_root: Path) -> dict:
    case_reports = []
    for case in cases:
        name = case["name"]
        measurements_by_threads = {}
        all_paths = set()
        for thread_count in thread_counts:
            report_path = (
                work_root / f"threads-{thread_count:02d}" / "runs" /
                name / "performance-report.json"
            )
            measurements = read_measurements(report_path)
            measurements_by_threads[thread_count] = measurements
            all_paths.update(measurements)

        baseline = measurements_by_threads[1]
        paths = []
        for path in sorted(all_paths):
            baseline_item = baseline.get(path)
            if baseline_item is None:
                continue
            baseline_ms = float(baseline_item["median_ms"])
            samples = []
            for thread_count in thread_counts:
                item = measurements_by_threads[thread_count].get(path)
                if item is None:
                    continue
                median_ms = float(item["median_ms"])
                speedup = baseline_ms / median_ms if median_ms > 0 else 0.0
                samples.append({
                    "threads": thread_count,
                    "median_ms": round(median_ms, 6),
                    "mad_ms": item.get("mad_ms"),
                    "speedup": round(speedup, 4),
                    "parallel_efficiency": round(speedup / thread_count, 4),
                })
            paths.append({"path": path, "samples": samples})
        case_reports.append({"case": name, "paths": paths})

    return {
        "schema_version": SCHEMA_VERSION,
        "module": module,
        "thread_counts": thread_counts,
        "cases": case_reports,
    }


def render_text(report: dict) -> str:
    lines = [
        "切片引擎多核扩展性分析",
        "=" * 72,
        "时间为各轮中位数；加速比以 1 线程为参考。",
    ]
    for case in report["cases"]:
        by_path = {item["path"]: item for item in case["paths"]}
        lines.extend(["", f"案例：{case['case']}", "-" * 72])
        for path in SUMMARY_PATHS:
            item = by_path.get(path)
            if item is None:
                continue
            lines.append(path)
            for sample in item["samples"]:
                lines.append(
                    f"  {sample['threads']:>2} 线程：{sample['median_ms']:>10.3f} ms，"
                    f"加速 {sample['speedup']:>6.2f}x，"
                    f"并行效率 {sample['parallel_efficiency'] * 100:>6.1f}%"
                )
    return "\n".join(lines) + "\n"


def main(argv=None) -> int:
    configure_console()
    parser = create_parser()
    args = parser.parse_args(argv)
    thread_counts = validate_arguments(parser, args)

    try:
        packs = common.case_packs(args)
        common.validate_work_dir(args.work_dir, packs)
        for pack in packs:
            cases = common.pack_cases(pack, args.selected_cases, args.module)
            if not any(c.get("performance") for c in cases):
                raise ValueError(f"案例包没有性能指标：{pack}")
        result = 0
        for pack in packs:
            run_args = copy.copy(args)
            run_args.manifest = pack / "manifest.json"
            run_args.work_dir = args.work_dir / common.pack_key(pack)
            if run_args.work_dir.resolve().is_relative_to(pack):
                raise ValueError("运行产物目录不能放入案例包内")
            result = max(result, run_pack(parser, run_args, thread_counts))
        return result
    except (OSError, ValueError, json.JSONDecodeError) as error:
        parser.error(str(error))


def run_pack(parser, args, thread_counts) -> int:

    manifest_path = args.manifest.resolve()
    executable = args.slicer.resolve()
    work_root = args.work_dir.resolve()
    if not executable.is_file():
        parser.error(f"切片程序不存在：{executable}")
    try:
        cases = common.select_cases(
            common.load_manifest(manifest_path), args.selected_cases
        )
    except (OSError, ValueError, json.JSONDecodeError) as error:
        parser.error(str(error))

    cases = [
        case for case in cases
        if args.module in case.get("modules", []) and case.get("performance")
    ]
    if not cases:
        parser.error(f"没有适用于 {args.module} 性能分析的案例")

    work_root.mkdir(parents=True, exist_ok=True)
    print(f"多核扩展性分析：{thread_counts}")
    print(f"工作目录：{work_root}")
    for thread_count in thread_counts:
        thread_root = work_root / f"threads-{thread_count:02d}"
        run_args = argparse.Namespace(
            mode="collect",
            module=args.module,
            count=args.count,
            timeout=args.timeout,
            threads=thread_count,
            selected_cases=args.selected_cases,
        )
        print(f"\n{'#' * 72}\n开始采集 {thread_count} 线程\n{'#' * 72}")
        result = performance.run(
            run_args,
            manifest_path,
            executable,
            thread_root / "unused-baselines",
            cases,
            thread_root / "runs",
        )
        if result != 0:
            return result

    report = build_report(args.module, cases, thread_counts, work_root)
    report_path = work_root / "scalability-report.json"
    text_path = work_root / "scalability.txt"
    common.write_json(report_path, report)
    text = render_text(report)
    text_path.write_text(text, encoding="utf-8")
    print("\n" + text)
    print(f"JSON 报告：{report_path}")
    print(f"文本报告：{text_path}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
