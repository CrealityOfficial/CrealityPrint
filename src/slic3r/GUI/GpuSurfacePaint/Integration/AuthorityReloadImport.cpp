#include "AuthorityReloadImport.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintSelectorRootOrder.hpp"
#include "../Authority/AuthorityProjectRegistry.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <utility>

namespace Slic3r::GUI {
namespace {

// The existing decoder remains the sole owner of its TLS private scope.
// Sampling is optional and throttled; callbacks cannot publish candidates or
// bypass the immutable task/wire/caller ceiling and the atomic global ledger.
class EntryDecodeBudgetCheckpoint {
public:
    EntryDecodeBudgetCheckpoint(const GpuPaintAuthorityReloadImportRequest& request,
        GpuPaintAuthorityReloadImportReport& report, SurfacePaintHostMemoryScope& memory)
        : m_request(request), m_report(report), m_memory(memory),
          m_enabled(request.refresh_host_budget && !request.history_identity_only &&
              request.decode_budget_refresh && request.decode_output_hard_limit_bytes != 0u)
    {
        if (m_enabled)
            m_memory.limit_bytes = std::min({m_memory.limit_bytes,
                request.decode_output_hard_limit_bytes, kGpuPaintEntryTaskCap});
        m_report.private_limit_min_bytes = m_memory.limit_bytes;
        m_report.private_limit_max_bytes = m_memory.limit_bytes;
    }

    bool root_checkpoint() {
        if (cancelled()) return false;
        return (m_report.completed_root_count & 1023u) != 0u || poll();
    }
    bool node_checkpoint() {
        return (++m_visits & 1023u) != 0u || poll();
    }
    bool poll() {
        if (cancelled()) return false;
        if (!m_enabled) return true;
        const uint64_t now = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
        const uint64_t elapsed = now >= m_last_sample_us ? now - m_last_sample_us : 0u;
        const uint64_t growth = m_memory.used_bytes > m_last_sample_live ?
            m_memory.used_bytes - m_last_sample_live : 0u;
        const uint64_t remaining = m_memory.limit_bytes > m_memory.used_bytes ?
            m_memory.limit_bytes - m_memory.used_bytes : 0u;
        if (m_sampled && elapsed < 100000u && growth < (16u << 20u) &&
            !(remaining <= (4u << 20u) && elapsed >= 10000u))
            return true;
        const GpuPaintEntryDecodeCheckpoint checkpoint{m_memory.used_bytes,
            m_memory.peak_bytes, m_memory.limit_bytes, m_report.completed_root_count,
            m_report.legacy_source_node_count};
        m_sampled = true;
        m_last_sample_us = now;
        m_last_sample_live = m_memory.used_bytes;
        ++m_report.decode_budget_refresh_count;
        m_report.decode_budget_last_checkpoint = checkpoint;
        const uint64_t quota = m_request.decode_budget_refresh(
            m_request.decode_budget_context, checkpoint);
        if (cancelled()) return false;
        m_memory.limit_bytes = std::min({quota,
            m_request.decode_output_hard_limit_bytes, kGpuPaintEntryTaskCap});
        m_report.private_limit_min_bytes = std::min(
            m_report.private_limit_min_bytes, m_memory.limit_bytes);
        m_report.private_limit_max_bytes = std::max(
            m_report.private_limit_max_bytes, m_memory.limit_bytes);
        return true;
    }
private:
    bool cancelled() const noexcept {
        return m_request.cancel && m_request.cancel->load(std::memory_order_relaxed);
    }
    const GpuPaintAuthorityReloadImportRequest& m_request;
    GpuPaintAuthorityReloadImportReport& m_report;
    SurfacePaintHostMemoryScope& m_memory;
    bool m_enabled = false, m_sampled = false;
    uint64_t m_visits = 0u, m_last_sample_us = 0u, m_last_sample_live = 0u;
};

// Reverse DFS is TriangleSelector's wire order. Sorting is per source root,
// never per complete model; only a bounded root scratch vector is mutable.
class ExactRootDecoder {
public:
    const TriangleSelector::TriangleSplittingData& data;
    const GpuPaintAuthorityReloadImportRequest& request;
    GpuPaintAuthorityReloadImportReport& report;
    EntryDecodeBudgetCheckpoint& budget;
    SurfacePaintHostVector<SurfacePaintHierarchyNodeSnapshot> nodes;
    size_t position = 0u, end = 0u, source_nodes = 0u, source_node_limit = 0u;

    bool fail(GpuPaintAuthorityReloadImportStatus status,
              PaintDomainPreflightFailure reason = PaintDomainPreflightFailure::InvalidInput) {
        report.status = status; report.preflight_failure = reason; return false;
    }
    bool nibble(uint8_t& value) {
        if (position > end || end - position < 4u)
            return fail(GpuPaintAuthorityReloadImportStatus::PreflightRejected,
                        PaintDomainPreflightFailure::CorruptLegacyBitstream);
        value = 0u;
        for (uint8_t bit = 0; bit < 4u; ++bit)
            if (data.bitstream[position++]) value |= uint8_t(1u << bit);
        return true;
    }
    bool decode(const SurfacePaintCellKey& key) {
        if (request.cancel && request.cancel->load(std::memory_order_relaxed))
            return fail(GpuPaintAuthorityReloadImportStatus::Cancelled);
        uint8_t code;
        if (!nibble(code)) return false;
        if (++source_nodes > source_node_limit) {
            report.failure = GpuPaintEntryFailure::RootLimit;
            report.peak_root_nodes = std::max(report.peak_root_nodes, uint64_t(source_nodes));
            return fail(GpuPaintAuthorityReloadImportStatus::BudgetExceeded,
                        PaintDomainPreflightFailure::MaxNodesExceeded);
        }
        ++report.legacy_source_node_count;
        if (!budget.node_checkpoint())
            return fail(GpuPaintAuthorityReloadImportStatus::Cancelled);
        const size_t index = nodes.size();
        nodes.push_back({key, SurfacePaintHierarchyNodeKind::Uniform, SurfacePaintState::Unpainted});
        if ((code & 3u) == 0u) {
            uint64_t state = code >> 2u;
            if (state == 3u) {
                uint8_t extension;
                do {
                    if (!nibble(extension)) return false;
                    state += extension;
                    // Bounds both the business state and malicious extension runs.
                    if (!surface_paint_state_code_is_valid(state))
                        return fail(GpuPaintAuthorityReloadImportStatus::PreflightRejected,
                                    PaintDomainPreflightFailure::UnsupportedState);
                } while (extension == 15u);
            }
            if (!surface_paint_state_code_is_valid(state) || state > request.max_state)
                return fail(GpuPaintAuthorityReloadImportStatus::PreflightRejected,
                            PaintDomainPreflightFailure::UnsupportedState);
            nodes[index].state = static_cast<SurfacePaintState>(state);
            return true;
        }
        SurfacePaintSubdivision split;
        if (!surface_paint_subdivision_from_selector(code & 3u, code >> 2u, split))
            return fail(GpuPaintAuthorityReloadImportStatus::PreflightRejected,
                        PaintDomainPreflightFailure::CorruptLegacyBitstream);
        if (key.level >= kSurfacePaintMaxLevel) {
            report.failure = GpuPaintEntryFailure::DepthLimit;
            return fail(GpuPaintAuthorityReloadImportStatus::BudgetExceeded,
                        PaintDomainPreflightFailure::MaxDepthExceeded);
        }
        nodes[index].kind = SurfacePaintHierarchyNodeKind::Mixed;
        nodes[index].state = SurfacePaintState::Invalid;
        nodes[index].subdivision = split;
        const int last_child = surface_paint_subdivision_child_count(split) - 1;
        bool uniform = true;
        SurfacePaintState first = SurfacePaintState::Invalid;
        for (int selector_child = last_child; selector_child >= 0; --selector_child) {
            SurfacePaintChild logical_child = SurfacePaintChild::Invalid;
            for (uint8_t child = 0; child < kSurfacePaintChildCount; ++child)
                if (surface_paint_triangle_selector_child_index(static_cast<SurfacePaintChild>(child)) == selector_child)
                    logical_child = static_cast<SurfacePaintChild>(child);
            SurfacePaintCellKey child_key;
            const size_t child_index = nodes.size();
            if (!surface_paint_child_cell_key(key, logical_child, child_key) || !decode(child_key))
                return false;
            const auto& child = nodes[child_index];
            if (selector_child == last_child) first = child.state;
            uniform &= child.kind == SurfacePaintHierarchyNodeKind::Uniform && child.state == first;
        }
        if (uniform) {
            nodes.resize(index + 1u);
            nodes[index].kind = SurfacePaintHierarchyNodeKind::Uniform;
            nodes[index].state = first;
            nodes[index].subdivision = SurfacePaintSubdivision::Red;
        }
        return true;
    }
};

template<class T> void append_hash(uint64_t& hash, T value) {
    for (size_t i = 0; i < sizeof(T); ++i) {
        hash ^= uint8_t(value & T(0xffu)); hash *= 1099511628211ULL; value >>= 8u;
    }
}

SurfacePaintCompatibilityBarrierToken import_barrier(
    const GpuPaintAuthorityReloadImportRequest& request,
    const GpuPaintAuthorityReloadImportReport& report)
{
    SurfacePaintCompatibilityBarrierToken token;
    token.barrier_version = kSurfacePaintExactImportBarrierVersion;
    token.volume_id = request.volume_id;
    token.mesh_revision = request.new_epoch_revision.mesh_revision;
    token.domain_revision = request.new_epoch_revision.domain_revision;
    token.commit_revision = request.new_epoch_revision.commit_revision;
    token.store_logical_hash = token.hierarchy_hash = report.visible_hash;
    token.materialization_plan_hash = report.annotation_token;
    token.facet_count = request.facet_count;
    token.selector_bit_count = report.selector_bit_count;
    uint64_t hash = 14695981039346656037ULL;
    append_hash(hash, token.barrier_version); append_hash(hash, token.volume_id);
    append_hash(hash, token.mesh_revision); append_hash(hash, token.domain_revision);
    append_hash(hash, token.commit_revision); append_hash(hash, token.store_logical_hash);
    append_hash(hash, token.hierarchy_hash); append_hash(hash, token.materialization_plan_hash);
    append_hash(hash, token.facet_count); append_hash(hash, token.selector_bit_count);
    token.input_hash = hash;
    return token;
}
} // namespace

const char* gpu_paint_entry_failure_name(GpuPaintEntryFailure failure) noexcept
{
    switch (failure) {
    case GpuPaintEntryFailure::None: return "none";
    case GpuPaintEntryFailure::InvalidInput: return "invalid_input";
    case GpuPaintEntryFailure::OutputQuota: return "output_quota";
    case GpuPaintEntryFailure::RootLimit: return "root_limit";
    case GpuPaintEntryFailure::DepthLimit: return "depth_limit";
    case GpuPaintEntryFailure::NodeLimit: return "node_limit";
    case GpuPaintEntryFailure::HostAdmission: return "host_admission";
    case GpuPaintEntryFailure::GpuAdmission: return "gpu_admission";
    case GpuPaintEntryFailure::HostLedger: return "host_ledger";
    case GpuPaintEntryFailure::Allocation: return "allocation";
    case GpuPaintEntryFailure::ThreadLaunch: return "thread_launch";
    case GpuPaintEntryFailure::UnsupportedTopology: return "unsupported_topology";
    case GpuPaintEntryFailure::Cancelled: return "cancelled";
    case GpuPaintEntryFailure::Verification: return "verification";
    case GpuPaintEntryFailure::Accounting: return "accounting";
    }
    return "unknown";
}

const char* gpu_paint_authority_reload_import_status_name(GpuPaintAuthorityReloadImportStatus status)
{
    switch (status) {
    case GpuPaintAuthorityReloadImportStatus::Imported: return "imported_complete";
    case GpuPaintAuthorityReloadImportStatus::ImportedExactLegacyBootstrap: return "retired_legacy_bootstrap";
    case GpuPaintAuthorityReloadImportStatus::InvalidInput: return "invalid_input";
    case GpuPaintAuthorityReloadImportStatus::EmptyLegacyValue: return "empty_legacy_value";
    case GpuPaintAuthorityReloadImportStatus::InexactLegacyTopology: return "inexact_legacy_topology";
    case GpuPaintAuthorityReloadImportStatus::BudgetExceeded: return "budget_exceeded";
    case GpuPaintAuthorityReloadImportStatus::PreflightRejected: return "preflight_rejected";
    case GpuPaintAuthorityReloadImportStatus::StructuralStoreRejected: return "structural_store_rejected";
    case GpuPaintAuthorityReloadImportStatus::MaterializationRejected: return "materialization_rejected";
    case GpuPaintAuthorityReloadImportStatus::RoundTripMismatch: return "round_trip_mismatch";
    case GpuPaintAuthorityReloadImportStatus::Cancelled: return "cancelled";
    }
    return "unknown";
}

GpuPaintAuthorityReloadImportStatus gpu_paint_import_authority_store_from_annotation(
    const TriangleSelector::TriangleSplittingData& annotation,
    const GpuPaintAuthorityReloadImportRequest& request,
    GpuPaintSparseHierarchyStoreOwner& out_owner,
    GpuPaintAuthorityReloadImportReport& out_report)
{
    GpuPaintAuthorityReloadImportReport report;
    SurfacePaintHostMemoryScope private_memory(request.max_output_bytes);
    EntryDecodeBudgetCheckpoint checkpoints(request, report, private_memory);
    SurfacePaintHierarchySnapshot snapshot;
    const auto finish = [&](GpuPaintAuthorityReloadImportStatus status) {
        report.partial_node_count = snapshot.nodes.size();
        report.private_peak_bytes = private_memory.peak_bytes;
        report.private_live_bytes = private_memory.used_bytes;
        report.rejected_allocation_bytes = private_memory.rejected_bytes;
        report.private_limit_bytes = private_memory.limit_bytes;
        if (status == GpuPaintAuthorityReloadImportStatus::Cancelled)
            report.failure = GpuPaintEntryFailure::Cancelled;
        else if (status != GpuPaintAuthorityReloadImportStatus::Imported &&
                 report.failure == GpuPaintEntryFailure::None)
            report.failure = GpuPaintEntryFailure::InvalidInput;
        report.status = status; out_report = report; return status;
    };
    if (request.import_version != kGpuPaintAuthorityReloadImportVersion ||
        request.volume_id == kSurfacePaintInvalidVolumeId || !request.facet_count ||
        !request.structural_node_budget || !request.max_output_bytes ||
        !request.new_epoch_revision.mesh_revision || !request.new_epoch_revision.domain_revision)
        return finish(GpuPaintAuthorityReloadImportStatus::InvalidInput);
    if (annotation.triangles_to_split.empty() && (!request.allow_empty_value || !annotation.bitstream.empty()))
        return finish(annotation.bitstream.empty() ? GpuPaintAuthorityReloadImportStatus::EmptyLegacyValue :
                      GpuPaintAuthorityReloadImportStatus::PreflightRejected);
    if (annotation.bitstream.size() % 4u || (!annotation.triangles_to_split.empty() &&
        annotation.triangles_to_split.front().bitstream_start_idx != 0))
        return finish(GpuPaintAuthorityReloadImportStatus::PreflightRejected);
    try {
        ExactRootDecoder decoder{annotation, request, report, checkpoints};
        int previous = -1;
        for (size_t root = 0; root < annotation.triangles_to_split.size(); ++root) {
            if (!checkpoints.root_checkpoint())
                return finish(GpuPaintAuthorityReloadImportStatus::Cancelled);
            const auto& mapping = annotation.triangles_to_split[root];
            if (mapping.triangle_idx <= previous || mapping.triangle_idx < 0 ||
                uint64_t(mapping.triangle_idx) >= request.facet_count || mapping.bitstream_start_idx < 0)
                return finish(GpuPaintAuthorityReloadImportStatus::PreflightRejected);
            previous = mapping.triangle_idx;
            decoder.position = size_t(mapping.bitstream_start_idx);
            decoder.end = root + 1u < annotation.triangles_to_split.size() ?
                size_t(annotation.triangles_to_split[root + 1u].bitstream_start_idx) : annotation.bitstream.size();
            if (decoder.position % 4u || decoder.end % 4u || decoder.position >= decoder.end ||
                decoder.end > annotation.bitstream.size())
                return finish(GpuPaintAuthorityReloadImportStatus::PreflightRejected);
            decoder.source_node_limit = size_t(gpu_paint_entry_root_work_bound(
                decoder.position, decoder.end, annotation.bitstream.size(), request.max_root_nodes));
            if (!decoder.source_node_limit)
                return finish(GpuPaintAuthorityReloadImportStatus::PreflightRejected);
            report.root_work_limit = std::max(report.root_work_limit, uint64_t(decoder.source_node_limit));
            decoder.nodes.clear(); decoder.source_nodes = 0u;
            if (!decoder.decode(surface_paint_root_cell_key(uint32_t(mapping.triangle_idx))))
                return finish(report.status);
            if (decoder.position != decoder.end)
                return finish(GpuPaintAuthorityReloadImportStatus::PreflightRejected);
            report.peak_root_nodes = std::max(report.peak_root_nodes, uint64_t(decoder.source_nodes));
            const auto& root_node = decoder.nodes.front();
            if (root_node.kind != SurfacePaintHierarchyNodeKind::Uniform || root_node.state != snapshot.default_state) {
                // Logical address bounds and physical allocator quotas are separate.
                // The shared Snapshot -> Store handoff owns the same blocks once.
                const uint64_t limit = request.structural_node_budget;
                if (snapshot.nodes.size() > limit || decoder.nodes.size() > limit - snapshot.nodes.size()) {
                    report.failure = GpuPaintEntryFailure::NodeLimit;
                    return finish(GpuPaintAuthorityReloadImportStatus::BudgetExceeded);
                }
                if (!surface_paint_order_selector_root(decoder.nodes, [&] { return checkpoints.poll(); }))
                    return finish(GpuPaintAuthorityReloadImportStatus::Cancelled);
                for (const auto& node : decoder.nodes) {
                    if (!checkpoints.node_checkpoint())
                        return finish(GpuPaintAuthorityReloadImportStatus::Cancelled);
                    snapshot.nodes.push_back(node);
                    if (node.kind == SurfacePaintHierarchyNodeKind::Mixed)
                        ++report.retained_mixed_parent_count;
                }
                ++report.explicit_root_count;
            }
            report.completed_root_count = root + 1u;
            if (request.completed_roots) request.completed_roots->store(root + 1u, std::memory_order_relaxed);
        }
        if (request.cancel && request.cancel->load(std::memory_order_relaxed))
            return finish(GpuPaintAuthorityReloadImportStatus::Cancelled);
        if (!checkpoints.poll())
            return finish(GpuPaintAuthorityReloadImportStatus::Cancelled);
        SurfacePaintSparseStructuralIdentity identity;
        if (!surface_paint_sparse_structural_identity(snapshot, identity))
            return finish(GpuPaintAuthorityReloadImportStatus::StructuralStoreRejected);
        if (!checkpoints.poll())
            return finish(GpuPaintAuthorityReloadImportStatus::Cancelled);
        auto hierarchy = surface_paint_host_shared<SurfacePaintSparseHierarchy>();
        if (!surface_paint_hierarchy_from_canonical_snapshot(snapshot, *hierarchy))
            return finish(GpuPaintAuthorityReloadImportStatus::StructuralStoreRejected);
        // The owner slot exposes only immutable Store access. Build the
        // private mutable value first, then install it through move assignment.
        if (!checkpoints.poll())
            return finish(GpuPaintAuthorityReloadImportStatus::Cancelled);
        SurfacePaintSparseStructuralStore imported_store;
        report.structural_status = SurfacePaintSparseStructuralStore::build_shared_verified(
            request.new_epoch_revision, request.structural_node_budget, hierarchy, identity, imported_store);
        if (report.structural_status != SurfacePaintSparseStructuralStoreStatus::Applied)
            return finish(GpuPaintAuthorityReloadImportStatus::StructuralStoreRejected);
        if (!gpu_paint_authority_annotation_token(annotation, report.annotation_token) || !report.annotation_token)
            return finish(GpuPaintAuthorityReloadImportStatus::PreflightRejected);
        if (request.cancel && request.cancel->load(std::memory_order_relaxed))
            return finish(GpuPaintAuthorityReloadImportStatus::Cancelled);
        GpuPaintSparseHierarchyStoreOwner candidate;
        candidate.store = std::move(imported_store);
        candidate.initialized = true; candidate.reseed_count = 1u;
        candidate.facet_count = request.facet_count; candidate.last_stroke_id = request.new_epoch_revision.stroke_id;
        report.explicit_node_count = identity.explicit_node_count;
        report.visible_hash = identity.visible_hash; report.structure_hash = identity.structure_hash;
        report.selector_bit_count = annotation.bitstream.size();
        report.preflight_failure = PaintDomainPreflightFailure::None;
        // Each split uses the versioned exact child permutation; all active
        // children and every wire bit are consumed. Folding equal children
        // preserves the categorical partition, even for nonminimal input.
        report.semantic_equivalence_verified = report.exact_legacy_value_validated = true;
        report.exact_import_barrier = import_barrier(request, report);
        if (!private_memory.valid) {
            report.failure = GpuPaintEntryFailure::Accounting;
            return finish(GpuPaintAuthorityReloadImportStatus::StructuralStoreRejected);
        }
        // No external/old owner may be released while the private quota is active.
        private_memory.close();
        out_owner = std::move(candidate);
        return finish(GpuPaintAuthorityReloadImportStatus::Imported);
    } catch (const SurfacePaintHostMemoryScopeExceeded&) {
        report.failure = GpuPaintEntryFailure::OutputQuota;
        return finish(GpuPaintAuthorityReloadImportStatus::BudgetExceeded);
    } catch (const SurfacePaintHostMemoryExceeded&) {
        report.failure = GpuPaintEntryFailure::HostLedger;
        return finish(GpuPaintAuthorityReloadImportStatus::BudgetExceeded);
    } catch (const std::bad_alloc&) {
        report.failure = GpuPaintEntryFailure::Allocation;
        return finish(GpuPaintAuthorityReloadImportStatus::BudgetExceeded);
    }
}
} // namespace Slic3r::GUI
