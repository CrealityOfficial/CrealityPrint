#pragma once
#include <cstdint>
#include <limits>
#include <stdexcept>

namespace Slic3r::GUI::PageHoverTest::complete_group {
struct CompleteGroupCounts { uint64_t nodes, groups, members, frontiers, boundaries; };
struct CompleteGroupLayout {
    uint64_t raw_bytes, span_bytes, group_word_offset, member_word_offset;
    uint64_t frontier_word_offset, boundary_word_offset, total_words;
};
struct BudgetAssessment { uint64_t total_bytes; bool fits; uint64_t available_candidate_bytes; };

inline uint64_t checked_add(uint64_t a, uint64_t b) {
    if (b > std::numeric_limits<uint64_t>::max() - a)
        throw std::overflow_error("uint64 overflow");
    return a + b;
}

inline CompleteGroupLayout complete_group_layout(CompleteGroupCounts c, uint64_t alignment) {
    if (!alignment || alignment % 4 || c.nodes > 32768 || c.groups > c.members || c.members > c.nodes ||
        c.frontiers > 1048576 || c.boundaries > 1048576 || (c.groups == 0) != (c.members == 0) ||
        (c.members == 0 && (c.frontiers || c.boundaries)))
        throw std::invalid_argument("invalid complete group counts or alignment");
    const uint64_t group = 24;
    const auto member = checked_add(group, c.groups * 4);
    const auto frontier = checked_add(member, c.members * 5);
    const auto boundary = checked_add(frontier, c.frontiers * 5);
    const auto total = checked_add(boundary, c.boundaries * 9);
    const auto raw = total * 4;
    const auto remainder = raw % alignment;
    const auto span = remainder ? checked_add(raw, alignment - remainder) : raw;
    return {raw, span, group, member, frontier, boundary, total};
}

inline BudgetAssessment budget_assessment(uint64_t fixed_bytes, uint64_t candidate_cache_bytes,
    uint64_t old_result_bytes, uint64_t pending_retired_bytes, uint64_t budget_bytes) {
    if (budget_bytes != 32ULL*1024*1024 && budget_bytes != 64ULL*1024*1024 && budget_bytes != 128ULL*1024*1024)
        throw std::invalid_argument("budget must be 32, 64 or 128 MiB");
    const auto occupied = checked_add(checked_add(fixed_bytes, old_result_bytes), pending_retired_bytes);
    const auto total = checked_add(occupied, candidate_cache_bytes);
    return {total, total <= budget_bytes, occupied < budget_bytes ? budget_bytes - occupied : 0};
}
}
