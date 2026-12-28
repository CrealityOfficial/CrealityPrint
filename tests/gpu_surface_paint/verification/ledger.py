"""Reconstruct instrumented GL buffer lifetimes, rather than trusting last=0.

These are requested GL buffer bytes on instrumented threads, not driver residency
or total VRAM. A fresh test process must finish with every observed lifetime
deleted and each instrumented thread's accounting at zero.
"""

from __future__ import annotations

import re
from collections import defaultdict
from pathlib import Path

try:
    from .evidence import sha256_file
except ImportError:
    from evidence import sha256_file


_TOKEN = re.compile(r"(?:^|\s)([A-Za-z_][A-Za-z_0-9]*)=([^\s]+)")
_UINT64_MAX = (1 << 64) - 1
_FIELDS = ("allocation_requested_count", "delete_requested_count",
           "tracked_live_samples", "unavailable_samples",
           "first_tracked_live_bytes", "peak_tracked_live_bytes", "last_tracked_live_bytes")


def inspect_ledger(path: Path, findings, test_id: str, expected_processes=1):
    live = {}
    seen = set()
    active_buffers = {}
    totals = defaultdict(int)
    sequences = {}
    processes = set()
    allocations = deletions = unavailable = samples = 0
    first = peak = last = None
    digest = None
    size = None
    start_issues = findings.failed + findings.incomplete

    def bad(code, message):
        findings.add("ledger_" + code, message, test_id)

    try:
        digest = sha256_file(path)
        size = path.stat().st_size
        with path.open("r", encoding="utf-8-sig", errors="strict") as stream:
            for line_number, line in enumerate(stream, 1):
                if "phase=gpu_paint_buffer_lifetime" not in line:
                    continue
                pairs = _TOKEN.findall(line)
                fields = dict(pairs)
                # The plural diagnostic phase is not an allocation event.
                if fields.get("phase") != "gpu_paint_buffer_lifetime":
                    continue
                if len(fields) != len(pairs):
                    bad("duplicate_field", "duplicate trace field at line %d" % line_number)
                    continue
                try:
                    values = {}
                    for name in ("pid", "tid", "seq", "lifetime", "buffer_id", "bytes", "tracked_live_bytes"):
                        token = fields[name]
                        if not token.isascii() or not token.isdecimal():
                            raise ValueError("invalid " + name)
                        values[name] = int(token)
                        if values[name] >= _UINT64_MAX:
                            if name == "tracked_live_bytes":
                                unavailable += 1
                            raise ValueError("unavailable/overflow " + name)
                    if any(values[name] == 0 for name in ("pid", "seq", "lifetime", "buffer_id")):
                        raise ValueError("zero event identity")
                except (KeyError, ValueError) as exc:
                    bad("decode", "line %d: %s" % (line_number, exc))
                    continue
                owner = (values["pid"], values["tid"])
                key = owner + (values["lifetime"],)
                buffer_key = owner + (values["buffer_id"],)
                processes.add(values["pid"])
                seq = values["seq"]
                if seq <= sequences.get(owner, -1):
                    bad("sequence", "non-increasing trace sequence at line %d" % line_number)
                sequences[owner] = seq
                result = fields.get("result")
                if result == "allocation_requested":
                    allocations += 1
                    if fields.get("scope") != "instrumented_gl_thread":
                        bad("scope", "allocation lacks instrumented GL thread scope at line %d" % line_number)
                    if key in seen or buffer_key in active_buffers:
                        bad("duplicate_lifetime", "duplicate lifetime or simultaneously live buffer at line %d" % line_number)
                    else:
                        seen.add(key)
                        live[key] = (values["buffer_id"], values["bytes"])
                        active_buffers[buffer_key] = key
                        totals[owner] += values["bytes"]
                elif result == "delete_requested":
                    deletions += 1
                    expected = live.pop(key, None)
                    if expected is None:
                        bad("unpaired_delete", "deletion has no live allocation at line %d" % line_number)
                    else:
                        active_buffers.pop(owner + (expected[0],), None)
                        totals[owner] -= expected[1]
                        if expected != (values["buffer_id"], values["bytes"]):
                            bad("delete_mismatch", "buffer or byte size changed at line %d" % line_number)
                else:
                    bad("result", "unknown lifetime result at line %d" % line_number)
                tracked = values["tracked_live_bytes"]
                samples += 1
                if first is None:
                    first = tracked
                peak = tracked if peak is None else max(peak, tracked)
                last = tracked
                if totals[owner] != tracked:
                    bad("accounting", "line %d reports %d bytes, reconstructed %d" %
                        (line_number, tracked, totals[owner]))
    except (OSError, UnicodeError) as exc:
        bad("read", str(exc))

    if not allocations or not deletions:
        bad("missing_events", "real GL evidence needs nonempty allocation and deletion events")
    if len(processes) != expected_processes:
        bad("process_scope", "expected %d fresh process, observed %d" % (expected_processes, len(processes)))
    if live or active_buffers or any(totals.values()) or last != 0 or allocations != deletions:
        bad("scope_end", "scope did not end at zero with every lifetime deleted")
    result = {
        "status": "available", "source_sha256": digest, "source_bytes": size,
        "allocation_requested_count": allocations, "delete_requested_count": deletions,
        "tracked_live_samples": samples, "unavailable_samples": unavailable,
        "first_tracked_live_bytes": first, "peak_tracked_live_bytes": peak,
        "last_tracked_live_bytes": last, "processes": sorted(processes),
        "instrumented_threads": len(totals), "remaining_lifetimes": len(live),
        "scope_end_zero": not live and not any(totals.values()) and last == 0,
        "verification_passed": findings.failed + findings.incomplete == start_issues,
        "measurement_scope": "instrumented requested GL buffer bytes; not driver residency or total VRAM",
    }
    return result


def compare_declared(declared, actual, findings, test_id, label):
    if not isinstance(declared, dict):
        findings.add("ledger_summary_missing", label + " missing", test_id, "incomplete")
        return
    if declared.get("status") != "available":
        findings.add("ledger_summary_status", label + " does not claim actual allocation events", test_id)
    for field in _FIELDS + ("source_bytes", "source_sha256"):
        expected = actual[field]
        value = declared.get(field)
        equal = (isinstance(value, str) and value.lower() == expected
                 if field == "source_sha256" else type(value) is type(expected) and value == expected)
        if not equal:
            findings.add("ledger_summary_mismatch", "%s %s disagrees with trace" % (label, field), test_id)
