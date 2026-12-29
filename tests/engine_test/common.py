#!/usr/bin/env python3
"""回归、稳定性和性能脚本共享的基础能力。"""

from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path


SCHEMA_VERSION = 1
SCRIPT_PATH = Path(__file__).resolve()
ENGINE_TEST_ROOT = SCRIPT_PATH.parent
PROJECT_ROOT = SCRIPT_PATH.parents[2]
DEFAULT_CASE_PACK = ENGINE_TEST_ROOT / "develop-case-packs"
DEFAULT_SLICER = (
    PROJECT_ROOT / "build_Release" / "src" / "RelWithDebInfo" / "CrealityPrint.exe"
)
DEFAULT_TRACY_TOOLS = PROJECT_ROOT / "tools" / "tracy-windows-0.13.1"


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as source:
        for chunk in iter(lambda: source.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def load_manifest(path: Path) -> dict:
    with path.open("r", encoding="utf-8") as source:
        manifest = json.load(source)
    if not isinstance(manifest.get("cases"), list) or not manifest["cases"]:
        raise ValueError("manifest 必须包含非空的 cases 数组")
    return manifest


def select_cases(manifest: dict, selected_names: list[str] | None) -> list[dict]:
    cases = [
        case for case in manifest["cases"]
        if not selected_names or case["name"] in selected_names
    ]
    if not cases:
        raise ValueError("没有选中任何案例")
    return cases


def resolve_from(base: Path, value: str) -> Path:
    path = Path(os.path.expandvars(value)).expanduser()
    return path if path.is_absolute() else (base / path).resolve()


def add_case_pack_option(parser) -> None:
    parser.add_argument(
        "--case-pack", type=Path, action="append", dest="case_packs",
        help="案例包目录，可重复指定；指定后替代默认仓库案例包",
    )


def case_packs(args) -> list[Path]:
    packs = [p.resolve() for p in (args.case_packs or [DEFAULT_CASE_PACK])]
    if len(set(packs)) != len(packs):
        raise ValueError("同一个案例包不能重复指定")
    return packs


def pack_key(pack: Path) -> str:
    # Same folder names/case IDs in different packs must never share artifacts.
    return pack.name + "-" + hashlib.sha256(str(pack).encode()).hexdigest()[:10]


def pack_cases(pack: Path, selected=None, module=None) -> list[dict]:
    manifest = load_manifest(pack / "manifest.json")
    names = [c["name"] for c in manifest["cases"]]
    if len(set(names)) != len(names):
        raise ValueError(f"案例名称重复：{pack}")
    for name in names:
        if not name or name in (".", "..") or any(c in name for c in '/\\:<>"|?*'):
            raise ValueError(f"非法案例名称：{name!r}")
    if selected and set(selected) - set(names):
        raise ValueError(f"案例包 {pack} 没有案例：{sorted(set(selected)-set(names))}")
    cases = select_cases(manifest, selected)
    if module:
        if selected and any(module not in c.get("modules", []) for c in cases):
            raise ValueError(f"选中案例不支持模块 {module}：{pack}")
        cases = [c for c in cases if module in c.get("modules", [])]
    if not cases:
        raise ValueError(f"案例包无适用案例：{pack}")
    for case in cases:
        model = resolve_from(pack, case["input"])
        if Path(case["input"]).is_absolute() or not model.is_relative_to(pack):
            raise ValueError(f"案例输入必须位于包内：{case['input']}")
        if not model.is_file():
            raise FileNotFoundError(f"案例输入不存在：{model}")
        if case.get("input_sha256") and sha256_file(model) != case["input_sha256"]:
            raise ValueError(f"案例输入SHA-256不匹配：{model}")
    return cases


def preflight_baselines(pack: Path, cases: list[dict], kind: str, module=None) -> None:
    suffix = {"gcode": "gcode", "module": "module",
              "performance": "performance"}[kind]
    for case in cases:
        if kind == "performance" and not case.get("performance"):
            continue
        path = pack / "baselines" / f"{case['name']}.{suffix}-baseline.json"
        if not path.is_file():
            raise FileNotFoundError(f"缺少审核基线（不会自动建立）：{path}")
        if kind == "module" and module_baseline_entry(read_json(path), module) is None:
            raise FileNotFoundError(f"模块基线文件缺少 {module} 模块：{path}")


def split_baselines(pack, cases, kind, module=None):
    suffix = {"gcode": "gcode", "module": "module",
              "performance": "performance"}[kind]
    runnable, skipped = [], []
    for case in cases:
        if kind == "performance" and not case.get("performance"):
            skipped.append(dict(case=case['name'], reason="no_performance_metrics"))
            continue
        path = pack / "baselines" / f"{case['name']}.{suffix}-baseline.json"
        if path.is_file():
            if kind == "module" and module_baseline_entry(read_json(path), module) is None:
                skipped.append(dict(case=case['name'], reason="missing_module_baseline", module=module, baseline=str(path)))
            else:
                runnable.append(case)
        else:
            skipped.append(dict(case=case['name'], reason="missing_baseline", baseline=str(path)))
    return runnable, skipped


def module_baseline_entry(document: dict, module: str) -> dict | None:
    if not isinstance(document, dict) or document.get("schema_version") != 2:
        raise ValueError("模块基线必须使用统一文件的 schema_version=2")
    modules = document.get("modules")
    if not isinstance(modules, dict):
        raise ValueError("模块基线缺少 modules 分组")
    if module not in modules:
        return None
    entry = modules[module]
    if not isinstance(entry, dict) or any(not isinstance(entry.get(k), dict) for k in ("input_fingerprints", "output_fingerprints")):
        raise ValueError(f"模块基线 {module} 的输入/输出指纹格式无效")
    return entry


def validate_work_dir(work_dir, packs) -> None:
    if work_dir and any(work_dir.resolve().is_relative_to(pack) for pack in packs):
        raise ValueError("运行产物目录不能放入案例包内")


def input_conditions(case: dict, model: Path) -> dict:
    return {
        "schema": SCHEMA_VERSION,
        "case": case["name"],
        "input": case["input"],
        "input_sha256": sha256_file(model),
        "plate": case.get("plate", 0),
        "args": case.get("args", []),
    }


def compare_conditions(expected: dict, actual: dict) -> list[str]:
    differences = []
    for field in ("input_sha256", "plate", "args"):
        if expected.get(field) != actual.get(field):
            differences.append(
                f"{field}: 基线 {expected.get(field)!r}，当前 {actual.get(field)!r}"
            )
    return differences


def read_json(path: Path) -> dict:
    return json.loads(path.read_text(encoding="utf-8"))


def write_json(path: Path, value: dict) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(
        json.dumps(value, indent=2, ensure_ascii=False) + "\n",
        encoding="utf-8",
    )
