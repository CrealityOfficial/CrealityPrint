"""同轮接缝证据管理；证据不是基线，不参与 G-code 指纹计算。"""
from pathlib import Path
import json
import os
import re
import shutil
import uuid


def create(work_root: Path, case_name: str) -> Path:
    directory = work_root / case_name / "seam-evidence" / uuid.uuid4().hex
    directory.mkdir(parents=True, exist_ok=False)
    return directory.resolve()


def environment(directory: Path | None) -> dict:
    env = os.environ.copy()
    env.pop("CREALITY_SEAM_EVIDENCE_DIR", None)
    if directory is not None:
        env["CREALITY_SEAM_EVIDENCE_DIR"] = str(directory.resolve())
    return env


def validate(directory: Path) -> None:
    if (directory / "errors.log").exists():
        raise RuntimeError(f"接缝留证失败，证据已保留：{directory}")
    inputs = list(directory.glob("plate-*-object-*/input.json"))
    if not inputs:
        raise RuntimeError(
            f"没有接缝快照：程序可能未启用诊断构建，或未经过接缝计算。目录：{directory}"
        )
    # Candidate files can be hundreds of MB; check existence/size, not parse all.
    for path in inputs:
        aligned = path.with_name("aligned.json")
        if path.stat().st_size == 0 or not aligned.is_file() or aligned.stat().st_size == 0:
            raise RuntimeError(f"跨层候选快照不完整：{path.parent}")
    loops = list(directory.glob("plate-*-object-*/loop-*.json"))
    if not loops:
        raise RuntimeError(f"没有首层实际闭环记录，无法用于当前接缝重放：{directory}")
    for path in loops:
        value = json.loads(path.read_text(encoding="utf-8"))
        if value.get("schema") != 2 or not value.get("complete"):
            raise RuntimeError(f"实际闭环记录不完整：{path}")
        for phase in ("input", "output"):
            if not value.get(phase, {}).get("paths"):
                raise RuntimeError(f"实际闭环缺少 {phase} 路径：{path}")
            if any("fitting" not in p or "xyz" not in p for p in value[phase]["paths"]):
                raise RuntimeError(f"实际闭环缺少弧线或三维边车字段：{path}")


def discard_success(directory: Path) -> None:
    resolved = directory.resolve()
    if resolved.parent.name != "seam-evidence" or not re.fullmatch(r"[0-9a-f]{32}", resolved.name):
        raise RuntimeError(f"拒绝清理非本轮留证目录：{resolved}")
    if directory.is_symlink() or directory.parent.is_symlink():
        raise RuntimeError(f"拒绝清理符号链接留证目录：{directory}")
    shutil.rmtree(resolved)
