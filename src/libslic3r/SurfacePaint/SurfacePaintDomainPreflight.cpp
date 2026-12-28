#include "SurfacePaintDomainPreflight.hpp"
#include "SurfacePaintSelectorRootOrder.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <numeric>
#include <utility>
#include <vector>

namespace Slic3r {
namespace {

// Preflight v1 uses fixed logical units so admission remains reproducible
// across GL drivers and C++ allocators. A later physical-page package may add
// a separate hardware residency estimate without changing these units.
constexpr uint64_t kAccountedGpuRootBytes   = 16u;
constexpr uint64_t kAccountedGpuNodeBytes   = 32u;
constexpr uint64_t kAccountedCpuStoreBytes  = 128u;
constexpr uint64_t kAccountedCpuVolumeBytes = 128u;
constexpr uint64_t kAccountedCpuNodeBytes   = 64u;

uint64_t saturating_add(uint64_t lhs, uint64_t rhs)
{
    return rhs > std::numeric_limits<uint64_t>::max() - lhs ? std::numeric_limits<uint64_t>::max() : lhs + rhs;
}

uint64_t saturating_multiply(uint64_t lhs, uint64_t rhs)
{
    return lhs != 0u && rhs > std::numeric_limits<uint64_t>::max() / lhs ? std::numeric_limits<uint64_t>::max() : lhs * rhs;
}

SurfacePaintState legacy_state_to_surface_paint(uint64_t state);

bool validate_exact_legacy_segment(
    const std::vector<bool>& bits, size_t begin, size_t end,
    uint32_t facet_id, PaintDomainPreflightReport& report,
    std::vector<uint8_t>& parents_remaining,
    const PaintDomainPreflightCancelCallback& cancel)
{
    size_t position = begin;
    parents_remaining.clear();
    const auto fail = [&](PaintDomainPreflightFailure failure) {
        if (report.failure == PaintDomainPreflightFailure::None) {
            report.failure = failure;
            report.first_rejected_facet = facet_id;
        }
        return false;
    };
    // A nibble batch also bounds cancellation in a long state-extension run,
    // where waiting for the next complete node would not be sufficient.
    size_t nibbles_since_cancel_check = 0u;
    const auto read_nibble = [&](uint8_t& out) {
        if (cancel && ++nibbles_since_cancel_check >= 1024u) {
            nibbles_since_cancel_check = 0u;
            if (cancel())
                return fail(PaintDomainPreflightFailure::Cancelled);
        }
        if (position > end || end - position < 4u)
            return false;
        uint8_t value = 0u;
        for (uint8_t bit = 0u; bit < 4u; ++bit)
            value |= static_cast<uint8_t>(
                bits[position++] ? uint8_t{1u} << bit : 0u);
        out = value;
        return true;
    };

    bool root_complete = false;
    while (!root_complete) {
        if (parents_remaining.size() >
            std::numeric_limits<uint16_t>::max())
            return fail(PaintDomainPreflightFailure::MaxDepthExceeded);

        uint8_t code = 0u;
        if (!read_nibble(code))
            return fail(PaintDomainPreflightFailure::CorruptLegacyBitstream);
        report.source_node_count =
            saturating_add(report.source_node_count, 1u);
        if (report.source_node_count ==
            std::numeric_limits<uint64_t>::max())
            return fail(PaintDomainPreflightFailure::MaxNodesExceeded);
        report.max_depth = (std::max)(
            report.max_depth,
            static_cast<uint16_t>(parents_remaining.size()));

        const uint8_t split_sides = code & 0x03u;
        bool node_complete = split_sides == 0u;
        if (split_sides != 0u) {
            const uint8_t special_side = code >> 2u;
            if (special_side > 2u ||
                (split_sides == 3u && special_side != 0u))
                return fail(
                    PaintDomainPreflightFailure::CorruptLegacyBitstream);
            if (split_sides != 3u)
                report.topology_normalized = true;
            parents_remaining.push_back(
                static_cast<uint8_t>(split_sides + 1u));
        } else {
            uint64_t state = code >> 2u;
            if (state == 3u) {
                uint64_t extension_count = 0u;
                uint8_t extension = 0u;
                do {
                    if (!read_nibble(extension))
                        return fail(
                            PaintDomainPreflightFailure::
                                CorruptLegacyBitstream);
                    if (extension == 0x0fu) {
                        if (extension_count >
                            (std::numeric_limits<uint64_t>::max() - 3u) /
                                15u)
                            return fail(
                                PaintDomainPreflightFailure::
                                    CorruptLegacyBitstream);
                        ++extension_count;
                    }
                } while (extension == 0x0fu);
                state = 3u + extension_count * 15u + extension;
            }
            if (!surface_paint_state_is_valid(
                    legacy_state_to_surface_paint(state)))
                return fail(PaintDomainPreflightFailure::UnsupportedState);
        }

        // A leaf completes itself immediately. Completing the last child also
        // completes its parent, which may recursively complete ancestors. A
        // split node is deliberately not charged to its parent until all of
        // its own children have been consumed.
        while (node_complete) {
            if (parents_remaining.empty()) {
                root_complete = true;
                break;
            }
            uint8_t& remaining = parents_remaining.back();
            if (remaining == 0u)
                return fail(
                    PaintDomainPreflightFailure::CorruptLegacyBitstream);
            --remaining;
            if (remaining != 0u)
                break;
            parents_remaining.pop_back();
        }
    }

    return position == end ? true :
        fail(PaintDomainPreflightFailure::CorruptLegacyBitstream);
}

SurfacePaintState legacy_state_to_surface_paint(uint64_t state)
{
    return surface_paint_state_code_is_valid(state) ?
        static_cast<SurfacePaintState>(state) : SurfacePaintState::Invalid;
}

class LegacyTreeReader
{
public:
    LegacyTreeReader(const std::vector<bool>&                     bits,
                     size_t                                       begin,
                     size_t                                       end,
                     uint32_t                                     facet_id,
                     const PaintDomainBudget&                     budget,
                     PaintDomainPreflightReport&                  report,
                     SurfacePaintHostVector<SurfacePaintHierarchyNodeSnapshot>& nodes)
        : m_bits(bits), m_position(begin), m_end(end), m_facet_id(facet_id), m_budget(budget), m_report(report), m_nodes(nodes)
    {}

    bool parse()
    {
        return parse_node(surface_paint_root_cell_key(m_facet_id)) && m_position == m_end;
    }

private:
    bool fail(PaintDomainPreflightFailure failure)
    {
        if (m_report.failure == PaintDomainPreflightFailure::None) {
            m_report.failure              = failure;
            m_report.first_rejected_facet = m_facet_id;
        }
        return false;
    }

    bool read_nibble(uint8_t& out)
    {
        if (m_position > m_end || m_end - m_position < 4u)
            return fail(PaintDomainPreflightFailure::CorruptLegacyBitstream);
        uint8_t value = 0u;
        for (uint8_t bit = 0u; bit < 4u; ++bit)
            value |= static_cast<uint8_t>(m_bits[m_position++] ? uint8_t{1u} << bit : 0u);
        out = value;
        return true;
    }

    bool count_node(uint16_t depth)
    {
        m_report.source_node_count     = saturating_add(m_report.source_node_count, 1u);
        m_report.max_depth             = (std::max)(m_report.max_depth, depth);
        if (m_report.source_node_count == std::numeric_limits<uint64_t>::max())
            return fail(PaintDomainPreflightFailure::MaxNodesExceeded);
        return true;
    }

    bool parse_node(const SurfacePaintCellKey& key)
    {
        uint8_t code = 0u;
        if (!read_nibble(code) || !count_node(key.level))
            return false;

        const uint64_t count = m_report.source_node_count;
        if (count > m_budget.max_nodes)
            return fail(PaintDomainPreflightFailure::MaxNodesExceeded);
        if (saturating_add(kAccountedCpuStoreBytes + kAccountedCpuVolumeBytes,
                saturating_multiply(count, kAccountedCpuNodeBytes)) > m_budget.max_cpu_bytes)
            return fail(PaintDomainPreflightFailure::CpuBudgetExceeded);
        const uint8_t split_sides = code & 0x03u;
        if (split_sides == 0u) {
            uint64_t state = code >> 2u;
            if (state == 3u) {
                uint64_t extension_count = 0u;
                uint8_t  extension       = 0u;
                do {
                    if (!read_nibble(extension))
                        return false;
                    if (extension == 0x0fu) {
                        if (extension_count > (std::numeric_limits<uint64_t>::max() - 3u) / 15u)
                            return fail(PaintDomainPreflightFailure::CorruptLegacyBitstream);
                        ++extension_count;
                    }
                } while (extension == 0x0fu);
                state = 3u + extension_count * 15u + extension;
            }

            const SurfacePaintState normalized_state = legacy_state_to_surface_paint(state);
            if (!surface_paint_state_is_valid(normalized_state))
                return fail(PaintDomainPreflightFailure::UnsupportedState);
            m_nodes.push_back({key, SurfacePaintHierarchyNodeKind::Uniform, normalized_state});
            return true;
        }

        const uint8_t special_side = code >> 2u;
        SurfacePaintSubdivision split;
        if (!surface_paint_subdivision_from_selector(split_sides, special_side, split))
            return fail(PaintDomainPreflightFailure::CorruptLegacyBitstream);
        if (key.level >= m_budget.max_depth)
            return fail(PaintDomainPreflightFailure::MaxDepthExceeded);
        m_report.topology_normalized |= split != SurfacePaintSubdivision::Red;
        const auto parent = m_nodes.size();
        m_nodes.push_back({key, SurfacePaintHierarchyNodeKind::Mixed, SurfacePaintState::Invalid, split});
        SurfacePaintState first_state = SurfacePaintState::Invalid;
        bool fold = true;
        for (int child = split_sides; child >= 0; --child) {
            SurfacePaintCellKey child_key;
            const auto index = m_nodes.size();
            if (!surface_paint_child_cell_key(key, static_cast<SurfacePaintChild>(child), child_key) || !parse_node(child_key))
                return false;
            if (child == split_sides) first_state = m_nodes[index].state;
            fold &= m_nodes[index].kind == SurfacePaintHierarchyNodeKind::Uniform && m_nodes[index].state == first_state;
        }
        if (fold) {
            m_nodes.resize(parent + 1);
            m_nodes[parent] = {key, SurfacePaintHierarchyNodeKind::Uniform, first_state};
        }
        return true;
    }

    const std::vector<bool>&                     m_bits;
    size_t                                       m_position = 0u;
    size_t                                       m_end      = 0u;
    uint32_t                                     m_facet_id = 0u;
    const PaintDomainBudget&                     m_budget;
    PaintDomainPreflightReport&                  m_report;
    SurfacePaintHostVector<SurfacePaintHierarchyNodeSnapshot>& m_nodes;
};

PaintDomainPreflightResult reject(PaintDomainPreflightFailure failure,
                                  PaintDomainPreflightReport& report,
                                  PaintDomainPreflightReport& out_report)
{
    if (report.failure == PaintDomainPreflightFailure::None)
        report.failure = failure;
    out_report = report;
    return PaintDomainPreflightResult::LegacyWholeVolume;
}

} // namespace

PaintDomainBudget PaintDomainBudget::unlimited() { return {}; }

const char* paint_domain_preflight_failure_name(PaintDomainPreflightFailure failure)
{
    switch (failure) {
    case PaintDomainPreflightFailure::None: return "None";
    case PaintDomainPreflightFailure::InvalidInput: return "InvalidInput";
    case PaintDomainPreflightFailure::CorruptLegacyBitstream: return "CorruptLegacyBitstream";
    case PaintDomainPreflightFailure::UnsupportedState: return "UnsupportedState";
    case PaintDomainPreflightFailure::InexactLegacyTopology: return "InexactLegacyTopology";
    case PaintDomainPreflightFailure::MaxDepthExceeded: return "MaxDepthExceeded";
    case PaintDomainPreflightFailure::MaxNodesExceeded: return "MaxNodesExceeded";
    case PaintDomainPreflightFailure::CpuBudgetExceeded: return "CpuBudgetExceeded";
    case PaintDomainPreflightFailure::GpuBudgetExceeded: return "GpuBudgetExceeded";
    case PaintDomainPreflightFailure::NormalizationExpansionExceeded: return "NormalizationExpansionExceeded";
    case PaintDomainPreflightFailure::StoreRejected: return "StoreRejected";
    case PaintDomainPreflightFailure::Cancelled: return "Cancelled";
    }
    return "Unknown";
}

PaintDomainPreflightFailure surface_paint_validate_exact_legacy_volume(
    const SurfacePaintLegacyVolumeInput& input,
    PaintDomainPreflightReport& out_report)
{
    return surface_paint_validate_exact_legacy_volume(input, out_report, {});
}

PaintDomainPreflightFailure surface_paint_validate_exact_legacy_volume(
    const SurfacePaintLegacyVolumeInput& input,
    PaintDomainPreflightReport& out_report,
    const PaintDomainPreflightCancelCallback& cancel)
{
    PaintDomainPreflightReport report;
    if (cancel && cancel()) {
        report.failure = PaintDomainPreflightFailure::Cancelled;
        out_report = report;
        return report.failure;
    }
    if (input.volume_id == kSurfacePaintInvalidVolumeId ||
        input.facet_count == 0u ||
        !surface_paint_state_is_valid(input.default_state) ||
        input.legacy_data == nullptr) {
        report.failure = PaintDomainPreflightFailure::InvalidInput;
        out_report = report;
        return report.failure;
    }

    const auto& mappings = input.legacy_data->triangles_to_split;
    const auto& bits = input.legacy_data->bitstream;
    if ((mappings.empty() && !bits.empty()) ||
        (!mappings.empty() && bits.empty())) {
        report.failure =
            PaintDomainPreflightFailure::CorruptLegacyBitstream;
        out_report = report;
        return report.failure;
    }

    uint32_t previous_facet = 0u;
    size_t previous_end = 0u;
    // Reuse one depth stack for the whole annotation. Ordinary paint trees fit
    // the initial reservation, while an unusually deep but valid tree may grow
    // dynamically without imposing a fixed topology capacity.
    std::vector<uint8_t> parents_remaining;
    parents_remaining.reserve(64u);
    for (size_t mapping_idx = 0u; mapping_idx < mappings.size();
         ++mapping_idx) {
        if (cancel && cancel()) {
            report.failure = PaintDomainPreflightFailure::Cancelled;
            out_report = report;
            return report.failure;
        }
        const TriangleSelector::TriangleBitStreamMapping& mapping =
            mappings[mapping_idx];
        if (mapping.triangle_idx < 0 ||
            static_cast<uint32_t>(mapping.triangle_idx) >=
                input.facet_count ||
            mapping.bitstream_start_idx < 0 ||
            static_cast<size_t>(mapping.bitstream_start_idx) !=
                previous_end ||
            (mapping_idx > 0u &&
             static_cast<uint32_t>(mapping.triangle_idx) <=
                 previous_facet)) {
            report.failure =
                PaintDomainPreflightFailure::CorruptLegacyBitstream;
            report.first_rejected_facet = mapping.triangle_idx >= 0 ?
                static_cast<uint32_t>(mapping.triangle_idx) :
                std::numeric_limits<uint32_t>::max();
            out_report = report;
            return report.failure;
        }

        const size_t end = mapping_idx + 1u < mappings.size() ?
            static_cast<size_t>(
                mappings[mapping_idx + 1u].bitstream_start_idx) :
            bits.size();
        if (end <= previous_end || end > bits.size() ||
            (end - previous_end) % 4u != 0u ||
            !validate_exact_legacy_segment(
                bits, previous_end, end,
                static_cast<uint32_t>(mapping.triangle_idx), report,
                parents_remaining, cancel)) {
            if (report.failure == PaintDomainPreflightFailure::None)
                report.failure =
                    PaintDomainPreflightFailure::CorruptLegacyBitstream;
            if (report.first_rejected_facet ==
                std::numeric_limits<uint32_t>::max())
                report.first_rejected_facet =
                    static_cast<uint32_t>(mapping.triangle_idx);
            out_report = report;
            return report.failure;
        }
        previous_facet = static_cast<uint32_t>(mapping.triangle_idx);
        previous_end = end;
    }

    report.failure = PaintDomainPreflightFailure::None;
    report.exact_legacy_value_validated = true;
    out_report = report;
    return report.failure;
}

PaintDomainPreflightFailure
surface_paint_exact_red_normalization_budget_failure(
    const PaintDomainBudget& budget, uint32_t facet_count,
    const PaintDomainPreflightReport& exact_validation_report)
{
    if (facet_count == 0u ||
        !exact_validation_report.exact_legacy_value_validated ||
        exact_validation_report.topology_normalized)
        return PaintDomainPreflightFailure::InvalidInput;

    if (exact_validation_report.max_depth > budget.max_depth)
        return PaintDomainPreflightFailure::MaxDepthExceeded;
    if (exact_validation_report.source_node_count > budget.max_nodes)
        return PaintDomainPreflightFailure::MaxNodesExceeded;

    // For an all-red source tree, normalization cannot require more logical
    // topology than the exact source stream; canonical collapse may make the
    // result smaller. Charging every source node is therefore deliberately
    // conservative and, most importantly, allocation-free. A false positive
    // only selects the exact baseline+overlay representation; it never changes
    // the visible value or rejects GPU authority.
    const uint64_t gpu_bytes = saturating_add(
        saturating_multiply(facet_count, kAccountedGpuRootBytes),
        saturating_multiply(exact_validation_report.source_node_count,
                            kAccountedGpuNodeBytes));
    if (gpu_bytes > budget.max_gpu_bytes)
        return PaintDomainPreflightFailure::GpuBudgetExceeded;

    const uint64_t cpu_bytes = saturating_add(
        saturating_add(kAccountedCpuStoreBytes,
                       kAccountedCpuVolumeBytes),
        saturating_multiply(exact_validation_report.source_node_count,
                            kAccountedCpuNodeBytes));
    if (cpu_bytes > budget.max_cpu_bytes)
        return PaintDomainPreflightFailure::CpuBudgetExceeded;

    return PaintDomainPreflightFailure::None;
}

PaintDomainPreflightResult surface_paint_preflight_legacy_volume(const SurfacePaintStoreRevision&     revision,
                                                                 const PaintDomainBudget&             budget,
                                                                 const SurfacePaintLegacyVolumeInput& input,
                                                                 SurfacePaintStore&                   out_store,
                                                                 PaintDomainPreflightReport&          out_report)
try {
    PaintDomainPreflightReport report;
    if (input.volume_id == kSurfacePaintInvalidVolumeId || input.facet_count == 0u || !surface_paint_state_is_valid(input.default_state) || input.legacy_data == nullptr ||
        budget.max_depth > kSurfacePaintMaxLevel)
        return reject(PaintDomainPreflightFailure::InvalidInput, report, out_report);

    report.root_bytes    = saturating_multiply(input.facet_count, kAccountedGpuRootBytes);
    const auto& mappings = input.legacy_data->triangles_to_split;
    const auto& bits     = input.legacy_data->bitstream;
    if ((mappings.empty() && !bits.empty()) || (!mappings.empty() && bits.empty()))
        return reject(PaintDomainPreflightFailure::CorruptLegacyBitstream, report, out_report);

    SurfacePaintHostMemoryScope workspace(budget.max_cpu_bytes);
    SurfacePaintStoreVolumeSnapshot seed;
    seed.volume_id = input.volume_id;
    seed.facet_count = input.facet_count;
    seed.hierarchy.default_state = input.default_state;
    SurfacePaintHostVector<SurfacePaintHierarchyNodeSnapshot> nodes;
    uint32_t                                    previous_facet = 0u;
    size_t                                      previous_end   = 0u;
    for (size_t mapping_idx = 0u; mapping_idx < mappings.size(); ++mapping_idx) {
        const TriangleSelector::TriangleBitStreamMapping& mapping = mappings[mapping_idx];
        if (mapping.triangle_idx < 0 || static_cast<uint32_t>(mapping.triangle_idx) >= input.facet_count ||
            mapping.bitstream_start_idx < 0 || static_cast<size_t>(mapping.bitstream_start_idx) != previous_end ||
            (mapping_idx > 0u && static_cast<uint32_t>(mapping.triangle_idx) <= previous_facet)) {
            report.first_rejected_facet = mapping.triangle_idx >= 0 ? static_cast<uint32_t>(mapping.triangle_idx) :
                                                                      std::numeric_limits<uint32_t>::max();
            return reject(PaintDomainPreflightFailure::CorruptLegacyBitstream, report, out_report);
        }

        const size_t end = mapping_idx + 1u < mappings.size() ? static_cast<size_t>(mappings[mapping_idx + 1u].bitstream_start_idx) :
                                                                bits.size();
        if (end <= previous_end || end > bits.size() || (end - previous_end) % 4u != 0u) {
            report.first_rejected_facet = static_cast<uint32_t>(mapping.triangle_idx);
            return reject(PaintDomainPreflightFailure::CorruptLegacyBitstream, report, out_report);
        }

        nodes.clear();
        LegacyTreeReader reader(bits, previous_end, end, uint32_t(mapping.triangle_idx), budget, report, nodes);
        if (!reader.parse())
            return reject(report.failure == PaintDomainPreflightFailure::None ?
                PaintDomainPreflightFailure::CorruptLegacyBitstream : report.failure, report, out_report);
        if (nodes.front().kind == SurfacePaintHierarchyNodeKind::Mixed || nodes.front().state != input.default_state) {
            // Equal children have folded. Only these retained nodes require GPU storage.
            const uint64_t retained = saturating_add(seed.hierarchy.nodes.size(), nodes.size());
            report.gpu_bytes = saturating_add(report.root_bytes, saturating_multiply(retained, kAccountedGpuNodeBytes));
            if (report.gpu_bytes > budget.max_gpu_bytes) {
                report.first_rejected_facet = uint32_t(mapping.triangle_idx);
                return reject(PaintDomainPreflightFailure::GpuBudgetExceeded, report, out_report);
            }
            surface_paint_order_selector_root(nodes, [] { return true; });
            for (const auto& node : nodes) seed.hierarchy.nodes.push_back(node);
        }
        previous_facet = static_cast<uint32_t>(mapping.triangle_idx);
        previous_end   = end;
    }

    report.normalized_node_count = seed.hierarchy.nodes.size();
    report.gpu_bytes = saturating_add(report.root_bytes, saturating_multiply(report.normalized_node_count, kAccountedGpuNodeBytes));
    if (report.gpu_bytes > budget.max_gpu_bytes)
        return reject(PaintDomainPreflightFailure::GpuBudgetExceeded, report, out_report);

    // Report and admit against a conservative retained upper bound before
    // constructing the candidate. Canonical omission of default leaves may
    // reduce the actual Store usage, which replaces these fields on success.
    report.active_node_bytes = saturating_multiply(report.normalized_node_count, kAccountedCpuNodeBytes);
    report.shadow_bytes      = saturating_add(saturating_add(kAccountedCpuStoreBytes, kAccountedCpuVolumeBytes), report.active_node_bytes);
    if (report.shadow_bytes > budget.max_cpu_bytes)
        return reject(PaintDomainPreflightFailure::CpuBudgetExceeded, report, out_report);

    SurfacePaintStoreBudget store_budget;
    store_budget.max_explicit_nodes  = budget.max_nodes;
    store_budget.max_accounted_bytes = budget.max_cpu_bytes;
    SurfacePaintStore             candidate;
    const SurfacePaintStoreResult store_result = SurfacePaintStore::build_shadow_from_snapshot(revision, store_budget, seed, candidate);
    if (store_result != SurfacePaintStoreResult::Applied) {
        const PaintDomainPreflightFailure failure = store_result == SurfacePaintStoreResult::BudgetExceeded ?
                                                        PaintDomainPreflightFailure::CpuBudgetExceeded :
                                                        PaintDomainPreflightFailure::StoreRejected;
        return reject(failure, report, out_report);
    }

    const SurfacePaintStoreMemoryUsage usage = candidate.memory_usage();
    report.active_node_bytes                 = usage.hierarchy_node_bytes;
    report.shadow_bytes                      = usage.total_accounted_bytes;
    if (report.shadow_bytes > budget.max_cpu_bytes)
        return reject(PaintDomainPreflightFailure::CpuBudgetExceeded, report, out_report);

    // Every mapped root was consumed in native selector order. Unmapped roots inherit the default.
    report.exact_legacy_value_validated = true;
    report.semantic_equivalence_verified = true;
    report.failure = PaintDomainPreflightFailure::None;
    if (!workspace.valid) return reject(PaintDomainPreflightFailure::StoreRejected, report, out_report);
    workspace.close();
    out_store      = std::move(candidate);
    out_report     = report;
    return PaintDomainPreflightResult::ShadowStoreAccepted;
} catch (const std::bad_alloc&) {
    PaintDomainPreflightReport report;
    return reject(PaintDomainPreflightFailure::CpuBudgetExceeded, report, out_report);
}

} // namespace Slic3r
