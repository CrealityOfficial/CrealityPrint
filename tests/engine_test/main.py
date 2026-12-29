#!/usr/bin/env python3
"""切片引擎模块、性能回归及按需 G-code 对比入口。"""

from __future__ import annotations

import argparse
import copy
import json
import subprocess
import sys
import tempfile
from pathlib import Path

sys.dont_write_bytecode = True

import common
import fingerprint
import performance


def configure_console() -> None:
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    if hasattr(sys.stderr, "reconfigure"):
        sys.stderr.reconfigure(encoding="utf-8", errors="replace")


def create_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(
        dest="command", required=True, title="命令", metavar="COMMAND"
    )

    compare = commands.add_parser("gcode-compare", help="按需比较两份已有 G-code，不切片、不读写固定基线")
    compare.set_defaults(report_type="gcode-compare")
    compare.add_argument("--reference", type=Path, required=True, help="参考 G-code 文件")
    compare.add_argument("--candidate", type=Path, required=True, help="待比较 G-code 文件")
    compare.add_argument("--result-json", type=Path, help="可选的诊断结果文件，不是基线")

    gcode_record = commands.add_parser(
        "gcode-record", help="按需记录外部诊断案例包快照（非默认回归）"
    )
    gcode_record.set_defaults(mode="record", report_type="gcode")
    add_common_options(gcode_record)

    gcode_test = commands.add_parser(
        "gcode-test", help="按需比较外部诊断案例包快照（非默认回归）"
    )
    gcode_test.set_defaults(mode="check", report_type="gcode")
    add_common_options(gcode_test)
    gcode_test.add_argument(
        "--seam-evidence", action="store_true",
        help="采集当轮跨层接缝候选与首层完整闭环；失败保留，一致时清理。需要 --work-dir 和诊断构建",
    )

    module_record = commands.add_parser(
        "module-record", help="建立或更新模块输出基线"
    )
    module_record.set_defaults(mode="record", report_type="module")
    add_common_options(module_record)
    add_module_options(module_record)

    module_test = commands.add_parser(
        "module-test", help="执行模块回归"
    )
    module_test.set_defaults(mode="check", report_type="module")
    add_common_options(module_test)
    add_module_options(module_test)

    performance_record = commands.add_parser(
        "performance-record", help="建立或更新性能基线"
    )
    performance_record.set_defaults(mode="record", report_type="performance")
    add_common_options(performance_record)
    add_module_options(performance_record, required=False)
    add_performance_options(performance_record)

    performance_test = commands.add_parser(
        "performance-test", help="执行性能回归"
    )
    performance_test.set_defaults(mode="check", report_type="performance")
    add_common_options(performance_test)
    add_module_options(performance_test, required=False)
    add_performance_options(performance_test)
    for command, mode, description in (
        ("resource-record", "record", "建立或更新资源基线"),
        ("resource-test", "check", "执行资源回归，或仅采集资源统计"),
    ):
        resource_parser = commands.add_parser(command, help=description)
        resource_parser.set_defaults(mode=mode, report_type="resource")
        resource_parser.add_argument("--manifest", type=Path)
        resource_parser.add_argument("--slicer", type=Path, default=common.DEFAULT_SLICER)
        resource_parser.add_argument("--baseline-dir", type=Path)
        resource_parser.add_argument("--work-dir", type=Path)
        resource_parser.add_argument("--case", action="append", dest="selected_cases")
        resource_parser.add_argument("--timeout", type=int, default=900)
        resource_parser.add_argument("--input", type=Path,
                                     help="一个 3MF 文件或模型目录；不传则按 --manifest 执行")
        resource_parser.set_defaults(manifest=None)
        resource_parser.add_argument("--count", type=int, default=3,
                                     help="每个案例的轮数，默认3；每轮重新加载同一项目")
        if mode == "check":
            resource_parser.add_argument("--collect-only", action="store_true",
                                         help="只生成资源统计 Excel，不读写基线")
    return parser


def add_common_options(parser: argparse.ArgumentParser) -> None:
    common_options = parser.add_argument_group("通用参数")
    common.add_case_pack_option(common_options)
    common_options.add_argument(
        "--slicer", type=Path, default=common.DEFAULT_SLICER,
        help="要测试的 CrealityPrint.exe，默认使用 RelWithDebInfo 构建",
    )
    common_options.add_argument(
        "--work-dir", type=Path,
        help="保留输出的工作目录；默认使用临时目录",
    )
    common_options.add_argument(
        "--case", action="append", dest="selected_cases",
        help="只处理指定案例，可重复传入；默认处理全部案例",
    )
    common_options.add_argument(
        "--timeout", type=int, default=900,
        help="单个案例的一次切片超时秒数，默认 900",
    )


def add_performance_options(parser: argparse.ArgumentParser) -> None:
    performance_options = parser.add_argument_group("采样与性能参数")
    performance_options.add_argument(
        "--count", type=int, default=5,
        help="性能正式采样次数，默认 5",
    )
    performance_options.add_argument(
        "--threads", type=int,
        help="限制性能采集使用的 TBB 并行度；默认不限制",
    )


def add_module_options(parser: argparse.ArgumentParser, required: bool = True) -> None:
    parser.add_argument(
        "--module", choices=("support", "wall", "infill"), required=required,
        help="指定支撑、墙或填充模块；性能命令省略时处理全部性能案例",
    )


def validate_mode(parser: argparse.ArgumentParser, args: argparse.Namespace) -> None:
    if args.report_type == "gcode":
        if not args.case_packs:
            parser.error("G-code 不再使用默认项目基线；请用 gcode-compare，或显式指定外部诊断 --case-pack")
        if any(p.resolve() == common.DEFAULT_CASE_PACK.resolve() for p in args.case_packs):
            parser.error("项目案例包不维护 G-code 固定基线；请复制到外部诊断包后按需比较")
    if args.report_type == "resource":
        if getattr(args, "collect_only", False):
            if args.baseline_dir is not None:
                parser.error("--collect-only 不能同时使用 --baseline-dir")
            args.mode = "collect"
        if args.input is not None and args.manifest is not None:
            parser.error("--input 和 --manifest 不能同时使用")
        if args.manifest is None:
            args.manifest = common.DEFAULT_CASE_PACK / "manifest.json"
        if args.work_dir is None:
            parser.error("resource-test 需要 --work-dir 保存资源报表")
        if args.count is not None and args.count <= 0:
            parser.error("--count 必须大于0")
    if getattr(args, "seam_evidence", False) and args.work_dir is None:
        parser.error("--seam-evidence 需要 --work-dir，以永久保留失败轮的证据")
    if args.report_type == "performance":
        if args.count <= 0:
            parser.error("--count 必须大于 0")
        if args.threads is not None and args.threads <= 0:
            parser.error("--threads 必须大于 0")


def run_regression(parser: argparse.ArgumentParser, args: argparse.Namespace) -> int:
    manifest_path = args.manifest.resolve()
    executable = args.slicer.resolve()
    baseline_dir = (args.baseline_dir or manifest_path.parent).resolve()
    if not executable.is_file():
        parser.error(f"切片程序不存在：{executable}")

    try:
        cases = common.select_cases(
            common.load_manifest(manifest_path), args.selected_cases
        )
    except (OSError, ValueError, json.JSONDecodeError) as error:
        parser.error(str(error))

    if args.report_type in {"module", "performance"} and args.module:
        unsupported = [
            case["name"] for case in cases
            if args.module not in case.get("modules", [])
        ]
        if args.selected_cases and unsupported:
            parser.error(
                f"案例未声明支持 {args.module} 模块回归：{', '.join(unsupported)}"
            )
        cases = [
            case for case in cases if args.module in case.get("modules", [])
        ]
        if not cases:
            parser.error(f"manifest 中没有声明 {args.module} 模块回归案例")

    temporary = None
    if args.work_dir:
        work_root = args.work_dir.resolve()
        work_root.mkdir(parents=True, exist_ok=True)
    else:
        temporary = tempfile.TemporaryDirectory(prefix="creality-slice-regression-")
        work_root = Path(temporary.name)
    if args.mode == "record":
        baseline_dir.mkdir(parents=True, exist_ok=True)

    try:
        runners = {
            "gcode": fingerprint.run_gcode,
            "module": fingerprint.run_module,
            "performance": performance.run,
        }
        runner = runners[args.report_type]
        return runner(args, manifest_path, executable, baseline_dir, cases, work_root)
    except (OSError, subprocess.SubprocessError, ValueError, RuntimeError) as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 2
    finally:
        if temporary:
            temporary.cleanup()


def main(argv=None) -> int:
    configure_console()
    parser = create_parser()
    args = parser.parse_args(argv)
    if args.report_type == "gcode-compare":
        try:
            return fingerprint.compare_gcode_files(args.reference, args.candidate, args.result_json)
        except (OSError, ValueError) as error:
            print(f"ERROR: {error}", file=sys.stderr)
            return 2
    args.result_json = None
    validate_mode(parser, args)
    if args.report_type == "resource":
        import gui_resources
        try:
            return gui_resources.run(args, parser)
        except (OSError, ValueError, KeyError, TypeError) as error:
            print(f"ERROR: {error}", file=sys.stderr)
            return 2
    try:
        packs = common.case_packs(args)
        common.validate_work_dir(args.work_dir, packs)
        # Validate every pack before launching the first model.
        prepared = []
        for pack in packs:
            cases = common.pack_cases(pack, args.selected_cases, getattr(args, "module", None))
            prepared.append((pack, cases))
        summary = dict(command=args.command, packs=[], status="pending")
        result = 0
        total_runnable = 0
        total_skipped = 0
        for pack, cases in prepared:
            skipped = []
            if args.mode == "check":
                cases, skipped = common.split_baselines(pack, cases, args.report_type, getattr(args, "module", None))
            total_runnable += len(cases)
            total_skipped += len(skipped)
            entry = dict(pack=str(pack), selected_for_execution=[c['name'] for c in cases], skipped=skipped)
            summary['packs'].append(entry)
            for item in skipped:
                print(f"SKIP {pack.name}/{item['case']}: {item['reason']} {item.get('baseline', '')}")
            if not cases:
                entry.update(status="skipped", exit_code=0)
                continue
            run_args = copy.copy(args)
            run_args.selected_cases = [c['name'] for c in cases]
            run_args.manifest = pack / "manifest.json"
            run_args.baseline_dir = pack / "baselines"
            if args.work_dir:
                run_args.work_dir = args.work_dir / common.pack_key(pack)
                if run_args.work_dir.resolve().is_relative_to(pack):
                    raise ValueError("运行产物目录不能放入案例包内")
            code = run_regression(parser, run_args)
            entry.update(status="completed" if code == 0 else "failed", exit_code=code)
            result = max(result, code)
        summary.update(exit_code=result, runnable_cases=total_runnable, skipped_cases=total_skipped,
                       status="failed" if result else ("skipped" if not total_runnable else
                               ("completed_with_skips" if total_skipped else "completed")))
        print(f"\n汇总：可执行 {total_runnable} 例，跳过 {total_skipped} 例，状态 {summary['status']}")
        if not total_runnable:
            print("未执行测试：没有可运行案例；这不代表测试通过。")
        for entry in summary['packs']:
            for item in entry['skipped']:
                print(f"  跳过 {entry['pack']}/{item['case']}: {item['reason']}")
        if args.work_dir:
            common.write_json(args.work_dir.resolve() / 'case-pack-summary.json', summary)
        return result
    except (OSError, ValueError, json.JSONDecodeError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    sys.exit(main())
