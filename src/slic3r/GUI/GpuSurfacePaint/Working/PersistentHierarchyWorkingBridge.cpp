#include "../Operations/RegionSchedule.hpp"
// P4H-W2 GUI-thread bridge from accepted brush samples to the private persistent
// hierarchy working runtime.  CPU work is deliberately limited to immutable
// source-facet reachability and fixed-point root preparation.  Every dyadic cell
// relation, refinement, page allocation, coverage union, and categorical write
// is performed by gpu_surface_paint_persistent_hierarchy_work.cs.  Returned GL
// views are borrowed for one draw only and never become Store/history identity.

#include "../Compute/ComputeBackend.hpp"
#include "StrokePipeline.hpp"
#include "AcceptedHeightBuilderInput.hpp"
#include "../Operations/HeightRange.hpp"
#include "../Integration/ProgressSchedule.hpp"

#include "../Policy/HierarchyRollout.hpp"
#include "../Rendering/PersistentHierarchyRuntime.hpp"
#include "../Rendering/MeshResources.hpp"
#include "../Rendering/PagedStoreResidency.hpp"
#include "libslic3r/PaintProfiling.hpp"
#include "slic3r/GUI/GUI_App.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstdint>
#include <fstream>
#include <limits>
#include <new>
#include <set>
#include <string>

namespace Slic3r::GUI {
namespace {

using RuntimeStatus = GpuPaintPersistentHierarchyWorkingRuntimeStatus;
using SegmentStatus = GpuPaintPersistentHierarchySegmentBuildStatus;

GpuPaintWorkingDiagnosticVariant working_diagnostic_variant()
{
    // One process-wide choice keeps prewarm, programs and every incarnation
    // paired even if a diagnostic launcher later changes its environment.
    static const GpuPaintWorkingDiagnosticVariant variant = [] {
        const char* enabled = std::getenv("CREALITY_GPU_PAINT_COPY_BIRTH_DIAGNOSTIC");
        return enabled != nullptr && enabled[0] == '1' && enabled[1] == '\0' ?
            GpuPaintWorkingDiagnosticVariant::CopyBirthV1 :
            GpuPaintWorkingDiagnosticVariant::None;
    }();
    return variant;
}

const char* runtime_status_name(RuntimeStatus status)
{
    switch (status) {
    case RuntimeStatus::Success: return "success";
    case RuntimeStatus::Pending: return "pending";
    case RuntimeStatus::Paused: return "paused";
    case RuntimeStatus::Busy: return "busy";
    case RuntimeStatus::InvalidArgument: return "invalid_argument";
    case RuntimeStatus::WrongThread: return "wrong_thread";
    case RuntimeStatus::MissingOpenGl43: return "missing_opengl_43";
    case RuntimeStatus::MissingProgram: return "missing_program";
    case RuntimeStatus::SourceNotReady: return "source_not_ready";
    case RuntimeStatus::SourceStale: return "source_stale";
    case RuntimeStatus::AdmissionRejected: return "admission_rejected";
    case RuntimeStatus::BufferCreateFailed: return "buffer_create_failed";
    case RuntimeStatus::BufferCopyFailed: return "buffer_copy_failed";
    case RuntimeStatus::ScratchUploadFailed: return "scratch_upload_failed";
    case RuntimeStatus::DispatchFailed: return "dispatch_failed";
    case RuntimeStatus::FenceFailed: return "fence_failed";
    case RuntimeStatus::HeaderReadbackFailed: return "header_readback_failed";
    case RuntimeStatus::PublicationRejected: return "publication_rejected";
    case RuntimeStatus::NoCandidate: return "no_candidate";
    }
    return "unknown";
}

bool advance_ready_serial_from_publication_observation(
    GpuPaintStrokeSession& session,
    RuntimeStatus status,
    const GpuPaintPersistentHierarchyWorkingRuntimeReport& report)
{
    // Only poll()/wait_latest() may provide PublicationObserved evidence.
    // A paused dispatch can describe an already-published prefix while carrying
    // the newer, still-unpublished requested serial, so dispatch reports must
    // never call this helper.
    if (!gpu_paint_persistent_hierarchy_working_report_confirms_ready_publication(
            GpuPaintPersistentHierarchyWorkingCompletionEvidence::
                PublicationObserved,
            status, report))
        return false;

    const uint64_t previous_ready_serial =
        session.persistent_hierarchy_latest_ready_serial;
    session.persistent_hierarchy_latest_ready_serial = std::max(
        previous_ready_serial, report.update_serial);
    return session.persistent_hierarchy_latest_ready_serial >
           previous_ready_serial;
}

bool metric_matches(const SurfacePaintTransformMetric& lhs,
                    const SurfacePaintTransformMetric& rhs)
{
    return lhs.valid == rhs.valid &&
           lhs.min_singular_value == rhs.min_singular_value &&
           (lhs.local_to_world_linear.array() ==
            rhs.local_to_world_linear.array()).all() &&
           (lhs.world_to_local_linear.array() ==
            rhs.world_to_local_linear.array()).all() &&
           (lhs.local_to_world_normal.array() ==
            rhs.local_to_world_normal.array()).all();
}

bool phase0_tuple_matches(const GpuPaintMeshResources& owner,
                          const GpuPaintStrokeSession& session)
{
    const auto& qualification =
        owner.persistent_hierarchy.renderer_qualification;
    return qualification.valid &&
           qualification.mesh_revision == session.mesh_revision &&
           qualification.domain_revision == session.domain_revision &&
           qualification.commit_revision == session.base_commit_revision;
}

// Completes only already-signaled Phase-0 publication work.  It never waits and
// never reads a header until its fence reports signaled.  Pending therefore
// means a whole-mesh Legacy frame, not a reason to block mouse input.
GpuPaintPersistentHierarchyGlView phase0_committed_source(
    GpuPaintMeshResources& owner,
    const GpuPaintStrokeSession& session)
{
    if (!phase0_tuple_matches(owner, session))
        return {};

    if (owner.persistent_hierarchy.candidate_valid) {
        GpuPaintPersistentHierarchyGlView candidate =
            gpu_paint_persistent_hierarchy_candidate_view(
                owner.persistent_hierarchy);
        if (!candidate.resident) {
            GpuPaintPersistentHierarchyRuntimeReport poll_report;
            const auto poll = gpu_paint_persistent_hierarchy_poll_candidate(
                owner.persistent_hierarchy, poll_report);
            if (poll != GpuPaintPersistentHierarchyRuntimeStatus::Success) {
                if (poll != GpuPaintPersistentHierarchyRuntimeStatus::Pending)
                    gpu_paint_persistent_hierarchy_invalidate_renderer_qualification(
                        owner.persistent_hierarchy);
                return {};
            }
            candidate = gpu_paint_persistent_hierarchy_candidate_view(
                owner.persistent_hierarchy);
        }
        if (!candidate.resident) {
            gpu_paint_persistent_hierarchy_invalidate_renderer_qualification(
                owner.persistent_hierarchy);
            return {};
        }
        GpuPaintPersistentHierarchyRuntimeReport promote_report;
        if (gpu_paint_persistent_hierarchy_promote_candidate(
                owner.persistent_hierarchy, candidate.allocator_epoch,
                candidate.working_revision, candidate.logical_hash,
                promote_report) !=
            GpuPaintPersistentHierarchyRuntimeStatus::Success) {
            gpu_paint_persistent_hierarchy_invalidate_renderer_qualification(
                owner.persistent_hierarchy);
            return {};
        }
    }

    GpuPaintPersistentHierarchyGlView source =
        gpu_paint_persistent_hierarchy_committed_view(
            owner.persistent_hierarchy);
    if (!source.resident || !source.publication_verified ||
        source.root_count != owner.source_facet_count ||
        source.working_revision != session.base_commit_revision) {
        gpu_paint_persistent_hierarchy_invalidate_renderer_qualification(
            owner.persistent_hierarchy);
        return {};
    }
    return source;
}

void log_runtime_event(const char* phase,
                       const GpuPaintStrokeMeshResources& dst,
                       const GpuPaintStrokeSession& session,
                       RuntimeStatus status,
                       const GpuPaintPersistentHierarchyWorkingRuntimeReport& report,
                       const GpuPaintPersistentHierarchyCapacityClassification*
                       capacity = nullptr)
{
    const auto build = [&](auto& log) {
        log << "phase=" << phase << " mesh_idx=" << dst.mesh_idx << " stroke_id=" << session.stroke_id
            << " result=" << runtime_status_name(status) << " update_serial=" << report.update_serial << " root_count=" << report.root_count
            << " page_capacity=" << report.page_capacity << " allocation_count=" << report.allocation_count
            << " validation_ready_page_count=" << report.validation_ready_page_count << " scratch_bytes=" << report.scratch_bytes
            << " scratch_append_migration_bytes="
            << report.scratch_append_migration_bytes
            << " scratch_budget_bytes=" << report.scratch_budget_bytes
            << " scratch_budget_exceeded="
            << PaintProfiling::bool_flag(report.scratch_budget_exceeded)
            << " checkpoint_retired_scratch_bytes="
            << report.checkpoint_retired_scratch_bytes
            << " checkpoint_recovery_peak_bytes_saved="
            << report.checkpoint_recovery_peak_bytes_saved
            << " checkpoint_recovery_selected_peak_bytes="
            << report.checkpoint_recovery_selected_peak_bytes
            << " checkpoint_residency_backpressure="
            << PaintProfiling::bool_flag(
                   report.checkpoint_residency_backpressure)
            << " admission_reason="
            << gpu_paint_persistent_hierarchy_working_admission_reason_name(
                   report.admission_reason)
            << " total_residency_bytes=" << report.total_residency_bytes
            << " residency_budget_bytes=" << report.residency_budget_bytes
            << " residency_budget_exceeded="
            << PaintProfiling::bool_flag(report.residency_budget_exceeded)
            << " phase0_owner_resident_bytes=" << report.phase0_owner_resident_bytes
            << " working_reserved_bytes=" << report.working_reserved_bytes
            << " seeded_from_ready=" << PaintProfiling::bool_flag(report.seeded_from_ready)
            << " resumed_inactive_ready=" << PaintProfiling::bool_flag(report.resumed_inactive_ready)
            << " cloned_ready_seed=" << PaintProfiling::bool_flag(report.cloned_ready_seed)
            << " seed_update_serial=" << report.seed_update_serial << " error_flags=" << report.error_flags
            << " overflow_flags=" << report.overflow_flags << " capacity_issue_flags=" << (capacity != nullptr ? capacity->issue_flags : 0u)
            << " capacity_retryable_after_growth="
            << PaintProfiling::bool_flag(capacity != nullptr && capacity->retryable_after_capacity_growth)
            << " capacity_requires_continuation=" << PaintProfiling::bool_flag(capacity != nullptr && capacity->requires_continuation)
            << " capacity_requires_checkpoint=" << PaintProfiling::bool_flag(capacity != nullptr && capacity->requires_checkpoint)
            << " dispatch_evidence_layout="
            << gpu_paint_dispatch_evidence_layout_name(report.dispatch_evidence_layout)
            << " evidence_allocation_planned="
            << PaintProfiling::bool_flag(report.evidence_allocation_planned)
            << " page_dirty_bitmap_word_capacity=" << report.page_dirty_bitmap_word_capacity
            << " page_dirty_bitmap_bytes=" << report.page_dirty_bitmap_bytes
            << " initial_capacity_rebalanced="
            << PaintProfiling::bool_flag(
                   report.initial_capacity_rebalanced)
            << " initial_cow_requested_page_capacity="
            << report.initial_cow_requested_page_capacity
            << " initial_cow_selected_page_capacity="
            << report.initial_cow_selected_page_capacity
            << " initial_capacity_peak_bytes_saved="
            << report.initial_capacity_peak_bytes_saved
            << " initial_capacity_budget_headroom_bytes="
            << report.initial_capacity_budget_headroom_bytes
            << " visited_cell_count=" << report.visited_cell_count
            << " segment_cell_test_count=" << report.segment_cell_test_count << " state_write_count=" << report.state_write_count
            << " uniform_override_count=" << report.uniform_override_count << " boundary_terminal_count=" << report.boundary_terminal_count
            << " requested_segment_count=" << report.requested_segment_count << " applied_segment_count=" << report.applied_segment_count
            << " slice_base_segment_count=" << report.slice_base_segment_count << " slice_segment_count=" << report.slice_segment_count
            << " continuation_pending=" << PaintProfiling::bool_flag(report.continuation_pending)
            << " ready_prefix_published=" << PaintProfiling::bool_flag(report.ready_prefix_published)
            << " continuation_pause_count=" << report.continuation_pause_count
            << " frontier_capacity=" << report.frontier_capacity
            << " frontier_capacity_grow_count="
            << report.frontier_capacity_grow_count
            << " cow_root_override_count=" << report.cow_root_override_count
            << " cow_root_override_capacity=" << report.cow_root_override_capacity
            << " cow_override_page_count=" << report.cow_override_page_count
            << " cow_override_page_capacity=" << report.cow_override_page_capacity
            << " cow_local_page_max_capacity="
            << report.cow_local_page_max_capacity
            << " cow_device_page_ceiling="
            << report.cow_device_page_ceiling
            << " validation_policy="
            << (report.validation_dirty_page_word_count != 0u ?
                    "dirty_evidence_v2" : "full_scan")
            << " dirty_root_words="
            << report.validation_dirty_root_word_count
            << " dirty_page_words="
            << report.validation_dirty_page_word_count
            << " sealed_private_drain="
            << PaintProfiling::bool_flag(report.sealed_private_drain)
            << " cow_override_capacity_grow_count=" << report.cow_override_capacity_grow_count
            << " cow_checkpoint_requested=" << PaintProfiling::bool_flag(report.cow_checkpoint_requested)
            << " cow_checkpoint_published=" << PaintProfiling::bool_flag(report.cow_checkpoint_published)
            << " checkpoint_wire_compaction_required="
            << PaintProfiling::bool_flag(
                   report.checkpoint_wire_compaction_required)
            << " work_cursor_continuation="
            << PaintProfiling::bool_flag(report.work_cursor_continuation)
            << " cow_checkpoint_count=" << report.cow_checkpoint_count
            << " cow_checkpoint_source_page_count=" << report.cow_checkpoint_source_page_count
            << " cow_checkpoint_live_page_count=" << report.cow_checkpoint_live_page_count
            << " cow_checkpoint_reclaimed_page_count=" << report.cow_checkpoint_reclaimed_page_count
            << " cow_checkpoint_page_capacity=" << report.cow_checkpoint_page_capacity
            << " cow_checkpoint_retry_floor="
            << report.cow_checkpoint_retry_floor
            << " cow_checkpoint_exceeds_local_max="
            << PaintProfiling::bool_flag(
                   report.cow_checkpoint_exceeds_local_max)
            << " cow_checkpoint_capacity_growth_requested="
            << PaintProfiling::bool_flag(
                   report.cow_checkpoint_capacity_growth_requested)
            << " cow_checkpoint_no_progress=" << PaintProfiling::bool_flag(report.cow_checkpoint_no_progress)
            << " cow_growth_admission_rejected="
            << PaintProfiling::bool_flag(report.cow_growth_admission_rejected)
            << " cow_growth_budget_exact_fit="
            << PaintProfiling::bool_flag(report.cow_growth_budget_exact_fit)
            << " cow_growth_requested_page_capacity="
            << report.cow_growth_requested_page_capacity
            << " cow_growth_selected_page_capacity="
            << report.cow_growth_selected_page_capacity
            << " cow_growth_requested_peak_residency_bytes="
            << report.cow_growth_requested_peak_residency_bytes
            << " cow_growth_selected_peak_residency_bytes="
            << report.cow_growth_selected_peak_residency_bytes
            << " cow_growth_budget_headroom_bytes="
            << report.cow_growth_budget_headroom_bytes
            << " cow_growth_peak_bytes_saved="
            << report.cow_growth_peak_bytes_saved
            << " wire_base_segment_count=" << report.wire_base_segment_count
            << " wire_compaction_count=" << report.wire_compaction_count
            << " wire_compaction_applied="
            << PaintProfiling::bool_flag(report.wire_compaction_applied)
            << " wire_compaction_removed_segment_count="
            << report.wire_compaction_removed_segment_count
            << " wire_compaction_removed_root_count="
            << report.wire_compaction_removed_root_count
            << " cow_override_bytes=" << report.cow_override_bytes << " hierarchy_seed_copy_bytes=" << report.hierarchy_seed_copy_bytes
            << " wire_segment_append_upload_call_count=" << report.wire_segment_append_upload_call_count
            << " wire_root_append_upload_call_count=" << report.wire_root_append_upload_call_count
            << " wire_full_upload_call_count=" << report.wire_full_upload_call_count << " wire_upload_bytes=" << report.wire_upload_bytes
            << " wire_gpu_migration_call_count=" << report.wire_gpu_migration_call_count
            << " wire_gpu_migration_bytes=" << report.wire_gpu_migration_bytes
            << " wire_rebase_gpu_copy_bytes=" << report.wire_rebase_gpu_copy_bytes
            << " history_head_patch_count=" << report.history_head_patch_count
            << " history_cross_stroke_reset_patch_count=" << report.history_cross_stroke_reset_patch_count
            << " history_head_sparse_restore="
            << PaintProfiling::bool_flag(
                   report.history_head_sparse_restore)
            << " history_rebase_head_patch_count=" << report.history_rebase_head_patch_count
            << " history_tail_patch_count=" << report.history_tail_patch_count
            << " history_patch_upload_call_count=" << report.history_patch_upload_call_count
            << " history_patch_dispatch_count=" << report.history_patch_dispatch_count
            << " history_node_append_upload_call_count=" << report.history_node_append_upload_call_count
            << " history_full_upload_call_count=" << report.history_full_upload_call_count
            << " history_node_gpu_migration_call_count=" << report.history_node_gpu_migration_call_count
            << " history_node_gpu_migration_bytes=" << report.history_node_gpu_migration_bytes
            << " history_patch_upload_bytes=" << report.history_patch_upload_bytes
            << " history_index_build_us=" << report.history_index_build_us << " history_index_upload_us=" << report.history_index_upload_us
            << " cpu_poll_call_us=" << report.cpu_poll_call_us << " cpu_dispatch_call_us=" << report.cpu_dispatch_call_us
            << " cpu_gl_command_submit_us=" << report.cpu_gl_command_submit_us << " cpu_dispatch_outside_gl_submit_us="
            << (report.cpu_dispatch_call_us >= report.cpu_gl_command_submit_us ?
                    report.cpu_dispatch_call_us - report.cpu_gl_command_submit_us :
                    0u)
            << " diagnostic_slot=" << report.diagnostic_slot
            << " accepted_serial=" << session.persistent_hierarchy_latest_accepted_sample_serial
            << " hierarchy_serial=" << session.persistent_hierarchy_update_serial
            << " queued_serial=" << session.persistent_hierarchy_latest_queued_serial
            << " ready_serial=" << session.persistent_hierarchy_latest_ready_serial
            << " rendered_serial=" << session.persistent_hierarchy_latest_rendered_serial
            << " hierarchy_state=" << gpu_paint_hierarchy_sample_state_name(session.persistent_hierarchy_last_state)
            << " hierarchy_failure_reason=" << gpu_paint_hierarchy_failure_reason_name(session.persistent_hierarchy_failure_reason)
            << " legacy_fallback_allowed=1";
    };
    if (session.persistent_hierarchy_height_input_frozen &&
        session.persistent_hierarchy_page_native_fast_path &&
        (status == RuntimeStatus::Success || status == RuntimeStatus::Pending || status == RuntimeStatus::Paused))
        PaintProfiling::log_timing(build);
    else
        PaintProfiling::log_info(build);
}

GpuPaintPersistentHierarchyWorkingRuntimeOptions
working_runtime_options(const GpuPaintStrokeMeshResources& dst,
                        GpuPaintStrokeSession* session = nullptr)
{
    const auto& budget = session != nullptr && session->persistent_hierarchy_memory_budget.selected ?
        session->persistent_hierarchy_memory_budget : dst.persistent_hierarchy_memory_budget;
    const auto source_residency =
        dst.render_mesh_resources != nullptr ?
            dst.render_mesh_resources->paged_store_residency : nullptr;
    const auto page_owner = source_residency != nullptr ?
        source_residency->canonical_store_owner() : nullptr;
    const GpuPaintCanonicalPageBaseline source_baseline =
        source_residency != nullptr ? source_residency->page_baseline() :
                                      GpuPaintCanonicalPageBaseline {};
    const GpuPaintCanonicalPageBaseline owner_baseline =
        page_owner != nullptr ? page_owner->current_page_baseline() :
                                GpuPaintCanonicalPageBaseline {};
    const GpuPaintCanonicalPageBaseline& expected_baseline =
        session != nullptr ? session->authority_page_baseline :
                             source_baseline;
    const auto baseline_exact = [](
        const GpuPaintCanonicalPageBaseline& lhs,
        const GpuPaintCanonicalPageBaseline& rhs) {
        return lhs.valid() && rhs.valid() &&
            lhs.revision == rhs.revision &&
            lhs.semantic_identity == rhs.semantic_identity &&
            lhs.root_count == rhs.root_count &&
            lhs.default_state == rhs.default_state &&
            lhs.receipt == rhs.receipt && lhs.archive == rhs.archive &&
            lhs.canonical_source == rhs.canonical_source &&
            lhs.page_authority == rhs.page_authority &&
            lhs.cpu_store_fallback_available ==
                rhs.cpu_store_fallback_available;
    };
    const bool trusted_predecessor = expected_baseline.valid() &&
        (expected_baseline.page_authority ||
         expected_baseline.cpu_store_fallback_available ||
         expected_baseline.receipt == nullptr);
    const bool exact_source =
        baseline_exact(source_baseline, expected_baseline) &&
        baseline_exact(owner_baseline, expected_baseline);
    // Prewarm has no stroke session yet. It may choose the compact Page
    // allocation layout from a verified live source, without arming authority
    // for a future stroke. That stroke still freezes and verifies its own tuple.
    const bool page_source_available = source_residency != nullptr &&
        source_residency->status() ==
            GpuPaintPagedStoreResidencyStatus::Ready &&
        page_owner != nullptr &&
        !page_owner->page_authority_circuit_broken() &&
        trusted_predecessor && exact_source &&
        expected_baseline.root_count == dst.source_facet_count &&
        expected_baseline.revision.mesh_revision == dst.mesh_revision &&
        expected_baseline.revision.domain_revision == dst.domain_revision;
    const bool page_native_can_arm = session != nullptr && page_source_available &&
        gpu_paint_working_operation_page_authority_enabled(session->working_operation) &&
        expected_baseline.revision.mesh_revision == session->mesh_revision &&
        expected_baseline.revision.domain_revision == session->domain_revision &&
        expected_baseline.revision.commit_revision ==
            session->base_commit_revision;
    if (page_native_can_arm)
        session->persistent_hierarchy_page_native_fast_path = true;
    // Sticky after the first Page checkpoint. Losing the owner later
    // must terminate this private stroke instead of fabricating a partial
    // history from the remaining suffix.
    const bool page_native_fast_path = session != nullptr ?
        session->persistent_hierarchy_page_native_fast_path : page_source_available;
    auto options = gpu_paint_persistent_hierarchy_working_options_for_source(
        dst.source_facet_count,
        session != nullptr && session->working_operation != GpuPaintWorkingOperation::Brush,
        budget.selected ? budget.budget_bytes : kGpuPaintMemoryFallbackBudgetBytes,
        (dst.render_mesh_resources && dst.render_mesh_resources->paged_store_residency) ||
            gpu_paint_persistent_hierarchy_working_view(dst.persistent_hierarchy_working).cow_parent_page_cache,
        page_native_fast_path,
        session != nullptr && session->working_operation == GpuPaintWorkingOperation::HeightRange);
    options.diagnostic_variant = working_diagnostic_variant();
#ifdef __APPLE__
    if (budget.selected && !options.page_native_height_fast_path) {
        // A pair of default queues costs 384 MiB with display mirrors. Size
        // the initial preference from available logical growth, leaving the
        // rest for COW images, history and archive handoff. The runtime still
        // applies exact admission and any larger GPU-proven frontier floor.
        const uint64_t spare = budget.budget_bytes > budget.owned_bytes ?
            budget.budget_bytes - budget.owned_bytes : 0u;
        constexpr uint64_t pair_bytes = 2u * sizeof(GpuPaintPersistentHierarchyWorkingFrontierGpuRecord);
        const uint64_t preferred = std::max<uint64_t>(65536u, spare / 8u / pair_bytes);
        options.frontier_capacity = uint32_t(std::min<uint64_t>(options.frontier_capacity, preferred));
    }
#endif
    // Brush/Erase retains geometric history throughout the stroke; leave room
    // for that history without squeezing the traversal queues to tiny slices.
    // Buffers still grow on demand under device and total-residency limits.
    if (session && session->working_operation == GpuPaintWorkingOperation::Brush)
        options.scratch_budget_bytes = 6ull << 30u;
    if (session && options.page_native_height_fast_path)
        options.cow_override_page_initial_capacity = gpu_paint_height_startup_page_capacity(
            options.cow_override_page_initial_capacity, options.cow_override_page_minimum_capacity,
            session->height_startup_page_work, session->height_startup_page_work_valid);
    if (session && session->working_operation == GpuPaintWorkingOperation::Brush &&
        source_residency && source_residency->page_cache_owner()) {
        // Eight-root descriptors need a larger descriptor quantum to retain
        // the previous ~4096-root dispatch target. Pin and shader admission
        // can still reduce the actual slice before any GPU mutation.
        options.max_segments_per_continuation_slice = 512u;
        options.max_segments_per_catch_up_slice = 1024u;
    }
    if (session && session->working_operation == GpuPaintWorkingOperation::RegionCells) {
        gpu_paint_configure_region_slices(options);
    }
    if (session && session->working_operation == GpuPaintWorkingOperation::Brush &&
        session->persistent_hierarchy_brush_input_frozen && options.page_native_fast_path) {
        // Frozen Brush may use the existing immutable archive maintenance path.
        // Keep its ordinary COW ceiling and initial allocation: this is only a
        // scheduling target, never a larger memory admission or Height policy.
        options.archive_page_checkpoints = true;
        options.archive_checkpoint_pages = options.cow_override_page_max_capacity;
    }
    // Paged roots use source-facet sparse draws. Preserve the existing flat
    // runtime for older explicit-domain renderers without that geometry path.
    options.archive_page_checkpoints = options.archive_page_checkpoints &&
        dst.render_mesh_resources != nullptr && dst.render_mesh_resources->lightweight_overlay;
    return options;
}

uint32_t compact_published_working_wire_prefix(
    GpuPaintStrokeMeshResources& dst,
    GpuPaintStrokeSession& session,
    uint32_t ready_applied_segment_count,
    bool checkpoint_published)
{
    // A sample retained while an archive checkpoint was Busy is not registered
    // in the runtime yet. Dispatch must bind that serial/hash before rebasing
    // its wire. Keep the verified prefix and retry after dispatch below.
    if (session.persistent_hierarchy_update_serial !=
        dst.persistent_hierarchy_working.latest_requested_update_serial)
        return 0u;
    const uint64_t compact_started_us = PaintProfiling::timestamp_us();
    const auto& old_wire = session.persistent_hierarchy_working_wire();
    if (old_wire.segments.empty() ||
        !gpu_paint_working_history_may_retire(
            static_cast<GpuPaintWorkingOperation>(old_wire.segments.front().operation)))
        return 0u;
    const uint32_t old_segment_count =
        static_cast<uint32_t>(old_wire.segments.size());
    const auto scheduling = working_runtime_options(dst, &session);
    auto retention = gpu_paint_working_wire_retention(scheduling);
    if (session.persistent_hierarchy_region_streaming) {
        // The admitted window is bounded already. Ordinary retirement waits
        // for the whole window: compacting every GPU slice repeatedly copies
        // the suffix and can invalidate the inactive ping-pong predecessor.
        // Memory-pressure checkpoints must still be allowed to make progress.
        if (!checkpoint_published && ready_applied_segment_count < old_segment_count)
            return 0u;
        // Region spans contain up to 4096 roots each; the scheduling quantum is
        // a root count, not a descriptor retention requirement. Retire at the
        // verified window boundary instead of retaining 32769 such spans.
        retention.retained = kGpuPaintPersistentHierarchyWorkingWireRetainedReadySegments;
        retention.threshold = retention.retained + 1u;
    }
    // Keep the inactive ping-pong prefix inside the retained overlap. A fixed
    // 64-descriptor tail would discard it after each larger root batch and
    // force replay/reseeding. Amortize host/GPU suffix copies at the same scale.
    if (!gpu_paint_should_compact_persistent_hierarchy_working_wire(
            old_segment_count, ready_applied_segment_count,
            checkpoint_published, retention.retained, retention.threshold) ||
        session.persistent_hierarchy_working_segments.size() !=
            old_wire.segments.size())
        return 0u;

    // Join the admitted prefix before changing its wire coordinates. Only
    // retain already-admitted scratch; pressure/post-checkpoint rebases still run.
    if (!checkpoint_published &&
        gpu_paint_persistent_hierarchy_defer_archive_wire_compaction(
            dst.persistent_hierarchy_working))
        return 0u;

    // Ordinary compaction retains the configured ping-pong overlap.
    // A pressure checkpoint that has already consumed that entire overlap must
    // retain only one nonempty suffix segment; otherwise rebase removes zero
    // records and the next one-segment admission retry repeats forever.
    const uint32_t retained_ready_segment_count = checkpoint_published ?
        gpu_paint_persistent_hierarchy_checkpoint_retained_segment_count(
            ready_applied_segment_count) : retention.retained;
    const uint32_t remove_segment_count = ready_applied_segment_count -
        retained_ready_segment_count;
    GpuPaintPersistentHierarchyWorkingWire compacted_wire;
    GpuPaintPersistentHierarchyWorkingWireAppendState compacted_append_state;
    GpuPaintPersistentHierarchyWorkingReport compact_report;
    const auto compact_status =
        gpu_paint_compact_persistent_hierarchy_working_wire_prefix(
            old_wire,
            session.persistent_hierarchy_working_wire_append_state,
            remove_segment_count,
            static_cast<uint32_t>(dst.source_facet_count), compacted_wire,
            compacted_append_state, compact_report);
    if (compact_status != GpuPaintPersistentHierarchyWorkingStatus::Success) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_persistent_hierarchy_wire_compaction"
                << " mesh_idx=" << dst.mesh_idx
                << " stroke_id=" << session.stroke_id
                << " result=wire_rebuild_rejected"
                << " wire_status="
                << gpu_paint_persistent_hierarchy_working_status_name(
                       compact_status)
                << " retained_segment_count=" << old_segment_count
                << " ready_applied_segment_count="
                << ready_applied_segment_count
                << " retained_ready_segment_count="
                << retained_ready_segment_count
                << " requested_remove_segment_count="
                << remove_segment_count;
        });
        return 0u;
    }

    GpuPaintPersistentHierarchyWorkingRuntimeReport runtime_report;
    const RuntimeStatus runtime_status =
        gpu_paint_persistent_hierarchy_working_rebase_compacted_wire(
            dst.persistent_hierarchy_working, old_wire, compacted_wire,
            remove_segment_count, compact_report.compacted_root_record_count,
            session.persistent_hierarchy_update_serial, runtime_report);
    if (runtime_status != RuntimeStatus::Success) {
        log_runtime_event(
            "gpu_paint_persistent_hierarchy_wire_compaction", dst, session,
            runtime_status, runtime_report);
        return 0u;
    }

    session.persistent_hierarchy_latest_working_wire =
        std::move(compacted_wire);
    session.persistent_hierarchy_working_wire_append_state =
        std::move(compacted_append_state);
    session.persistent_hierarchy_working_segments.erase(
        session.persistent_hierarchy_working_segments.begin(),
        session.persistent_hierarchy_working_segments.begin() +
            remove_segment_count);
    session.persistent_hierarchy_compacted_segment_count +=
        remove_segment_count;
    ++session.persistent_hierarchy_wire_compaction_count;
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_persistent_hierarchy_wire_compaction"
            << " mesh_idx=" << dst.mesh_idx
            << " stroke_id=" << session.stroke_id
            << " result=applied"
            << " compact_wall_us=" << (PaintProfiling::timestamp_us() - compact_started_us)
            << " trigger="
            << (checkpoint_published ? "checkpoint_pressure" : "threshold")
            << " removed_segment_count=" << remove_segment_count
            << " removed_root_count="
            << compact_report.compacted_root_record_count
            << " retained_segment_count="
            << session.persistent_hierarchy_working_wire().segments.size()
            << " retained_root_count="
            << session.persistent_hierarchy_working_wire().roots.size()
            << " cumulative_compacted_segment_count="
            << session.persistent_hierarchy_compacted_segment_count
            << " compaction_count="
            << session.persistent_hierarchy_wire_compaction_count
            << " ready_serial="
            << session.persistent_hierarchy_latest_ready_serial
            << " latest_update_serial="
            << session.persistent_hierarchy_update_serial;
    });
    return remove_segment_count;
}

void compact_checkpoint_wire_after_dispatch(
    GpuPaintStrokeMeshResources& dst,
    GpuPaintStrokeSession& session,
    RuntimeStatus dispatch,
    const GpuPaintPersistentHierarchyWorkingRuntimeReport& dispatch_report,
    const GpuPaintPersistentHierarchyWorkingRuntimeReport& poll_report,
    const char* origin)
{
    // Checkpoint completion is a one-shot poll event. Its first rebase may be
    // deferred until dispatch registers a newer input retained during Busy.
    // Honor the persistent compaction request on every dispatch owner, even
    // when the next poll returns NoCandidate and no more mouse input arrives.
    if (dispatch != RuntimeStatus::Paused)
        return;
    const uint32_t prefix = dispatch_report.checkpoint_wire_compaction_required ?
        dispatch_report.applied_segment_count :
        (poll_report.cow_checkpoint_published ? poll_report.applied_segment_count : 0u);
    if (prefix == 0u)
        return;
    const uint32_t removed = compact_published_working_wire_prefix(dst, session, prefix, true);
    if (removed != 0u) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_checkpoint_resume"
                << " mesh_idx=" << dst.mesh_idx
                << " stroke_id=" << session.stroke_id
                << " result=wire_rebased policy=post_dispatch_retry_v1"
                << " origin=" << origin
                << " update_serial=" << session.persistent_hierarchy_update_serial
                << " removed_segment_count=" << removed
                << " wire_base_segment_count="
                << dst.persistent_hierarchy_working.wire_base_segment_count;
        });
    }
}

GpuPaintHierarchyFailureReason wire_failure_reason(
    GpuPaintPersistentHierarchyWorkingStatus status)
{
    switch (status) {
    case GpuPaintPersistentHierarchyWorkingStatus::SegmentLimitExceeded:
        return GpuPaintHierarchyFailureReason::SegmentLimit;
    case GpuPaintPersistentHierarchyWorkingStatus::RootLimitExceeded:
        return GpuPaintHierarchyFailureReason::RootLimit;
    case GpuPaintPersistentHierarchyWorkingStatus::FrontierLimitExceeded:
        return GpuPaintHierarchyFailureReason::FrontierLimit;
    case GpuPaintPersistentHierarchyWorkingStatus::AdmissionRejected:
        return GpuPaintHierarchyFailureReason::WireAdmission;
    case GpuPaintPersistentHierarchyWorkingStatus::Success:
        return GpuPaintHierarchyFailureReason::None;
    default:
        return GpuPaintHierarchyFailureReason::WireInvalid;
    }
}

GpuPaintHierarchyFailureReason capacity_failure_reason(uint32_t issue_flags)
{
    if (gpu_paint_capacity_issue_has(
            issue_flags,
            GpuPaintPersistentHierarchyCapacityIssue::SegmentCellTests))
        return GpuPaintHierarchyFailureReason::RuntimeSegmentCellTestBudget;
    if (gpu_paint_capacity_issue_has(
            issue_flags, GpuPaintPersistentHierarchyCapacityIssue::CellVisits))
        return GpuPaintHierarchyFailureReason::RuntimeCellVisitBudget;
    if (gpu_paint_capacity_issue_has(
            issue_flags, GpuPaintPersistentHierarchyCapacityIssue::Frontier))
        return GpuPaintHierarchyFailureReason::RuntimeFrontierCapacity;
    if (gpu_paint_capacity_issue_has(
            issue_flags, GpuPaintPersistentHierarchyCapacityIssue::CowRoot))
        return GpuPaintHierarchyFailureReason::RuntimeCowRootCapacity;
    if (gpu_paint_capacity_issue_has(
            issue_flags, GpuPaintPersistentHierarchyCapacityIssue::CowPages))
        return GpuPaintHierarchyFailureReason::RuntimeCowPageCapacity;
    return GpuPaintHierarchyFailureReason::RuntimeFailure;
}

void copy_hierarchy_status_to_dispatch(
    const GpuPaintStrokeSession& session,
    GpuPaintStrokeDispatchResult& result)
{
    result.hierarchy_serial = session.persistent_hierarchy_update_serial;
    result.queued_serial = session.persistent_hierarchy_latest_queued_serial;
    result.ready_serial = session.persistent_hierarchy_latest_ready_serial;
    result.rendered_serial = session.persistent_hierarchy_latest_rendered_serial;
    result.capacity_issue_flags =
        session.persistent_hierarchy_capacity_issue_flags;
    result.hierarchy_state = session.persistent_hierarchy_last_state;
    result.hierarchy_failure_reason =
        session.persistent_hierarchy_failure_reason;
}

} // namespace

bool GpuPaintStrokePipeline::prewarm_persistent_hierarchy_working(
    GpuPaintStrokeMeshResources& dst,
    const SurfacePaintTransformMetric& transform_metric,
    uint64_t phase0_owner_resident_bytes) const
{
    if (!dst.initialized || dst.source_facet_count == 0u ||
        dst.source_facet_count > std::numeric_limits<uint32_t>::max() ||
        !gpu_paint_hierarchy_authority_enabled(gpu_paint_requested_hierarchy_rollout_stage()))
        return false;

    if (!dst.persistent_hierarchy_memory_budget.selected) {
        const uint64_t owned = gpu_paint_memory_add(phase0_owner_resident_bytes,
            gpu_paint_persistent_hierarchy_working_owned_resident_bytes(dst.persistent_hierarchy_working));
        dst.persistent_hierarchy_memory_budget = gpu_paint_begin_memory_budget(owned);
        gpu_paint_log_memory_budget(dst.persistent_hierarchy_memory_budget, "prewarm");
    }
    const uint64_t geometry_started_us = PaintProfiling::timestamp_us();
    const bool geometry_cached = dst.cpu_mesh != nullptr &&
        dst.facet_topology != nullptr &&
        dst.persistent_hierarchy_segment_geometry.valid_for(
            *dst.cpu_mesh, *dst.facet_topology) &&
        metric_matches(dst.persistent_hierarchy_segment_geometry.metric,
                       transform_metric);
    GpuPaintPersistentHierarchySegmentBuildReport geometry_report;
    SegmentStatus geometry_status = geometry_cached ? SegmentStatus::Success :
        SegmentStatus::InvalidMeshOrTopology;
    if (!geometry_cached && dst.cpu_mesh != nullptr &&
        dst.facet_topology != nullptr && transform_metric.valid) {
        geometry_status =
            gpu_paint_prepare_persistent_hierarchy_segment_geometry(
                *dst.cpu_mesh, *dst.facet_topology, transform_metric,
                dst.persistent_hierarchy_segment_geometry,
                geometry_report);
    }
    const uint64_t geometry_elapsed_us =
        PaintProfiling::timestamp_us() - geometry_started_us;
    if (geometry_status == SegmentStatus::Success &&
        dst.persistent_hierarchy_reachability_scratch.visit_epochs.size() !=
            dst.source_facet_count) {
        // Avoid the first sample's model-sized allocation/zero fill as well as
        // its transform-bound normal build.
        dst.persistent_hierarchy_reachability_scratch.visit_epochs.assign(
            dst.source_facet_count, 0u);
        dst.persistent_hierarchy_reachability_scratch.next_epoch = 1u;
    }

    // The pending canonical index stages against a frozen retained peak. Do
    // not add GPU windows between that admission and its metadata allocation.
    // Geometry preparation above is CPU-only and remains useful meanwhile.
    if (dst.render_mesh_resources && dst.render_mesh_resources->paged_store_residency &&
        dst.render_mesh_resources->paged_store_residency->status() ==
            GpuPaintPagedStoreResidencyStatus::Pending) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_persistent_hierarchy_working_prewarm"
                << " mesh_idx=" << dst.mesh_idx
                << " result=deferred reason=page_source_pending"
                << " allocation_policy=wait_for_page"
                << " prewarm_set_count=0"
                << " page_dirty_bitmap_bytes_per_set=0"
                << " segment_geometry_result="
                << gpu_paint_persistent_hierarchy_segment_build_status_name(geometry_status);
        });
        return geometry_status == SegmentStatus::Success;
    }
    if (dst.render_mesh_resources && dst.render_mesh_resources->paged_store_residency)
        phase0_owner_resident_bytes = gpu_paint_memory_add(
            gpu_paint_memory_add(dst.render_mesh_resources->persistent_hierarchy.committed.resident_bytes,
                                 dst.render_mesh_resources->persistent_hierarchy.candidate.resident_bytes),
            dst.render_mesh_resources->paged_store_residency->resident_bytes());
    const uint64_t started_us = PaintProfiling::timestamp_us();
    auto prewarm_options = working_runtime_options(dst);
    // Entry may still be converting an imported/default source to Pages.
    // Geometry is reusable; GPU scratch waits for a qualified Page baseline.
    if (!prewarm_options.page_native_fast_path) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_persistent_hierarchy_working_prewarm"
                << " mesh_idx=" << dst.mesh_idx
                << " result=deferred reason=page_baseline_unavailable"
                << " prewarm_set_count=0";
        });
        return geometry_status == SegmentStatus::Success;
    }
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    const RuntimeStatus status =
        gpu_paint_persistent_hierarchy_working_prewarm(
            dst.persistent_hierarchy_working,
            static_cast<uint32_t>(dst.source_facet_count),
            prewarm_options, report, phase0_owner_resident_bytes);
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_persistent_hierarchy_working_prewarm"
            << " mesh_idx=" << dst.mesh_idx
            << " result=" << runtime_status_name(status)
            << " allocation_policy=page_dirty_bitmap"
            << " page_native_allocation="
            << PaintProfiling::bool_flag(prewarm_options.page_native_fast_path)
            << " root_count=" << report.root_count
            << " prewarm_set_count=" <<
                   (status == RuntimeStatus::Success ? 2 : 0)
            << " cow_root_override_capacity="
            << report.cow_root_override_capacity
            << " cow_override_page_capacity="
            << report.cow_override_page_capacity
            << " dispatch_evidence_layout="
            << gpu_paint_dispatch_evidence_layout_name(report.dispatch_evidence_layout)
            << " evidence_allocation_planned="
            << PaintProfiling::bool_flag(report.evidence_allocation_planned)
            << " page_dirty_bitmap_bytes_per_set=" << report.page_dirty_bitmap_bytes
            << " cow_override_bytes_per_set="
            << report.cow_override_bytes
            << " phase0_owner_resident_bytes=" << report.phase0_owner_resident_bytes
            << " total_residency_bytes=" << report.total_residency_bytes
            << " prewarm_reserved_bytes="
            << report.working_reserved_bytes
            << " history_head_preinitialized="
            << PaintProfiling::bool_flag(
                   report.history_head_preinitialized)
            << " segment_geometry_result="
            << gpu_paint_persistent_hierarchy_segment_build_status_name(
                   geometry_status)
            << " segment_geometry_cached="
            << PaintProfiling::bool_flag(geometry_cached)
            << " segment_geometry_elapsed_us=" << geometry_elapsed_us
            << " reachability_epoch_capacity="
            << dst.persistent_hierarchy_reachability_scratch
                   .visit_epochs.size()
            << " elapsed_us="
            << (PaintProfiling::timestamp_us() - started_us)
            << " dispatch_retry_allowed=1";
    });
    return status == RuntimeStatus::Success &&
        geometry_status == SegmentStatus::Success;
}

bool GpuPaintStrokePipeline::ensure_persistent_hierarchy_working_program() const
{
    if (m_persistent_hierarchy_working_program != nullptr)
        return true;
    if (m_persistent_hierarchy_working_program_init_failed ||
        !paint_compute::available())
        return false;

    auto program = std::make_unique<GpuPaintComputeProgram>();
    GpuPaintComputeProgram::ShaderFilenames files = {};
    files[static_cast<size_t>(GpuPaintComputeProgram::EShaderType::Compute)] =
        "140/surface_paint/gpu_surface_paint_persistent_hierarchy_work.cs";
    const bool copy_birth_diagnostic =
        working_diagnostic_variant() == GpuPaintWorkingDiagnosticVariant::CopyBirthV1;
    const char* program_name = copy_birth_diagnostic ?
        "gpu_surface_paint_persistent_hierarchy_work_copy_birth_v1" :
        "gpu_surface_paint_persistent_hierarchy_work";
    const bool loaded = copy_birth_diagnostic ?
        program->init_from_files(program_name, files, {"GPU_PAINT_COPY_BIRTH_DIAGNOSTIC"}) :
        program->init_from_files(program_name, files);
    if (!loaded) {
        m_persistent_hierarchy_working_program_init_failed = true;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_working_program result=rejected reason=shader_load_compile_or_link"
                << " shader=gpu_surface_paint_persistent_hierarchy_work.cs"
                << " host_abi=" << kGpuPaintPersistentHierarchyWorkingAbiVersion;
        });
        return false;
    }
    const GLint abi_location = ::Slic3r::GUI::paint_compute::GetUniformLocation(program->get_id(), "u_working_abi_version");
    GLuint shader_abi = 0u;
    if (abi_location >= 0)
        ::Slic3r::GUI::paint_compute::GetUniformuiv(program->get_id(), abi_location, &shader_abi);
    if (shader_abi != kGpuPaintPersistentHierarchyWorkingAbiVersion) {
        m_persistent_hierarchy_working_program_init_failed = true;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_working_program result=rejected reason=shader_abi_mismatch"
                << " host_abi=" << kGpuPaintPersistentHierarchyWorkingAbiVersion
                << " shader_abi=" << shader_abi;
        });
        return false;
    }
    const GLuint control_block = ::Slic3r::GUI::paint_compute::GetProgramResourceIndex(
        program->get_id(), GL_SHADER_STORAGE_BLOCK, "ControlBuffer");
    GLint linked_control_bytes = 0;
    const GLenum size_property = GL_BUFFER_DATA_SIZE;
    if (control_block != GL_INVALID_INDEX)
        ::Slic3r::GUI::paint_compute::GetProgramResourceiv(program->get_id(), GL_SHADER_STORAGE_BLOCK,
            control_block, 1, &size_property, 1, nullptr, &linked_control_bytes);
    constexpr GLint normal_control_bytes =
        static_cast<GLint>(sizeof(GpuPaintPersistentHierarchyWorkingControlGpuRecord));
    static_assert(normal_control_bytes == 96, "Working Control ABI18 includes level schedule evidence");
    const GLint expected_control_bytes = normal_control_bytes +
        (copy_birth_diagnostic ? static_cast<GLint>(4u * sizeof(uint32_t)) : 0);
    if (control_block == GL_INVALID_INDEX || linked_control_bytes != expected_control_bytes) {
        m_persistent_hierarchy_working_program_init_failed = true;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_working_program result=rejected reason=control_buffer_layout_mismatch"
                << " program=" << program->get_id()
                << " diagnostic_variant=" << (copy_birth_diagnostic ? "copy_birth_v1" : "none")
                << " expected_control_bytes=" << expected_control_bytes
                << " linked_control_bytes=" << linked_control_bytes;
        });
        return false;
    }
    m_persistent_hierarchy_working_program = std::move(program);
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_working_program result=ready"
            << " host_abi=" << kGpuPaintPersistentHierarchyWorkingAbiVersion
            << " shader_abi=" << shader_abi
            << " program=" << m_persistent_hierarchy_working_program->get_id()
            << " diagnostic_variant=" << (copy_birth_diagnostic ? "copy_birth_v1" : "none")
            << " diagnostic_define=" << (copy_birth_diagnostic ? "GPU_PAINT_COPY_BIRTH_DIAGNOSTIC" : "absent")
            << " diagnostic_schema=" << (copy_birth_diagnostic ? 0x43420001u : 0u)
            << " linked_control_bytes=" << linked_control_bytes;
    });
    return true;
}

void GpuPaintStrokePipeline::begin_persistent_hierarchy_working(
    GpuPaintStrokeMeshResources& dst,
    GpuPaintStrokeSession& session) const
{
    session.persistent_hierarchy_working_requested =
        session.active && gpu_paint_uses_working_commit_evidence(session.resolved_path);
    if (!session.persistent_hierarchy_working_requested ||
        session.persistent_hierarchy_working_failed ||
        session.persistent_hierarchy_working_active)
        return;

    const auto fail_source = [&]() {
        session.persistent_hierarchy_working_failed = true;
        session.persistent_hierarchy_terminal_page_failed = true;
        session.persistent_hierarchy_last_state = GpuPaintHierarchySampleState::Fatal;
        session.persistent_hierarchy_failure_reason = GpuPaintHierarchyFailureReason::RuntimeFailure;
    };
    if (dst.cpu_mesh == nullptr || dst.render_mesh_resources == nullptr ||
        dst.facet_topology == nullptr ||
        dst.facet_topology->facet_count() != dst.source_facet_count ||
        !session.authority_page_baseline.valid() ||
        !gpu_paint_working_operation_page_authority_enabled(session.working_operation)) {
        fail_source();
        return;
    }
    // Freeze once before rearm/cold begin. SourcePending retries and every
    // continuation of this accepted stroke retain exactly this budget.
    if (!session.persistent_hierarchy_memory_budget.selected) {
        gpu_paint_refresh_host_memory_budget("stroke_begin", session.stroke_id);
        const auto& physical = dst.render_mesh_resources->persistent_hierarchy;
        uint64_t owned = gpu_paint_memory_add(
            gpu_paint_memory_add(physical.committed.resident_bytes, physical.candidate.resident_bytes),
            gpu_paint_persistent_hierarchy_working_owned_resident_bytes(dst.persistent_hierarchy_working));
        if (dst.render_mesh_resources->paged_store_residency)
            owned = gpu_paint_memory_add(owned,
                dst.render_mesh_resources->paged_store_residency->resident_bytes());
        owned = gpu_paint_memory_add(owned, session.sibling_resident_bytes);
        session.persistent_hierarchy_memory_budget = gpu_paint_begin_memory_budget(owned,
            dst.persistent_hierarchy_memory_budget.budget_bytes);
        dst.persistent_hierarchy_memory_budget = session.persistent_hierarchy_memory_budget;
        gpu_paint_log_memory_budget(session.persistent_hierarchy_memory_budget, "stroke_begin", session.stroke_id);
    }

    // The immutable Page predecessor is frozen before any sample is accepted.
    // Residency preparation may span frames, but it cannot change that lineage
    // or switch backends after input has been retained.
    const auto source_owner = dst.render_mesh_resources->paged_store_residency;
    if (source_owner == nullptr) {
        fail_source();
        return;
    }
    const auto residency = source_owner->poll();
    if (residency == GpuPaintPagedStoreResidencyStatus::Pending) {
        session.persistent_hierarchy_last_state = GpuPaintHierarchySampleState::SourcePending;
        session.persistent_hierarchy_failure_reason = GpuPaintHierarchyFailureReason::SourcePending;
        return;
    }
    const auto same_baseline = [](const GpuPaintCanonicalPageBaseline& lhs,
                                  const GpuPaintCanonicalPageBaseline& rhs) {
        return lhs.valid() && rhs.valid() && lhs.revision == rhs.revision &&
            lhs.semantic_identity == rhs.semantic_identity &&
            lhs.root_count == rhs.root_count && lhs.default_state == rhs.default_state &&
            lhs.receipt == rhs.receipt && lhs.archive == rhs.archive &&
            lhs.canonical_source == rhs.canonical_source &&
            lhs.page_authority == rhs.page_authority &&
            lhs.cpu_store_fallback_available == rhs.cpu_store_fallback_available;
    };
    const auto canonical_owner = source_owner->canonical_store_owner();
    const auto source_baseline = source_owner->page_baseline();
    const auto& expected = session.authority_page_baseline;
    const bool source_exact = residency == GpuPaintPagedStoreResidencyStatus::Ready &&
        canonical_owner != nullptr && !canonical_owner->page_authority_circuit_broken() &&
        same_baseline(source_baseline, expected) &&
        same_baseline(canonical_owner->current_page_baseline(), expected) &&
        expected.root_count == dst.source_facet_count &&
        expected.revision.mesh_revision == session.mesh_revision &&
        expected.revision.domain_revision == session.domain_revision &&
        expected.revision.commit_revision == session.base_commit_revision;
    if (!source_exact || !ensure_persistent_hierarchy_working_program()) {
        fail_source();
        return;
    }
    const auto seed_options = working_runtime_options(dst, &session);
    if (!seed_options.page_native_fast_path) {
        fail_source();
        return;
    }
    const auto& flat = dst.render_mesh_resources->persistent_hierarchy;
    const auto& old_source = dst.persistent_hierarchy_working.source;
    const bool flat_already_charged = old_source.resident &&
        (old_source.header_ssbo == flat.committed.header_ssbo ||
         old_source.header_ssbo == flat.candidate.header_ssbo);
    const uint64_t external = gpu_paint_memory_add(session.sibling_resident_bytes,
        flat_already_charged ? 0u : gpu_paint_memory_add(flat.committed.resident_bytes, flat.candidate.resident_bytes));
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    const RuntimeStatus status = gpu_paint_persistent_hierarchy_working_begin_from_paged_store(
        dst.persistent_hierarchy_working, source_owner, source_baseline.semantic_identity,
        source_baseline.compatibility_identity, source_baseline.compatibility_identity_available,
        session.mesh_revision, session.domain_revision, session.base_commit_revision,
        session.stroke_id, seed_options, m_persistent_hierarchy_working_program->get_id(),
        report, external);
    if (status == RuntimeStatus::Pending) {
        session.persistent_hierarchy_last_state = GpuPaintHierarchySampleState::SourcePending;
        session.persistent_hierarchy_failure_reason = GpuPaintHierarchyFailureReason::SourcePending;
    } else if (status == RuntimeStatus::Success) {
        dst.persistent_hierarchy_commit_handoff_pending = false;
        dst.persistent_hierarchy_commit_handoff_direct = false;
        dst.persistent_hierarchy_commit_handoff_revision = 0u;
        dst.persistent_hierarchy_commit_handoff_logical_hash = 0u;
        dst.persistent_hierarchy_commit_handoff_structural_identity = {};
        dst.persistent_hierarchy_commit_handoff_working_revision = 0u;
        gpu_paint_persistent_hierarchy_release(dst.render_mesh_resources->persistent_hierarchy);
        session.persistent_hierarchy_working_active = true;
        session.persistent_hierarchy_last_state = GpuPaintHierarchySampleState::SourcePending;
        session.persistent_hierarchy_failure_reason = GpuPaintHierarchyFailureReason::None;
    } else {
        fail_source();
        session.persistent_hierarchy_failure_reason = gpu_paint_hierarchy_runtime_failure_reason(status, report.admission_reason);
    }
    log_runtime_event("gpu_paint_paged_store_begin", dst, session, status, report);
}

void GpuPaintStrokePipeline::append_persistent_hierarchy_working_segment(GpuPaintStrokeMeshResources&     dst,
                                                                         GpuPaintStrokeSession&           session,
                                                                         const GpuPaintStrokeBrushSample& sample,
                                                                         GpuPaintStrokeDispatchResult&    result,
                                                                         bool                             defer_dispatch) const
{
    bool           hierarchy_view_advanced = false;
    const uint64_t ready_serial_before     = session.persistent_hierarchy_latest_ready_serial;
    auto           finish                  = [&]() {
        copy_hierarchy_status_to_dispatch(session, result);
        result.preview_updated = hierarchy_view_advanced || session.persistent_hierarchy_latest_ready_serial > ready_serial_before;
        result.redraw_requested = result.sample_accepted;
    };

    if (!session.persistent_hierarchy_working_requested) {
        session.persistent_hierarchy_last_state =
            GpuPaintHierarchySampleState::NotRequested;
        finish();
        return;
    }
    if (session.persistent_hierarchy_capacity_blocked) {
        session.persistent_hierarchy_last_state =
            GpuPaintHierarchySampleState::CapacityBlocked;
        finish();
        return;
    }
    if (session.persistent_hierarchy_working_failed || !session.active ||
        session.persistent_hierarchy_frozen_brush_wire) {
        session.persistent_hierarchy_last_state = GpuPaintHierarchySampleState::Fatal;
        if (session.persistent_hierarchy_failure_reason ==
            GpuPaintHierarchyFailureReason::None)
            session.persistent_hierarchy_failure_reason =
                GpuPaintHierarchyFailureReason::RuntimeFailure;
        finish();
        return;
    }
    begin_persistent_hierarchy_working(dst, session);
    if (session.persistent_hierarchy_working_failed || dst.cpu_mesh == nullptr) {
        finish();
        return;
    }

    // Cache validity includes the exact frozen transform; a same-shaped mesh at
    // a different instance scale may not reuse world normals.
    if (!sample.region && sample.cursor_type != TriangleSelector::HEIGHT_RANGE &&
        (!dst.persistent_hierarchy_segment_geometry.valid_for(
            *dst.cpu_mesh, *dst.facet_topology) ||
        !metric_matches(dst.persistent_hierarchy_segment_geometry.metric,
                        session.transform_metric))) {
        GpuPaintPersistentHierarchySegmentBuildReport geometry_report;
        if (gpu_paint_prepare_persistent_hierarchy_segment_geometry(
                *dst.cpu_mesh, *dst.facet_topology, session.transform_metric,
                dst.persistent_hierarchy_segment_geometry,
                geometry_report) != SegmentStatus::Success) {
            session.persistent_hierarchy_working_failed = true;
            session.persistent_hierarchy_last_state = GpuPaintHierarchySampleState::Fatal;
            session.persistent_hierarchy_failure_reason =
                GpuPaintHierarchyFailureReason::GeometryUnavailable;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_persistent_hierarchy_working_begin"
                    << " mesh_idx=" << dst.mesh_idx
                    << " stroke_id=" << session.stroke_id
                    << " result=geometry_rejected"
                    << " segment_status="
                    << gpu_paint_persistent_hierarchy_segment_build_status_name(
                           geometry_report.status)
                    << " legacy_fallback_allowed=1";
            });
            finish();
            return;
        }
    }

    GpuPaintPersistentHierarchyWorkingSegment segment;
    GpuPaintPersistentHierarchySegmentBuildReport segment_report;
    const uint64_t segment_build_started_us = PaintProfiling::timestamp_us();
    const bool region_matches = !sample.region || (sample.region->base_revision.mesh_revision == session.mesh_revision &&
        sample.region->base_revision.domain_revision == session.domain_revision &&
        sample.region->base_revision.commit_revision == session.base_commit_revision &&
        (!session.authority_page_baseline.valid() ||
         sample.region->base_revision == session.authority_page_baseline.revision));
    const SegmentStatus segment_status = sample.region ?
        (region_matches ? SegmentStatus::Success : SegmentStatus::InvalidSample) :
        sample.cursor_type == TriangleSelector::HEIGHT_RANGE ?
        (dst.cpu_chunk_tree != nullptr ? gpu_paint_build_height_range_segment(
            *dst.cpu_mesh, *dst.cpu_chunk_tree, session.transform_metric, sample,
            session.precision_contract, segment, segment_report) : SegmentStatus::InvalidMeshOrTopology) :
        gpu_paint_build_persistent_hierarchy_working_segment(
            *dst.cpu_mesh, *dst.facet_topology,
            dst.persistent_hierarchy_segment_geometry, sample,
            session.precision_contract, segment, segment_report,
            &dst.persistent_hierarchy_reachability_scratch);
    const uint64_t segment_build_us =
        PaintProfiling::timestamp_us() - segment_build_started_us;
    if (segment_status == SegmentStatus::EmptyReachability &&
        sample.cursor_type == TriangleSelector::HEIGHT_RANGE) {
        // A disconnected mesh can span the band without any triangle in it.
        // Advance input only; no wire, preview, ownership change or history.
        result.sample_accepted = true;
        finish();
        return;
    }
    if (segment_status == SegmentStatus::VisibilityFiltered) {
        // Acknowledge the input without advancing the wire or replay serial.
        // Keep the first skipped point for one location hint at stroke end.
        result.sample_accepted = true;
        if (!session.skipped_circle_position) {
            session.skipped_circle_position = sample.p0;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_visibility_filter result=skipped"
                    << " stroke_id=" << session.stroke_id << " mesh_idx=" << dst.mesh_idx
                    << " seed_facet=" << sample.facet_hint
                    << " accepted_serial=" << session.persistent_hierarchy_latest_accepted_sample_serial
                    << " reason=visibility_occluded";
            });
        }
        finish();
        return;
    }
    if (segment_status == SegmentStatus::OverhangFiltered) {
        // A rejected seed is acknowledged without a wire record, preview or history.
        result.sample_accepted = true;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_overhang_filter result=no_change"
                << " stroke_id=" << session.stroke_id << " seed_facet=" << sample.facet_hint
                << " angle=" << sample.overhang_angle << " cpu_fallback=0";
        });
        finish();
        return;
    }
    if (segment_status != SegmentStatus::Success) {
        session.persistent_hierarchy_working_failed = true;
        session.persistent_hierarchy_last_state = GpuPaintHierarchySampleState::Fatal;
        session.persistent_hierarchy_failure_reason =
            GpuPaintHierarchyFailureReason::SegmentBuildFailed;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_persistent_hierarchy_segment"
                << " operation=" << (sample.region ? "region_cells" : sample.cursor_type == TriangleSelector::HEIGHT_RANGE ? "height_range" : "brush")
                << " mesh_idx=" << dst.mesh_idx
                << " stroke_id=" << session.stroke_id
                << " result=rejected"
                << " segment_status="
                << gpu_paint_persistent_hierarchy_segment_build_status_name(
                       segment_status)
                << " reachability_result="
                << surface_paint_facet_reachability_result_name(
                       segment_report.reachability_result)
                << " seed_facet=" << segment_report.seed_facet
                << " reached_facets=" << segment_report.reached_facet_count
                << " segment_build_us=" << segment_build_us
                << " lazy_visibility_tests="
                << segment_report.lazy_visibility_test_count
                << " reachability_examined_edges="
                << segment_report.examined_edge_count
                << " reachability_blocked_edges="
                << segment_report.blocked_boundary_or_exceptional
                << " non_manifold_edges="
                << segment_report.unsupported_non_manifold_edges
                << " accepted_serial=" << result.accepted_serial
                << " hierarchy_state="
                << gpu_paint_hierarchy_sample_state_name(
                       session.persistent_hierarchy_last_state)
                << " hierarchy_failure_reason="
                << gpu_paint_hierarchy_failure_reason_name(
                       session.persistent_hierarchy_failure_reason)
                << " legacy_fallback_allowed=1";
        });
        finish();
        return;
    }

    // Capture only actual successful builder scalars before partition moves roots.
    const auto i1_height_builder = gpu_paint_i1_capture_height_builder(
        sample, segment, segment_report, session.persistent_hierarchy_latest_working_wire, dst);

    if (segment_report.unsupported_non_manifold_edges != 0u) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_persistent_hierarchy_segment_topology_diagnostic"
                << " mesh_idx=" << dst.mesh_idx
                << " stroke_id=" << session.stroke_id
                << " result=continued"
                << " policy=non_manifold_edge_barrier"
                << " reachability_result="
                << surface_paint_facet_reachability_result_name(
                       segment_report.reachability_result)
                << " seed_facet=" << segment_report.seed_facet
                << " reached_facets=" << segment_report.reached_facet_count
                << " reachability_examined_edges="
                << segment_report.examined_edge_count
                << " reachability_blocked_edges="
                << segment_report.blocked_boundary_or_exceptional
                << " non_manifold_edges="
                << segment_report.unsupported_non_manifold_edges
                << " accepted_serial=" << result.accepted_serial
                << " hierarchy_fatal=0";
        });
    }

    const uint64_t partition_started_us = PaintProfiling::timestamp_us();
    std::vector<uint32_t> preview_facets;
    bool preview_slot_ready = false;
    if (!sample.region && sample.cursor_type != TriangleSelector::HEIGHT_RANGE) {
        try {
            preview_facets.reserve(segment.roots.size());
            for (const auto& root : segment.roots)
                preview_facets.push_back(root.facet_id);
            session.brush_preview_reachable_facets.reserve(
                session.brush_preview_reachable_facets.size() + 1u);
            preview_slot_ready = true;
        } catch (const std::bad_alloc&) {
            preview_facets.clear(); // Do not turn missing admissions into a broad preview.
        }
    }
    std::vector<GpuPaintPersistentHierarchyWorkingSegment> input_segments;
    GpuPaintHeightRangeBatchReport height_batches;
    GpuPaintPagedBrushBatchReport brush_batches;
    uint64_t brush_archive_revision = 0u;
    uint64_t height_baseline_archive_revision = 0u;
    const GpuPaintWorkingPageArchive* height_merge_baseline = nullptr;
    if (sample.region) {
        if (session.working_operation != GpuPaintWorkingOperation::RegionCells) {
            session.persistent_hierarchy_working_failed = true;
            session.persistent_hierarchy_last_state = GpuPaintHierarchySampleState::Fatal;
            session.persistent_hierarchy_failure_reason = GpuPaintHierarchyFailureReason::SegmentBuildFailed;
            finish(); return;
        }
    } else if (sample.cursor_type == TriangleSelector::HEIGHT_RANGE) {
        // Batch against the minimum working-pin capacity, never the enlarged
        // display cache. Unchanged roots retain block addresses across archive
        // revisions. Repeated input may group one dependency-growing root only
        // with empty peers proved whole-root for predecessors and this sample.
        // Its actual pin unit never grows by grouping.
        const auto working_view = gpu_paint_persistent_hierarchy_working_last_ready_view(dst.persistent_hierarchy_working);
        const auto display_owner = dst.render_mesh_resources && dst.render_mesh_resources->paged_store_residency ?
            dst.render_mesh_resources->paged_store_residency->page_cache_owner() : nullptr;
        const auto* page_cache = working_view.cow_parent_page_cache ?
            working_view.cow_parent_page_cache : display_owner.get();
        GpuPaintHeightRangePageBudget page_budget;
        const auto& baseline = session.authority_page_baseline;
        page_budget.archive = baseline.valid() ? baseline.archive.get() :
            (page_cache ? page_cache->archive.get() : nullptr);
        page_budget.block_limit = kGpuPaintArchiveWorkingPinGuarantee;
        page_budget.repeated_input = result.accepted_serial != 1u;
        if (page_budget.repeated_input && session.persistent_hierarchy_compacted_segment_count == 0u) {
            page_budget.predecessor_wire = &session.persistent_hierarchy_latest_working_wire;
            page_budget.merge_target = sample.state_value;
            height_merge_baseline = session.authority_page_baseline.archive.get();
        }
        height_baseline_archive_revision = page_budget.archive ? page_budget.archive->revision : 0u;
        if (!gpu_paint_partition_height_range_segment(std::move(segment), input_segments,
                kGpuPaintHeightRangeRootsPerBatch, kGpuPaintHeightRangeWorkPerBatch, &height_batches, &page_budget)) {
            session.persistent_hierarchy_working_failed = true;
            session.persistent_hierarchy_last_state = GpuPaintHierarchySampleState::Fatal;
            const bool root_exceeds_contract = height_batches.oversized_page_facet != UINT32_MAX;
            session.persistent_hierarchy_failure_reason = root_exceeds_contract ?
                GpuPaintHierarchyFailureReason::RuntimeAdmission : GpuPaintHierarchyFailureReason::SegmentBuildFailed;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_height_batches mesh_idx=" << dst.mesh_idx
                    << " stroke_id=" << session.stroke_id << " result=rejected reason="
                    << (root_exceeds_contract ? "root_exceeds_page_contract" : "partition_failed")
                    << " oversized_page_facet=" << height_batches.oversized_page_facet
                    << " page_budget_blocks=" << page_budget.block_limit
                    << " baseline_archive_revision=" << height_baseline_archive_revision
                    << " accepted_serial=" << result.accepted_serial << " wire_appended=0";
            });
            finish();
            return;
        }
    } else if ((dst.render_mesh_resources && dst.render_mesh_resources->paged_store_residency) ||
               gpu_paint_persistent_hierarchy_working_view(dst.persistent_hierarchy_working).cow_parent_page_cache) {
        const auto working_view =
            gpu_paint_persistent_hierarchy_working_last_ready_view(dst.persistent_hierarchy_working);
        const auto display_owner = dst.render_mesh_resources &&
            dst.render_mesh_resources->paged_store_residency ?
            dst.render_mesh_resources->paged_store_residency->page_cache_owner() : nullptr;
        const auto* page_cache = working_view.cow_parent_page_cache ?
            working_view.cow_parent_page_cache : display_owner.get();
        const auto* archive = page_cache && page_cache->archive ?
            page_cache->archive.get() : nullptr;
        brush_archive_revision = archive ? archive->revision : 0u;
        // Keep the exact source-root order and brush predicate, while grouping
        // a small number of roots under a conservative baseline block bound.
        // The runtime rechecks the actual page dependencies at each slice.
        if (!gpu_paint_partition_paged_brush_segment(
                std::move(segment), archive, input_segments, &brush_batches)) {
            session.persistent_hierarchy_working_failed = true;
            session.persistent_hierarchy_last_state = GpuPaintHierarchySampleState::Fatal;
            session.persistent_hierarchy_failure_reason = GpuPaintHierarchyFailureReason::SegmentBuildFailed;
            finish();
            return;
        }
    } else {
        input_segments.emplace_back(std::move(segment));
    }
    const uint64_t partition_us = PaintProfiling::timestamp_us() - partition_started_us;
    size_t input_batch_count = input_segments.size();
    GpuPaintPersistentHierarchyWorkingReport wire_report;
    const uint64_t wire_append_started_us = PaintProfiling::timestamp_us();
    auto wire_status = GpuPaintPersistentHierarchyWorkingStatus::Success;
    // The retained wire owns execution and freeze/hash evidence. Height/Region
    // session segments need only contracts/count alignment unless a dump is requested.
    const bool retain_height_roots_for_dump =
        std::getenv("CREALITY_PAINT_WIRE_DUMP_DIR") != nullptr;
    // Admit the complete input before dispatch or advancing accepted/update
    // serials. A partial append failure makes the private stroke unpublishable;
    // the established rollback route retains the previous committed value.
    uint64_t staging_root_capacity_bytes = 0u;
    for (const auto& input_segment : input_segments)
        staging_root_capacity_bytes += uint64_t(input_segment.roots.capacity()) *
            sizeof(GpuPaintSparseFixedPointRootGpuRecord) + uint64_t(input_segment.height_roots.capacity()) *
            sizeof(GpuPaintPersistentHierarchyWorkingSegment::HeightRoot);
    try {
        auto& retained_segments = session.persistent_hierarchy_working_segments;
        const size_t required = retained_segments.size() + input_segments.size();
        if (required > retained_segments.capacity())
            retained_segments.reserve(std::max(required, retained_segments.capacity() +
                std::max<size_t>(64u, retained_segments.capacity() / 2u)));
    } catch (const std::bad_alloc&) {
        wire_status = GpuPaintPersistentHierarchyWorkingStatus::AdmissionRejected;
    }
    const auto append_input_segment = [&](GpuPaintPersistentHierarchyWorkingSegment&& input_segment) {
        if (wire_status != GpuPaintPersistentHierarchyWorkingStatus::Success)
            return false;
        wire_status = gpu_paint_append_persistent_hierarchy_working_wire(
            input_segment, sample.state_value, dst.source_facet_count,
            session.persistent_hierarchy_latest_working_wire,
            session.persistent_hierarchy_working_wire_append_state, wire_report);
        if (wire_status != GpuPaintPersistentHierarchyWorkingStatus::Success)
            return false;
        // Prefix compaction uses wire records; diagnostics use contracts. Both
        // builders reject these contract-only entries as EmptyRootSet, so they
        // cannot accidentally reconstruct authority from an empty payload.
        if (input_segment.operation == GpuPaintWorkingOperation::RegionCells ||
            (!retain_height_roots_for_dump && input_segment.operation == GpuPaintWorkingOperation::HeightRange)) {
            std::vector<GpuPaintSparseFixedPointRootGpuRecord>().swap(
                input_segment.roots);
            GpuPaintPersistentHierarchyWorkingSegment::HeightRoots().swap(
                input_segment.height_roots);
        }
        session.persistent_hierarchy_working_segments.emplace_back(
            std::move(input_segment));
        return true;
    };
    if (sample.region && wire_status == GpuPaintPersistentHierarchyWorkingStatus::Success) {
        // Expanded staging is one bounded span, retired after append. The
        // authoritative wire alone retains the complete execution/replay input.
        const bool appended = gpu_paint_visit_region_segments(*sample.region, dst.source_facet_count,
            [&](GpuPaintPersistentHierarchyWorkingSegment&& span) {
                staging_root_capacity_bytes = std::max(staging_root_capacity_bytes,
                    uint64_t(span.roots.capacity()) * sizeof(GpuPaintSparseFixedPointRootGpuRecord));
                if (input_batch_count == 0u) {
                    auto& roots = session.persistent_hierarchy_latest_working_wire.roots;
                    const auto count = sample.region->cell_count();
                    if (session.persistent_hierarchy_region_streaming &&
                        (sample.region->validated_source_facets != dst.source_facet_count ||
                         count > kGpuPaintRegionWindowCells ||
                         roots.size() > size_t(kGpuPaintPersistentHierarchyWorkingWireRetainedReadySegments) * kGpuPaintRegionCellsPerSpan))
                        return false;
                    if (count > kGpuPaintPersistentHierarchyWorkingMaxRoots ||
                        roots.size() > kGpuPaintPersistentHierarchyWorkingMaxRoots - count) {
                        wire_status = GpuPaintPersistentHierarchyWorkingStatus::RootLimitExceeded;
                        return false;
                    }
                    // The immutable count is known: avoid geometric old/new
                    // whole-wire allocation overlap while appending spans.
                    roots.reserve(roots.size() + count);
                }
                ++input_batch_count;
                return append_input_segment(std::move(span));
            });
        if (!appended && wire_status == GpuPaintPersistentHierarchyWorkingStatus::Success)
            wire_status = GpuPaintPersistentHierarchyWorkingStatus::AdmissionRejected;
    } else for (auto& input_segment : input_segments) {
        if (!append_input_segment(std::move(input_segment))) break;
    }
    // A changed prefix is registered under the new sample's serial, never
    // under an existing hash. The runtime replays from the original Page
    // if the old prefix has already been classified. Skip retired histories.
    uint32_t overwritten_roots = 0u;
    auto& height_wire = session.persistent_hierarchy_latest_working_wire;
    const auto& working = dst.persistent_hierarchy_working;
    if (wire_status == GpuPaintPersistentHierarchyWorkingStatus::Success &&
        height_merge_baseline && !retain_height_roots_for_dump &&
        height_batches.repeated_uncertain_roots != 0u &&
        height_wire.segments.size() > kGpuPaintHeightSingleRootSliceRoots &&
        working.wire_base_segment_count == 0u && !working.cow_checkpoint_required &&
        !working.checkpoint_wire_compaction_required && !working.append_rebase_relocation_in_flight) {
        overwritten_roots = gpu_paint_prune_overwritten_height_roots(height_wire,
            session.persistent_hierarchy_working_segments, height_wire.segments.size() - input_batch_count,
            *height_merge_baseline);
    }
    const uint64_t wire_append_us =
        PaintProfiling::timestamp_us() - wire_append_started_us;
    if (wire_status != GpuPaintPersistentHierarchyWorkingStatus::Success) {
        session.persistent_hierarchy_working_failed = true;
        session.persistent_hierarchy_last_state =
            GpuPaintHierarchySampleState::WireRejected;
        session.persistent_hierarchy_failure_reason =
            wire_failure_reason(wire_status);
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_persistent_hierarchy_wire_append"
                << " mesh_idx=" << dst.mesh_idx
                << " stroke_id=" << session.stroke_id
                << " result=rejected"
                << " wire_status="
                << gpu_paint_persistent_hierarchy_working_status_name(wire_status)
                << " accepted_serial=" << result.accepted_serial
                << " last_ready_serial="
                << session.persistent_hierarchy_latest_ready_serial
                << " segment_count=" << wire_report.segment_count
                << " root_record_count=" << wire_report.root_record_count
                << " union_root_count=" << wire_report.union_root_count
                << " scratch_bytes=" << wire_report.scratch_bytes
                << " wire_compaction_threshold="
                << kGpuPaintPersistentHierarchyWorkingWireCompactionThreshold
                << " root_limit=" << gpu_paint_working_root_limit(session.working_operation)
                << " frontier_limit=" << gpu_paint_working_union_limit(session.working_operation)
                << " gpu_frontier_limit=" << kGpuPaintPersistentHierarchyWorkingMaxFrontier
                << " hierarchy_failure_reason="
                << gpu_paint_hierarchy_failure_reason_name(
                       session.persistent_hierarchy_failure_reason)
                << " legacy_fallback_allowed=1";
        });
        finish();
        return;
    }
    if (sample.cursor_type == TriangleSelector::HEIGHT_RANGE) {
        if (result.accepted_serial == 1u) {
            session.height_startup_page_work = height_batches.total_estimated_work - height_batches.root_count;
            session.height_startup_page_work_valid = true;
        }
        const auto& wire = session.persistent_hierarchy_latest_working_wire;
        uint64_t session_root_capacity_bytes = 0u;
        if (retain_height_roots_for_dump)
            for (const auto& retained : session.persistent_hierarchy_working_segments)
                session_root_capacity_bytes += uint64_t(retained.roots.capacity()) *
                    sizeof(GpuPaintSparseFixedPointRootGpuRecord) + uint64_t(retained.height_roots.capacity()) *
                    sizeof(GpuPaintPersistentHierarchyWorkingSegment::HeightRoot);
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_height_batches mesh_idx=" << dst.mesh_idx
                << " stroke_id=" << session.stroke_id
                << " roots=" << segment_report.fixed_root_count
                << " elided_roots=" << height_batches.elided_roots
                << " overwritten_roots=" << overwritten_roots
                << " retained_segments=" << wire.segments.size()
                << " batches=" << input_batch_count
                << " segment_build_us=" << segment_build_us
                << " partition_us=" << partition_us
                << " wire_append_us=" << wire_append_us
                << " staging_root_capacity_bytes=" << staging_root_capacity_bytes
                << " wire_root_count=" << wire.roots.size()
                << " wire_segment_capacity_bytes=" << uint64_t(wire.segments.capacity()) * sizeof(wire.segments.front())
                << " wire_root_capacity_bytes=" << uint64_t(wire.roots.capacity()) * sizeof(wire.roots.front())
                << " wire_frontier_count=" << wire.initial_frontier_count()
                << " wire_frontier_capacity_bytes=" << uint64_t(wire.initial_frontier.capacity()) *
                    sizeof(GpuPaintPersistentHierarchyWorkingFrontierGpuRecord) +
                    uint64_t(wire.initial_height_facets.capacity()) * sizeof(uint32_t)
                << " session_segment_count=" << session.persistent_hierarchy_working_segments.size()
                << " session_segment_capacity_bytes=" << uint64_t(session.persistent_hierarchy_working_segments.capacity()) *
                    sizeof(GpuPaintPersistentHierarchyWorkingSegment)
                << " session_root_capacity_bytes=" << session_root_capacity_bytes
                << " retain_height_roots_for_dump=" << (retain_height_roots_for_dump ? 1 : 0)
                << " roots_per_batch=" << kGpuPaintHeightRangeRootsPerBatch
                << " work_per_batch=" << kGpuPaintHeightRangeWorkPerBatch
                << " max_batch_work=" << height_batches.max_batch_work
                << " total_estimated_work=" << height_batches.total_estimated_work
                << " page_budget_blocks=" << kGpuPaintArchiveWorkingPinGuarantee
                << " baseline_archive_revision=" << height_baseline_archive_revision
                << " max_batch_blocks=" << height_batches.max_batch_blocks
                << " page_budget_splits=" << height_batches.page_budget_splits
                << " repeated_input_single_root=" << (result.accepted_serial != 1u &&
                    height_batches.repeated_proven_roots == 0u ? 1 : 0)
                << " repeated_proven_roots=" << height_batches.repeated_proven_roots
                << " repeated_singleton_roots=" << height_batches.repeated_singleton_roots
                << " repeated_uncertain_roots=" << height_batches.repeated_uncertain_roots
                << " repeated_grouped_uncertain_roots=" << height_batches.repeated_grouped_uncertain_roots
                << " repeated_zero_dependency_grouped_roots=" << height_batches.repeated_zero_dependency_grouped_roots
                << " repeated_dependency_splits=" << height_batches.repeated_dependency_splits
                << " predecessor_proof_capacity_bytes=" << height_batches.predecessor_proof_capacity_bytes
                << " predecessor_proof_scratch_rejected=" << height_batches.predecessor_proof_scratch_rejected
                << " dependency_partition_policy=single_growing_root_whole_root_empty_peers_v3"
                << " locality_policy=independent_input_bounded_windows_v1"
                << " locality_batch_window=" << kGpuPaintHeightLocalityBatchWindow
                << " locality_windows=" << height_batches.locality_windows
                << " locality_reordered_batches=" << height_batches.locality_reordered_batches
                << " locality_pin_windows_before=" << height_batches.locality_pin_windows_before
                << " locality_pin_windows_after=" << height_batches.locality_pin_windows_after
                << " locality_scratch_rejected=" << height_batches.locality_scratch_rejected
                << " max_root_work=" << height_batches.max_root_work
                << " refined_roots=" << height_batches.refined_root_count
                << " oversized_singletons=" << height_batches.oversized_singleton_count
                << " accepted_input_count=1 normal_batches_per_dispatch="
                << working_runtime_options(dst, &session).max_segments_per_continuation_slice
                << " max_batches_per_dispatch="
                << working_runtime_options(dst, &session).max_segments_per_catch_up_slice;
        });
    }
    if (sample.region) {
        const auto& wire = session.persistent_hierarchy_latest_working_wire;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_region_batches stroke_id=" << session.stroke_id
                << " members=" << sample.region->cell_count() << " batches=" << input_batch_count
                << " compact_members=" << bool(sample.region->member_source)
                << " member_retained_bytes=" << (sample.region->member_source ? sample.region->member_source->retained_bytes() : 0u)
                << " staging_peak_bytes=" << staging_root_capacity_bytes
                << " wire_root_capacity_bytes=" << uint64_t(wire.roots.capacity()) * sizeof(wire.roots[0])
                << " wire_append_us=" << wire_append_us << " retained_dump=0 dump_from_wire=" << retain_height_roots_for_dump;
        });
    }
    if (!sample.region && sample.cursor_type != TriangleSelector::HEIGHT_RANGE && input_batch_count > 1u &&
        (result.accepted_serial == 1u || result.accepted_serial % 64u == 0u)) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_brush_root_batches stroke_id=" << session.stroke_id
                << " roots=" << segment_report.fixed_root_count << " batches=" << input_batch_count
                << " roots_per_batch=" << brush_batches.max_batch_roots
                << " baseline_block_limit=" << kGpuPaintPagedBrushBaselineBlocksPerBatch
                << " max_baseline_blocks=" << brush_batches.max_baseline_blocks
                << " dependency_splits=" << brush_batches.dependency_splits
                << " oversized_singletons=" << brush_batches.oversized_singletons
                << " archive_revision=" << brush_archive_revision
                << " target_state=" << sample.state_value
                << " brush_radius_world=" << sample.radius
                << " accepted_serial=" << result.accepted_serial
                << " partition_us=" << partition_us << " wire_append_us=" << wire_append_us
                << " scheduling_policy=paged_brush_bounded_batches_v2"
                << " root_quantum=" << working_runtime_options(dst, &session).max_single_root_segments_per_slice
                << " root_catch_up_quantum=" << working_runtime_options(dst, &session).max_single_root_segments_per_catch_up_slice;
        });
    }
    session.persistent_hierarchy_latest_wire_pending = true;
    ++session.persistent_hierarchy_update_serial;
    if (!sample.region && sample.cursor_type != TriangleSelector::HEIGHT_RANGE) {
        if (preview_slot_ready) {
            try {
                session.brush_preview_reachable_facets.emplace_back(
                    std::move(preview_facets));
            } catch (const std::bad_alloc&) {
                session.brush_preview_reachable_facets.clear();
            }
        } else session.brush_preview_reachable_facets.clear();
    }
    result.hierarchy_accepted = true;
    gpu_paint_i1_height_builder_admitted(session, sample, result, i1_height_builder);
    session.persistent_hierarchy_failure_reason =
        GpuPaintHierarchyFailureReason::None;
    session.persistent_hierarchy_capacity_issue_flags = 0u;

    if (!session.persistent_hierarchy_working_active) {
        session.persistent_hierarchy_last_state =
            GpuPaintHierarchySampleState::SourcePending;
        session.persistent_hierarchy_failure_reason =
            GpuPaintHierarchyFailureReason::SourcePending;
        finish();
        return;
    }
    // One GUI event may simplify to several capsules. Retain every exact
    // segment in the cumulative wire, but launch only after the final segment
    // so the GPU does not start an immediately obsolete prefix.
    if (defer_dispatch) {
        session.persistent_hierarchy_last_state =
            GpuPaintHierarchySampleState::BusyRetained;
        finish();
        return;
    }
    if (!ensure_persistent_hierarchy_working_program()) {
        session.persistent_hierarchy_working_failed = true;
        session.persistent_hierarchy_last_state = GpuPaintHierarchySampleState::Fatal;
        session.persistent_hierarchy_failure_reason =
            GpuPaintHierarchyFailureReason::ProgramUnavailable;
        finish();
        return;
    }

    const GpuPaintPersistentHierarchyWorkingRuntimeOptions options = working_runtime_options(dst, &session);
    GpuPaintPersistentHierarchyWorkingRuntimeReport        poll_report;
    const uint64_t                                         poll_call_started_us = PaintProfiling::timestamp_us();
    const RuntimeStatus poll     = gpu_paint_persistent_hierarchy_working_poll(dst.persistent_hierarchy_working, poll_report);
    poll_report.cpu_poll_call_us = PaintProfiling::timestamp_us() - poll_call_started_us;
    advance_ready_serial_from_publication_observation(session, poll,
                                                      poll_report);
    if (poll == RuntimeStatus::Success && poll_report.update_serial != 0u) {
        session.persistent_hierarchy_failure_reason       = GpuPaintHierarchyFailureReason::None;
        session.persistent_hierarchy_capacity_issue_flags = 0u;
    }
    if (poll == RuntimeStatus::Paused) {
        hierarchy_view_advanced                           = poll_report.ready_prefix_published;
        session.persistent_hierarchy_latest_wire_pending  = true;
        session.persistent_hierarchy_last_state           = GpuPaintHierarchySampleState::ContinuationPending;
        session.persistent_hierarchy_failure_reason       = GpuPaintHierarchyFailureReason::None;
        session.persistent_hierarchy_capacity_issue_flags = 0u;
        log_runtime_event("gpu_paint_persistent_hierarchy_working_poll", dst, session, poll, poll_report);
    }
    if (poll != RuntimeStatus::Success && poll != RuntimeStatus::Pending && poll != RuntimeStatus::Paused &&
        poll != RuntimeStatus::NoCandidate) {
        const auto capacity = gpu_paint_classify_persistent_hierarchy_capacity(poll_report, options);
        if (poll == RuntimeStatus::PublicationRejected && poll_report.error_flags == 0u && capacity.issue_flags != 0u) {
            session.persistent_hierarchy_capacity_issue_flags = capacity.issue_flags;
            session.persistent_hierarchy_failure_reason       = capacity_failure_reason(capacity.issue_flags);
            session.persistent_hierarchy_latest_wire_pending  = true;
            log_runtime_event("gpu_paint_persistent_hierarchy_working_poll", dst, session, poll, poll_report, &capacity);
            if (capacity.retryable_after_capacity_growth) {
                session.persistent_hierarchy_last_state = GpuPaintHierarchySampleState::CapacityGrowthPending;
            } else {
                session.persistent_hierarchy_capacity_blocked    = true;
                session.persistent_hierarchy_latest_wire_pending = false;
                session.persistent_hierarchy_last_state          = GpuPaintHierarchySampleState::CapacityBlocked;
                finish();
                return;
            }
        } else {
            session.persistent_hierarchy_working_failed = true;
            session.persistent_hierarchy_last_state     = GpuPaintHierarchySampleState::Fatal;
            session.persistent_hierarchy_failure_reason = gpu_paint_hierarchy_runtime_failure_reason(poll, poll_report.admission_reason);
            log_runtime_event("gpu_paint_persistent_hierarchy_working_poll", dst, session, poll, poll_report);
        }
        if (session.persistent_hierarchy_working_failed) {
            finish();
            return;
        }
    }

    GpuPaintPersistentHierarchyWorkingRuntimeReport dispatch_report;
    const uint64_t                                  dispatch_call_started_us = PaintProfiling::timestamp_us();
    const RuntimeStatus dispatch         = gpu_paint_persistent_hierarchy_working_dispatch(dst.persistent_hierarchy_working,
                                                                                           session.persistent_hierarchy_latest_working_wire,
                                                                                           m_persistent_hierarchy_working_program->get_id(),
                                                                                           session.persistent_hierarchy_update_serial, options,
                                                                                           dispatch_report);
    dispatch_report.cpu_poll_call_us     = poll_report.cpu_poll_call_us;
    dispatch_report.cpu_dispatch_call_us = PaintProfiling::timestamp_us() - dispatch_call_started_us;
    if (dispatch == RuntimeStatus::Success) {
        session.persistent_hierarchy_latest_wire_pending  = dispatch_report.continuation_pending;
        session.persistent_hierarchy_latest_queued_serial =
            dispatch_report.update_serial != 0u ?
                dispatch_report.update_serial :
                session.persistent_hierarchy_update_serial;
        session.persistent_hierarchy_last_state = dispatch_report.continuation_pending ? GpuPaintHierarchySampleState::ContinuationPending :
                                                                                         GpuPaintHierarchySampleState::Queued;
    } else if (dispatch == RuntimeStatus::Paused) {
        session.persistent_hierarchy_latest_wire_pending = true;
        session.persistent_hierarchy_last_state =
            GpuPaintHierarchySampleState::ContinuationPending;
        session.persistent_hierarchy_failure_reason =
            GpuPaintHierarchyFailureReason::None;
        session.persistent_hierarchy_capacity_issue_flags = 0u;
    } else if (dispatch == RuntimeStatus::Busy || dispatch == RuntimeStatus::Pending) {
        session.persistent_hierarchy_latest_wire_pending = true;
        session.persistent_hierarchy_last_state          = GpuPaintHierarchySampleState::BusyRetained;
    } else {
        session.persistent_hierarchy_working_failed = true;
        session.persistent_hierarchy_last_state     = GpuPaintHierarchySampleState::Fatal;
        session.persistent_hierarchy_failure_reason = gpu_paint_hierarchy_runtime_failure_reason(dispatch, dispatch_report.admission_reason);
    }
    log_runtime_event("gpu_paint_persistent_hierarchy_working_dispatch", dst, session, dispatch, dispatch_report);
    compact_checkpoint_wire_after_dispatch(
        dst, session, dispatch, dispatch_report, poll_report, "sample");
    finish();
    if (!session.persistent_hierarchy_working_segments.empty()) {
        const GpuPaintSparseFixedPointContract& contract        = session.persistent_hierarchy_working_segments.front().fixed_point;
        const GpuPaintSparseFixedPointContract& latest_contract = session.persistent_hierarchy_working_segments.back().fixed_point;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_persistent_hierarchy_working_segment_diagnostic"
                << " operation=" << (sample.region ? "region_cells" : sample.cursor_type == TriangleSelector::HEIGHT_RANGE ? "height_range" : "brush")
                << " mesh_idx=" << dst.mesh_idx << " stroke_id=" << session.stroke_id
                << " relation_dimensions=" << contract.relation_dimensions << " brush_end_q=" << contract.brush_end_q
                << " diagnostic_segment=first"
                << " latest_brush_end_q=" << latest_contract.brush_end_q
                << " boundary_precision_metric_version=" << kGpuPaintSparseBoundaryPrecisionMetricVersion
                << " precision_edge_limit_q=" << contract.precision_edge_limit_q << " max_lod=" << contract.max_lod
                << " reached_facets=" << segment_report.reached_facet_count << " segment_build_us=" << segment_build_us
                << " lazy_visibility_tests=" << segment_report.lazy_visibility_test_count
                << " reachability_examined_edges=" << segment_report.examined_edge_count
                << " reachability_result="
                << surface_paint_facet_reachability_result_name(
                       segment_report.reachability_result)
                << " reachability_blocked_edges="
                << segment_report.blocked_boundary_or_exceptional
                << " non_manifold_edges="
                << segment_report.unsupported_non_manifold_edges
                << " visit_epoch_capacity=" << dst.persistent_hierarchy_reachability_scratch.visit_epochs.size()
                << " visit_epoch_next=" << dst.persistent_hierarchy_reachability_scratch.next_epoch
                << " retained_segment_count=" << session.persistent_hierarchy_working_segments.size()
                << " cumulative_segment_count="
                << session.persistent_hierarchy_compacted_segment_count +
                       session.persistent_hierarchy_working_segments.size()
                << " wire_compaction_count="
                << session.persistent_hierarchy_wire_compaction_count
                << " wire_build_mode=append"
                << " wire_append_us=" << wire_append_us << " wire_append_roots=" << wire_report.appended_root_record_count
                << " wire_append_frontier=" << wire_report.appended_frontier_count << " wire_total_roots=" << wire_report.root_record_count
                << " wire_total_frontier=" << wire_report.union_root_count;
        });
    }
}

GpuPaintPersistentHierarchyGlView GpuPaintStrokePipeline::poll_persistent_hierarchy_working_preview(GpuPaintStrokeMeshResources& dst,
                                                                                                    GpuPaintStrokeSession& session) const
{
    auto last_ready_view = [&]() {
        GpuPaintPersistentHierarchyGlView view = gpu_paint_persistent_hierarchy_working_last_ready_view(dst.persistent_hierarchy_working);
        return view;
    };

    if (!session.active || !session.persistent_hierarchy_working_requested)
        return {};
    if (session.page_region_edit)
        return {}; // Private Page producer has no GPU Working tail.
    if (session.persistent_hierarchy_working_failed || session.persistent_hierarchy_capacity_blocked)
        return last_ready_view();
    begin_persistent_hierarchy_working(dst, session);
    if (!session.persistent_hierarchy_working_active)
        return last_ready_view();
    if (session.persistent_hierarchy_height_input_frozen &&
        session.persistent_hierarchy_page_native_fast_path)
        (void)gpu_paint_persistent_hierarchy_working_freeze_height_input(
            dst.persistent_hierarchy_working,
            session.persistent_hierarchy_working_wire());
    if (session.persistent_hierarchy_brush_input_frozen &&
        session.persistent_hierarchy_page_native_fast_path)
        (void)session.freeze_brush_input(dst.persistent_hierarchy_working);

    const GpuPaintPersistentHierarchyWorkingRuntimeOptions options = working_runtime_options(dst, &session);
    GpuPaintPersistentHierarchyWorkingRuntimeReport        poll_report;
    const uint64_t                                         poll_call_started_us = PaintProfiling::timestamp_us();
    const RuntimeStatus poll     = gpu_paint_persistent_hierarchy_working_poll(dst.persistent_hierarchy_working, poll_report);
    poll_report.cpu_poll_call_us = PaintProfiling::timestamp_us() - poll_call_started_us;
    advance_ready_serial_from_publication_observation(session, poll,
                                                      poll_report);
    if (poll == RuntimeStatus::Success && poll_report.update_serial != 0u) {
        if (poll_report.update_serial == session.persistent_hierarchy_update_serial && !poll_report.continuation_pending) {
            session.persistent_hierarchy_latest_wire_pending = false;
            session.persistent_hierarchy_last_state          = GpuPaintHierarchySampleState::ReadyPublished;
        }
        session.persistent_hierarchy_failure_reason       = GpuPaintHierarchyFailureReason::None;
        session.persistent_hierarchy_capacity_issue_flags = 0u;
    }
    if (poll == RuntimeStatus::Paused) {
        session.persistent_hierarchy_latest_wire_pending  = true;
        session.persistent_hierarchy_last_state           = GpuPaintHierarchySampleState::ContinuationPending;
        session.persistent_hierarchy_failure_reason       = GpuPaintHierarchyFailureReason::None;
        session.persistent_hierarchy_capacity_issue_flags = 0u;
        log_runtime_event("gpu_paint_persistent_hierarchy_working_poll", dst, session, poll, poll_report);
    }
    if (poll != RuntimeStatus::Success && poll != RuntimeStatus::Pending && poll != RuntimeStatus::Paused &&
        poll != RuntimeStatus::NoCandidate) {
        const auto capacity = gpu_paint_classify_persistent_hierarchy_capacity(poll_report, options);
        if (poll == RuntimeStatus::PublicationRejected && poll_report.error_flags == 0u && capacity.issue_flags != 0u) {
            session.persistent_hierarchy_capacity_issue_flags = capacity.issue_flags;
            session.persistent_hierarchy_failure_reason       = capacity_failure_reason(capacity.issue_flags);
            // The rejected runtime candidate no longer owns the newest wire.
            // Restore the host pending bit explicitly; the previous code only
            // promised this in a comment and could lose a retry when input
            // stopped immediately after the rejection.
            session.persistent_hierarchy_latest_wire_pending = true;
            log_runtime_event("gpu_paint_persistent_hierarchy_working_poll", dst, session, poll, poll_report, &capacity);
            if (capacity.retryable_after_capacity_growth) {
                session.persistent_hierarchy_last_state = GpuPaintHierarchySampleState::CapacityGrowthPending;
            } else {
                session.persistent_hierarchy_capacity_blocked    = true;
                session.persistent_hierarchy_latest_wire_pending = false;
                session.persistent_hierarchy_last_state          = GpuPaintHierarchySampleState::CapacityBlocked;
                return last_ready_view();
            }
        } else {
            session.persistent_hierarchy_working_failed = true;
            session.persistent_hierarchy_last_state     = GpuPaintHierarchySampleState::Fatal;
            session.persistent_hierarchy_failure_reason = gpu_paint_hierarchy_runtime_failure_reason(poll, poll_report.admission_reason);
            log_runtime_event("gpu_paint_persistent_hierarchy_working_poll", dst, session, poll, poll_report);
        }
        if (session.persistent_hierarchy_working_failed)
            return last_ready_view();
    }

    if ((poll == RuntimeStatus::Success ||
         (poll == RuntimeStatus::Paused &&
           poll_report.ready_prefix_published)) &&
        poll_report.applied_segment_count != 0u) {
        compact_published_working_wire_prefix(
            dst, session, poll_report.applied_segment_count,
            poll_report.cow_checkpoint_published);
    }

    if (session.persistent_hierarchy_latest_wire_pending) {
        if (!ensure_persistent_hierarchy_working_program()) {
            session.persistent_hierarchy_working_failed = true;
            session.persistent_hierarchy_last_state     = GpuPaintHierarchySampleState::Fatal;
            session.persistent_hierarchy_failure_reason = GpuPaintHierarchyFailureReason::ProgramUnavailable;
            return last_ready_view();
        }
        GpuPaintPersistentHierarchyWorkingRuntimeReport dispatch_report;
        const uint64_t                                  dispatch_call_started_us = PaintProfiling::timestamp_us();
        const RuntimeStatus dispatch         = gpu_paint_persistent_hierarchy_working_dispatch(dst.persistent_hierarchy_working,
                                                                                               session.persistent_hierarchy_working_wire(),
                                                                                               m_persistent_hierarchy_working_program->get_id(),
                                                                                               session.persistent_hierarchy_update_serial, options,
                                                                                               dispatch_report);
        dispatch_report.cpu_poll_call_us     = poll_report.cpu_poll_call_us;
        dispatch_report.cpu_dispatch_call_us = PaintProfiling::timestamp_us() - dispatch_call_started_us;
        if (dispatch == RuntimeStatus::Success) {
            session.persistent_hierarchy_latest_wire_pending  = dispatch_report.continuation_pending;
            session.persistent_hierarchy_latest_queued_serial =
                dispatch_report.update_serial != 0u ?
                    dispatch_report.update_serial :
                    session.persistent_hierarchy_update_serial;
            session.persistent_hierarchy_last_state           = dispatch_report.continuation_pending ?
                                                                    GpuPaintHierarchySampleState::ContinuationPending :
                                                                    GpuPaintHierarchySampleState::Queued;
        } else if (dispatch == RuntimeStatus::Paused) {
            session.persistent_hierarchy_latest_wire_pending = true;
            session.persistent_hierarchy_last_state =
                GpuPaintHierarchySampleState::ContinuationPending;
            session.persistent_hierarchy_failure_reason =
                GpuPaintHierarchyFailureReason::None;
            session.persistent_hierarchy_capacity_issue_flags = 0u;
        } else if (dispatch == RuntimeStatus::Busy || dispatch == RuntimeStatus::Pending) {
            session.persistent_hierarchy_latest_wire_pending = true;
            session.persistent_hierarchy_last_state          = GpuPaintHierarchySampleState::BusyRetained;
        } else {
            session.persistent_hierarchy_working_failed = true;
            session.persistent_hierarchy_last_state     = GpuPaintHierarchySampleState::Fatal;
            session.persistent_hierarchy_failure_reason = gpu_paint_hierarchy_runtime_failure_reason(dispatch, dispatch_report.admission_reason);
        }
        if (dispatch != RuntimeStatus::Busy)
            log_runtime_event("gpu_paint_persistent_hierarchy_working_dispatch", dst, session, dispatch, dispatch_report);
        compact_checkpoint_wire_after_dispatch(
            dst, session, dispatch, dispatch_report, poll_report, "preview_poll");
    }

    GpuPaintPersistentHierarchyGlView view = gpu_paint_persistent_hierarchy_working_view(dst.persistent_hierarchy_working);
    if (!view.resident || view.root_count != dst.source_facet_count)
        view = last_ready_view();
    if (!view.resident || view.root_count != dst.source_facet_count)
        return {};
    return view;
}

GpuPaintHierarchyFinalizationProgress GpuPaintStrokePipeline::poll_region_execution_window(
    GpuPaintStrokeMeshResources& dst, GpuPaintStrokeSession& session) const
{
    using Progress = GpuPaintHierarchyFinalizationProgress;
    session.persistent_hierarchy_region_streaming = true;
    if (!session.active || session.persistent_hierarchy_working_failed ||
        session.persistent_hierarchy_capacity_blocked) return Progress::TerminalFailure;
    if (session.persistent_hierarchy_update_serial == 0u) return Progress::Ready;
    const auto view = poll_persistent_hierarchy_working_preview(dst, session);
    const auto progress = gpu_paint_hierarchy_finalization_progress(
        session, view, session.persistent_hierarchy_update_serial);
    if (progress != Progress::Ready) return progress;
    const auto& wire = session.persistent_hierarchy_working_wire();
    if (wire.segments.empty() || wire.segments.front().operation != uint32_t(GpuPaintWorkingOperation::RegionCells))
        return Progress::TerminalFailure;
    if (wire.segments.size() > kGpuPaintPersistentHierarchyWorkingWireRetainedReadySegments) {
        // NoCandidate polls can still owe a rebase after a completed checkpoint.
        compact_published_working_wire_prefix(dst, session,
            dst.persistent_hierarchy_working.ready.applied_segment_count, false);
        if (wire.segments.size() > kGpuPaintPersistentHierarchyWorkingWireRetainedReadySegments) {
            // Rebase may request a parent checkpoint. Drive that request before
            // accepting more input, even though the current window is READY.
            session.persistent_hierarchy_latest_wire_pending = true;
            return Progress::Pending;
        }
    }
    return Progress::Ready;
}

bool GpuPaintStrokePipeline::finalize_persistent_hierarchy_working_pages(GpuPaintStrokeMeshResources& dst,
                                                                           GpuPaintStrokeSession&       session) const
{
    // A sealed Page result is polled until its immutable receipt is qualified.
    if (session.persistent_hierarchy_terminal_page_authority_ready ||
        session.persistent_hierarchy_terminal_page_no_change)
        return true;
    if (session.persistent_hierarchy_terminal_page_failed ||
        session.persistent_hierarchy_terminal_archive_ready)
        return false;
    if (!session.active || !session.persistent_hierarchy_working_requested ||
        session.persistent_hierarchy_working_failed ||
        session.persistent_hierarchy_capacity_blocked) {
        session.persistent_hierarchy_terminal_page_failed = true;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_persistent_hierarchy_finalize_gate"
                << " mesh_idx=" << dst.mesh_idx
                << " stroke_id=" << session.stroke_id
                << " result=blocked"
                << " capacity_issue_flags="
                << session.persistent_hierarchy_capacity_issue_flags
                << " hierarchy_state="
                << gpu_paint_hierarchy_sample_state_name(
                       session.persistent_hierarchy_last_state)
                << " hierarchy_failure_reason="
                << gpu_paint_hierarchy_failure_reason_name(
                       session.persistent_hierarchy_failure_reason);
        });
        return false;
    }
    begin_persistent_hierarchy_working(dst, session);
    if (!session.persistent_hierarchy_working_active) {
        if (session.persistent_hierarchy_last_state != GpuPaintHierarchySampleState::SourcePending)
            session.persistent_hierarchy_terminal_page_failed = true;
        return false;
    }
    if (!session.persistent_hierarchy_page_native_fast_path ||
        session.persistent_hierarchy_update_serial == 0u ||
        !ensure_persistent_hierarchy_working_program()) {
        session.persistent_hierarchy_terminal_page_failed = true;
        return false;
    }

    if (const char* dump_dir = std::getenv("CREALITY_PAINT_WIRE_DUMP_DIR");
        dump_dir != nullptr &&
        session.persistent_hierarchy_compacted_segment_count == 0u) {
        const std::string path = std::string(dump_dir) + "/wire_stroke_" +
            std::to_string(session.stroke_id) + "_serial_" +
            std::to_string(session.persistent_hierarchy_update_serial) + ".bin";
        std::string dump_error;
        if (!gpu_paint_persistent_hierarchy_working_dump_wire(
                session.persistent_hierarchy_working_segments,
                session.persistent_hierarchy_working_wire().target_state,
                session.stroke_id, session.mesh_revision,
                session.domain_revision, session.base_commit_revision,
                session.persistent_hierarchy_update_serial, path, dump_error,
                &session.persistent_hierarchy_working_wire()))
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_wire_dump result=rejected path="
                    << path << " error=" << dump_error;
            });
    } else if (dump_dir != nullptr) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_wire_dump result=skipped"
                << " reason=compacted_suffix_requires_materialized_base"
                << " stroke_id=" << session.stroke_id
                << " compacted_segment_count="
                << session.persistent_hierarchy_compacted_segment_count
                << " retained_segment_count="
                << session.persistent_hierarchy_working_segments.size();
        });
    }

    const GpuPaintPersistentHierarchyWorkingRuntimeOptions options                        = working_runtime_options(dst, &session);
    constexpr uint64_t                                     kCommitFenceTimeoutNanoseconds = 0u;
    GpuPaintPersistentHierarchyWorkingRuntimeReport        wait_report;
    auto                                                   wait_current = [&]() {
        // A checkpoint may have kept the accepted serial ahead of runtime.
        // Retry the exact seal after dispatch registered it, before polling a
        // suffix that can now remain private. Failure preserves live execution.
        if (session.persistent_hierarchy_brush_input_frozen &&
            session.persistent_hierarchy_page_native_fast_path)
            (void)session.freeze_brush_input(dst.persistent_hierarchy_working);
        wait_report = {};
        const RuntimeStatus status = gpu_paint_persistent_hierarchy_working_wait_latest(dst.persistent_hierarchy_working,
                                                                                                                                           kCommitFenceTimeoutNanoseconds, wait_report);
        advance_ready_serial_from_publication_observation(session, status,
                                                          wait_report);
        const auto          capacity = gpu_paint_classify_persistent_hierarchy_capacity(wait_report, options);
        if (capacity.issue_flags != 0u)
            log_runtime_event("gpu_paint_persistent_hierarchy_working_left_up_wait", dst, session, status, wait_report, &capacity);
        else
            log_runtime_event("gpu_paint_persistent_hierarchy_working_left_up_wait", dst, session, status, wait_report);
        return status;
    };
    GpuPaintPersistentHierarchyWorkingRuntimeReport dispatch_report;
    auto dispatch_retained_wire = [&]() {
        dispatch_report = {};
        const uint64_t                                  dispatch_call_started_us = PaintProfiling::timestamp_us();
        const RuntimeStatus dispatch         = gpu_paint_persistent_hierarchy_working_dispatch(dst.persistent_hierarchy_working,
                                                                                               session.persistent_hierarchy_working_wire(),
                                                                                               m_persistent_hierarchy_working_program->get_id(),
                                                                                               session.persistent_hierarchy_update_serial, options,
                                                                                               dispatch_report);
        dispatch_report.cpu_dispatch_call_us = PaintProfiling::timestamp_us() - dispatch_call_started_us;
        log_runtime_event("gpu_paint_persistent_hierarchy_working_left_up_dispatch", dst, session, dispatch, dispatch_report);
        if (dispatch == RuntimeStatus::Success) {
            session.persistent_hierarchy_latest_wire_pending  = dispatch_report.continuation_pending;
            session.persistent_hierarchy_latest_queued_serial =
                dispatch_report.update_serial != 0u ?
                    dispatch_report.update_serial :
                    session.persistent_hierarchy_update_serial;
            session.persistent_hierarchy_last_state           = dispatch_report.continuation_pending ?
                                                                    GpuPaintHierarchySampleState::ContinuationPending :
                                                                    GpuPaintHierarchySampleState::Queued;
        } else if (dispatch == RuntimeStatus::Paused) {
            session.persistent_hierarchy_latest_wire_pending = true;
            session.persistent_hierarchy_last_state =
                GpuPaintHierarchySampleState::ContinuationPending;
            session.persistent_hierarchy_failure_reason =
                GpuPaintHierarchyFailureReason::None;
            session.persistent_hierarchy_capacity_issue_flags = 0u;
        } else if (dispatch == RuntimeStatus::Busy || dispatch == RuntimeStatus::Pending) {
            session.persistent_hierarchy_latest_wire_pending = true;
            session.persistent_hierarchy_last_state          = GpuPaintHierarchySampleState::BusyRetained;
        }
        compact_checkpoint_wire_after_dispatch(
            dst, session, dispatch, dispatch_report, wait_report, "finalize");
        return dispatch;
    };

    auto remember_capacity_failure = [&](const auto& capacity) {
        if (capacity.issue_flags == 0u)
            return;
        session.persistent_hierarchy_capacity_issue_flags = capacity.issue_flags;
        session.persistent_hierarchy_failure_reason       = capacity_failure_reason(capacity.issue_flags);
        if (!capacity.retryable_after_capacity_growth) {
            session.persistent_hierarchy_capacity_blocked    = true;
            session.persistent_hierarchy_latest_wire_pending = false;
            session.persistent_hierarchy_last_state          = GpuPaintHierarchySampleState::CapacityBlocked;
        }
    };

    // A Paused result is an exact, publication-verified stroke prefix, or a
    // WORK/FRONTIER slice that was reduced before publication. Drain those
    // prefixes independently from the small number of COW growth retries.
    constexpr uint32_t kMaxLeftUpCapacityGrowthRetries = 4u;
    const uint64_t kMaxLeftUpContinuationSteps = std::max<uint64_t>(
        64u,
        static_cast<uint64_t>(
            session.persistent_hierarchy_working_wire().segments.size()) *
            2u + 8u);
    uint32_t capacity_growth_retries = 0u;
    bool exact_ready = false;
    bool& direct_commit_flatten_attempted = session.persistent_hierarchy_finalize_flatten_attempted;
    bool& direct_commit_flatten_in_flight = session.persistent_hierarchy_finalize_flatten_in_flight;
    for (uint64_t step = 0u; step < kMaxLeftUpContinuationSteps; ++step) {
        bool capacity_growth_retry_requested = false;
        const RuntimeStatus waited            = wait_current();
        const uint32_t expected_segment_count = static_cast<uint32_t>(session.persistent_hierarchy_working_wire().segments.size());
        const uint64_t expected_wire_base_segment_count =
            session.persistent_hierarchy_compacted_segment_count;
        const uint64_t expected_cumulative_segment_count =
            expected_wire_base_segment_count + expected_segment_count;
        const bool exact_wait =
            gpu_paint_persistent_hierarchy_working_report_confirms_exact_ready(
                GpuPaintPersistentHierarchyWorkingCompletionEvidence::
                    PublicationObserved,
                waited, wait_report,
                session.persistent_hierarchy_update_serial,
                expected_segment_count, expected_wire_base_segment_count,
                expected_cumulative_segment_count);
        if (exact_wait) {
            const auto exact_view = gpu_paint_persistent_hierarchy_working_last_ready_view(
                dst.persistent_hierarchy_working);
            const bool needs_terminal_page_seal = exact_view.resident &&
                exact_view.publication_verified && exact_view.cow_override &&
                exact_view.cow_parent_page_cache != nullptr &&
                (exact_view.cow_root_override_count != 0u ||
                 exact_view.cow_override_page_count != 0u);
            if (needs_terminal_page_seal) {
                // Seal the bounded COW tail before deriving its Page receipt.
                // Async archive work and admission pressure resume next frame.
                direct_commit_flatten_attempted = true;
                dst.persistent_hierarchy_working.cow_checkpoint_required = true;
                dst.persistent_hierarchy_working.cow_checkpoint_page_capacity_hint = 0u;
                dst.persistent_hierarchy_working.checkpoint_admission_reason =
                    GpuPaintPersistentHierarchyWorkingAdmissionReason::None;
                session.persistent_hierarchy_latest_wire_pending = true;
                const RuntimeStatus seal_status = dispatch_retained_wire();
                direct_commit_flatten_in_flight = seal_status == RuntimeStatus::Success ||
                    seal_status == RuntimeStatus::Pending || seal_status == RuntimeStatus::Paused ||
                    seal_status == RuntimeStatus::Busy;
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_terminal_archive_seal mesh_idx=" << dst.mesh_idx
                        << " stroke_id=" << session.stroke_id
                        << " result=" << (direct_commit_flatten_in_flight ? "pending" : "rejected")
                        << " update_serial=" << session.persistent_hierarchy_update_serial
                        << " dispatch_status=" << runtime_status_name(seal_status);
                });
                if (!direct_commit_flatten_in_flight) {
                    session.persistent_hierarchy_terminal_page_failed = true;
                    session.persistent_hierarchy_working_failed = true;
                    session.persistent_hierarchy_last_state = GpuPaintHierarchySampleState::Fatal;
                    session.persistent_hierarchy_failure_reason = gpu_paint_hierarchy_runtime_failure_reason(seal_status, dispatch_report.admission_reason);
                }
                return false;
            }
            direct_commit_flatten_in_flight = false;
            exact_ready = true;
            session.persistent_hierarchy_latest_wire_pending = false;
            session.persistent_hierarchy_last_state = GpuPaintHierarchySampleState::ReadyPublished;
            session.persistent_hierarchy_failure_reason = GpuPaintHierarchyFailureReason::None;
            session.persistent_hierarchy_capacity_issue_flags = 0u;
            break;
        }

        if ((waited == RuntimeStatus::Success ||
             (waited == RuntimeStatus::Paused &&
               wait_report.ready_prefix_published)) &&
            wait_report.applied_segment_count != 0u) {
            compact_published_working_wire_prefix(
                dst, session, wait_report.applied_segment_count,
                wait_report.cow_checkpoint_published);
        }

        if (waited == RuntimeStatus::Pending) {
            // The fence still owns the same candidate. A timeout is only one
            // bounded wait quantum; do not redispatch or revoke GPU authority.
            session.persistent_hierarchy_latest_wire_pending  = true;
            session.persistent_hierarchy_last_state           = GpuPaintHierarchySampleState::BusyRetained;
            session.persistent_hierarchy_failure_reason       = GpuPaintHierarchyFailureReason::None;
            session.persistent_hierarchy_capacity_issue_flags = 0u;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_persistent_hierarchy_continuation_drain"
                    << " mesh_idx=" << dst.mesh_idx
                    << " stroke_id=" << session.stroke_id
                    << " result=candidate_pending"
                    << " step=" << step + 1u
                    << " step_limit=" << kMaxLeftUpContinuationSteps
                    << " update_serial=" << wait_report.update_serial
                    << " ui_yielding=1 terminal_failure=0";
            });
            // Archive preparation can be waiting on a CPU future with no GL
            // fence. Re-polling it 64 times here exhausted a loop counter in
            // milliseconds and incorrectly aborted valid small-mesh strokes.
            return false;
        }

        const auto capacity = gpu_paint_classify_persistent_hierarchy_capacity(wait_report, options);
        if (waited == RuntimeStatus::Paused) {
            session.persistent_hierarchy_latest_wire_pending  = true;
            session.persistent_hierarchy_last_state           = GpuPaintHierarchySampleState::ContinuationPending;
            session.persistent_hierarchy_failure_reason       = GpuPaintHierarchyFailureReason::None;
            session.persistent_hierarchy_capacity_issue_flags = 0u;
        } else if (waited == RuntimeStatus::Success || waited == RuntimeStatus::NoCandidate) {
            // The runtime is idle, but its READY image predates an accepted
            // host wire or is only a prefix. Queue the retained exact wire.
            session.persistent_hierarchy_latest_wire_pending = true;
            session.persistent_hierarchy_last_state          = GpuPaintHierarchySampleState::ContinuationPending;
        } else if (waited == RuntimeStatus::PublicationRejected && capacity.retryable_after_capacity_growth) {
            remember_capacity_failure(capacity);
            if (capacity_growth_retries >= kMaxLeftUpCapacityGrowthRetries) {
                session.persistent_hierarchy_capacity_blocked = true;
                session.persistent_hierarchy_last_state       = GpuPaintHierarchySampleState::CapacityBlocked;
                session.persistent_hierarchy_terminal_page_failed   = true;
                return false;
            }
            capacity_growth_retry_requested = true;
            session.persistent_hierarchy_latest_wire_pending = true;
            session.persistent_hierarchy_last_state          = GpuPaintHierarchySampleState::CapacityGrowthPending;
        } else {
            remember_capacity_failure(capacity);
            if (capacity.issue_flags == 0u) {
                session.persistent_hierarchy_last_state     = GpuPaintHierarchySampleState::Fatal;
                session.persistent_hierarchy_failure_reason = gpu_paint_hierarchy_runtime_failure_reason(waited, wait_report.admission_reason);
            }
            session.persistent_hierarchy_terminal_page_failed = true;
            return false;
        }

        const RuntimeStatus dispatch = dispatch_retained_wire();
        if (capacity_growth_retry_requested &&
            dispatch == RuntimeStatus::Success)
            ++capacity_growth_retries;
        // Page archive staging advances at most one host-transfer quantum here.
        // Yield instead of draining it in the LeftUp continuation loop.
        if (dispatch == RuntimeStatus::Pending)
            return false;
        if (dispatch == RuntimeStatus::Busy ||
            dispatch == RuntimeStatus::Paused)
            continue;
        if (dispatch != RuntimeStatus::Success) {
            session.persistent_hierarchy_working_failed = true;
            session.persistent_hierarchy_last_state     = GpuPaintHierarchySampleState::Fatal;
            session.persistent_hierarchy_failure_reason = gpu_paint_hierarchy_runtime_failure_reason(dispatch, dispatch_report.admission_reason);
            session.persistent_hierarchy_terminal_page_failed = true;
            return false;
        }
        // Success here means only that GL commands and a completion fence were
        // enqueued. Even when the dispatched slice reaches the full retained
        // wire, Page qualification must wait for the next loop iteration to
        // validate and promote CANDIDATE into READY.
        const uint32_t retained_segment_count = static_cast<uint32_t>(
            session.persistent_hierarchy_working_wire().segments.size());
        if (dispatch_report.update_serial ==
                session.persistent_hierarchy_update_serial &&
            dispatch_report.applied_segment_count ==
                retained_segment_count &&
            !dispatch_report.continuation_pending) {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_persistent_hierarchy_final_time_slice"
                    << " mesh_idx=" << dst.mesh_idx
                    << " stroke_id=" << session.stroke_id
                    << " result=dispatch_accepted_waiting_for_publication"
                    << " update_serial=" << dispatch_report.update_serial
                    << " requested_segment_count="
                    << retained_segment_count
                    << " applied_segment_count="
                    << dispatch_report.applied_segment_count
                    << " slice_base_segment_count="
                    << dispatch_report.slice_base_segment_count
                    << " slice_segment_count="
                    << dispatch_report.slice_segment_count
                    << " wire_base_segment_count="
                    << dispatch_report.wire_base_segment_count;
            });
        }
    }
    if (!exact_ready) {
        session.persistent_hierarchy_latest_wire_pending = true;
        session.persistent_hierarchy_last_state = GpuPaintHierarchySampleState::ContinuationPending;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_persistent_hierarchy_continuation_drain"
                << " mesh_idx=" << dst.mesh_idx << " stroke_id=" << session.stroke_id << " result=work_quantum_yield terminal_failure=0"
                << " requested_segment_count=" << session.persistent_hierarchy_working_wire().segments.size()
                << " applied_segment_count=" << wait_report.applied_segment_count
                << " continuation_pause_count=" << wait_report.continuation_pause_count;
        });
        return false;
    }

    {
        const GpuPaintPersistentHierarchyGlView terminal_view =
            gpu_paint_persistent_hierarchy_working_last_ready_view(
                dst.persistent_hierarchy_working);
        const bool terminal_archive_ready = terminal_view.resident &&
            terminal_view.publication_verified &&
            terminal_view.working_revision ==
                session.persistent_hierarchy_update_serial &&
            terminal_view.cow_override &&
            terminal_view.cow_parent_page_cache != nullptr &&
            terminal_view.cow_root_override_count == 0u &&
            terminal_view.cow_override_page_count == 0u;
        if (!terminal_archive_ready) {
            session.persistent_hierarchy_terminal_page_failed = true;
            session.persistent_hierarchy_working_failed = true;
            session.persistent_hierarchy_last_state =
                GpuPaintHierarchySampleState::Fatal;
            session.persistent_hierarchy_failure_reason =
                GpuPaintHierarchyFailureReason::RuntimeFailure;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_page_native_terminal_archive"
                    << " mesh_idx=" << dst.mesh_idx
                    << " stroke_id=" << session.stroke_id
                    << " result=rejected"
                    << " reason=terminal_archive_not_sealed"
                    << " working_revision="
                    << terminal_view.working_revision
                    << " expected_serial="
                    << session.persistent_hierarchy_update_serial
                    << " parent_page_cache="
                    << PaintProfiling::bool_flag(
                           terminal_view.cow_parent_page_cache != nullptr)
                    << " root_override_count="
                    << terminal_view.cow_root_override_count
                    << " page_override_count="
                    << terminal_view.cow_override_page_count;
            });
            return false;
        }
        session.persistent_hierarchy_terminal_archive_ready = true;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_page_native_terminal_archive"
                << " mesh_idx=" << dst.mesh_idx
                << " stroke_id=" << session.stroke_id
                << " result=ready"
                << " update_serial="
                << session.persistent_hierarchy_update_serial
                << " cpu_store_projection=deferred";
        });
        // The caller now starts/polls the immutable Page candidate. Returning
        // Pending keeps finalization alive without pretending an empty receipt
        // is a legacy Store transaction.
        return false;
    }
}

GpuPaintPersistentHierarchyGlView
GpuPaintStrokePipeline::persistent_hierarchy_commit_handoff_view(
    const GpuPaintStrokeMeshResources& dst) const
{
    if (!dst.persistent_hierarchy_commit_handoff_pending ||
        !dst.sparse_hierarchy_store.initialized)
        return {};
    const SurfacePaintRevision& live_store_revision =
        dst.sparse_hierarchy_store.store.revision();
    const SurfacePaintSparseStructuralIdentity& live_store_identity =
        dst.sparse_hierarchy_store.store.identity();
    // This entry point is also used while no stroke session is active. Do not
    // infer authority from the retained GL owner or its visible hash alone:
    // an Undo/Redo, reload or external Store publication may have advanced the
    // canonical value since the handoff was armed. The exact revision plus the
    // independent visible/topology/node-count identity makes a stale promoted
    // READY image non-renderable without reading back or scanning any payload.
    if (dst.sparse_hierarchy_store.facet_count != dst.source_facet_count ||
        live_store_revision.mesh_revision !=
            dst.persistent_hierarchy_working.mesh_revision ||
        live_store_revision.domain_revision !=
            dst.persistent_hierarchy_working.domain_revision ||
        live_store_revision.commit_revision !=
            dst.persistent_hierarchy_commit_handoff_revision ||
        live_store_identity !=
            dst.persistent_hierarchy_commit_handoff_structural_identity)
        return {};
    GpuPaintPersistentHierarchyGlView view =
        gpu_paint_persistent_hierarchy_working_last_ready_view(
            dst.persistent_hierarchy_working);
    if (!view.resident || !view.publication_verified || !view.cow_override ||
        view.root_count != dst.source_facet_count ||
        view.working_revision !=
            dst.persistent_hierarchy_commit_handoff_working_revision ||
        view.logical_hash !=
            dst.persistent_hierarchy_commit_handoff_logical_hash ||
        dst.persistent_hierarchy_commit_handoff_structural_identity
                .identity_version !=
            kSurfacePaintSparseStructuralHashVersion ||
        dst.persistent_hierarchy_commit_handoff_structural_identity
                .visible_hash != view.logical_hash ||
        dst.persistent_hierarchy_commit_handoff_structural_identity
                .structure_hash == 0u)
        return {};
    return view;
}

bool GpuPaintStrokePipeline::persistent_hierarchy_commit_handoff_matches(
    const GpuPaintStrokeMeshResources& dst,
    const GpuPaintPersistentHierarchyGlView& committed_view) const
{
    const auto residency = dst.render_mesh_resources != nullptr ?
        dst.render_mesh_resources->paged_store_residency : nullptr;
    const auto page = residency != nullptr ?
        residency->staged_page_baseline() : GpuPaintCanonicalPageBaseline {};
    const auto owner = residency != nullptr ?
        residency->canonical_store_owner() : nullptr;
    const auto current = owner != nullptr ?
        owner->current_page_baseline() : GpuPaintCanonicalPageBaseline {};
    const auto published = residency != nullptr ?
        residency->view() : GpuPaintPersistentHierarchyGlView {};
    // Page-native commits deliberately defer the CPU Store projection. Their
    // immutable Page tuple, not the predecessor Store, qualifies the new GPU
    // owner. Compare the complete owner/GL allocation before retiring W2.
    const bool page_handoff_ready = residency != nullptr &&
        residency->status() == GpuPaintPagedStoreResidencyStatus::Ready &&
        page.valid() && page.page_authority && current.valid() &&
        owner != nullptr && owner->page_authority_active() &&
        !owner->page_authority_circuit_broken() &&
        page.revision == current.revision &&
        page.semantic_identity == current.semantic_identity &&
        page.root_count == current.root_count &&
        page.default_state == current.default_state &&
        page.receipt == current.receipt && page.archive == current.archive &&
        page.canonical_source == current.canonical_source &&
        page.revision.mesh_revision == dst.mesh_revision &&
        page.revision.domain_revision == dst.domain_revision &&
        page.revision.commit_revision ==
            dst.persistent_hierarchy_commit_handoff_revision &&
        page.root_count == dst.source_facet_count &&
        page.semantic_identity.visible_hash ==
            dst.persistent_hierarchy_commit_handoff_logical_hash &&
        residency->matches(page.revision, page.semantic_identity) &&
        published.resident && published.publication_verified &&
        published.header_ssbo == committed_view.header_ssbo &&
        published.root_tbo == committed_view.root_tbo &&
        published.child_block_tbo == committed_view.child_block_tbo &&
        published.pool_slot_tbo == committed_view.pool_slot_tbo &&
        published.cow_override_tbo == committed_view.cow_override_tbo &&
        published.cow_parent_override_tbo ==
            committed_view.cow_parent_override_tbo &&
        published.cow_parent_page_cache ==
            committed_view.cow_parent_page_cache &&
        published.publication_serial == committed_view.publication_serial &&
        published.working_revision == committed_view.working_revision;
    return dst.persistent_hierarchy_commit_handoff_pending &&
        committed_view.resident && committed_view.publication_verified &&
        (page_handoff_ready || !committed_view.cow_override ||
         (dst.render_mesh_resources && dst.render_mesh_resources->paged_store_residency &&
          dst.sparse_hierarchy_store.initialized &&
          dst.render_mesh_resources->paged_store_residency->matches(
              dst.sparse_hierarchy_store.store.revision(),
              dst.persistent_hierarchy_commit_handoff_structural_identity))) &&
        committed_view.root_count == dst.source_facet_count &&
        committed_view.working_revision ==
            dst.persistent_hierarchy_commit_handoff_revision &&
        committed_view.logical_hash ==
            dst.persistent_hierarchy_commit_handoff_logical_hash;
}

void GpuPaintStrokePipeline::complete_persistent_hierarchy_commit_handoff(
    GpuPaintStrokeMeshResources& dst) const
{
    if (!dst.persistent_hierarchy_commit_handoff_pending)
        return;
    const uint64_t target_revision =
        dst.persistent_hierarchy_commit_handoff_revision;
    const uint64_t working_revision =
        dst.persistent_hierarchy_commit_handoff_working_revision;
    gpu_paint_persistent_hierarchy_working_release(
        dst.persistent_hierarchy_working);
    dst.persistent_hierarchy_commit_handoff_pending = false;
    dst.persistent_hierarchy_commit_handoff_direct = false;
    dst.persistent_hierarchy_commit_handoff_revision = 0u;
    dst.persistent_hierarchy_commit_handoff_logical_hash = 0u;
    dst.persistent_hierarchy_commit_handoff_structural_identity = {};
    dst.persistent_hierarchy_commit_handoff_working_revision = 0u;
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_persistent_hierarchy_commit_handoff"
            << " mesh_idx=" << dst.mesh_idx
            << " result=completed"
            << " target_commit_revision=" << target_revision
            << " working_revision=" << working_revision
            << " working_release=1";
    });
}

void GpuPaintStrokePipeline::cancel_persistent_hierarchy_working(
    GpuPaintStrokeMeshResources& dst,
    GpuPaintStrokeSession& session) const
{
    (void)gpu_paint_persistent_hierarchy_working_cancel_paged_store_begin(
        dst.persistent_hierarchy_working);
    const bool retain_for_commit_handoff =
        dst.persistent_hierarchy_commit_handoff_pending &&
        persistent_hierarchy_commit_handoff_view(dst).resident;
    if (!retain_for_commit_handoff) {
        gpu_paint_persistent_hierarchy_working_release(
            dst.persistent_hierarchy_working);
        dst.persistent_hierarchy_commit_handoff_pending = false;
        dst.persistent_hierarchy_commit_handoff_direct = false;
        dst.persistent_hierarchy_commit_handoff_revision = 0u;
        dst.persistent_hierarchy_commit_handoff_logical_hash = 0u;
        dst.persistent_hierarchy_commit_handoff_structural_identity = {};
        dst.persistent_hierarchy_commit_handoff_working_revision = 0u;
    } else {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_persistent_hierarchy_commit_handoff"
                << " mesh_idx=" << dst.mesh_idx
                << " stroke_id=" << session.stroke_id
                << " result=working_retained"
                << " target_commit_revision="
                << dst.persistent_hierarchy_commit_handoff_revision
                << " working_revision="
                << dst.persistent_hierarchy_commit_handoff_working_revision
                << " synchronous_wait=0";
            });
    }
    session.persistent_hierarchy_memory_budget = {};
    session.persistent_hierarchy_finalize_flatten_attempted = false;
    session.persistent_hierarchy_finalize_flatten_in_flight = false;
    session.height_range_preview = {};
    session.persistent_hierarchy_working_requested = false;
    session.persistent_hierarchy_working_active = false;
    session.persistent_hierarchy_working_failed = false;
    session.persistent_hierarchy_capacity_blocked = false;
    session.persistent_hierarchy_latest_wire_pending = false;
    session.persistent_hierarchy_update_serial = 0u;
    session.persistent_hierarchy_latest_accepted_sample_serial = 0u;
    session.persistent_hierarchy_latest_queued_serial = 0u;
    session.persistent_hierarchy_latest_ready_serial = 0u;
    session.persistent_hierarchy_latest_rendered_serial = 0u;
    session.persistent_hierarchy_latest_commit_qualified_serial = 0u;
    session.persistent_hierarchy_capacity_issue_flags = 0u;
    session.persistent_hierarchy_last_state =
        GpuPaintHierarchySampleState::NotRequested;
    session.persistent_hierarchy_failure_reason =
        GpuPaintHierarchyFailureReason::None;
    session.persistent_hierarchy_working_segments.clear();
    session.persistent_hierarchy_latest_working_wire = {};
    session.persistent_hierarchy_frozen_brush_wire.reset();
    session.persistent_hierarchy_working_wire_append_state.reset();
    session.persistent_hierarchy_compacted_segment_count = 0u;
    session.persistent_hierarchy_wire_compaction_count = 0u;
}

} // namespace Slic3r::GUI
