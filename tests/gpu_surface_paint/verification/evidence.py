"""Strict readers shared by the offline regression verifier (standard library only)."""

from __future__ import annotations

import hashlib
import json
import math
from pathlib import Path


class EvidenceError(ValueError):
    pass


def _unique_object(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise EvidenceError("duplicate JSON key: " + key)
        result[key] = value
    return result


def _invalid_constant(value):
    raise EvidenceError("non-finite JSON number: " + value)


def read_json(path: Path):
    try:
        return json.loads(path.read_text(encoding="utf-8-sig"),
                          object_pairs_hook=_unique_object,
                          parse_constant=_invalid_constant)
    except (OSError, UnicodeError, ValueError, RecursionError) as exc:
        raise EvidenceError(str(exc)) from exc


def sha256_file(path: Path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def integer(value, minimum=0):
    return type(value) is int and value >= minimum


def number(value, minimum=0):
    return (type(value) in (int, float) and math.isfinite(value)
            and value >= minimum)


class Findings:
    """Bound diagnostic size without turning a large corrupt log into a pass."""

    def __init__(self):
        self.items = []
        self.failed = 0
        self.incomplete = 0

    def add(self, code, message, test=None, severity="failed"):
        if severity == "incomplete":
            self.incomplete += 1
        else:
            self.failed += 1
        if len(self.items) < 200:
            item = {"code": code, "severity": severity, "message": str(message)}
            if test is not None:
                item["test"] = test
            self.items.append(item)

    @property
    def status(self):
        return "failed" if self.failed else "incomplete" if self.incomplete else "passed"
