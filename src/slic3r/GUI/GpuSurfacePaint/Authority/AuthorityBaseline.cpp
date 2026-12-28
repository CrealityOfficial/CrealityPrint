// Exact CPU baseline for hierarchy working sessions. Store leases are immutable;
// initialization from selector-derived data requires matching revision evidence.
#include "../Working/StrokePipeline.hpp"
#include "../Rendering/MeshResources.hpp"
#include "SparseHierarchySeed.hpp"
#include "AuthorityBaselinePolicy.hpp"
#include "libslic3r/PaintProfiling.hpp"
#include <algorithm>
#include <limits>
#include <memory>
#include <utility>
namespace Slic3r::GUI {
namespace {
// Preserve the existing bounded admission for initial exact imports.
constexpr uint64_t kAuthorityBaselineMaxNodes = 2097152u;
constexpr uint64_t kAuthorityBaselineMaxInputCells = 16000000u;
}
bool GpuPaintStrokePipeline::prepare_authority_baseline(
    GpuPaintStrokeMeshResources& dst,
    GpuPaintStrokeSession& session) const
{
    auto& observation = session.authority_baseline_status;
    observation.enabled = true;
    session.authority_baseline_shared.reset();

    // Lease the canonical Store in O(1). Its identity was verified before atomic
    // publication; subsequent commits replace the shared value instead of mutating it.
    const GpuPaintSparseHierarchyStoreOwner& structural_owner =
        dst.sparse_hierarchy_store;
    const SurfacePaintRevision structural_revision =
        structural_owner.store.revision();
    const bool structural_revision_matches =
        structural_owner.initialized &&
        structural_owner.facet_count == dst.source_facet_count &&
        structural_revision.mesh_revision == session.mesh_revision &&
        structural_revision.domain_revision == session.domain_revision &&
        structural_revision.commit_revision == session.base_commit_revision;
    if (structural_revision_matches) {
        std::shared_ptr<const SurfacePaintSparseHierarchy> baseline =
            structural_owner.store.hierarchy_shared();
        const SurfacePaintSparseStructuralIdentity identity =
            structural_owner.store.identity();
        if (baseline != nullptr &&
            identity.explicit_node_count == baseline->explicit_node_count()) {
            session.authority_baseline_shared =
                std::move(baseline);
            observation.baseline_ready = true;
            observation.baseline_reused = true;
            observation.explicit_nodes_before =
                static_cast<size_t>(identity.explicit_node_count);
            observation.logical_hash_before = identity.visible_hash;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_authority_baseline_seed"
                    << " mesh_idx=" << dst.mesh_idx
                    << " stroke_id=" << session.stroke_id
                    << " result=ready source=committed_store_shared"
                    << " base_commit_revision=" << session.base_commit_revision
                    << " explicit_node_count="
                    << observation.explicit_nodes_before
                    << " logical_hash=" << observation.logical_hash_before
                    << " immutable_lease=1 hierarchy_copy_bytes=0"
                    << " source_facet_scan=0"
                    << " authority=structural_store legacy_output_unchanged=1";
            });
            return true;
        }

        // An initialized Store with an internally inconsistent shared value is
        // an authority invariant failure. Never hide it behind an expensive
        // Phase-0 facet scan: that scan cannot repair Store identity and would
        // make the UI appear hung while producing a non-authoritative mirror.
        ++observation.unavailable_count;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_authority_baseline_seed"
                << " mesh_idx=" << dst.mesh_idx
                << " stroke_id=" << session.stroke_id
                << " result=unavailable"
                << " reason=committed_store_shared_identity_mismatch"
                << " base_commit_revision=" << session.base_commit_revision
                << " store_explicit_node_count="
                << identity.explicit_node_count
                << " leased_explicit_node_count="
                << (baseline != nullptr ? baseline->explicit_node_count() : 0u)
                << " source_facet_scan=0 fail_closed=1"
                << " authority=structural_store legacy_output_unchanged=1";
        });
        return false;
    }

    if (structural_owner.initialized) {
        // A live Store may only seed the exact revision frozen into this stroke.
        // Falling through to the legacy root-state scan would be both expensive
        // and semantically wrong because it could mix two committed revisions.
        ++observation.unavailable_count;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_authority_baseline_seed"
                << " mesh_idx=" << dst.mesh_idx
                << " stroke_id=" << session.stroke_id
                << " result=unavailable"
                << " reason=committed_store_revision_mismatch"
                << " base_commit_revision=" << session.base_commit_revision
                << " store_mesh_revision=" << structural_revision.mesh_revision
                << " store_domain_revision="
                << structural_revision.domain_revision
                << " store_commit_revision="
                << structural_revision.commit_revision
                << " source_facet_scan=0 fail_closed=1"
                << " authority=structural_store legacy_output_unchanged=1";
        });
        return false;
    }

    const bool reusable = dst.authority_baseline_initialized &&
        dst.authority_baseline_mesh_revision == session.mesh_revision &&
        dst.authority_baseline_domain_revision == session.domain_revision &&
        dst.authority_baseline_commit_revision == session.base_commit_revision;
    if (reusable) {
        observation.baseline_ready = true;
        observation.baseline_reused = true;
        observation.explicit_nodes_before =
            dst.authority_baseline.explicit_node_count();
        observation.logical_hash_before =
            dst.authority_baseline_logical_hash;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_authority_baseline_seed"
                << " mesh_idx=" << dst.mesh_idx
                << " stroke_id=" << session.stroke_id
                << " result=ready source=initial_exact_baseline"
                << " base_commit_revision=" << session.base_commit_revision
                << " explicit_node_count=" << observation.explicit_nodes_before
                << " logical_hash=" << observation.logical_hash_before
                << " authority=initial_baseline legacy_output_unchanged=1";
        });
        return true;
    }

    // A mesh/domain rebuild or an external commit-history transition makes the
    // old value tree unusable even though it owns no raw mesh pointer. Release
    // it lazily at this gated boundary because the legacy resource teardown is
    // intentionally unaware of initial baseline state.
    if (dst.authority_baseline_initialized) {
        dst.authority_baseline = SurfacePaintSparseHierarchy {};
        dst.authority_baseline_initialized = false;
        dst.authority_baseline_mesh_revision = 0u;
        dst.authority_baseline_domain_revision = 0u;
        dst.authority_baseline_commit_revision = 0u;
        dst.authority_baseline_logical_hash = 0u;
    }

    // A revision number cannot prove uniformity: normal Phase-0 initialization
    // advances the mirror revision before the first stroke. Instead consume the
    // explicit TriangleSelector summary qualification stored by the Phase-0
    // owner. A root label is exact only when no source facet owns a mixed hidden
    // subtree; otherwise it is merely a display summary.
    const GpuPaintMeshResources* phase0_owner =
        dst.sparse_domain.phase0_owner;
    GpuPaintSparseHierarchySeedEvidence seed_evidence;
    seed_evidence.session_mesh_revision = session.mesh_revision;
    seed_evidence.session_domain_revision = session.domain_revision;
    seed_evidence.source_facet_count = dst.source_facet_count;
    seed_evidence.root_state_count = dst.sparse_lookup_root_states.size();
    seed_evidence.implicit_default_source_facets =
        dst.sparse_lookup_implicit_default_roots;
    if (phase0_owner != nullptr &&
        &phase0_owner->sparse_domain == dst.sparse_domain.owner) {
        seed_evidence.owner_mesh_revision = phase0_owner->mesh_revision;
        seed_evidence.owner_domain_revision = phase0_owner->domain_revision;
        seed_evidence.exact_uniform_source_facets =
            !phase0_owner->has_mixed_source_facets;
    }
    const bool exact_uniform_seed =
        gpu_paint_sparse_hierarchy_seed_allowed(seed_evidence);
    const uint64_t seed_node_budget = std::min<uint64_t>(
        session.precision_contract.max_cells,
        kAuthorityBaselineMaxNodes);
    if (!exact_uniform_seed) {
        GpuPaintSparseHierarchyExplicitSeedEvidence explicit_seed_evidence;
        explicit_seed_evidence.session_mesh_revision = session.mesh_revision;
        explicit_seed_evidence.session_domain_revision = session.domain_revision;
        explicit_seed_evidence.session_commit_revision =
            session.base_commit_revision;
        explicit_seed_evidence.source_facet_count = dst.source_facet_count;
        explicit_seed_evidence.input_cell_budget = static_cast<size_t>(
            std::min<uint64_t>(kAuthorityBaselineMaxInputCells,
                               std::numeric_limits<size_t>::max()));
        if (phase0_owner != nullptr &&
            &phase0_owner->sparse_domain == dst.sparse_domain.owner) {
            explicit_seed_evidence.mirror_mesh_revision =
                phase0_owner->uploaded_domain_cell_states_exact_mesh_revision;
            explicit_seed_evidence.mirror_domain_revision =
                phase0_owner->uploaded_domain_cell_states_exact_domain_revision;
            explicit_seed_evidence.mirror_commit_revision =
                phase0_owner->uploaded_domain_cell_states_exact_commit_revision;
            explicit_seed_evidence.facet_descriptor_count =
                phase0_owner->domain_facet_descs.size();
            explicit_seed_evidence.cell_descriptor_count =
                phase0_owner->domain_cell_descs.size();
            explicit_seed_evidence.cell_state_count =
                phase0_owner->uploaded_domain_cell_states.size();
            explicit_seed_evidence.exact_cell_states =
                phase0_owner->uploaded_domain_cell_states_exact;
        }
        const bool exact_explicit_seed =
            gpu_paint_sparse_hierarchy_explicit_seed_allowed(
                explicit_seed_evidence);
        GpuPaintSparseHierarchySeedReport exact_seed_report;
        SurfacePaintSparseHierarchy exact_candidate;
        GpuPaintSparseHierarchySeedStatus exact_seed_status =
            GpuPaintSparseHierarchySeedStatus::InvalidInput;
        const uint64_t exact_seed_start_us = PaintProfiling::timestamp_us();
        if (exact_explicit_seed) {
            exact_seed_status = gpu_paint_sparse_hierarchy_seed_from_explicit_domain(
                phase0_owner->domain_facet_descs,
                phase0_owner->domain_cell_descs,
                phase0_owner->uploaded_domain_cell_states,
                dst.source_facet_count,
                static_cast<size_t>(std::min<uint64_t>(
                    seed_node_budget,
                    std::numeric_limits<size_t>::max())),
                exact_candidate, exact_seed_report);
        }
        if (exact_explicit_seed &&
            exact_seed_status == GpuPaintSparseHierarchySeedStatus::Success) {
            dst.authority_baseline = std::move(exact_candidate);
            dst.authority_baseline_initialized = true;
            dst.authority_baseline_mesh_revision = session.mesh_revision;
            dst.authority_baseline_domain_revision = session.domain_revision;
            dst.authority_baseline_commit_revision =
                session.base_commit_revision;
            dst.authority_baseline_logical_hash =
                exact_seed_report.logical_hash;
            observation.baseline_ready = true;
            observation.explicit_nodes_before =
                exact_seed_report.explicit_node_count;
            observation.logical_hash_before = exact_seed_report.logical_hash;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_authority_baseline_seed"
                    << " mesh_idx=" << dst.mesh_idx
                    << " stroke_id=" << session.stroke_id
                    << " result=ready source=phase0_exact_explicit_domain"
                    << " base_commit_revision=" << session.base_commit_revision
                    << " input_cell_count=" << exact_seed_report.input_cell_count
                    << " non_default_cell_count="
                    << exact_seed_report.non_default_cell_count
                    << " coalesced_uniform_write_count="
                    << exact_seed_report.coalesced_uniform_write_count
                    << " explicit_node_count="
                    << exact_seed_report.explicit_node_count
                    << " logical_hash=" << exact_seed_report.logical_hash
                    << " elapsed_us="
                    << (PaintProfiling::timestamp_us() - exact_seed_start_us)
                    << " authority=initial_baseline legacy_output_unchanged=1";
            });
            return true;
        }
        const bool budget_rejected = exact_explicit_seed &&
            exact_seed_status ==
                GpuPaintSparseHierarchySeedStatus::NodeBudgetExceeded;
        if (budget_rejected)
            ++observation.budget_rejected_count;
        else
            ++observation.unavailable_count;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_authority_baseline_seed"
                << " mesh_idx=" << dst.mesh_idx
                << " stroke_id=" << session.stroke_id
                << " result=unavailable reason=exact_sparse_seed_not_available"
                << " base_commit_revision=" << session.base_commit_revision
                << " exact_uniform_seed="
                << PaintProfiling::bool_flag(exact_uniform_seed)
                << " exact_explicit_seed="
                << PaintProfiling::bool_flag(exact_explicit_seed)
                << " exact_explicit_seed_status="
                << gpu_paint_sparse_hierarchy_seed_status_name(exact_seed_status)
                << " exact_explicit_seed_input_cell_count="
                << exact_seed_report.input_cell_count
                << " exact_explicit_seed_node_count="
                << exact_seed_report.explicit_node_count
                << " elapsed_us="
                << (PaintProfiling::timestamp_us() - exact_seed_start_us)
                << " root_state_count=" << dst.sparse_lookup_root_states.size()
                << " source_facet_count=" << dst.source_facet_count
                << " authority=initial_baseline legacy_output_unchanged=1";
        });
        return false;
    }

    SurfacePaintSparseHierarchy candidate;
    uint64_t non_default_root_count = 0u;
    for (uint32_t raw_state : dst.sparse_lookup_root_states) {
        if (raw_state > static_cast<uint32_t>(kSurfacePaintMaterialCount)) {
            ++observation.unavailable_count;
            return false;
        }
        const SurfacePaintState state = static_cast<SurfacePaintState>(raw_state);
        if (state != candidate.default_state() &&
            !gpu_paint_sparse_hierarchy_seed_node_budget_allows(
                ++non_default_root_count, seed_node_budget)) {
            ++observation.budget_rejected_count;
            return false;
        }
    }
    for (uint32_t facet = 0u; facet < dst.sparse_lookup_root_states.size(); ++facet) {
        const SurfacePaintState state = static_cast<SurfacePaintState>(
            dst.sparse_lookup_root_states[facet]);
        if (state != candidate.default_state() &&
            !candidate.write_uniform(surface_paint_root_cell_key(facet), state)) {
            ++observation.unavailable_count;
            return false;
        }
    }

    dst.authority_baseline = std::move(candidate);
    dst.authority_baseline_initialized = true;
    dst.authority_baseline_mesh_revision = session.mesh_revision;
    dst.authority_baseline_domain_revision = session.domain_revision;
    dst.authority_baseline_commit_revision = session.base_commit_revision;
    dst.authority_baseline_logical_hash =
        dst.authority_baseline.logical_hash();
    observation.baseline_ready = true;
    observation.explicit_nodes_before =
        dst.authority_baseline.explicit_node_count();
    observation.logical_hash_before =
        dst.authority_baseline_logical_hash;

    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_authority_baseline_seed"
            << " mesh_idx=" << dst.mesh_idx
            << " stroke_id=" << session.stroke_id
            << " result=ready source="
            << (dst.sparse_lookup_implicit_default_roots ?
                    "phase0_implicit_default" :
                    "phase0_uniform_source_facets")
            << " base_commit_revision=" << session.base_commit_revision
            << " explicit_node_count=" << observation.explicit_nodes_before
            << " logical_hash=" << observation.logical_hash_before
            << " implicit_default_roots="
            << PaintProfiling::bool_flag(
                   dst.sparse_lookup_implicit_default_roots)
            << " authority=initial_baseline legacy_output_unchanged=1";
    });
    return true;
}

void GpuPaintStrokePipeline::invalidate_authority_baseline(
    GpuPaintStrokeMeshResources& dst,
    GpuPaintStrokeSession& session,
    const char* reason) const
{
    if (!session.authority_baseline_status.enabled)
        return;
    dst.authority_baseline_initialized = false;
    dst.authority_baseline_mesh_revision = 0u;
    dst.authority_baseline_domain_revision = 0u;
    dst.authority_baseline_commit_revision = 0u;
    dst.authority_baseline_logical_hash = 0u;
    dst.authority_baseline = SurfacePaintSparseHierarchy {};
    session.authority_baseline_shared.reset();
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_authority_baseline_publish"
            << " mesh_idx=" << dst.mesh_idx
            << " stroke_id=" << session.stroke_id
            << " result=invalidated reason="
            << (reason != nullptr ? reason : "unspecified")
            << " authority=initial_baseline legacy_output_unchanged=1";
    });
}

} // namespace Slic3r::GUI
