"""Portable resource-only entry; no imports of other automation runners."""
import argparse
import sys
from pathlib import Path

sys.dont_write_bytecode = True
import gui_resources


def default_manifest(directory):
    """Support the existing engine layout and the flat portable tests folder."""
    candidates = (directory / 'manifest.json', directory / 'develop-case-packs/manifest.json', directory / 'baseline/manifest.json',
                  directory.parent / 'engine_test/develop-case-packs/manifest.json',
                  directory.parent / 'engine_test/baseline/manifest.json')
    return next((path for path in candidates if path.is_file()), None)


def create_parser():
    parser = argparse.ArgumentParser(description="切片资源测试")
    commands = parser.add_subparsers(dest="command", required=True)
    for command, mode in (("resource-record", "record"), ("resource-test", "check")):
        child = commands.add_parser(command)
        child.set_defaults(mode=mode, report_type="resource")
        child.add_argument("--manifest", type=Path)
        child.add_argument("--input", type=Path)
        child.add_argument("--slicer", type=Path, default=Path("build_Release/src/Release/CrealityPrint.exe"))
        child.add_argument("--work-dir", type=Path, required=True)
        child.add_argument("--baseline-dir", type=Path)
        child.add_argument("--case", dest="selected_cases", action="append")
        child.add_argument("--count", type=int, default=3)
        child.add_argument("--timeout", type=int, default=900)
        if mode == "check":
            child.add_argument("--collect-only", action="store_true")
    return parser


def main(argv=None):
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8", errors="replace")
    parser = create_parser()
    args = parser.parse_args(argv)
    if args.input is not None and args.manifest is not None:
        parser.error("--input 和 --manifest 不能同时使用")
    if getattr(args, "collect_only", False):
        if args.baseline_dir is not None:
            parser.error("--collect-only 不能同时使用 --baseline-dir")
        args.mode = "collect"
    if args.count <= 0:
        parser.error("--count 必须大于0")
    if args.manifest is None:
        directory = Path(__file__).resolve().parent
        args.manifest = default_manifest(directory)
        if args.manifest is None:
            if args.input is None:
                parser.error('没有找到模型清单；请用 --input 指定文件或目录，或用 --manifest 指定原 JSON')
            # --input does not read a manifest. Its implicit baseline directory
            # belongs beside this portable entry, not an invented engine folder.
            args.manifest = directory / 'manifest.json'
    try:
        return gui_resources.run(args, parser)
    except (OSError, ValueError, KeyError, TypeError) as error:
        print(f"错误：{error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
