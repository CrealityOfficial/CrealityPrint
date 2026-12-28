"""Checked byte layout and peak budget for complete group blocks."""
from dataclasses import dataclass

_MAX = (1 << 64) - 1


@dataclass(frozen=True)
class CompleteGroupCounts:
    nodes: int
    groups: int
    members: int
    frontiers: int
    boundaries: int


@dataclass(frozen=True)
class CompleteGroupLayout:
    raw_bytes: int
    span_bytes: int
    group_word_offset: int
    member_word_offset: int
    frontier_word_offset: int
    boundary_word_offset: int
    total_words: int


@dataclass(frozen=True)
class BudgetAssessment:
    total_bytes: int
    fits: bool
    available_candidate_bytes: int


def _uint(value):
    if not isinstance(value, int) or isinstance(value, bool) or value < 0:
        raise ValueError("expected a nonnegative integer")
    if value > _MAX:
        raise OverflowError("uint64 overflow")
    return value


def _add(a, b):
    result = a + b
    if result > _MAX:
        raise OverflowError("uint64 overflow")
    return result


def layout(counts, alignment):
    nodes, groups, members, frontiers, boundaries = map(_uint, (counts.nodes, counts.groups, counts.members, counts.frontiers, counts.boundaries))
    alignment = _uint(alignment)
    if (not alignment or alignment % 4 or nodes > 32768 or groups > members or members > nodes
            or frontiers > 1048576 or boundaries > 1048576 or (groups == 0) != (members == 0)
            or (members == 0 and (frontiers or boundaries))):
        raise ValueError("invalid complete group counts or alignment")
    group = 24
    member = _add(group, groups * 4)
    frontier = _add(member, members * 5)
    boundary = _add(frontier, frontiers * 5)
    total = _add(boundary, boundaries * 9)
    raw = total * 4
    remainder = raw % alignment
    span = _add(raw, alignment - remainder) if remainder else raw
    return CompleteGroupLayout(raw, span, group, member, frontier, boundary, total)


def budget_assessment(fixed_bytes, candidate_cache_bytes, old_result_bytes, pending_retired_bytes, budget_bytes):
    fixed, candidate, old, pending, budget = map(_uint, (fixed_bytes, candidate_cache_bytes, old_result_bytes, pending_retired_bytes, budget_bytes))
    if budget not in (32 * 1024 * 1024, 64 * 1024 * 1024, 128 * 1024 * 1024):
        raise ValueError("budget must be 32, 64 or 128 MiB")
    occupied = _add(_add(fixed, old), pending)
    total = _add(occupied, candidate)
    return BudgetAssessment(total, total <= budget, max(0, budget - occupied))
