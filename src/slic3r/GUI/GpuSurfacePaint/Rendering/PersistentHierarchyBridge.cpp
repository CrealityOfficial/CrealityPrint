// P4H-W2 render-thread bridge from canonical logical hierarchy state to the
// persistent GPU page-image runtime. Logical ownership stays with the CPU
// hierarchy/Store; this module owns only compilation and staging of a complete
// immutable residency candidate. No physical slot, generation, buffer name, or
// allocator epoch is allowed to enter Store identity or stroke history.

#include "../Compute/ComputeBackend.hpp"
#include "../Working/StrokePipeline.hpp"

#include "../Archive/CanonicalPageSource.hpp"
#include "../Policy/HierarchyRollout.hpp"
#include "PersistentHierarchyImage.hpp"
#include "PersistentHierarchyRuntime.hpp"
#include "MeshResources.hpp"
#include "PagedStoreResidency.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "libslic3r/PaintProfiling.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <limits>

namespace Slic3r::GUI {
namespace {

constexpr size_t kPersistentHierarchyMinimumWorkingHeadroomPages = 262144u;
constexpr size_t kPersistentHierarchyWorkingHeadroomCeilingPages = 262144u;
constexpr size_t kPersistentHierarchyPageCapacityBucket = 131072u;
constexpr uint32_t kImplicitDefaultSourcePageCapacity = 1u;

void log_elapsed_us(const char* phase,
                    std::chrono::steady_clock::time_point start)
{
    const auto end = std::chrono::steady_clock::now();
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=" << phase << " elapsed_us="
            << std::chrono::duration_cast<std::chrono::microseconds>(
                   end - start).count();
    });
}

const char* image_status_name(GpuPaintPersistentHierarchyImageStatus status)
{
    switch (status) {
    case GpuPaintPersistentHierarchyImageStatus::Success: return "success";
    case GpuPaintPersistentHierarchyImageStatus::InvalidArgument: return "invalid_argument";
    case GpuPaintPersistentHierarchyImageStatus::UnsupportedImageVersion: return "unsupported_image_version";
    case GpuPaintPersistentHierarchyImageStatus::UnsupportedSparseAbi: return "unsupported_sparse_abi";
    case GpuPaintPersistentHierarchyImageStatus::InvalidCanonicalSnapshot: return "invalid_snapshot";
    case GpuPaintPersistentHierarchyImageStatus::FacetOutOfRange: return "facet_out_of_range";
    case GpuPaintPersistentHierarchyImageStatus::PageBudgetExceeded: return "page_budget_exceeded";
    case GpuPaintPersistentHierarchyImageStatus::SizeMismatch: return "size_mismatch";
    case GpuPaintPersistentHierarchyImageStatus::InvalidDefaultState: return "invalid_default_state";
    case GpuPaintPersistentHierarchyImageStatus::InvalidPoolHeader: return "invalid_pool_header";
    case GpuPaintPersistentHierarchyImageStatus::InvalidFreeList: return "invalid_free_list";
    case GpuPaintPersistentHierarchyImageStatus::InvalidNodeRecord: return "invalid_node_record";
    case GpuPaintPersistentHierarchyImageStatus::NonReadyResidency: return "non_ready_residency";
    case GpuPaintPersistentHierarchyImageStatus::InvalidHandle: return "invalid_handle";
    case GpuPaintPersistentHierarchyImageStatus::StaleGeneration: return "stale_generation";
    case GpuPaintPersistentHierarchyImageStatus::AliasedPage: return "aliased_page";
    case GpuPaintPersistentHierarchyImageStatus::CyclicPage: return "cyclic_page";
    case GpuPaintPersistentHierarchyImageStatus::UnreachableReadyPage: return "unreachable_ready_page";
    case GpuPaintPersistentHierarchyImageStatus::NonCanonicalTopology: return "non_canonical_topology";
    case GpuPaintPersistentHierarchyImageStatus::LogicalHashMismatch: return "logical_hash_mismatch";
    case GpuPaintPersistentHierarchyImageStatus::WireHashMismatch: return "wire_hash_mismatch";
    }
    return "unknown";
}

const char* runtime_status_name(GpuPaintPersistentHierarchyRuntimeStatus status)
{
    switch (status) {
    case GpuPaintPersistentHierarchyRuntimeStatus::Success: return "success";
    case GpuPaintPersistentHierarchyRuntimeStatus::Pending: return "pending";
    case GpuPaintPersistentHierarchyRuntimeStatus::InvalidArgument: return "invalid_argument";
    case GpuPaintPersistentHierarchyRuntimeStatus::WrongThread: return "wrong_thread";
    case GpuPaintPersistentHierarchyRuntimeStatus::MissingOpenGl43: return "missing_opengl_43";
    case GpuPaintPersistentHierarchyRuntimeStatus::MissingPublishProgram: return "missing_publish_program";
    case GpuPaintPersistentHierarchyRuntimeStatus::AdmissionRejected: return "admission_rejected";
    case GpuPaintPersistentHierarchyRuntimeStatus::CpuImageInvalid: return "cpu_image_invalid";
    case GpuPaintPersistentHierarchyRuntimeStatus::CandidateCreateFailed: return "candidate_create_failed";
    case GpuPaintPersistentHierarchyRuntimeStatus::CandidateUploadFailed: return "candidate_upload_failed";
    case GpuPaintPersistentHierarchyRuntimeStatus::PublishDispatchFailed: return "publish_dispatch_failed";
    case GpuPaintPersistentHierarchyRuntimeStatus::PublicationFenceFailed: return "publication_fence_failed";
    case GpuPaintPersistentHierarchyRuntimeStatus::PublicationRejected: return "publication_rejected";
    case GpuPaintPersistentHierarchyRuntimeStatus::HeaderReadbackFailed: return "header_readback_failed";
    case GpuPaintPersistentHierarchyRuntimeStatus::SampleReadbackFailed: return "sample_readback_failed";
    case GpuPaintPersistentHierarchyRuntimeStatus::NoCandidate: return "no_candidate";
    case GpuPaintPersistentHierarchyRuntimeStatus::CandidateNotVerified: return "candidate_not_verified";
    case GpuPaintPersistentHierarchyRuntimeStatus::StaleCandidate: return "stale_candidate";
    }
    return "unknown";
}

bool page_baseline_exact_match(const GpuPaintCanonicalPageBaseline& lhs,
                               const GpuPaintCanonicalPageBaseline& rhs)
{
    return lhs.valid() && rhs.valid() && lhs.revision == rhs.revision &&
        lhs.semantic_identity == rhs.semantic_identity &&
        lhs.root_count == rhs.root_count &&
        lhs.default_state == rhs.default_state &&
        lhs.receipt == rhs.receipt && lhs.archive == rhs.archive &&
        lhs.canonical_source == rhs.canonical_source;
}
} // namespace

bool GpuPaintStrokePipeline::ensure_persistent_hierarchy_publish_program() const
{
    if (m_persistent_hierarchy_publish_program != nullptr)
        return true;
    if (m_persistent_hierarchy_publish_program_init_failed ||
        !paint_compute::available())
        return false;

    auto program = std::make_unique<GpuPaintComputeProgram>();
    GpuPaintComputeProgram::ShaderFilenames files = {};
    files[static_cast<size_t>(GpuPaintComputeProgram::EShaderType::Compute)] =
        "140/surface_paint/gpu_surface_paint_persistent_hierarchy_publish.cs";
    if (!program->init_from_files(
            "gpu_surface_paint_persistent_hierarchy_publish", files)) {
        m_persistent_hierarchy_publish_program_init_failed = true;
        return false;
    }
    m_persistent_hierarchy_publish_program = std::move(program);
    return true;
}

GpuPaintCanonicalPageBaseline GpuPaintStrokePipeline::prepare_implicit_default_page_source(
    GpuPaintMeshResources& render_dst,
    const GpuPaintStrokeMeshResources& stroke_src,
    const std::vector<uint32_t>& committed_facet_states,
    uint64_t committed_revision, uint64_t stroke_id) const noexcept
{
    const auto log_result = [&](const char* result, const char* reason,
                                const GpuPaintCanonicalPageBaseline* baseline = nullptr) {
        try {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_page_baseline_bootstrap"
                    << " mesh_idx=" << render_dst.mesh_idx
                    << " stroke_id=" << stroke_id
                    << " commit_revision=" << committed_revision
                    << " result=" << result << " reason=" << reason
                    << " baseline_frozen="
                    << PaintProfiling::bool_flag(
                           baseline != nullptr && baseline->valid())
                    << " semantic_visible_hash="
                    << (baseline != nullptr ?
                            baseline->semantic_identity.visible_hash : 0u)
                    << " residency_installed="
                    << PaintProfiling::bool_flag(
                           render_dst.paged_store_residency != nullptr)
                    << " cpu_store_required=0 gl_wait=0";
            });
        } catch (...) {}
    };

    try {
        const bool implicit_default_store = [&]() {
            if (!stroke_src.sparse_hierarchy_store.initialized ||
                stroke_src.sparse_hierarchy_store.facet_count !=
                    stroke_src.source_facet_count)
                return false;
            const auto& store = stroke_src.sparse_hierarchy_store.store;
            const auto& revision = store.revision();
            const auto& identity = store.identity();
            return revision.mesh_revision == stroke_src.mesh_revision &&
                revision.domain_revision == stroke_src.domain_revision &&
                revision.commit_revision == committed_revision &&
                store.hierarchy().default_state() ==
                    SurfacePaintState::Unpainted &&
                store.hierarchy().explicit_node_count() == 0u &&
                identity.explicit_node_count == 0u;
        }();
        const auto* phase0 = stroke_src.sparse_domain.phase0_owner;
        const bool exact_implicit_default = implicit_default_store ||
            (!stroke_src.sparse_hierarchy_store.initialized && phase0 == &render_dst &&
             &phase0->sparse_domain == stroke_src.sparse_domain.owner &&
             !phase0->has_mixed_source_facets &&
             committed_facet_states.size() == stroke_src.source_facet_count &&
             std::all_of(committed_facet_states.begin(), committed_facet_states.end(),
                 [](uint32_t state) { return state == uint32_t(SurfacePaintState::Unpainted); }));
        const bool eligible =
            exact_implicit_default &&
            stroke_src.source_facet_count != 0u &&
            stroke_src.source_facet_count <=
                std::numeric_limits<uint32_t>::max() &&
            render_dst.initialized && stroke_src.initialized &&
            render_dst.mesh_idx == stroke_src.mesh_idx &&
            render_dst.mesh_revision == stroke_src.mesh_revision &&
            render_dst.domain_revision == stroke_src.domain_revision &&
            render_dst.source_facet_count == stroke_src.source_facet_count &&
            stroke_src.render_mesh_resources == &render_dst &&
            render_dst.paged_store_residency == nullptr &&
            render_dst.page_authority_residency_pending == nullptr &&
            committed_revision !=
                std::numeric_limits<uint64_t>::max();
        if (!eligible) {
            log_result("skipped", "not_exact_implicit_default");
            return {};
        }
        if (!ensure_persistent_hierarchy_publish_program() ||
            !ensure_persistent_hierarchy_working_program()) {
            log_result("skipped", "program_unavailable");
            return {};
        }

        SurfacePaintRevision baseline_revision = implicit_default_store ?
            stroke_src.sparse_hierarchy_store.store.revision() :
            SurfacePaintRevision {};
        if (!implicit_default_store) {
            baseline_revision.mesh_revision = stroke_src.mesh_revision;
            baseline_revision.domain_revision = stroke_src.domain_revision;
            baseline_revision.commit_revision = committed_revision;
        }
        const auto archive = CanonicalPageSource::create_default(
            static_cast<uint32_t>(stroke_src.source_facet_count),
            SurfacePaintState::Unpainted,
            kImplicitDefaultSourcePageCapacity);
        const GpuPaintCanonicalPageBaseline baseline =
            GpuPaintCanonicalPageBaseline::from_implicit_default(
                archive, baseline_revision);
        if (!baseline.valid()) {
            log_result("rejected", "baseline_create_failed");
            return {};
        }

        auto canonical_owner =
            std::make_shared<GpuPaintCanonicalStoreOwner>();
        GpuPaintCanonicalStoreShadowReport seed_report;
        const auto seed_status = canonical_owner->seed_page_baseline(
            baseline, kSurfacePaintDefaultHistoryHorizon, seed_report);
        gpu_paint_log_canonical_store_shadow(
            "implicit_default_page_bootstrap", baseline_revision,
            seed_report);
        if (seed_status != GpuPaintCanonicalStoreShadowStatus::Seeded &&
            seed_status != GpuPaintCanonicalStoreShadowStatus::NoChange) {
            log_result("rejected", "owner_seed_failed");
            return {};
        }

        uint64_t external_resident_bytes = gpu_paint_memory_add(
            render_dst.persistent_hierarchy.committed.resident_bytes,
            render_dst.persistent_hierarchy.candidate.resident_bytes);
        external_resident_bytes = gpu_paint_memory_add(
            external_resident_bytes,
            gpu_paint_persistent_hierarchy_working_owned_resident_bytes(
                stroke_src.persistent_hierarchy_working));
        if (external_resident_bytes ==
            std::numeric_limits<uint64_t>::max()) {
            log_result("rejected", "external_residency_overflow");
            return {};
        }
        const uint64_t previous_budget =
            stroke_src.persistent_hierarchy_memory_budget.budget_bytes;
        stroke_src.persistent_hierarchy_memory_budget =
            gpu_paint_query_memory_budget(external_resident_bytes,
                                          previous_budget);
        gpu_paint_log_memory_budget(
            stroke_src.persistent_hierarchy_memory_budget,
            "page_baseline_bootstrap", stroke_id);
        const auto& budget = stroke_src.persistent_hierarchy_memory_budget;
        if (!budget.selected || budget.budget_bytes == 0u ||
            external_resident_bytes > budget.budget_bytes) {
            log_result("rejected", "residency_budget_unavailable");
            return {};
        }

        GpuPaintPagedStoreResidencyRequest request;
        request.archive = baseline.archive;
        request.page_baseline = baseline;
        request.revision = baseline_revision;
        request.root_count = baseline.root_count;
        request.default_state = baseline.default_state;
        request.publish_program =
            m_persistent_hierarchy_publish_program->get_id();
        request.working_program =
            m_persistent_hierarchy_working_program->get_id();
        request.budget_bytes = budget.budget_bytes;
        request.external_resident_bytes = external_resident_bytes;

        auto residency = std::make_shared<GpuPaintPagedStoreResidency>();
        residency->inherit_canonical_store_shadow_owner(canonical_owner);
        if (!residency->stage(request) ||
            !page_baseline_exact_match(
                residency->staged_page_baseline(), baseline) ||
            !page_baseline_exact_match(
                canonical_owner->current_page_baseline(), baseline)) {
            log_result("rejected", "residency_stage_failed");
            return {};
        }

        // There is no older renderer owner to preserve during bootstrap. Hover
        // and queued edits share this Pending facade; zero-timeout polls finish
        // preparation without creating a paint operation or a history entry.
        render_dst.paged_store_residency = std::move(residency);
        log_result("pending", "implicit_default_seeded", &baseline);
        return baseline;
    } catch (...) {
        log_result("rejected", "exception");
        return {};
    }
}

GpuPaintPageResidencyTransitionStatus
GpuPaintStrokePipeline::stage_or_poll_page_authority_residency(
    GpuPaintMeshResources& render_dst,
    const GpuPaintStrokeMeshResources& stroke_src,
    const GpuPaintCanonicalPageBaseline& page_baseline,
    const SurfacePaintRevision& target_revision,
    std::shared_ptr<GpuPaintPagedStoreResidency>& pending,
    bool defer_install_until_owner_current,
    uint64_t sibling_resident_bytes) const noexcept
{
    using TransitionStatus = GpuPaintPageResidencyTransitionStatus;
    using ResidencyStatus = GpuPaintPagedStoreResidencyStatus;

    const auto reject = [&](const char* reason) {
        // pending is private to this transition. Releasing it cannot mutate the
        // previously installed renderer residency or canonical Page owner.
        pending.reset();
        try {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_page_authority_residency_transition"
                    << " mesh_idx=" << render_dst.mesh_idx
                    << " stroke_id=" << target_revision.stroke_id
                    << " commit_revision=" << target_revision.commit_revision
                    << " result=rejected reason=" << reason
                    << " old_residency_retained="
                    << PaintProfiling::bool_flag(
                           render_dst.paged_store_residency != nullptr)
                    << " authority_unchanged=1";
            });
        } catch (...) {}
        return TransitionStatus::Rejected;
    };

    try {
        const bool tuple_valid = page_baseline.valid() &&
            page_baseline.revision == target_revision &&
            page_baseline.root_count == render_dst.source_facet_count &&
            render_dst.source_facet_count != 0u &&
            render_dst.source_facet_count <=
                std::numeric_limits<uint32_t>::max() &&
            render_dst.initialized && stroke_src.initialized &&
            render_dst.mesh_idx == stroke_src.mesh_idx &&
            render_dst.mesh_revision == target_revision.mesh_revision &&
            render_dst.domain_revision == target_revision.domain_revision &&
            stroke_src.mesh_revision == target_revision.mesh_revision &&
            stroke_src.domain_revision == target_revision.domain_revision &&
            stroke_src.source_facet_count == render_dst.source_facet_count &&
            (stroke_src.render_mesh_resources == nullptr ||
             stroke_src.render_mesh_resources == &render_dst);
        if (!tuple_valid)
            return reject("invalid_page_tuple");

        if (!ensure_persistent_hierarchy_publish_program() ||
            !ensure_persistent_hierarchy_working_program())
            return reject("program_unavailable");

        const auto old_residency = render_dst.paged_store_residency;
        const auto canonical_owner = old_residency != nullptr ?
            old_residency->canonical_store_owner() : nullptr;
        if (canonical_owner == nullptr ||
            canonical_owner->page_authority_circuit_broken())
            return reject("canonical_owner_unavailable");
        const GpuPaintCanonicalPageBaseline owner_baseline =
            canonical_owner->current_page_baseline();
        const bool owner_is_target =
            page_baseline_exact_match(owner_baseline, page_baseline);
        if (!owner_baseline.valid() ||
            (!defer_install_until_owner_current && !owner_is_target))
            return reject("canonical_owner_mismatch");

        // Idempotent calls do not allocate another facade. Older code may have
        // installed a pending Page facade directly, so poll it without waiting.
        if (old_residency != nullptr &&
            old_residency->matches(target_revision,
                                   page_baseline.semantic_identity) &&
            page_baseline_exact_match(
                old_residency->staged_page_baseline(), page_baseline)) {
            const ResidencyStatus status = old_residency->poll();
            if (status == ResidencyStatus::Ready) {
                pending.reset();
                return TransitionStatus::Ready;
            }
            return status == ResidencyStatus::Pending ?
                TransitionStatus::Pending :
                reject("installed_candidate_rejected");
        }

        if (pending != nullptr &&
            (!pending->matches(target_revision,
                               page_baseline.semantic_identity) ||
             !page_baseline_exact_match(
                 pending->staged_page_baseline(), page_baseline)))
            pending.reset();

        if (pending != nullptr) {
            const ResidencyStatus status = pending->poll();
            if (status == ResidencyStatus::Pending)
                return TransitionStatus::Pending;
            if (status != ResidencyStatus::Ready)
                return reject("candidate_rejected");

            // Authority can advance while a fence is pending. Re-prove both
            // the shared owner and immutable baseline immediately before the
            // only renderer-visible pointer swap.
            const bool owner_now_is_target = page_baseline_exact_match(
                canonical_owner->current_page_baseline(), page_baseline);
            if (pending->canonical_store_owner() != canonical_owner ||
                !pending->matches(target_revision,
                                  page_baseline.semantic_identity) ||
                !page_baseline_exact_match(
                    pending->staged_page_baseline(), page_baseline))
                return reject("authority_changed_before_swap");
            if (!owner_now_is_target) {
                if (!defer_install_until_owner_current)
                    return reject("authority_not_current_before_swap");
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_page_authority_residency_transition"
                        << " mesh_idx=" << render_dst.mesh_idx
                        << " stroke_id=" << target_revision.stroke_id
                        << " commit_revision="
                        << target_revision.commit_revision
                        << " result=prepared pointer_swap=0"
                        << " owner_commit_deferred=1 cpu_store_required=0"
                        << " gl_wait=0";
                });
                return TransitionStatus::Prepared;
            }

            const uint64_t new_resident_bytes = pending->resident_bytes();
            render_dst.paged_store_residency = std::move(pending);
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_page_authority_residency_transition"
                    << " mesh_idx=" << render_dst.mesh_idx
                    << " stroke_id=" << target_revision.stroke_id
                    << " commit_revision="
                    << target_revision.commit_revision
                    << " result=ready pointer_swap=1"
                    << " semantic_visible_hash="
                    << page_baseline.semantic_identity.visible_hash
                    << " semantic_structure_hash="
                    << page_baseline.semantic_identity.structure_hash
                    << " new_resident_bytes=" << new_resident_bytes
                    << " cpu_store_required=0 gl_wait=0";
            });
            return TransitionStatus::Ready;
        }

        // Include the other displays held for this multipart gesture as well
        // as the active part's allocations and Working READY.
        uint64_t external_resident_bytes = gpu_paint_memory_add(sibling_resident_bytes,
            gpu_paint_memory_add(render_dst.persistent_hierarchy.committed.resident_bytes,
                                 render_dst.persistent_hierarchy.candidate.resident_bytes));
        external_resident_bytes = gpu_paint_memory_add(
            external_resident_bytes,
            gpu_paint_persistent_hierarchy_working_owned_resident_bytes(
                stroke_src.persistent_hierarchy_working));
        const auto reusable_page_cache =
            gpu_paint_persistent_hierarchy_working_share_terminal_page_cache(
                stroke_src.persistent_hierarchy_working,
                page_baseline.receipt != nullptr ?
                    page_baseline.receipt->working_update_serial() : 0u,
                page_baseline.archive);
        if (old_residency != nullptr)
            external_resident_bytes = gpu_paint_memory_add(
                external_resident_bytes, old_residency->resident_bytes());
        if (external_resident_bytes ==
            std::numeric_limits<uint64_t>::max())
            return reject("external_residency_overflow");
        // The terminal cache is already present in either working-owned bytes
        // or its borrowed source residency. The new candidate becomes another
        // owner of the same allocation, so move that one physical charge from
        // external into the candidate's own accounting instead of counting it
        // twice during the overlap.
        // An exact cache reuse transfers the same GL allocation to the new
        // residency and therefore moves its charge from the external owners
        // into the candidate. A checkpoint successor is different: the
        // incremental cache copies old payloads into a new buffer while the
        // predecessor remains live, so both allocations must be charged until
        // the authority pointer swap retires the predecessor.
        if (reusable_page_cache != nullptr &&
            reusable_page_cache->archive == page_baseline.archive) {
            if (external_resident_bytes < reusable_page_cache->resident_bytes)
                return reject("reusable_cache_accounting");
            external_resident_bytes -= reusable_page_cache->resident_bytes;
        }

        const uint64_t previous_budget =
            stroke_src.persistent_hierarchy_memory_budget.budget_bytes;
        stroke_src.persistent_hierarchy_memory_budget =
            gpu_paint_query_memory_budget(external_resident_bytes,
                                          previous_budget);
        gpu_paint_log_memory_budget(
            stroke_src.persistent_hierarchy_memory_budget,
            "page_authority_residency", target_revision.stroke_id);
        const auto& budget = stroke_src.persistent_hierarchy_memory_budget;
        if (!budget.selected || budget.budget_bytes == 0u ||
            external_resident_bytes > budget.budget_bytes)
            return reject("residency_budget_unavailable");

        GpuPaintPagedStoreResidencyRequest request;
        request.archive = page_baseline.archive;
        request.page_baseline = page_baseline;
        request.revision = target_revision;
        request.identity = page_baseline.compatibility_identity_available ?
            page_baseline.compatibility_identity :
            SurfacePaintSparseStructuralIdentity {};
        request.root_count = page_baseline.root_count;
        request.default_state = page_baseline.default_state;
        request.publish_program =
            m_persistent_hierarchy_publish_program->get_id();
        request.working_program =
            m_persistent_hierarchy_working_program->get_id();
        request.budget_bytes = budget.budget_bytes;
        request.external_resident_bytes = external_resident_bytes;
        request.reusable_page_cache = reusable_page_cache;

        auto candidate = std::make_shared<GpuPaintPagedStoreResidency>();
        candidate->inherit_canonical_store_shadow_owner(canonical_owner);
        if (!candidate->stage(request))
            return reject("candidate_stage_failed");
        if (!page_baseline_exact_match(
                candidate->staged_page_baseline(), page_baseline))
            return reject("candidate_baseline_mismatch");
        const GpuPaintCanonicalPageBaseline owner_after_stage =
            canonical_owner->current_page_baseline();
        if (!page_baseline_exact_match(owner_after_stage, owner_baseline))
            return reject("authority_changed_during_stage");
        pending = std::move(candidate);
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_page_authority_residency_transition"
                << " mesh_idx=" << render_dst.mesh_idx
                << " stroke_id=" << target_revision.stroke_id
                << " commit_revision=" << target_revision.commit_revision
                << " result=pending external_resident_bytes="
                << external_resident_bytes
                << " candidate_resident_bytes=" << pending->resident_bytes()
                << " terminal_cache_reused="
                << PaintProfiling::bool_flag(reusable_page_cache != nullptr)
                << " budget_bytes=" << budget.budget_bytes
                << " old_residency_retained="
                << PaintProfiling::bool_flag(old_residency != nullptr)
                << " working_ready_retained=1 cpu_store_required=0 gl_wait=0";
        });
        return TransitionStatus::Pending;
    } catch (...) {
        return reject("exception");
    }
}
bool GpuPaintStrokePipeline::stage_persistent_hierarchy_preview(
    GpuPaintMeshResources&              render_dst,
    const GpuPaintStrokeMeshResources& stroke_src,
    uint64_t                            committed_revision,
    const SurfacePaintHierarchySnapshot* trusted_canonical_snapshot,
    bool                                scene_archive_only_roots) const noexcept
{
    if (!gpu_paint_hierarchy_authority_enabled(gpu_paint_requested_hierarchy_rollout_stage()))
        return true;

    // Authority may already have crossed its publication boundary before this
    // derived-view hook. Allocation, shader-loader, or driver exceptions must
    // therefore degrade the whole mesh to Legacy without escaping to a caller
    // that could mistake the published Store for an aborted transaction.
    try {
    // Authority has already crossed its publication boundary before this hook.
    // Clear renderer qualification first, even when CPU encoding, GL admission,
    // shader dispatch, or READY publication later fails. Old committed/candidate
    // GL objects may stay alive for safe deferred deletion, but Phase 0 can no
    // longer select them for the newer authoritative revision.
    gpu_paint_persistent_hierarchy_invalidate_renderer_qualification(
        render_dst.persistent_hierarchy);
    gpu_paint_invalidate_committed_active_roots(render_dst);

    const GpuPaintHierarchyRolloutStage hierarchy_stage =
        gpu_paint_requested_hierarchy_rollout_stage();
    const bool structural_source_required =
        gpu_paint_hierarchy_authority_enabled(hierarchy_stage) &&
        stroke_src.sparse_hierarchy_store.initialized;
    const bool structural_source_qualified =
        stroke_src.sparse_hierarchy_store.initialized &&
        stroke_src.sparse_hierarchy_store.facet_count ==
            render_dst.source_facet_count &&
        stroke_src.sparse_hierarchy_store.store.revision().mesh_revision ==
            render_dst.mesh_revision &&
        stroke_src.sparse_hierarchy_store.store.revision().domain_revision ==
            render_dst.domain_revision &&
        stroke_src.sparse_hierarchy_store.store.revision().commit_revision ==
            committed_revision;
    const bool initial_source_qualified =
        stroke_src.authority_baseline_initialized &&
        stroke_src.authority_baseline_mesh_revision ==
            render_dst.mesh_revision &&
        stroke_src.authority_baseline_domain_revision ==
            render_dst.domain_revision &&
        stroke_src.authority_baseline_commit_revision ==
            committed_revision;
    const bool qualified = stroke_src.source_facet_count ==
            render_dst.source_facet_count &&
        render_dst.source_facet_count != 0u &&
        (structural_source_required ? structural_source_qualified :
                                      initial_source_qualified);
    if (!qualified || !ensure_persistent_hierarchy_publish_program()) {
        render_dst.page_authority_residency_pending.reset();
        render_dst.paged_store_residency.reset();
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_persistent_hierarchy_stage"
                << " mesh_idx=" << render_dst.mesh_idx
                << " result=not_staged"
                << " reason=" << (!qualified ?
                    (structural_source_required ?
                        "structural_store_unqualified" :
                        "logical_hierarchy_unqualified") :
                    "publish_program_unavailable")
                << " commit_revision=" << committed_revision
                << " legacy_fallback_allowed=1";
        });
        return false;
    }

    if (structural_source_required) {
        const auto& store = stroke_src.sparse_hierarchy_store.store;
        const auto revision = store.revision();
        const auto identity = store.identity();
        const auto receipt = store.snapshot_receipt();
        if (!receipt.valid() || !ensure_persistent_hierarchy_working_program()) {
            render_dst.page_authority_residency_pending.reset();
            render_dst.paged_store_residency.reset();
            return false;
        }
        // The complete ordinary scene renders all explicit roots from this
        // exact canonical archive. Its source body supplies the implicit
        // default, so scanning every node again to upload a redundant root-ID
        // table would block the GUI thread on painter close.
        const bool archive_only_scene_qualified =
            scene_archive_only_roots && render_dst.lightweight_overlay &&
            receipt.snapshot().default_state == SurfacePaintState::Unpainted;
        if (scene_archive_only_roots && !archive_only_scene_qualified)
            return false;
        render_dst.scene_archive_only_roots = archive_only_scene_qualified;
        const bool roots_ready = !render_dst.lightweight_overlay ||
            archive_only_scene_qualified ||
            gpu_paint_upload_committed_active_roots(
                render_dst, receipt.snapshot(), committed_revision,
                identity.visible_hash);
        if (render_dst.paged_store_residency &&
            render_dst.paged_store_residency->matches(revision, identity) &&
            render_dst.paged_store_residency->status() !=
                GpuPaintPagedStoreResidencyStatus::Rejected) {
            render_dst.page_authority_residency_pending.reset();
            return true;
        }

        uint64_t retained = gpu_paint_memory_add(
            render_dst.persistent_hierarchy.committed.resident_bytes,
            render_dst.persistent_hierarchy.candidate.resident_bytes);
        retained = gpu_paint_memory_add(retained,
            gpu_paint_persistent_hierarchy_working_owned_resident_bytes(
                stroke_src.persistent_hierarchy_working));
        if (render_dst.paged_store_residency)
            retained = gpu_paint_memory_add(retained,
                render_dst.paged_store_residency->resident_bytes());
        if (!stroke_src.persistent_hierarchy_memory_budget.selected) {
            stroke_src.persistent_hierarchy_memory_budget = gpu_paint_query_memory_budget(retained);
            gpu_paint_log_memory_budget(stroke_src.persistent_hierarchy_memory_budget, "paged_display_load");
        }
        GpuPaintPagedStoreResidencyRequest request;
        request.receipt = receipt;
        request.revision = revision;
        request.identity = identity;
        request.root_count = static_cast<uint32_t>(render_dst.source_facet_count);
        request.default_state = receipt.snapshot().default_state;
        request.publish_program = m_persistent_hierarchy_publish_program->get_id();
        request.working_program = m_persistent_hierarchy_working_program->get_id();
        request.budget_bytes = stroke_src.persistent_hierarchy_memory_budget.budget_bytes;
        request.external_resident_bytes = retained;
        const auto shadow_owner = render_dst.paged_store_residency ?
            render_dst.paged_store_residency->canonical_store_shadow_owner() :
            nullptr;
        auto next = std::make_shared<GpuPaintPagedStoreResidency>();
        next->inherit_canonical_store_shadow_owner(shadow_owner);
        const bool staged = next->stage(request);
        // The old Store view is no longer qualified for this revision. Working
        // READY retains the exact post-commit picture until the new view is ready.
        render_dst.page_authority_residency_pending.reset();
        render_dst.paged_store_residency = std::move(next);
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_persistent_hierarchy_stage"
                << " mesh_idx=" << render_dst.mesh_idx
                << " commit_revision=" << committed_revision
                << " policy=canonical_store_paged_v1"
                << " result=" << (staged ? "pending" : "not_staged")
                << " active_roots_published=" << (roots_ready ? 1 : 0)
                << " explicit_nodes=" << identity.explicit_node_count
                << " full_image_encode=0 full_page_upload=0";
        });
        return staged;
    }
    render_dst.page_authority_residency_pending.reset();
    render_dst.paged_store_residency.reset();

    // Once structural Commit is enabled the Store is the sole canonical source
    // for renderer residency.  W1 Shadow remains an independent oracle and may
    // never reseed or replace a published adaptive Store/history value.
    SurfacePaintHierarchySnapshot owned_snapshot;
    const bool trusted_snapshot_reused =
        structural_source_required && trusted_canonical_snapshot != nullptr &&
        trusted_canonical_snapshot->nodes.size() ==
            stroke_src.sparse_hierarchy_store.store.identity()
                .explicit_node_count &&
        trusted_canonical_snapshot->default_state ==
            stroke_src.sparse_hierarchy_store.store.hierarchy().default_state();
    const SurfacePaintHierarchySnapshot* snapshot_source =
        trusted_snapshot_reused ? trusted_canonical_snapshot : nullptr;
    if (snapshot_source == nullptr) {
        owned_snapshot = structural_source_required ?
            stroke_src.sparse_hierarchy_store.store.hierarchy().snapshot() :
            stroke_src.authority_baseline.snapshot();
        snapshot_source = &owned_snapshot;
    }
    const SurfacePaintHierarchySnapshot& snapshot = *snapshot_source;
    const uint64_t active_root_logical_hash = structural_source_required ?
        stroke_src.sparse_hierarchy_store.store.identity().visible_hash :
        stroke_src.authority_baseline_logical_hash;
    const bool active_roots_published = !render_dst.lightweight_overlay ||
        gpu_paint_upload_committed_active_roots(
            render_dst, snapshot, committed_revision,
            active_root_logical_hash);
    const size_t mixed_pages = static_cast<size_t>(std::count_if(
        snapshot.nodes.begin(), snapshot.nodes.end(),
        [](const SurfacePaintHierarchyNodeSnapshot& node) {
            return node.kind == SurfacePaintHierarchyNodeKind::Mixed;
        }));
    const bool implicit_default_cold_start = snapshot.nodes.empty();
    // Store-backed seeds need no speculative full-size standby. Subsequent
    // strokes use bounded COW windows; actual live allocations still count.
    const bool reserve_replacement = !structural_source_required;
    GLint64 max_block_bytes = 0;
    GLint max_texture_buffer_texels = 0;
    ::Slic3r::GUI::paint_compute::GetInteger64v(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &max_block_bytes);
    ::Slic3r::GUI::paint_compute::GetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE, &max_texture_buffer_texels);
    if (!stroke_src.persistent_hierarchy_memory_budget.selected) {
        const uint64_t owned = gpu_paint_memory_add(
            gpu_paint_memory_add(render_dst.persistent_hierarchy.committed.resident_bytes,
                                 render_dst.persistent_hierarchy.candidate.resident_bytes),
            gpu_paint_persistent_hierarchy_working_owned_resident_bytes(stroke_src.persistent_hierarchy_working));
        stroke_src.persistent_hierarchy_memory_budget = gpu_paint_query_memory_budget(owned);
        gpu_paint_log_memory_budget(stroke_src.persistent_hierarchy_memory_budget, "display_load");
    }
    const uint64_t residency_budget_bytes = stroke_src.persistent_hierarchy_memory_budget.budget_bytes;
    uint64_t retained_bytes = 0u;
    const bool retained_size_valid =
        gpu_paint_persistent_hierarchy_admit_peak_residency(
            render_dst.persistent_hierarchy.committed.resident_bytes,
            render_dst.persistent_hierarchy.candidate.resident_bytes,
            residency_budget_bytes, retained_bytes);
    const uint64_t working_bytes = gpu_paint_persistent_hierarchy_working_owned_resident_bytes(
        stroke_src.persistent_hierarchy_working);
    uint64_t all_retained_bytes = 0u;
    const bool peak_size_valid = retained_size_valid &&
        gpu_paint_persistent_hierarchy_admit_peak_residency(retained_bytes, working_bytes,
            residency_budget_bytes, all_retained_bytes);
    const size_t maximum_pages = peak_size_valid && max_block_bytes > 0 &&
            max_texture_buffer_texels > 0 ?
        gpu_paint_persistent_hierarchy_page_capacity_limit(
            implicit_default_cold_start ? 1u : render_dst.source_facet_count,
            all_retained_bytes, residency_budget_bytes,
            static_cast<uint64_t>(max_block_bytes),
            static_cast<uint64_t>(max_texture_buffer_texels), reserve_replacement) : 0u;
    if (maximum_pages == 0u || mixed_pages > maximum_pages ||
        committed_revision == std::numeric_limits<uint64_t>::max()) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_persistent_hierarchy_stage"
                << " mesh_idx=" << render_dst.mesh_idx
                << " result=not_staged reason=page_or_revision_budget"
                << " mixed_pages=" << mixed_pages
                << " page_budget=" << maximum_pages
                << " retained_resident_bytes=" << retained_bytes
                << " working_owned_bytes=" << working_bytes
                << " budget_bytes=" << residency_budget_bytes
                << " max_storage_block_bytes=" << max_block_bytes
                << " max_texture_buffer_texels=" << max_texture_buffer_texels
                << " commit_revision=" << committed_revision
                << " legacy_fallback_allowed=1";
        });
        return false;
    }

    const uint64_t last_allocator_epoch = std::max(
        render_dst.persistent_hierarchy.publication_serial,
        std::max(render_dst.persistent_hierarchy.committed.allocator_epoch,
                 render_dst.persistent_hierarchy.candidate.allocator_epoch));
    if (last_allocator_epoch == std::numeric_limits<uint64_t>::max()) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_persistent_hierarchy_stage"
                << " mesh_idx=" << render_dst.mesh_idx
                << " result=not_staged reason=allocator_epoch_exhausted"
                << " legacy_fallback_allowed=1";
        });
        return false;
    }
    const uint64_t allocator_epoch = last_allocator_epoch + 1u;

    // The committed image is also the immutable seed for P4H-W2 drag-time
    // candidates.  Encoding only the currently mixed pages would leave an
    // empty free list (and a uniform mesh would have zero storage), making the
    // first Boundary refinement deterministically fail.  Reserve bounded
    // growth headroom here; page exhaustion remains an explicit candidate
    // rejection and can never publish a coarse parent.
    // The historical facet_count/2 scaling made every commit stage a
    // page-capacity-sized image (up to ~100MB on a 1.7M facet mesh) even
    // though real strokes only refine a few thousand pages. Cap the
    // proportional term at a fixed ceiling so staging cost stays bounded;
    // CREALITY_PAINT_WORKING_HEADROOM_PAGES overrides the ceiling for
    // meshes/strokes that genuinely need more drag-time growth.
    const size_t headroom_ceiling = [maximum_pages]() {
        if (const char* value =
                std::getenv("CREALITY_PAINT_WORKING_HEADROOM_PAGES")) {
            const unsigned long long parsed =
                std::strtoull(value, nullptr, 10);
            if (parsed != 0ull && parsed <= maximum_pages)
                return static_cast<size_t>(parsed);
        }
        return kPersistentHierarchyWorkingHeadroomCeilingPages;
    }();
    const size_t proportional_headroom = std::min(
        std::max(mixed_pages / 2u, render_dst.source_facet_count / 2u),
        headroom_ceiling);
    const size_t requested_headroom = std::max(
        kPersistentHierarchyMinimumWorkingHeadroomPages,
        proportional_headroom);
    const size_t raw_page_capacity = mixed_pages > maximum_pages -
        std::min(requested_headroom, maximum_pages) ?
        maximum_pages :
        std::min(maximum_pages,
                 mixed_pages + requested_headroom);
    // Round capacity up to a fixed bucket so consecutive commits reuse the
    // same GL buffer allocations (the runtime keeps a two-slot ping-pong) and
    // the working store keeps stable seeding instead of reallocating a ~50MB
    // image on every small page-count change. A larger bucket makes capacity
    // crossings (and therefore full reallocation + full upload) rare.
    // CREALITY_PAINT_PAGE_CAPACITY_BUCKET overrides the bucket size.
    const size_t page_capacity_bucket = [maximum_pages]() {
        if (const char* value =
                std::getenv("CREALITY_PAINT_PAGE_CAPACITY_BUCKET")) {
            const unsigned long long parsed =
                std::strtoull(value, nullptr, 10);
            if (parsed != 0ull && parsed <= maximum_pages)
                return static_cast<size_t>(parsed);
        }
        return kPersistentHierarchyPageCapacityBucket;
    }();
    const size_t bucketed_page_capacity = std::min(
        maximum_pages,
        ((raw_page_capacity + page_capacity_bucket - 1u) /
         page_capacity_bucket) *
            page_capacity_bucket);
    // A uniform baseline used to stop at exactly the 262144-page headroom
    // minimum, while the first Mixed page rounded the next image to 393216.
    // That guaranteed two full allocations/uploads before the A/B ping-pong
    // had matching shapes. Reserve the bucket that contains the first Mixed
    // page from the initial baseline onward, so both preallocated slots remain
    // shape-compatible with ordinary early commits.
    const size_t stable_page_capacity_floor =
        gpu_paint_persistent_hierarchy_stable_capacity_floor(
            kPersistentHierarchyMinimumWorkingHeadroomPages,
            page_capacity_bucket, maximum_pages);
    // The implicit default root image owns no page handle. Keep only one dummy
    // pool slot to satisfy the immutable source ABI; live-stroke COW pages are
    // separately prewarmed and do not consume committed free-list headroom.
    // Explicit hierarchies retain the normal capacity bucket policy.
    const size_t page_capacity = implicit_default_cold_start ? 1u :
        std::max(bucketed_page_capacity, stable_page_capacity_floor);

    // Keep the rotated READY prefix strictly before the end of the committed
    // image's headroom. The working runtime may append a larger transient page
    // range without relocating physical handles; this bound makes the old
    // cyclic free range plus the appended slots one contiguous cyclic range in
    // the enlarged address space. A full image has no rotatable headroom.
    const size_t free_headroom = page_capacity - mixed_pages;
    const size_t extension_stable_rotation_span =
        std::min(mixed_pages, free_headroom);

    GpuPaintPersistentHierarchyEncodeOptions encode_options;
    encode_options.facet_count = render_dst.source_facet_count;
    encode_options.page_capacity = page_capacity;
    encode_options.allocator_epoch = allocator_epoch;
    encode_options.working_revision = committed_revision;
    encode_options.physical_slot_rotation =
        extension_stable_rotation_span == 0u ? 0u :
        static_cast<uint32_t>(
            allocator_epoch % extension_stable_rotation_span);
    encode_options.allow_implicit_default_roots = implicit_default_cold_start;

    GpuPaintPersistentHierarchyImage image;
    GpuPaintPersistentHierarchyImageReport image_report;
    const auto image_encode_start = std::chrono::steady_clock::now();
    const GpuPaintPersistentHierarchyImageStatus image_status =
        gpu_paint_encode_persistent_hierarchy_image(
            snapshot, encode_options, image, image_report);
    log_elapsed_us("gpu_paint_commit_stage_tail_shadow_image_encode",
                   image_encode_start);
    if (image_status != GpuPaintPersistentHierarchyImageStatus::Success) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_persistent_hierarchy_stage"
                << " mesh_idx=" << render_dst.mesh_idx
                << " result=not_staged reason=cpu_image_rejected"
                << " image_status=" << image_status_name(image_status)
                << " mixed_pages=" << image_report.mixed_page_count
                << " commit_revision=" << committed_revision
                << " legacy_fallback_allowed=1";
        });
        return false;
    }

    GpuPaintPersistentHierarchyStageOptions stage_options;
    stage_options.budget_bytes = residency_budget_bytes;
    stage_options.reserve_replacement = reserve_replacement;
    stage_options.external_resident_bytes = working_bytes;
    GpuPaintPersistentHierarchyRuntimeReport runtime_report;
    const auto stage_candidate_start = std::chrono::steady_clock::now();
    const GpuPaintPersistentHierarchyRuntimeStatus runtime_status =
        gpu_paint_persistent_hierarchy_stage_candidate(
            render_dst.persistent_hierarchy, image,
            m_persistent_hierarchy_publish_program->get_id(), stage_options,
            runtime_report);
    log_elapsed_us("gpu_paint_commit_stage_tail_display_handoff_candidate",
                   stage_candidate_start);
    const bool staged =
        runtime_status == GpuPaintPersistentHierarchyRuntimeStatus::Success;
    const bool renderer_qualified = staged &&
        gpu_paint_persistent_hierarchy_set_renderer_qualification(
            render_dst.persistent_hierarchy, render_dst.mesh_revision,
            render_dst.domain_revision, image.working_revision,
            image.allocator_epoch, image.logical_hash, image.wire_hash);
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_persistent_hierarchy_stage"
            << " mesh_idx=" << render_dst.mesh_idx
            << " result=" << (renderer_qualified ? "staged" : "not_staged")
            << " runtime_status=" << runtime_status_name(runtime_status)
            << " image_status=" << image_status_name(image_status)
            << " root_count=" << image.root_count
            << " implicit_default_roots="
            << PaintProfiling::bool_flag(
                   gpu_paint_persistent_hierarchy_has_implicit_default_roots(image))
            << " mixed_pages=" << image.pool_header.allocation_count
            << " reserve_replacement=" << PaintProfiling::bool_flag(reserve_replacement)
            << " residency_budget_bytes=" << residency_budget_bytes
            << " page_capacity=" << image.page_capacity
            << " page_budget=" << maximum_pages
            << " page_capacity_bucket=" << page_capacity_bucket
            << " stable_page_capacity_floor="
            << stable_page_capacity_floor
            << " implicit_default_cold_start="
            << PaintProfiling::bool_flag(implicit_default_cold_start)
            << " allocator_epoch=" << image.allocator_epoch
            << " working_revision=" << image.working_revision
            << " logical_hash=" << image.logical_hash
            << " wire_hash=" << image.wire_hash
            << " requested_bytes=" << runtime_report.requested_bytes
            << " retained_resident_bytes="
            << runtime_report.retained_resident_bytes
            << " peak_resident_bytes=" << runtime_report.peak_resident_bytes
            << " staging_slot_page_capacity="
            << runtime_report.staging_slot_page_capacity
            << " staging_reuse_reason="
            << gpu_paint_persistent_hierarchy_staging_reuse_reason_name(
                   runtime_report.staging_reuse_reason)
            << " staging_fence_signaled="
            << PaintProfiling::bool_flag(
                   runtime_report.staging_fence_signaled)
            << " staging_slot_reused="
            << PaintProfiling::bool_flag(
                   runtime_report.staging_slot_reused)
            << " upload_mode="
            << gpu_paint_persistent_hierarchy_upload_mode_name(
                   runtime_report.upload_mode)
            << " partial_upload_reason="
            << gpu_paint_persistent_hierarchy_partial_upload_reason_name(
                   runtime_report.partial_upload_reason)
            << " full_payload_bytes="
            << runtime_report.full_payload_bytes
            << " changed_payload_bytes="
            << runtime_report.changed_payload_bytes
            << " uploaded_payload_bytes="
            << runtime_report.uploaded_payload_bytes
            << " root_run_count=" << runtime_report.root_run_count
            << " child_run_count=" << runtime_report.child_run_count
            << " slot_run_count=" << runtime_report.slot_run_count
            << " standby_preallocation_attempted="
            << PaintProfiling::bool_flag(
                   runtime_report.standby_preallocation_attempted)
            << " standby_preallocated="
            << PaintProfiling::bool_flag(
                   runtime_report.standby_preallocated)
            << " standby_preallocation_bytes="
            << runtime_report.standby_preallocation_bytes
            << " standby_clone_copy_bytes="
            << runtime_report.standby_clone_copy_bytes
            << " trusted_snapshot_reused="
            << PaintProfiling::bool_flag(
                   trusted_snapshot_reused)
            << " active_roots_published="
            << PaintProfiling::bool_flag(active_roots_published)
            << " active_root_count="
            << render_dst.committed_active_root_count
            << " previous_committed_preserved="
            << PaintProfiling::bool_flag(runtime_report.previous_committed_preserved)
            << " renderer_qualified="
            << PaintProfiling::bool_flag(renderer_qualified)
            << " legacy_fallback_allowed="
            << PaintProfiling::bool_flag(!renderer_qualified);
    });
    return renderer_qualified;
    } catch (...) {
        gpu_paint_invalidate_mesh_hierarchy(render_dst);
        gpu_paint_invalidate_committed_active_roots(render_dst);
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_persistent_hierarchy_stage"
                << " mesh_idx=" << render_dst.mesh_idx
                << " result=not_staged reason=exception"
                << " commit_revision=" << committed_revision
                << " legacy_fallback_allowed=1";
        });
        return false;
    }
}

} // namespace Slic3r::GUI
