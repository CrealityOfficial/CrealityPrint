// Connects application snapshot navigation to canonical Page history.
// Model reloads retain the normal CPU selector/resource rebuild while obsolete
// compatibility producers are cancelled before they can publish stale results.
// All GUI/GL ownership work remains on the render thread.
#include "slic3r/GUI/Gizmos/GLGizmoPainterBase.hpp"
#include "ApplicationHistoryBoundary.hpp"
#include "PaintHistoryCheckpoint.hpp"
#include "../Policy/Acceleration.hpp"
#include "../Compatibility/PageClosePublication.hpp"
#include "slic3r/GUI/Gizmos/GLGizmosCommon.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/NotificationManager.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Authority/AuthorityProjectRegistry.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Authority/SparseHierarchyStoreBridge.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Diagnostics/MemoryDiagnostics.hpp"
#include "ProgressWakeup.hpp"
#include "MultipartHeight.hpp"
#include "PageHistoryNavigationPolicy.hpp"
#include "PageHistoryAnnotationPolicy.hpp"
#include "../Working/AcceptedHeightTerminal.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Compatibility/CompatibilityProjectCoordinator.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Policy/HierarchyRollout.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/PagedStoreResidency.hpp"

#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/PaintProfiling.hpp"

#ifdef GPU_PAINT_PAGE_HOVER_TESTS
#include "tests/gpu_surface_paint/page_hover/Hooks.hpp"
#endif

#include <algorithm>
#include <limits>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

namespace Slic3r::GUI {
namespace {

enum class SparseHierarchyHistoryDirection : uint8_t {
    None = 0,
    Undo,
    Redo
};

constexpr uint8_t kSparseHierarchyHistoryInvalidPosition =
    std::numeric_limits<uint8_t>::max();

void reset_sparse_hierarchy_history_materialization(
    GpuPaintStrokeMeshResources& stroke) noexcept
{
    stroke.hierarchy_compatibility_history_materialization.reset();
    stroke.hierarchy_compatibility_history_store.reset();
    stroke.hierarchy_compatibility_history_annotation_timestamp = 0u;
    stroke.hierarchy_compatibility_history_annotation_token = 0u;
    stroke.hierarchy_compatibility_history_next_position = 0u;
    stroke.hierarchy_compatibility_history_inflight_position =
        kSparseHierarchyHistoryInvalidPosition;
    stroke.hierarchy_compatibility_history_budget_retry_used = false;
}

const char* sparse_hierarchy_history_direction_name(
    SparseHierarchyHistoryDirection direction)
{
    switch (direction) {
    case SparseHierarchyHistoryDirection::None: return "none";
    case SparseHierarchyHistoryDirection::Undo: return "undo";
    case SparseHierarchyHistoryDirection::Redo: return "redo";
    }
    return "unknown";
}

std::vector<const ModelVolume*> history_model_part_volumes(const ModelObject* object)
{
    std::vector<const ModelVolume*> volumes;
    if (object == nullptr)
        return volumes;
    volumes.reserve(object->volumes.size());
    for (const ModelVolume* volume : object->volumes)
        if (volume->is_model_part())
            volumes.emplace_back(volume);
    return volumes;
}

ModelVolume* history_model_part_volume(ModelObject* object, size_t mesh_index)
{
    if (object == nullptr)
        return nullptr;
    size_t current_index = 0u;
    for (ModelVolume* volume : object->volumes) {
        if (volume == nullptr || !volume->is_model_part())
            continue;
        if (current_index == mesh_index)
            return volume;
        ++current_index;
    }
    return nullptr;
}

uint64_t history_mesh_signature(const TriangleMesh& mesh)
{
    // Use the same versioned geometry identity as the project authority. It is
    // computed once per Phase-1 mesh revision and can therefore be reused on
    // every mouse-up; this fallback only scans after a Model snapshot replaced
    // the shared mesh owner and must prove byte-equivalent geometry.
    uint64_t hash = 0u;
    return gpu_paint_hierarchy_compatibility_mesh_hash(mesh, hash) ? hash : 0u;
}

} // namespace

struct GLGizmoPainterBase::GpuPaintBrushHistoryState {
    uint64_t started_us = 0u, poll_after_us = 0u;
    std::shared_ptr<GpuPaintCanonicalStoreOwner> owner;
    std::shared_ptr<const GpuPaintCanonicalPageReceipt> receipt;
    SurfacePaintRevision revision;
    std::shared_ptr<GpuPaintCanonicalStoreColdHistoryPreparation> preparation;
    GpuPaintCanonicalStoreColdHistoryReport report;
    GpuPaintCanonicalStoreRetentionPreflight retention;
    bool admitted = false;
};

void GLGizmoPainterBase::cancel_gpu_paint_brush_history()
{
    auto state = std::move(m_gpu_paint_brush_history);
    if (state && state->preparation) {
        m_gpu_paint_cold_history_retiring = state->preparation->retirement_slot();
        state->preparation->cancel("brush_finalization_retired");
    }
}

GpuPaintCanonicalStoreColdHistoryStatus GLGizmoPainterBase::prepare_gpu_paint_brush_history(
    const std::shared_ptr<GpuPaintCanonicalStoreOwner>& owner,
    const std::shared_ptr<const GpuPaintCanonicalPageReceipt>& receipt,
    const SurfacePaintRevision& revision,
    GpuPaintCanonicalStoreRetentionPreflight& retention,
    std::shared_ptr<GpuPaintCanonicalStoreColdHistoryPreparation>& cold) try
{
    using Status = GpuPaintCanonicalStoreColdHistoryStatus;
    const auto now = PaintProfiling::timestamp_us();
    auto state = m_gpu_paint_brush_history;
    const auto log_result = [&](const char* result, const char* reason) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_brush_history result=" << result << " reason=" << reason
                << " stroke_id=" << revision.stroke_id << " target_commit_revision=" << revision.commit_revision
                << " preflight_valid=" << retention.valid
                << " predecessor_available=" << retention.predecessor_available
                << " predecessor_fits_budget=" << retention.predecessor_fits_budget
                << " predecessor_incremental_page_estimate_bytes=" << retention.predecessor_incremental_page_estimate_bytes
                << " candidate_page_estimate_bytes=" << retention.candidate_page_estimate_bytes
                << " required_page_estimate_bytes=" << retention.required_page_estimate_bytes
                << " retained_budget_bytes=" << retention.retained_budget_bytes
                << " cold_page_bytes=" << (state ? state->report.cold_page_bytes : 0u)
                << " disk_payload_bytes=" << (state ? state->report.disk_payload_bytes : 0u)
                << " elapsed_us=" << (state ? now - state->started_us : 0u)
                << " authority_mutated=0 history_dropped=0 worker_joined=0";
        });
    };
    cold.reset();
    if (!owner || !receipt || (state && (state->owner != owner ||
            state->receipt != receipt || state->revision != revision))) {
        log_result("rejected", "candidate_changed"); return Status::Stale;
    }
    if (state && now < state->poll_after_us) return Status::Pending;
    if (state && now - state->started_us >= kGpuPaintIdleColdCompactPrepareWaitUs) {
        log_result("rejected", "history_prepare_timeout"); return Status::Rejected;
    }
    // Residency may still be polling a fence. Its pending polls need no new
    // allocating accounting walk; publication revalidates at Prepared below.
    if (state && state->admitted) {
        cold = state->preparation;
        retention = state->retention;
        return Status::Ready;
    }
    if (state && state->preparation) {
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
        if (PageHoverTest::hold_brush_history_delivery_for_test()) return Status::Pending;
#endif
        const auto status = owner->poll_cold_history(state->preparation, state->report);
        if (status == Status::Pending) {
            state->poll_after_us = now + uint64_t(kGpuPaintColdPrerequisiteRetryMs) * 1000u;
            return status;
        }
        if (status != Status::Ready) {
            log_result("rejected", state->report.reason); return status;
        }
        cold = state->preparation;
    }
    // Recheck the owner epoch and incremental retained bytes. Preparing cold
    // owners does not publish or replace the visible Page.
    retention = owner->preflight_page_publication(receipt, revision, receipt->page_semantic_identity(), cold);
    if (!retention.valid || !retention.predecessor_available) {
        log_result("rejected", "predecessor_changed"); return Status::Stale;
    }
    if (retention.predecessor_fits_budget) {
        if (state && !state->admitted) {
            log_result("admitted", cold ? "cold_predecessor" : "resident_predecessor");
            state->retention = retention;
            state->admitted = true;
        }
        return Status::Ready;
    }
    if (cold) {
        log_result("rejected", "cold_predecessor_exceeds_budget"); return Status::Rejected;
    }
    if (!state) {
        state = std::make_shared<GpuPaintBrushHistoryState>();
        state->owner = owner; state->receipt = receipt; state->revision = revision;
        state->started_us = now;
        m_gpu_paint_brush_history = state;
        cancel_gpu_paint_idle_cold_history("mandatory_brush_history");
        cancel_gpu_paint_page_preparation("mandatory_brush_history");
        log_result("preparing", "raw_predecessor_exceeds_budget");
    }
    // Keep the existing hard staging and host reserve limits for recovery.
    gpu_paint_refresh_host_memory_budget("brush_cold_history_launch", revision.stroke_id);
    const auto ledger = surface_paint_host_memory().stats();
    const auto memory = surface_paint_query_host_memory();
    const uint64_t available = ledger.limit_bytes > ledger.used_bytes ? ledger.limit_bytes - ledger.used_bytes : 0u;
    const uint64_t reserve = std::max(uint64_t(256u) << 20u, memory.total_bytes / 32u);
    const uint64_t host_available = memory.available_valid && memory.available_bytes > reserve ?
        memory.available_bytes - reserve : 0u;
    if (available < kGpuPaintColdPrepareHostLimitBytes || host_available < kGpuPaintColdPrepareHostLimitBytes) {
        log_result("rejected", "host_memory_reserve"); return Status::Rejected;
    }
    state->preparation = owner->prepare_cold_history(state->report);
    if (!state->preparation && (!state->report.retryable ||
            now - state->started_us >= kGpuPaintIdleColdPrerequisiteWaitUs)) {
        log_result("rejected", state->report.reason); return Status::Rejected;
    }
    // The coordinator polls independently of drawing. Pointer activity cannot
    // cancel this mandatory predecessor preparation.
    state->poll_after_us = now + uint64_t(kGpuPaintColdPrerequisiteRetryMs) * 1000u;
    return Status::Pending;
}
catch (...) {
    return GpuPaintCanonicalStoreColdHistoryStatus::Rejected;
}

void GLGizmoPainterBase::abort_gpu_paint_brush_history()
{
    // Roll back only the uncommitted executor; retain its accepted input for
    // Redo without manufacturing a Model Undo snapshot.
    auto& queue = m_gpu_paint_queue;
    const uint64_t id = queue.executing;
    const int mesh_index = m_gpu_paint_finalization_mesh_idx;
    bool retained_input = false;
    bool removed_input = false;
    if (id && !queue.pending.empty() && queue.pending.front()->id == id &&
            !queue.pending.front()->authority_committed) {
        try {
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
            if (std::exchange(PageHoverTest::fail_brush_history_input_retention_for_test(), false))
                throw std::bad_alloc();
#endif
            queue.undone.push_back(queue.pending.front());
            auto& input = *queue.undone.back();
            input.next_sample = 0u; input.already_submitted = false;
            retained_input = true;
        } catch (...) {
            // There is no committed change to undo. Under allocation failure,
            // release this uncommitted input rather than strand the executor.
            // The current Page and its successful Undo history remain intact.
        }
        removed_input = queue.complete(id); // deque removal does not allocate
    }
    if (auto* resources = gpu_paint_stroke_mesh(mesh_index))
        if (resources->render_mesh_resources)
            resources->render_mesh_resources->page_authority_residency_pending.reset();
    if (m_paint_stroke_active) m_stroke_profile.gpu_commit_route = GpuPaintCommitRoute::Aborted;
    accumulate_gpu_preview_stroke_profile(m_gpu_paint_stroke_session);
    cancel_gpu_paint_preview_stroke();
    if (m_paint_stroke_active) finish_stroke_profile("history_prepare_aborted", 0u);
    reset_gpu_paint_finalization();
    if (!removed_input && !queue.pending.empty()) {
        fail_gpu_paint_queue("history_recovery_executor_mismatch");
    } else {
        if (queue.pending.empty() && !queue.executing && !queue.capturing)
            queue.failed = false;
        queue.cancel_wakeup(); m_gpu_paint_queue_tick = false;
        schedule_gpu_paint_page_preparation(mesh_index);
        // Match successful brush completion: publish the retained Page to
        // Model before resuming a pending close and its LeavingGizmo snapshot.
        // The generic region resume may start a Scene handoff too early here.
        if (queue.pending.empty() && m_gpu_paint_queue_deactivation &&
                m_gpu_paint_page_legacy_materialization_required)
            advance_gpu_paint_page_close();
        else
            resume_gpu_paint_queue_after_region();
        wxGetApp().plater()->get_notification_manager()->push_paint_issue(
            NotificationType::GpuPaintOperationStatus,
            _u8L("Unable to prepare painting history. This stroke was not applied; previous painting is retained. Try a smaller stroke."));
    }
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_brush_history result=rolled_back queue_id=" << id
            << " input_retained_for_redo=" << retained_input
            << " authority_retained=1 model_mutated=0 finalizer_released="
            << (!gpu_paint_finalization_active() && !queue.failed);
    });
    m_parent.set_as_dirty(); m_parent.request_extra_frame();
}

struct GLGizmoPainterBase::GpuPaintIdleColdHistoryState {
    int mesh_index = -1;
    uint64_t generation = 0u, scheduled_us = 0u, not_before_us = 0u;
    uint64_t optional_preparation_not_before_us = 0u;
    uint64_t raw_bytes = 0u, raw_limit_bytes = 0u, ledger_before_bytes = 0u;
    uint64_t compact_prepare_started_us = 0u, compact_last_progress_us = 0u;
    size_t label_progress_bytes = 0u, mixed_progress_bytes = 0u, root_progress_bytes = 0u;
    bool completed = false, pressure_checked = false, compact_worker_ready = false;
    SurfacePaintRevision target_revision;
    GpuPaintPageSemanticIdentityV2 target_identity;
    std::weak_ptr<const GpuPaintCanonicalPageReceipt> target_receipt;
    std::weak_ptr<const GpuPaintWorkingPageArchive> target_archive;
    std::weak_ptr<GpuPaintRootDisplayProjection> compact_projection;
    GpuPaintCanonicalStoreShadowReport pressure;
    std::weak_ptr<GpuPaintPagedStoreResidency> residency;
    std::shared_ptr<GpuPaintCanonicalStoreOwner> owner;
    std::shared_ptr<GpuPaintCanonicalStoreColdHistoryPreparation> preparation;
    GpuPaintCanonicalStoreColdHistoryReport report;
    std::unique_ptr<GpuPaintProgressWakeup> wakeup;
};

void GLGizmoPainterBase::cancel_gpu_paint_idle_cold_history(const char* reason)
{
    auto state = std::move(m_gpu_paint_idle_cold_history);
    if (!state) return;
    if (state->preparation) {
        m_gpu_paint_cold_history_retiring = state->preparation->retirement_slot();
        state->preparation->cancel(reason);
    }
    if (state->compact_prepare_started_us && !gpu_paint_finalization_active()) {
        auto* render = m_gpu_paint_resources ? m_gpu_paint_resources->mesh(state->mesh_index) : nullptr;
        if (render && render->paged_store_residency == state->residency.lock())
            render->compact_commit_preparation = false;
    }
    try { PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_idle_cold_history result=cancelled reason=" << reason
            << " mesh_idx=" << state->mesh_index
            << " worker_started=" << PaintProfiling::bool_flag(bool(state->preparation))
            << " compact_prepare_started=" << PaintProfiling::bool_flag(state->compact_prepare_started_us != 0u)
            << " authority_mutated=0 history_mutated=0 worker_joined=0";
    }); } catch (...) {}
}

void GLGizmoPainterBase::schedule_gpu_paint_idle_cold_history(int mesh_idx)
{
    if (mesh_idx < 0 || m_state != On || m_gpu_paint_idle_cold_history ||
        m_gpu_paint_stroke_session.active || gpu_paint_finalization_active() ||
        !m_gpu_paint_queue.pending.empty() || m_gpu_paint_queue.capturing ||
        m_gpu_paint_queue_deactivation || m_gpu_paint_deferred_deactivation ||
        m_gpu_paint_page_close || m_gpu_paint_entry_conversion_active ||
        m_gpu_paint_page_history_navigation_pending || !m_gpu_paint_resources)
        return;
    auto* render = m_gpu_paint_resources->mesh(mesh_idx);
    const auto residency = render ? render->paged_store_residency : nullptr;
    const auto owner = residency ? residency->canonical_store_owner() : nullptr;
    if (!owner || !owner->page_authority_active()) return;
    try {
        auto state = std::make_shared<GpuPaintIdleColdHistoryState>();
        state->mesh_index = mesh_idx;
        state->generation = m_gpu_paint_callback_generation;
        state->scheduled_us = PaintProfiling::timestamp_us();
        state->not_before_us = state->scheduled_us + kGpuPaintIdleColdQuietUs;
        state->residency = residency;
        state->owner = owner;
        const std::weak_ptr<GpuPaintIdleColdHistoryState> weak = state;
        const std::weak_ptr<uint8_t> lifetime = m_gpu_paint_finalization_lifetime;
        auto* app = &wxGetApp();
        state->wakeup = std::make_unique<GpuPaintProgressWakeup>(
            [app, this, weak, lifetime](const GpuPaintProgressDelivery&) {
                if (lifetime.expired() || weak.expired()) return;
                app->CallAfter([this, weak, lifetime]() {
                    if (lifetime.expired()) return;
                    const auto active = weak.lock();
                    if (!active || active != m_gpu_paint_idle_cold_history ||
                        active->generation != m_gpu_paint_callback_generation)
                        return;
                    advance_gpu_paint_idle_cold_history();
                });
            });
        m_gpu_paint_idle_cold_history = state;
        if (!state->wakeup->StartOnce(int(kGpuPaintIdleColdQuietUs / 1000u)))
            cancel_gpu_paint_idle_cold_history("wakeup_unavailable");
    } catch (...) {
        cancel_gpu_paint_idle_cold_history("allocation_failed");
    }
}

void GLGizmoPainterBase::advance_gpu_paint_idle_cold_history()
{
    auto state = m_gpu_paint_idle_cold_history;
    if (!state) return;
    const bool idle = state->generation == m_gpu_paint_callback_generation && m_state == On &&
        !m_gpu_paint_stroke_session.active && !gpu_paint_finalization_active() &&
        m_gpu_paint_queue.pending.empty() && !m_gpu_paint_queue.capturing &&
        !m_gpu_paint_queue.published_undo_pending && !m_gpu_paint_queue_deactivation &&
        !m_gpu_paint_deferred_deactivation && !m_gpu_paint_page_close &&
        !m_gpu_paint_entry_conversion_active && !m_gpu_paint_page_history_navigation_pending;
    if (!idle) { cancel_gpu_paint_idle_cold_history("interaction_resumed"); return; }
    const uint64_t now = PaintProfiling::timestamp_us();
    const auto retry = [&]() {
        const bool preparing_compact = state->compact_prepare_started_us != 0u;
        if (now - state->scheduled_us >= (preparing_compact ?
                kGpuPaintIdleColdCompactPrepareWaitUs : kGpuPaintIdleColdPrerequisiteWaitUs))
            cancel_gpu_paint_idle_cold_history(preparing_compact ?
                "compact_prepare_total_wait_expired" : "prerequisite_wait_expired");
        else if (preparing_compact && now - state->compact_last_progress_us >=
                kGpuPaintIdleColdPrerequisiteWaitUs)
            cancel_gpu_paint_idle_cold_history("compact_prepare_no_progress_expired");
        else if (!state->wakeup->StartOnce(kGpuPaintColdPrerequisiteRetryMs))
            cancel_gpu_paint_idle_cold_history("wakeup_unavailable");
    };
    if (now < state->not_before_us) {
        if (!state->wakeup->StartOnce(int((state->not_before_us - now + 999u) / 1000u)))
            cancel_gpu_paint_idle_cold_history("wakeup_unavailable");
        return;
    }
    // A started worker has exactly one completion notification. Rendering or
    // another coordinator callback must never turn it into a polling loop.
    if (state->preparation && !state->completed) return;
    auto* render = m_gpu_paint_resources ? m_gpu_paint_resources->mesh(state->mesh_index) : nullptr;
    const auto residency = state->residency.lock();
    const auto owner = state->owner;
    auto baseline = owner ? owner->current_page_baseline() : GpuPaintCanonicalPageBaseline {};
    if (!render || !residency || !owner || !baseline.valid() || !baseline.page_authority ||
        owner->page_authority_circuit_broken() || render->paged_store_residency != residency ||
        render->page_authority_residency_pending ||
        residency->status() != GpuPaintPagedStoreResidencyStatus::Ready ||
        residency->canonical_store_owner() != owner ||
        baseline.revision.mesh_revision != render->mesh_revision ||
        baseline.revision.domain_revision != render->domain_revision ||
        residency->page_baseline().receipt != baseline.receipt ||
        residency->page_baseline().archive != baseline.archive) {
        cancel_gpu_paint_idle_cold_history("source_changed"); return;
    }
    if (state->pressure_checked && (baseline.revision != state->target_revision ||
            baseline.semantic_identity != state->target_identity ||
            baseline.receipt != state->target_receipt.lock() ||
            baseline.archive != state->target_archive.lock())) {
        cancel_gpu_paint_idle_cold_history("target_changed"); return;
    }
    if (!state->preparation && state->compact_prepare_started_us &&
        now - state->scheduled_us >= kGpuPaintIdleColdCompactPrepareWaitUs) {
        cancel_gpu_paint_idle_cold_history("compact_prepare_total_wait_expired"); return;
    }
    if (!state->pressure_checked) {
        owner->retained_report(state->pressure);
        const auto memory = surface_paint_query_host_memory();
        const bool system_pressure = memory.available_valid && memory.total_bytes &&
            memory.available_bytes < memory.total_bytes / 8u;
        state->raw_limit_bytes = gpu_paint_idle_cold_raw_limit(memory.total_bytes, system_pressure);
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
        if (const auto trigger = PageHoverTest::idle_cold_raw_trigger_for_test())
            state->raw_limit_bytes = std::min(state->raw_limit_bytes, trigger);
#endif
        state->raw_bytes = state->pressure.retained_unique_raw_page_block_estimate_bytes;
        if (state->raw_bytes < state->raw_limit_bytes) {
            m_gpu_paint_idle_cold_history.reset(); return;
        }
        state->target_revision = baseline.revision;
        state->target_identity = baseline.semantic_identity;
        state->target_receipt = baseline.receipt;
        state->target_archive = baseline.archive;
        state->pressure_checked = true;
        // Keep only timing; the resumed request captures the current cold Page.
        // A storage-only migration does not restart the adaptive quiet period.
        state->optional_preparation_not_before_us = now;
        cancel_gpu_paint_page_preparation("cold_history_migration",
            &state->optional_preparation_not_before_us);
    }
    const auto exact_compact = [&]() {
        return m_gpu_paint_renderer &&
            m_gpu_paint_renderer->has_exact_ready_compact_display(*render, baseline);
    };
    if (!exact_compact()) {
        if (state->preparation) {
            cancel_gpu_paint_idle_cold_history("display_changed"); return;
        }
        if (baseline.archive->roots.empty()) {
            cancel_gpu_paint_idle_cold_history("empty_target_compact_not_applicable"); return;
        }
        owner->retained_report(state->pressure);
        if (state->pressure.projection_status == GpuPaintCanonicalStoreProjectionStatus::Pending) {
            retry(); return;
        }
        if (!m_gpu_paint_renderer || state->mesh_index < 0 ||
            size_t(state->mesh_index) >= m_triangle_selectors.size() ||
            !m_triangle_selectors[size_t(state->mesh_index)] ||
            !m_parent.make_current_for_postinit()) {
            cancel_gpu_paint_idle_cold_history("compact_prepare_unavailable"); return;
        }
        const auto& selector = m_triangle_selectors[size_t(state->mesh_index)];
        if (selector->get_wireframe_needed() && wxGetApp().plater()->is_wireframe_enabled() &&
            wxGetApp().plater()->is_show_wireframe()) {
            cancel_gpu_paint_idle_cold_history("compact_prepare_wireframe"); return;
        }
        const bool started = state->compact_prepare_started_us == 0u;
        if (started) state->compact_prepare_started_us = state->compact_last_progress_us = now;
        const auto status = m_gpu_paint_renderer->prepare_committed_scene_compact_display(
            *render, selector->gpu_paint_palette(), true);
        const auto projection = render->root_display_projection;
        const bool worker_ready = projection && projection->ready.load(std::memory_order_acquire);
        const bool progressed = projection != state->compact_projection.lock() ||
            worker_ready != state->compact_worker_ready ||
            render->root_display_uploaded_bytes != state->label_progress_bytes ||
            render->compact_mixed_uploaded_bytes != state->mixed_progress_bytes ||
            render->compact_mixed_roots_uploaded_bytes != state->root_progress_bytes;
        state->compact_projection = projection;
        state->compact_worker_ready = worker_ready;
        state->label_progress_bytes = render->root_display_uploaded_bytes;
        state->mixed_progress_bytes = render->compact_mixed_uploaded_bytes;
        state->root_progress_bytes = render->compact_mixed_roots_uploaded_bytes;
        if (progressed) state->compact_last_progress_us = now;
        if (started || status != GpuPaintSceneCompactStatus::Pending) PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_idle_cold_compact_prepare result="
                << (status == GpuPaintSceneCompactStatus::Pending ? "pending" :
                    status == GpuPaintSceneCompactStatus::Ready ? "ready" : "unsupported")
                << " mesh_idx=" << state->mesh_index << " commit_revision=" << baseline.revision.commit_revision
                << " unique_raw_page_bytes=" << state->raw_bytes
                << " retry_ms=" << kGpuPaintColdPrerequisiteRetryMs
                << " total_wait_limit_us=" << kGpuPaintIdleColdCompactPrepareWaitUs
                << " no_progress_limit_us=" << kGpuPaintIdleColdPrerequisiteWaitUs
                << " uploaded_label_bytes=" << state->label_progress_bytes
                << " uploaded_mixed_bytes=" << state->mixed_progress_bytes
                << " raw_frame_requested=0 compact_budget_relaxed=0 store_materialized=0";
        });
        if (status == GpuPaintSceneCompactStatus::Unsupported) {
            cancel_gpu_paint_idle_cold_history("compact_prepare_unsupported"); return;
        }
        if (!exact_compact()) { retry(); return; }
    }
    if (state->compact_prepare_started_us) render->compact_commit_preparation = false;
    if (!render->last_render_used_gpu || render->last_render_provisional ||
            render->last_page_recovery_pending) {
        if (state->preparation) cancel_gpu_paint_idle_cold_history("display_changed");
        else {
            // The exact derivative is ready, so this request cannot launch a
            // model-sized raw Page sweep. The next real draw qualifies itself.
            m_parent.set_as_dirty();
            m_parent.request_extra_frame();
            retry();
        }
        return;
    }
    if (!state->preparation) {
        owner->retained_report(state->pressure);
        const auto& pressure = state->pressure;
        const auto memory = surface_paint_query_host_memory();
        if (pressure.projection_status == GpuPaintCanonicalStoreProjectionStatus::Pending) {
            retry(); return;
        }
        gpu_paint_refresh_host_memory_budget("idle_cold_history_launch", baseline.revision.stroke_id);
        const auto ledger = surface_paint_host_memory().stats();
        const uint64_t available = ledger.limit_bytes > ledger.used_bytes ?
            ledger.limit_bytes - ledger.used_bytes : 0u;
        const uint64_t reserve = std::max(uint64_t(256u) << 20u, memory.total_bytes / 32u);
        const uint64_t host_available = memory.available_valid && memory.available_bytes > reserve ?
            memory.available_bytes - reserve : 0u;
        if (available < kGpuPaintColdPrepareHostLimitBytes ||
            !memory.available_valid || host_available < kGpuPaintColdPrepareHostLimitBytes) {
            retry(); return;
        }
        cancel_gpu_paint_page_preparation("cold_history_migration");
        state->ledger_before_bytes = ledger.used_bytes;
        const std::weak_ptr<GpuPaintIdleColdHistoryState> weak = state;
        const std::weak_ptr<uint8_t> lifetime = m_gpu_paint_finalization_lifetime;
        auto* app = &wxGetApp();
        state->preparation = owner->prepare_cold_history(state->report,
            [app, this, weak, lifetime]() {
                if (lifetime.expired() || weak.expired()) return;
                app->CallAfter([this, weak, lifetime]() {
                    if (lifetime.expired()) return;
                    const auto active = weak.lock();
                    if (!active || active != m_gpu_paint_idle_cold_history ||
                        active->generation != m_gpu_paint_callback_generation)
                        return;
                    active->completed = true;
                    advance_gpu_paint_idle_cold_history();
                });
            });
        if (!state->preparation) {
            if (state->report.retryable) retry();
            else cancel_gpu_paint_idle_cold_history(state->report.reason);
            return;
        }
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_idle_cold_history result=started mesh_idx=" << state->mesh_index
                << " commit_revision=" << baseline.revision.commit_revision
                << " unique_raw_page_bytes=" << state->raw_bytes
                << " raw_pressure_limit_bytes=" << state->raw_limit_bytes
                << " total_page_estimate_bytes=" << pressure.retained_page_estimate_bytes
                << " cpu_projection_estimate_bytes=" << pressure.retained_cpu_projection_estimate_bytes
                << " prepare_host_limit_bytes=" << kGpuPaintColdPrepareHostLimitBytes
                << " current_and_history_counted=1 store_materialized=0 completion_notification=1";
        });
        return;
    }
    if (owner->poll_cold_history(state->preparation, state->report) !=
            GpuPaintCanonicalStoreColdHistoryStatus::Ready) {
        cancel_gpu_paint_idle_cold_history(state->report.reason); return;
    }
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
    if (PageHoverTest::hold_idle_cold_adoption_for_test()) { retry(); return; }
#endif
    if (!m_parent.make_current_for_postinit()) {
        cancel_gpu_paint_idle_cold_history("context_unavailable"); return;
    }
    GpuPaintCanonicalStorePublicationToken transaction;
    if (!owner->adopt_cold_history(state->preparation, transaction, state->report)) {
        cancel_gpu_paint_idle_cold_history(state->report.reason); return;
    }
    const auto cold = owner->current_page_baseline();
    if (!residency->rebind_cold_page_baseline(cold)) {
        GpuPaintCanonicalStoreShadowReport ignored;
        owner->abort_page_publication(transaction, ignored);
        cancel_gpu_paint_idle_cold_history("display_rebind_rejected"); return;
    }
    if (!owner->commit_page_publication(transaction)) {
        // This callback never yields between the no-throw residency swap and
        // commit, and owner mutations reject an armed publication. A foreign
        // reset still must not leave this disposable display qualified.
        GpuPaintCanonicalStoreShadowReport ignored;
        if (transaction.armed()) owner->abort_page_publication(transaction, ignored);
        residency->invalidate_renderer();
        cancel_gpu_paint_idle_cold_history("publication_commit_rejected");
        m_parent.set_as_dirty();
        m_parent.request_extra_frame();
        return;
    }
    if (m_gpu_paint_renderer) m_gpu_paint_renderer->rebind_cold_history_compact_display(*render);
    // The completed worker/handle and rollback token must relinquish their raw
    // graph as well; the ledger continues charging any independently held owner.
    const auto report = state->report;
    m_gpu_paint_cold_history_retiring = state->preparation->retirement_slot();
    state->preparation.reset();
    baseline = {};
    m_gpu_paint_idle_cold_history.reset();
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_idle_cold_history result=adopted mesh_idx=" << state->mesh_index
            << " commit_revision=" << cold.revision.commit_revision
            << " source_page_bytes=" << report.source_page_bytes
            << " cold_page_bytes=" << report.cold_page_bytes
            << " disk_payload_bytes=" << report.disk_payload_bytes
            << " page_estimate_reduction_bytes=" << report.page_estimate_reduction_bytes
            << " ledger_before_bytes=" << state->ledger_before_bytes
            << " ledger_after_owner_rebind_bytes=" << surface_paint_host_memory().stats().used_bytes
            << " elapsed_us=" << now - state->scheduled_us
            << " logical_revision_unchanged=1 history_cursor_unchanged=1 history_entries_unchanged=1"
            << " complete_frame_proof_relabelled=0 polls=1 frozen_graph_retirement=worker"
            << " retired_charges_may_still_be_live=1";
    });
    gpu_paint_log_memory_snapshot(render, gpu_paint_stroke_mesh(state->mesh_index), "idle_cold_history_adopted");
    schedule_gpu_paint_page_preparation(state->mesh_index, state->optional_preparation_not_before_us);
    m_parent.set_as_dirty();
    m_parent.request_extra_frame();
}

bool GLGizmoPainterBase::prepare_gpu_paint_history_identity(
    std::vector<uint64_t>& out_volume_ids,
    std::vector<uint64_t>& out_mesh_signatures) const noexcept
{
    try {
        const ModelObject* object =
            m_c != nullptr && m_c->selection_info() != nullptr ?
                m_c->selection_info()->model_object() : nullptr;
        if (object == nullptr)
            return false;
        const std::vector<const ModelVolume*> volumes =
            history_model_part_volumes(object);
        if (volumes.empty() || volumes.size() != m_triangle_selectors.size() ||
            volumes.size() != m_gpu_paint_stroke_resources.size())
            return false;
        std::vector<uint64_t> volume_ids;
        std::vector<uint64_t> mesh_signatures;
        volume_ids.reserve(volumes.size());
        mesh_signatures.reserve(volumes.size());
        for (size_t mesh_index = 0u; mesh_index < volumes.size(); ++mesh_index) {
            const ModelVolume* volume = volumes[mesh_index];
            const GpuPaintStrokeMeshResources& stroke =
                m_gpu_paint_stroke_resources[mesh_index];
            const bool cached_mesh_identity_ready =
                stroke.authority_mesh_hash_valid &&
                stroke.authority_mesh_hash != 0u &&
                stroke.authority_mesh_identity != nullptr &&
                stroke.authority_mesh_identity.get() ==
                    volume->mesh_ptr().get() &&
                stroke.authority_mesh_hash_volume_id == volume->id().id &&
                stroke.authority_mesh_hash_mesh_revision ==
                    stroke.mesh_revision;
            const uint64_t mesh_signature = cached_mesh_identity_ready ?
                stroke.authority_mesh_hash :
                history_mesh_signature(volume->mesh());
            if (mesh_signature == 0u)
                return false;
            volume_ids.emplace_back(volume->id().id);
            mesh_signatures.emplace_back(mesh_signature);
        }
        out_volume_ids.swap(volume_ids);
        out_mesh_signatures.swap(mesh_signatures);
        return true;
    } catch (const std::bad_alloc&) {
        return false;
    }
}

void GLGizmoPainterBase::publish_gpu_paint_history_identity(
    std::vector<uint64_t>&& volume_ids,
    std::vector<uint64_t>&& mesh_signatures) noexcept
{
    static_assert(std::is_nothrow_swappable_v<std::vector<uint64_t>>,
                  "history identity publication must not allocate");
    const ModelObject* object = m_c != nullptr && m_c->selection_info() != nullptr ?
        m_c->selection_info()->model_object() : nullptr;
    const uint64_t project_id = object != nullptr && object->get_model() != nullptr ?
        object->get_model()->id().id : 0u;
    const uint64_t object_id = object != nullptr ? object->id().id : 0u;
    if (project_id != m_gpu_paint_history_project_identity ||
        object_id != m_gpu_paint_history_object_id ||
        volume_ids != m_gpu_paint_history_volume_ids ||
        mesh_signatures != m_gpu_paint_history_mesh_signatures)
        m_gpu_paint_history_transition_predecessors.clear();
    m_gpu_paint_history_project_identity = project_id;
    m_gpu_paint_history_object_id = object_id;
    m_gpu_paint_history_volume_ids.swap(volume_ids);
    m_gpu_paint_history_mesh_signatures.swap(mesh_signatures);
}

void GLGizmoPainterBase::restore_gpu_paint_legacy_conversion_history_directions()
{
    auto* plater = wxGetApp().plater();
    const auto* object = m_c && m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
    if (!plater || !object || !object->get_model() || !m_gpu_paint_resources) return;
    try {
        const auto volumes = history_model_part_volumes(object);
        for (size_t index = 0u; index < volumes.size() && index < m_gpu_paint_stroke_resources.size(); ++index) {
            const auto* volume = volumes[index];
            const auto& stroke = m_gpu_paint_stroke_resources[index];
            const auto* render = m_gpu_paint_resources->mesh(int(index));
            const auto page = render && render->paged_store_residency ? render->paged_store_residency->canonical_store_owner() : nullptr;
            if (!page || !stroke.authority_mesh_hash_valid || stroke.authority_mesh_identity != volume->mesh_ptr()) continue;
            GpuPaintAuthorityModelVolumeKey key;
            key.annotation_target = gpu_paint_annotation_target(); key.project_identity = object->get_model()->id().id;
            key.object_id = object->id().id; key.volume_id = volume->id().id; key.mesh_hash = stroke.authority_mesh_hash;
            std::map<size_t, uint64_t> transitions;
            std::map<size_t, std::pair<size_t, uint64_t>> predecessors;
            if (!gpu_paint_authority_project_registry(key.annotation_target).legacy_conversion_directions(
                    key, page, plater->get_active_snapshot_time(), transitions, predecessors)) continue;
            GpuPaintApplicationHistoryProofs proofs;
            for (const auto& item : predecessors)
                proofs.emplace(item.first, GpuPaintApplicationHistoryProof{item.second.first, item.second.second});
            m_gpu_paint_history_paint_snapshot_volumes.swap(transitions);
            m_gpu_paint_history_transition_predecessors.swap(proofs);
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_legacy_conversion_history result=directions_restored"
                    << " volume_id=" << key.volume_id << " snapshot_time=" << plater->get_active_snapshot_time()
                    << " transitions=" << m_gpu_paint_history_paint_snapshot_volumes.size()
                    << " proofs=" << m_gpu_paint_history_transition_predecessors.size()
                    << " history_size=" << page->history_size() << " history_cursor=" << page->history_cursor();
            });
            return;
        }
    } catch (const std::bad_alloc&) {
        // Existing directions remain intact; no fabricated adjacent edge.
    }
}

bool GLGizmoPainterBase::gpu_paint_history_retention_context(
    std::vector<GpuPaintApplicationHistoryPosition>& positions,
    bool& page_native) const
{
    page_native = false;
    if (m_state != On || m_gpu_paint_resources == nullptr) return true;
    for (size_t index = 0u; index < m_gpu_paint_resources->mesh_count(); ++index) {
        const auto* render = m_gpu_paint_resources->mesh(static_cast<int>(index));
        const auto owner = render != nullptr && render->paged_store_residency != nullptr ?
            render->paged_store_residency->canonical_store_owner() : nullptr;
        const auto retained_value = owner != nullptr ? owner->current() : nullptr;
        if (retained_value != nullptr && retained_value->page_backed() &&
            (owner->page_authority_active() || owner->history_size() != 0u)) page_native = true;
    }
    if (!page_native) return true;
    auto* plater = wxGetApp().plater();
    if (plater == nullptr || m_gpu_paint_history_project_identity == 0u ||
        m_gpu_paint_history_object_id == 0u ||
        plater->model().id().id != m_gpu_paint_history_project_identity)
        return false;
    // Selection has not yet been restored when application Undo runs its GC.
    // Resolve the cached object in the loaded Model without using old pointers.
    const ModelObject* object = nullptr;
    for (const auto* candidate : plater->model().objects)
        if (candidate != nullptr && candidate->id().id == m_gpu_paint_history_object_id) {
            if (object != nullptr) return false;
            object = candidate;
        }
    if (object == nullptr || object->id() != m_old_mo_id) return false;
    const auto volumes = history_model_part_volumes(object);
    if (volumes.empty() || volumes.size() != m_gpu_paint_history_volume_ids.size() ||
        volumes.size() != m_gpu_paint_history_mesh_signatures.size() ||
        volumes.size() != m_triangle_selectors.size() ||
        volumes.size() != m_gpu_paint_stroke_resources.size() ||
        volumes.size() != m_gpu_paint_resources->mesh_count())
        return false;
    positions.reserve(volumes.size());
    for (size_t index = 0u; index < volumes.size(); ++index) {
        const auto* volume = volumes[index];
        const auto& stroke = m_gpu_paint_stroke_resources[index];
        const auto* render = m_gpu_paint_resources->mesh(static_cast<int>(index));
        if (volume == nullptr || render == nullptr || m_triangle_selectors[index] == nullptr ||
            volume->id().id != m_gpu_paint_history_volume_ids[index] ||
            !stroke.authority_mesh_hash_valid || stroke.authority_mesh_hash == 0u ||
            stroke.authority_mesh_identity == nullptr ||
            stroke.authority_mesh_identity.get() != volume->mesh_ptr().get() ||
            stroke.authority_mesh_hash_volume_id != volume->id().id ||
            stroke.authority_mesh_hash_mesh_revision != stroke.mesh_revision ||
            stroke.authority_mesh_hash != m_gpu_paint_history_mesh_signatures[index] ||
            !stroke.initialized || !render->initialized || stroke.render_mesh_resources != render ||
            stroke.source_facet_count != render->source_facet_count ||
            stroke.source_facet_count != volume->mesh().facets_count())
            return false;
        GpuPaintApplicationHistoryPosition position;
        position.volume_id = volume->id().id;
        const auto owner = render->paged_store_residency != nullptr ?
            render->paged_store_residency->canonical_store_owner() : nullptr;
        if (owner != nullptr && owner->initialized()) {
            if (owner->page_authority_circuit_broken()) return false;
            const auto current = owner->current();
            if (current == nullptr || !current->page_backed() ||
                current->logical_revision().mesh_revision != stroke.mesh_revision ||
                current->logical_revision().domain_revision != stroke.domain_revision ||
                current->root_count() != stroke.source_facet_count)
                return false;
            position.cursor = owner->history_cursor();
            position.size = owner->history_size();
            position.horizon = owner->history_horizon();
            if (position.cursor > position.size) return false;
        }
        positions.push_back(position);
    }
    return true;
}

bool GpuPaintHistoryCheckpoint::add_part(uint64_t volume, const std::shared_ptr<const TriangleMesh>& mesh,
                                        const std::shared_ptr<const GpuPaintCanonicalStoreValue>& value)
{
    if (!value || !value->valid()) return false;
    const auto page = value->page_baseline();
    if (!page.valid()) return false;
    if (!page.page_authority) return true; // The imported origin already lives in Model.
    if (!mesh || mesh->facets_count() != value->root_count() ||
        !page.receipt || !page.receipt->authority_eligible()) return false;
    parts.push_back({volume, mesh, value});
    return true;
}

// Charge the newest reference for shared blocks. Updating just the latest
// pair bounds per-stroke work independently of the length of the session.
static void account_paint_history(const UndoRedo::Snapshot* first, const UndoRedo::Snapshot* end)
{
    std::vector<std::shared_ptr<const GpuPaintCanonicalStoreValue>> values;
    std::vector<UndoRedo::PaintHistorySlot*> slots;
    for (auto it = end; it != first; ) {
        if (!(--it)->snapshot_data.paint_history) continue;
        auto& slot = *it->snapshot_data.paint_history;
        if (!slot.checkpoint) continue;
        for (const auto& part : slot.checkpoint->parts) {
            values.push_back(part.value);
            slots.push_back(&slot);
        }
    }
    const auto costs = gpu_paint_checkpoint_costs(values);
    for (auto it = first; it != end; ++it)
        if (const auto& slot = it->snapshot_data.paint_history)
            slot->retained_bytes = slot->checkpoint ? sizeof(GpuPaintHistoryCheckpoint) : 0;
    for (size_t i = 0; i < slots.size(); ++i)
        slots[i]->retained_bytes += costs[i] + sizeof(GpuPaintHistoryCheckpoint::Part);
}

void reaccount_gpu_paint_history(const std::vector<UndoRedo::Snapshot>& snapshots)
{
    if (snapshots.empty()) return;
    try {
        account_paint_history(snapshots.data(), snapshots.data() + snapshots.size());
    } catch (const std::bad_alloc&) {
        // Preserve the existing estimates if temporary accounting storage is unavailable.
    }
}

std::vector<size_t> GLGizmoPainterBase::gpu_paint_history_retention_targets(
    const std::vector<UndoRedo::Snapshot>& snapshots, size_t active) const
{
    try {
        std::vector<GpuPaintApplicationHistoryPosition> positions;
        bool page_native = false;
        // Mark a new boundary before any fallible validation. Missing Page
        // evidence must not turn an unpublished edit into a Model-only undo.
        const auto bind_checkpoint = [&](const UndoRedo::Snapshot* entry,
                                         std::shared_ptr<GpuPaintHistoryCheckpoint> checkpoint) {
            const auto& slot = entry->snapshot_data.paint_history;
            checkpoint->time = entry->timestamp;
            slot->requires_page = !checkpoint->parts.empty();
            slot->checkpoint = std::move(checkpoint);
            auto first = entry;
            if (entry != snapshots.data() && (entry - 1)->snapshot_data.paint_history &&
                !(entry - 1)->snapshot_data.paint_history->sealed) --first;
            account_paint_history(first, entry + 1);
        };
        const UndoRedo::Snapshot* edit = nullptr;
        if (snapshots.size() >= 2 && snapshots.back().timestamp == active &&
            snapshots.back().model_id == 0 && m_state == On && m_gpu_paint_resources) {
            const auto* candidate = &snapshots[snapshots.size() - 2];
            const auto& slot = candidate->snapshot_data.paint_history;
            const bool continuation = candidate != snapshots.data() &&
                candidate->snapshot_data.snapshot_type == UndoRedo::SnapshotType::GizmoAction &&
                (candidate - 1)->snapshot_data.snapshot_type == UndoRedo::SnapshotType::GizmoAction &&
                !((candidate - 1)->snapshot_data.flags & UndoRedo::SnapshotData::CLOSED_PAINT);
            if (slot && !slot->sealed && !slot->checkpoint && !continuation && candidate->timestamp + 1 == active) {
                slot->requires_page = true;
                // ClearAll still owns an open publication. Bind its prepared predecessor
                // before retention checks, using the new timestamp even on a redo branch.
                const auto* stroke = m_gpu_paint_queue.pending.empty() ? nullptr : m_gpu_paint_queue.pending.front().get();
                if (candidate->snapshot_data.snapshot_type == UndoRedo::SnapshotType::GizmoAction &&
                    stroke && stroke->clear_all_checkpoint && stroke->clear_all_checkpoint->project == candidate->model_id)
                    bind_checkpoint(candidate, stroke->clear_all_checkpoint);
                else
                    edit = candidate;
            }
        }
        if (!gpu_paint_history_retention_context(positions, page_native)) return {};
        if (!page_native) {
            if (edit) edit->snapshot_data.paint_history->requires_page = false;
            return {};
        }
        uint64_t fresh_volume = 0u;
        if ((!m_gpu_paint_history_snapshot_time_valid || active > m_gpu_paint_history_snapshot_time) &&
            m_gpu_paint_finalization_state == GpuPaintFinalizationState::ModelUpdateDispatchQueued &&
            m_gpu_paint_finalization_commit_result && m_gpu_paint_finalization_page_authority_published &&
            !m_gpu_paint_finalization_page_no_change && m_gpu_paint_finalization_complete_frame_ack &&
            m_gpu_paint_finalization_mesh_idx >= 0 &&
            size_t(m_gpu_paint_finalization_mesh_idx) < positions.size()) {
            const auto* render = m_gpu_paint_resources->mesh(m_gpu_paint_finalization_mesh_idx);
            const auto owner = render != nullptr && render->paged_store_residency != nullptr ?
                render->paged_store_residency->canonical_store_owner() : nullptr;
            const auto current = owner != nullptr ? owner->current() : nullptr;
            if (current != nullptr &&
                current->logical_revision() == m_gpu_paint_finalization_display_revision &&
                current->page_semantic_identity() == m_gpu_paint_finalization_display_identity)
                fresh_volume = positions[size_t(m_gpu_paint_finalization_mesh_idx)].volume_id;
        }
        // ClearAll captures its snapshot inside an already published private
        // transaction, before installing the new cursor map on the GUI owner.
        if (fresh_volume == 0u && !m_gpu_paint_queue.pending.empty() &&
            m_gpu_paint_history_paint_snapshot_volumes.find(active) ==
                m_gpu_paint_history_paint_snapshot_volumes.end() &&
            (!m_gpu_paint_history_snapshot_time_valid || active > m_gpu_paint_history_snapshot_time)) {
            const auto& stroke = *m_gpu_paint_queue.pending.front();
            if (stroke.operation == GpuPaintOperationKind::ClearAll && stroke.clear_all_receipt &&
                stroke.mesh_idx >= 0 && size_t(stroke.mesh_idx) < positions.size() &&
                positions[size_t(stroke.mesh_idx)].volume_id == stroke.volume_id) {
                const auto* render = m_gpu_paint_resources->mesh(stroke.mesh_idx);
                const auto owner = render != nullptr && render->paged_store_residency != nullptr ?
                    render->paged_store_residency->canonical_store_owner() : nullptr;
                const auto current = owner != nullptr ? owner->current() : nullptr;
                if (current != nullptr && current->page_receipt_owner() == stroke.clear_all_receipt)
                    fresh_volume = stroke.volume_id;
            }
        }
        std::vector<uint64_t> companions;
        if (!m_gpu_paint_queue.pending.empty()) {
            const auto& group = m_gpu_paint_queue.pending.front()->multipart;
            if (group && group->taking_snapshot && !group->changed.empty()) {
                fresh_volume = group->changed.front();
                companions.assign(group->changed.begin() + 1, group->changed.end());
                // TakeSnapshot runs before the private Page owners switch.
                // Account for the entire incoming edge during snapshot GC.
                for (auto& position : positions) {
                    if (std::find(group->changed.begin(), group->changed.end(), position.volume_id) == group->changed.end())
                        continue;
                    position.horizon = kSurfacePaintDefaultHistoryHorizon;
                    position.cursor = std::min(position.cursor + 1u, position.horizon);
                    position.size = position.cursor;
                }
            }
        }
        // Capture only run heads and separators. Interior strokes remain
        // entirely in the ordinary Page history.
        if (edit && edit->model_id == m_gpu_paint_history_project_identity && m_gpu_paint_history_object_id) {
            const auto capture = [&]() {
                const bool painting = edit->snapshot_data.snapshot_type == UndoRedo::SnapshotType::GizmoAction;
                if (painting && !fresh_volume) return;
                auto checkpoint = std::make_shared<GpuPaintHistoryCheckpoint>();
                checkpoint->target = gpu_paint_annotation_target();
                checkpoint->project = edit->model_id;
                checkpoint->object = m_gpu_paint_history_object_id;
                // A regular stroke has already published. A multipart
                // transaction still holds all its changes privately.
                const bool before_switch = !m_gpu_paint_queue.pending.empty() &&
                    m_gpu_paint_queue.pending.front()->multipart &&
                    m_gpu_paint_queue.pending.front()->multipart->taking_snapshot;
                for (size_t index = 0; index < positions.size(); ++index) {
                    const auto& position = positions[index];
                    const bool rewind = painting && !before_switch && position.volume_id == fresh_volume;
                    const auto* render = m_gpu_paint_resources->mesh(static_cast<int>(index));
                    const auto owner = render->paged_store_residency ?
                        render->paged_store_residency->canonical_store_owner() : nullptr;
                    if (!owner || !owner->initialized()) {
                        if (rewind) return;
                        continue;
                    }
                    auto value = owner->current();
                    if (rewind) {
                        GpuPaintCanonicalPageHistorySnapshot history;
                        if (owner->capture_page_history_snapshot(value, history) !=
                            GpuPaintCanonicalStoreShadowStatus::HistoryPrepared || !history.cursor()) return;
                        value = history.values()[history.cursor() - 1];
                    }
                    if (!checkpoint->add_part(position.volume_id,
                            m_gpu_paint_stroke_resources[index].authority_mesh_identity, value)) return;
                }
                bind_checkpoint(edit, std::move(checkpoint));
            };
            capture();
        }
        const bool undo = active < m_gpu_paint_history_snapshot_time;
        const auto transition = m_gpu_paint_history_paint_snapshot_volumes.find(
            undo ? m_gpu_paint_history_snapshot_time : active);
        const bool already_switched = transition != m_gpu_paint_history_paint_snapshot_volumes.end() &&
            m_gpu_paint_history_reconcile_progress.transition_valid &&
            m_gpu_paint_history_reconcile_progress.valid &&
            !m_gpu_paint_history_reconcile_progress.cpu_snapshot_route &&
            m_gpu_paint_history_reconcile_progress.source_snapshot_time ==
                m_gpu_paint_history_snapshot_time &&
            m_gpu_paint_history_reconcile_progress.observed_snapshot_time == active &&
            m_gpu_paint_history_reconcile_progress.direction == (undo ? -1 : 1) &&
            m_gpu_paint_history_reconcile_progress.volume_id == transition->second &&
            m_gpu_paint_history_reconcile_progress.project_identity == m_gpu_paint_history_project_identity &&
            m_gpu_paint_history_reconcile_progress.object_id == m_gpu_paint_history_object_id;
        auto plan = gpu_paint_plan_application_history_retention(snapshots, active,
            m_gpu_paint_history_snapshot_time, m_gpu_paint_history_snapshot_time_valid,
            m_gpu_paint_history_paint_snapshot_volumes, std::move(positions),
            m_gpu_paint_history_transition_predecessors, fresh_volume, already_switched, companions);
        if (!plan.aligned) return {};
        m_gpu_paint_history_transition_predecessors.swap(plan.proofs);
        std::map<size_t, uint64_t> conversion_transitions = m_gpu_paint_history_paint_snapshot_volumes;
        std::map<size_t, std::pair<size_t, uint64_t>> conversion_predecessors;
        for (const auto& item : m_gpu_paint_history_transition_predecessors) {
            conversion_predecessors.emplace(item.first, std::make_pair(item.second.predecessor, item.second.volume_id));
            conversion_transitions.insert_or_assign(item.first, item.second.volume_id);
        }
        gpu_paint_authority_project_registry(gpu_paint_annotation_target()).remember_legacy_conversion_directions(
            m_gpu_paint_history_project_identity, m_gpu_paint_history_object_id,
            conversion_transitions, conversion_predecessors);
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_application_history_retention result=proven"
                << " active_snapshot_time=" << active << " preferred_targets=" << plan.targets.size()
                << " transition_proofs=" << m_gpu_paint_history_transition_predecessors.size()
                << " soft_target_limit=" << kGpuPaintApplicationHistoryPreferredLimit
                << " fresh_publication=" << (fresh_volume != 0u)
                << " cold_reads=0 geometry_hash_scans=0 gl_calls=0 retained_report_calls=0";
        });
        return std::move(plan.targets);
    } catch (const std::bad_alloc&) {
        return {};
    }
}

void GLGizmoPainterBase::record_gpu_paint_project_action(size_t before)
{
    auto* plater = wxGetApp().plater();
    if (!gpu_paint_acceleration_enabled()) return;
    const auto& stack = plater->undo_redo_stack_main();
    const auto& snapshots = stack.snapshots();
    const auto after = stack.active_snapshot_time();
    if (after <= before || snapshots.size() < 2) return;
    if (!m_gpu_paint_queue.undone.empty()) {
        cancel_gpu_paint_idle_cold_history("project_option");
        m_gpu_paint_queue.undone.clear();
        ++m_gpu_paint_queue.revision;
    }
    const auto& edit = snapshots[snapshots.size() - 2];
    const auto& slot = edit.snapshot_data.paint_history;
    if (!slot || slot->sealed || edit.snapshot_data.snapshot_type != UndoRedo::SnapshotType::Action ||
        edit.timestamp + 1 != after || !gpu_paint_input_activity().can_begin()) return;
    // A setting can precede the first stroke. No Page cursor exists yet,
    // but that option must still be undoable after undoing the first stroke.
    if (!slot->requires_page && !slot->checkpoint) {
        const auto* object = m_c && m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
        if (!object || object->id() != m_old_mo_id || object->get_model() != &plater->model() ||
            edit.model_id != plater->model().id().id) return;
        auto option = std::make_shared<GpuPaintHistoryCheckpoint>();
        option->target = gpu_paint_annotation_target();
        option->time = edit.timestamp;
        option->option_successor = after;
        option->project = edit.model_id;
        option->object = object->id().id;
        slot->checkpoint = std::move(option);
        slot->retained_bytes = sizeof(GpuPaintHistoryCheckpoint);
        if (!m_gpu_paint_history_snapshot_time_valid) return;
    }
    if (!m_gpu_paint_history_snapshot_time_valid || before != m_gpu_paint_history_snapshot_time ||
        !m_gpu_paint_history_object_id || edit.model_id != m_gpu_paint_history_project_identity) return;

    // Branching after Undo timestamps the incoming paint edge anew.
    auto& transitions = m_gpu_paint_history_paint_snapshot_volumes;
    auto& proofs = m_gpu_paint_history_transition_predecessors;
    transitions.erase(transitions.upper_bound(before), transitions.end());
    proofs.erase(proofs.upper_bound(before), proofs.end());
    if (edit.timestamp != before) {
        if (auto incoming = transitions.extract(before); !incoming.empty()) {
            incoming.key() = edit.timestamp;
            transitions.insert(std::move(incoming));
        }
        if (auto proof = proofs.extract(before); !proof.empty()) {
            proof.key() = edit.timestamp;
            proofs.insert(std::move(proof));
        }
    }
    if (!slot->checkpoint) return;
    auto option = std::make_shared<GpuPaintHistoryCheckpoint>(*slot->checkpoint);
    option->time = edit.timestamp;
    option->option_successor = after;
    option->object = m_gpu_paint_history_object_id;
    option->project = m_gpu_paint_history_project_identity;
    slot->checkpoint = std::move(option);
    m_gpu_paint_history_snapshot_time = after;
}

// Run only after the application stack has discarded interior pen states.
// A re-opened tool can undo to an old boundary without retaining a live
// Page owner. Never infer the channel from the currently active tool.
void seal_gpu_paint_history(const std::vector<UndoRedo::Snapshot>& snapshots, size_t first,
                            const std::vector<size_t>& conversion_boundaries)
{
    if (snapshots.size() < 3 || first >= snapshots.size() - 2) return;
    const size_t end = snapshots.size() - 2;
    size_t retained = 0;
    for (size_t index = first; index < end; ++index) {
        const auto& entry = snapshots[index];
        const auto& slot = entry.snapshot_data.paint_history;
        if (!slot || slot->sealed) continue;
        // Conversion endpoints have their own exact source and restore path.
        if (!slot->requires_page || std::find(conversion_boundaries.begin(),
                conversion_boundaries.end(), entry.timestamp) != conversion_boundaries.end()) {
            slot->checkpoint.reset();
            slot->retained_bytes = 0;
            continue;
        }
        slot->sealed = true;
        if (slot->checkpoint) ++retained;
        else PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_segment_history result=checkpoint_unavailable time=" << entry.timestamp;
        });
    }
    if (!retained) return;
    try {
        account_paint_history(snapshots.data() + first, snapshots.data() + end);
    } catch (const std::bad_alloc&) {
        // Keep the per-boundary accounting computed during painting.
    }
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_segment_history result=sealed retained=" << retained
            << " actions=" << (end - first);
    });
}

namespace {
ModelVolume* paint_history_part(const Model& model, const GpuPaintHistoryCheckpoint& checkpoint,
                                  const GpuPaintHistoryCheckpoint::Part& part)
{
    if (model.id().id != checkpoint.project) return nullptr;
    for (auto* object : model.objects)
        if (object && object->id().id == checkpoint.object)
            for (auto* volume : object->volumes)
                if (volume && volume->id().id == part.volume && volume->is_model_part() &&
                    volume->mesh_ptr() == part.mesh.lock() && volume->mesh().facets_count() == part.value->root_count())
                    return volume;
    return nullptr;
}
} // namespace

bool GpuPaintHistoryRestore::prepare(const Model& model, const UndoRedo::Snapshot& source,
                                     const UndoRedo::Snapshot& target) try
{
    const auto resolve = [&](const UndoRedo::Snapshot& snapshot, auto& output) {
        const auto& slot = snapshot.snapshot_data.paint_history;
        if (!slot || !slot->sealed) return true;
        output = slot->checkpoint;
        return output && output->project == model.id().id && output->time == snapshot.timestamp;
    };
    if (!resolve(source, m_source) || !resolve(target, m_target)) return false;
    if (m_source) for (const auto& part : m_source->parts) {
        const auto* volume = paint_history_part(model, *m_source, part);
        if (!volume) return false;
        m_rollback.emplace_back(volume->surface_paint_annotation(m_source->target).copy_for_rollback());
    }
    if (!m_target) return true;
    for (const auto& part : m_target->parts) {
        const auto receipt = part.value->page_baseline().receipt;
        std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> encoded;
        SurfacePaintSparseStructuralIdentity identity;
        GpuPaintPageCompatibilityArtifactReport report;
        GpuPaintPageCompatibilityArtifactOptions options;
        options.retain_artifacts = false;
        if (!receipt || !receipt->authority_eligible() ||
            !receipt->materialize_compatibility_data(gpu_paint_hierarchy_compatibility_consumer_budget(),
                encoded, identity, report, nullptr, nullptr, options) ||
            !encoded || !encoded->valid() || encoded->facet_count() != receipt->root_count() ||
            !encoded->annotation_token() ||
            (receipt->compatibility_identity_available() && receipt->identity() != identity)) return false;
        auto& result = m_encoded.emplace_back();
        result.token = encoded->annotation_token();
        result.lease = encoded->allocation_lease();
        encoded->take_data(result.data);
        uint64_t token = 0;
        if (!gpu_paint_authority_annotation_token(result.data, token) || token != result.token) return false;
    }
    return true;
} catch (const std::bad_alloc&) { return false; }

bool GpuPaintHistoryRestore::apply(Model& model, size_t time)
{
    if (!m_target) return true;
    if (m_target->time != time) return false;
    for (const auto& part : m_target->parts)
        if (!paint_history_part(model, *m_target, part)) return false;
    for (size_t i = 0; i < m_encoded.size(); ++i) {
        auto* volume = paint_history_part(model, *m_target, m_target->parts[i]);
        auto& result = m_encoded[i];
        volume->surface_paint_annotation(m_target->target).set_serialized_prevalidated(std::move(result.data), true, std::move(result.lease));
    }
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_segment_history result=applied channel=" << int(m_target->target) << " target=" << time << " parts=" << m_encoded.size();
    });
    return true;
}

bool GpuPaintHistoryRestore::rollback(Model& model)
{
    for (size_t i = 0; i < m_rollback.size(); ++i) {
        auto* volume = paint_history_part(model, *m_source, m_source->parts[i]);
        if (!volume) return false;
        volume->surface_paint_annotation(m_source->target).assign(std::move(*m_rollback[i]));
    }
    return true;
}

bool GLGizmoPainterBase::gpu_paint_suspend_redo(size_t source, GpuPaintSuspendedHistory& out) const try
{
    if (!m_gpu_paint_history_snapshot_time_valid || m_gpu_paint_history_snapshot_time != source ||
        m_gpu_paint_history_paint_snapshot_volumes.upper_bound(source) ==
            m_gpu_paint_history_paint_snapshot_volumes.end()) return true;
    const auto* object = m_c && m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
    if (!object || !object->get_model() || !m_gpu_paint_resources || m_gpu_paint_stroke_session.active ||
        m_gpu_paint_history_object_id != object->id().id ||
        m_gpu_paint_history_project_identity != object->get_model()->id().id) return false;
    const auto volumes = history_model_part_volumes(object);
    const auto target = gpu_paint_annotation_target();
    for (size_t i = 0; i < volumes.size(); ++i) {
        const auto* render = m_gpu_paint_resources->mesh(static_cast<int>(i));
        const auto page = render && render->paged_store_residency ?
            render->paged_store_residency->canonical_store_owner() : nullptr;
        if (!page || page->history_size() == page->history_cursor()) continue;
        if (i >= m_gpu_paint_stroke_resources.size()) return false;
        const auto* volume = volumes[i];
        const auto& stroke = m_gpu_paint_stroke_resources[i];
        GpuPaintAuthorityModelVolumeKey key;
        key.project_identity = m_gpu_paint_history_project_identity;
        key.object_id = object->id().id;
        key.volume_id = volume->id().id;
        key.mesh_hash = stroke.authority_mesh_hash;
        key.annotation_target = target;
        uint64_t token = 0;
        if (!stroke.authority_mesh_hash_valid || stroke.authority_mesh_identity != volume->mesh_ptr() ||
            stroke.authority_mesh_hash_volume_id != key.volume_id ||
            !gpu_paint_authority_annotation_token(volume->surface_paint_annotation(target).get_data(), token))
            return false;
        if (!out.registry)
            out.registry = std::make_unique<GpuPaintAuthorityProjectRegistry>(gpu_paint_authority_project_registry(target));
        // A reopened painter may be based on an already published native
        // Page at a nonzero cursor. Only an imported Store needs promotion.
        const auto baseline = page->current_page_baseline();
        if (baseline.page_authority) {
            if (!gpu_paint_page_close_publication_current(*out.registry, key, page, baseline, token)) return false;
        } else {
            GpuPaintAuthorityProjectReport report;
            const auto status = out.registry->retain_published_origin_page(key, volume->mesh_ptr(), page, token, report);
            if (status != GpuPaintAuthorityProjectStatus::Applied && status != GpuPaintAuthorityProjectStatus::Ready)
                return false;
        }
        GpuPaintSuspendedHistory::Page retained;
        retained.owner = page;
        if (page->capture_page_history_snapshot(page->current(), retained.history) !=
            GpuPaintCanonicalStoreShadowStatus::HistoryPrepared) return false;
        out.pages.emplace_back(std::move(retained));
    }
    if (out.pages.empty()) return true;
    out.origin = source;
    out.object = object->id().id;
    out.proofs = m_gpu_paint_history_transition_predecessors;
    out.transitions = m_gpu_paint_history_paint_snapshot_volumes;
    out.projection.remember(*object->get_model());
    return out.current(*object->get_model(), source);
} catch (const std::bad_alloc&) { return false; }

void GLGizmoPainterBase::gpu_paint_resume_redo(GpuPaintSuspendedHistory& saved)
{
    if (!saved.registry || saved.registry->annotation_target() != gpu_paint_annotation_target() ||
        saved.object != m_gpu_paint_history_object_id ||
        saved.registry->project_identity() != m_gpu_paint_history_project_identity) return;
    m_gpu_paint_history_paint_snapshot_volumes.swap(saved.transitions);
    m_gpu_paint_history_transition_predecessors.swap(saved.proofs);
    m_gpu_paint_history_snapshot_time = saved.origin;
    m_gpu_paint_history_snapshot_time_valid = true;
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_history_boundary result=redo_resumed snapshot=" << saved.origin
            << " pages=" << saved.pages.size() << " transitions=" << m_gpu_paint_history_paint_snapshot_volumes.size();
    });
    saved = {};
}

bool GLGizmoPainterBase::gpu_paint_prepare_legacy_conversion_source(
    const ModelVolume& source, const std::vector<UndoRedo::Snapshot>& snapshots,
    size_t active, size_t target, uint64_t source_token, GpuPaintAuthorityProjectRegistry& candidate) const try
{
    // This is part of real navigation, never a can_undo/can_redo query. All
    // remembered directions and Page bindings stay in the caller's candidate.
    if (&candidate == &gpu_paint_authority_project_registry(gpu_paint_annotation_target())) return false;
    GpuPaintLegacyConversionBoundary boundary;
    if (!candidate.legacy_conversion_boundary(snapshots, active, target, boundary) || boundary.original_active ||
        source.id().id != boundary.key.volume_id || source.mesh_ptr() != boundary.mesh || source_token != boundary.converted_token)
        return false;
    const auto* object = m_c && m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
    // A previously closed tool has already transferred its owner to Registry.
    if (m_state != On || object != source.get_object()) return true;
    if (!gpu_paint_input_activity().can_begin() || m_paint_stroke_active || m_gpu_paint_conversion ||
        m_gpu_paint_scene_handoff_requested || gpu_paint_scene_handoff_pending()) return false;
    size_t index = 0u;
    for (const auto* volume : object->volumes) {
        if (!volume || !volume->is_model_part()) continue;
        if (volume == &source) {
            const auto* render = m_gpu_paint_resources ? m_gpu_paint_resources->mesh(int(index)) : nullptr;
            if (!render || index >= m_gpu_paint_stroke_resources.size()) return false;
            const auto& stroke = m_gpu_paint_stroke_resources[index];
            if (!stroke.authority_mesh_hash_valid || stroke.authority_mesh_identity != source.mesh_ptr() ||
                stroke.authority_mesh_hash != boundary.key.mesh_hash || stroke.authority_mesh_hash_volume_id != source.id().id)
                return false;
            const auto page = render->paged_store_residency ? render->paged_store_residency->canonical_store_owner() : nullptr;
            if (page) {
                GpuPaintAuthorityProjectReport report;
                const auto status = candidate.retain_legacy_conversion_page(boundary, snapshots, active, target, page, source_token, report);
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_legacy_conversion_history result=retain_runtime_page"
                        << " status=" << static_cast<unsigned>(status) << " volume_id=" << source.id().id
                        << " history_size=" << page->history_size() << " history_cursor=" << page->history_cursor()
                        << " private_registry=1 model_mutated=0";
                });
                if (status != GpuPaintAuthorityProjectStatus::Applied && status != GpuPaintAuthorityProjectStatus::Ready) return false;
            } else if (std::any_of(m_gpu_paint_history_paint_snapshot_volumes.begin(), m_gpu_paint_history_paint_snapshot_volumes.end(),
                [&](const auto& edge) { return edge.second == source.id().id; })) return false;
            std::map<size_t, std::pair<size_t, uint64_t>> predecessors;
            for (const auto& item : m_gpu_paint_history_transition_predecessors)
                predecessors.emplace(item.first, std::make_pair(item.second.predecessor, item.second.volume_id));
            return candidate.remember_legacy_conversion_directions(boundary.key.project_identity,
                boundary.key.object_id, m_gpu_paint_history_paint_snapshot_volumes, predecessors);
        }
        ++index;
    }
    return false;
} catch (const std::bad_alloc&) { return false; }

static bool paint_option_step(const std::vector<UndoRedo::Snapshot>& snapshots,
                                size_t active, size_t target, uint64_t project, uint64_t object,
                              SurfacePaintAnnotationTarget channel)
{
    const auto from = std::min(active, target);
    const auto step = std::lower_bound(snapshots.begin(), snapshots.end(), UndoRedo::Snapshot(from));
    if (step == snapshots.end() || step->timestamp != from || step + 1 == snapshots.end() ||
        (step + 1)->timestamp != std::max(active, target) ||
        step->snapshot_data.snapshot_type != UndoRedo::SnapshotType::Action) return false;
    const auto& slot = step->snapshot_data.paint_history;
    if (!slot || slot->sealed || !slot->checkpoint) return false;
    const auto& option = *slot->checkpoint;
    return option.time == from && option.option_successor == (step + 1)->timestamp &&
        option.project == project && option.object == object && option.target == channel;
}

bool GLGizmoPainterBase::gpu_paint_application_history_target_valid(
    const std::vector<UndoRedo::Snapshot>& snapshots, size_t active, size_t target) const
{
    if (!gpu_paint_history_target_available(snapshots, active, target))
        return false;
    GpuPaintLegacyConversionBoundary conversion;
    auto& conversion_registry = gpu_paint_authority_project_registry(gpu_paint_annotation_target());
    if (conversion_registry.legacy_conversion_boundary(snapshots, active, target, conversion)) {
        if (!gpu_paint_input_activity().can_begin() || m_paint_stroke_active || m_gpu_paint_conversion ||
            m_gpu_paint_scene_handoff_requested || gpu_paint_scene_handoff_pending()) return false;
        return true;
    }
    if (gpu_paint_history_crosses_application_boundary(snapshots, active, target))
        return true;
    bool page_native = false;
    bool valid = false;
    try {
        std::vector<GpuPaintApplicationHistoryPosition> positions;
        const bool context_valid = gpu_paint_history_retention_context(positions, page_native);
        if (!page_native) return true;
        valid = context_valid && m_gpu_paint_history_snapshot_time_valid &&
            active == m_gpu_paint_history_snapshot_time &&
            (paint_option_step(snapshots, active, target, m_gpu_paint_history_project_identity, m_gpu_paint_history_object_id, gpu_paint_annotation_target()) ||
             gpu_paint_history_target_is_exact(m_gpu_paint_history_transition_predecessors,
                m_gpu_paint_history_paint_snapshot_volumes, positions, active, target));
    } catch (const std::bad_alloc&) {}
    if (!valid && page_native && (active != m_gpu_paint_history_rejected_source ||
        target != m_gpu_paint_history_rejected_target)) {
        m_gpu_paint_history_rejected_source = active;
        m_gpu_paint_history_rejected_target = target;
        try {
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_application_history_target result=rejected"
                    << " source_snapshot_time=" << active << " target_snapshot_time=" << target
                    << " reason=unproved_page_transition model_mutated=0 page_owner_mutated=0"
                    << " annotation_fallback=0";
            });
        } catch (const std::bad_alloc&) {}
    }
    return valid;
}

std::map<uint64_t, std::shared_ptr<GpuPaintCanonicalStoreOwner>>
GLGizmoPainterBase::gpu_paint_capture_imported_snapshot_seeds() const try
{
    std::map<uint64_t, std::shared_ptr<GpuPaintCanonicalStoreOwner>> seeds;
    auto* plater = wxGetApp().plater();
    const auto* object = m_c && m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
    if (m_state != On || get_painter_type() != PainterGizmoType::MMU_SEGMENTATION ||
        !plater || !object || object->get_model() != &plater->model() || object->id() != m_old_mo_id ||
        !gpu_paint_input_activity().can_begin() || m_paint_stroke_active ||
        m_gpu_paint_history_reconcile_retry_queued || m_gpu_paint_conversion ||
        m_gpu_paint_scene_handoff_requested || gpu_paint_scene_handoff_pending() ||
        gpu_paint_project_page_state(plater->model().id().id) != GpuPaintProjectPageState::NotRequired)
        return seeds;
    const auto volumes = history_model_part_volumes(object);
    if (volumes.size() != m_gpu_paint_stroke_resources.size()) return seeds;
    // Check all owners before capturing anything. A private first native WORK
    // still has the imported seed and history0; source shape alone is not idle.
    for (size_t i = 0; i < volumes.size(); ++i) {
        const auto& stroke = m_gpu_paint_stroke_resources[i];
        const auto* render = m_gpu_paint_resources ? m_gpu_paint_resources->mesh(int(i)) : nullptr;
        const auto& work = stroke.persistent_hierarchy_working;
        const auto pending_set = [](const auto& set) { return set.dispatch_pending || set.completion_fence ||
            set.work_continuation_pending || set.continuation_pending || set.cow_checkpoint_candidate; };
        if (!render || render->page_authority_residency_pending ||
            (render->paged_store_residency && render->paged_store_residency->status() == GpuPaintPagedStoreResidencyStatus::Pending) ||
            stroke.persistent_hierarchy_commit_handoff_pending || stroke.hierarchy_compatibility_pending ||
            stroke.hierarchy_compatibility_materialization.valid() ||
            stroke.hierarchy_compatibility_history_materialization.valid() || stroke.hierarchy_compatibility_lane_wait.valid() ||
            work.cow_checkpoint_required || work.checkpoint_wire_compaction_required || work.append_rebase_relocation_in_flight ||
            pending_set(work.ready) || pending_set(work.candidate)) return {};
    }
    for (size_t i = 0; i < volumes.size(); ++i) {
        const auto& stroke = m_gpu_paint_stroke_resources[i];
        const auto* render = m_gpu_paint_resources->mesh(int(i));
        const auto seed = render->paged_store_residency ? render->paged_store_residency->canonical_store_owner() : nullptr;
        const auto value = seed ? seed->current() : nullptr;
        if (seed && value && value->kind() == GpuPaintCanonicalStoreValueKind::StoreProjection &&
            seed->history_size() == 0u && !seed->page_authority_active() && !seed->page_authority_circuit_broken() &&
            stroke.persistent_hierarchy_working.stroke_id == 0u)
            seeds.emplace(volumes[i]->id().id, seed);
    }
    PaintProfiling::log_info([&](auto& log) { log << "phase=gpu_paint_imported_snapshot_capture result=idle"
        << " seed_count=" << seeds.size() << " captured_before_resource_release=1"; });
    return seeds;
} catch (const std::bad_alloc&) { return {}; }

bool GLGizmoPainterBase::gpu_paint_imported_snapshot_context_current(
    const GpuPaintImportedSnapshotContinuation& pending) const
{
    auto* plater = wxGetApp().plater();
    const auto* object = m_c && m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
    if (!pending.context || pending.generation != m_gpu_paint_callback_generation || !plater || !object ||
        object->get_model() != &plater->model() || object->get_model()->id().id != pending.project ||
        object->id().id != pending.object || plater->get_active_snapshot_time() != pending.context->target_snapshot_time())
        return false;
    for (const auto* volume : object->volumes) if (volume && volume->is_model_part() && volume->id().id == pending.volume)
        return volume->mesh_ptr() == pending.mesh &&
            gpu_paint_target_annotation(*volume).timestamp() == pending.context->target_annotation_epoch();
    return false;
}

bool GLGizmoPainterBase::gpu_paint_can_navigate_unpublished_page_history(
    const std::vector<UndoRedo::Snapshot>& snapshots, size_t active, size_t target) const
{
    GpuPaintPageHistoryNavigationAdmission admission;
    const auto* plater = wxGetApp().plater();
    const ModelObject* object = m_c && m_c->selection_info() ?
        m_c->selection_info()->model_object() : nullptr;
    admission.painter_on = m_state == On;
    admission.same_project = plater && object && object->get_model() == &plater->model() &&
        object->id() == m_old_mo_id;
    admission.local_unpublished_page = m_gpu_paint_page_legacy_materialization_required;
    admission.accepted_input_idle = !m_gpu_paint_stroke_session.active &&
        m_gpu_paint_queue.pending.empty() && !m_gpu_paint_queue.capturing &&
        !m_gpu_paint_queue.executing && !m_gpu_paint_queue.failed &&
        m_button_down == Button::None && !m_paint_stroke_active;
    admission.finalization_idle = !gpu_paint_finalization_active() &&
        !m_gpu_paint_queue.published_undo_pending;
    admission.history_idle = !m_gpu_paint_page_history_navigation_pending &&
        !m_gpu_paint_history_reconcile_retry_pending && !m_gpu_paint_history_reconcile_retry_queued &&
        !m_gpu_paint_entry_conversion_active && !m_gpu_paint_entry_abort_pending;
    admission.no_close_request = !m_gpu_paint_page_close &&
        !m_gpu_paint_queue_deactivation && !m_gpu_paint_deferred_deactivation;
    admission.no_conversion = !m_gpu_paint_conversion;
    admission.no_scene_handoff = !m_gpu_paint_scene_handoff_requested &&
        !gpu_paint_scene_handoff_pending();
    if (!admission.painter_on || !admission.same_project || !admission.local_unpublished_page ||
        !admission.accepted_input_idle || !admission.finalization_idle || !admission.history_idle ||
        !admission.no_close_request || !admission.no_conversion || !admission.no_scene_handoff)
        return false;

    // Only the idle painter's own unpublished-value flag may be crossed.
    // A project producer/failure/Scene close still blocks every Model consumer.
    admission.coordinator_not_required = gpu_paint_project_page_state(plater->model().id().id) ==
        GpuPaintProjectPageState::NotRequired;
    if (!admission.coordinator_not_required)
        return false;
    try {
        std::vector<GpuPaintApplicationHistoryPosition> positions;
        bool page_native = false;
        admission.exact_page_context = gpu_paint_history_retention_context(positions, page_native) && page_native;
        admission.within_application_boundary = gpu_paint_history_target_available(snapshots, active, target) &&
            !gpu_paint_history_crosses_application_boundary(snapshots, active, target);
        admission.exact_page_transition = admission.exact_page_context &&
            m_gpu_paint_history_snapshot_time_valid && active == m_gpu_paint_history_snapshot_time &&
            (paint_option_step(snapshots, active, target, m_gpu_paint_history_project_identity, m_gpu_paint_history_object_id, gpu_paint_annotation_target()) ||
             gpu_paint_history_target_is_exact(m_gpu_paint_history_transition_predecessors,
                m_gpu_paint_history_paint_snapshot_volumes, positions, active, target));
    } catch (const std::bad_alloc&) {
        return false;
    }
    return gpu_paint_unpublished_page_history_navigation_allowed(admission);
}

bool GLGizmoPainterBase::verify_gpu_paint_history_load(
    const Model& model, size_t source, size_t target, bool restoring_source) try
{
    // The normal application admission already proved the directed Page edge.
    // Only Stack::load can tell us which annotation a saved snapshot restores.
    // Check it before GC, gizmo callbacks or a delayed residency upload can
    // separate the application cursor from the still-visible Page owner.
    if (!m_gpu_paint_resources || !m_gpu_paint_history_snapshot_time_valid ||
        !gpu_paint_history_transition_is_exact(m_gpu_paint_history_transition_predecessors,
            m_gpu_paint_history_paint_snapshot_volumes, source, target))
        return !restoring_source; // CPU, a parameter-only step or a non-Page action.
    if (m_gpu_paint_history_snapshot_time != source || model.id().id != m_gpu_paint_history_project_identity)
        return false;

    const auto object = std::find_if(model.objects.begin(), model.objects.end(), [&](const ModelObject* item) {
        return item && item->id().id == m_gpu_paint_history_object_id;
    });
    if (object == model.objects.end()) return false;
    const auto transition = std::max(source, target);
    const auto proof = m_gpu_paint_history_transition_predecessors.find(transition);
    const auto verify_part = [&](uint64_t id) {
        const auto it = std::find(m_gpu_paint_history_volume_ids.begin(), m_gpu_paint_history_volume_ids.end(), id);
        if (it == m_gpu_paint_history_volume_ids.end()) return false;
        const size_t index = size_t(it - m_gpu_paint_history_volume_ids.begin());
        const auto* volume = history_model_part_volume(*object, index);
        if (!volume || volume->id().id != id || index >= m_gpu_paint_stroke_resources.size()) return false;
        const auto& stroke = m_gpu_paint_stroke_resources[index];
        if (!stroke.authority_mesh_hash_valid || !stroke.authority_mesh_hash ||
            stroke.authority_mesh_identity != volume->mesh_ptr() ||
            stroke.authority_mesh_identity.owner_before(volume->mesh_ptr()) ||
            volume->mesh_ptr().owner_before(stroke.authority_mesh_identity)) return false;

        const auto& annotation = gpu_paint_target_annotation(*volume);
        const auto& previous = stroke.hierarchy_compatibility;
        const bool published = previous.has_published_compatibility();
        const uint64_t epoch = published ? previous.published_annotation_timestamp() : stroke.model_annotation_timestamp;
        // Unchanged epochs are the common case. The final live owner transition
        // still checks the actual payload, even when no new proof is needed here.
        auto expected_epoch = annotation.timestamp();
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
        auto& probe = PageHoverTest::history_annotation_for_test();
        const bool reject_once = !restoring_source && probe.matches(this, model.id().id, source);
        if (reject_once) expected_epoch = 0u; // Exercise the real check without modifying any annotation.
#endif
        if (expected_epoch == epoch && epoch != 0u)
            return !restoring_source || !published || previous.published_annotation_matches(annotation);
        if (restoring_source) return false;

        auto* render = stroke.render_mesh_resources;
        const auto owner = render && render->paged_store_residency ?
            render->paged_store_residency->canonical_store_owner() : nullptr;
        GpuPaintCanonicalStoreHistoryPreflight preflight;
        GpuPaintCanonicalStoreShadowReport shadow;
        GpuPaintCanonicalPageBaseline baseline;
        const auto direction = target < source ? GpuPaintCanonicalStoreHistoryDirection::Undo :
                                                GpuPaintCanonicalStoreHistoryDirection::Redo;
        if (!owner || owner->prepare_page_history_transition(direction, preflight, baseline, shadow) !=
                GpuPaintCanonicalStoreShadowStatus::HistoryPrepared || !preflight.armed()) return false;

        GpuPaintAuthorityModelVolumeKey key;
        key.annotation_target = gpu_paint_annotation_target();
        key.project_identity = m_gpu_paint_history_project_identity;
        key.object_id = m_gpu_paint_history_object_id;
        key.volume_id = id;
        key.mesh_hash = stroke.authority_mesh_hash;
        GpuPaintHierarchyCompatibilityOwner unused_owner;
        std::unique_ptr<GpuPaintAuthorityProjectRegistry> unused_registry;
        GpuPaintPageHistoryAnnotationPreparationReport report;
        GpuPaintAuthorityProjectReport project;
        GpuPaintHierarchyCompatibilityReport compatibility;
#ifdef GPU_PAINT_PAGE_HOVER_TESTS
        if (reject_once) probe = {};
#endif
        const auto admission = gpu_paint_prepare_page_history_annotation_baseline(
            gpu_paint_authority_project_registry(key.annotation_target), key, owner, baseline, *volume,
            stroke.authority_mesh_identity, expected_epoch, previous, unused_owner, unused_registry,
            report, project, compatibility, /*validate_only=*/true);
        const bool accepted = admission == GpuPaintHierarchyCompatibilityAdmission::Ready;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_page_history_annotation_preflight result=" << (accepted ? "ready" : "rejected")
                << " source_snapshot_time=" << source << " target_snapshot_time=" << target
                << " volume_id=" << id << " reason=" << report.reason
                << " registry_core_status=" << int(project.core_status) << " owner_mutated=0";
        });
        return accepted;
    };
    if (proof != m_gpu_paint_history_transition_predecessors.end() ?
            !proof->second.all(verify_part) :
            !verify_part(m_gpu_paint_history_paint_snapshot_volumes.at(transition))) return false;

    if (restoring_source) {
        // The second synchronous load restored the cursor before any Page or
        // renderer moved. Its serialization callback must keep the live owner,
        // including edits newer than the Model's last published annotation.
        auto& progress = m_gpu_paint_history_reconcile_progress;
        progress = {};
        progress.source_restored = true;
        progress.source_snapshot_time = source;
        progress.project_identity = model.id().id;
        progress.object_id = m_gpu_paint_history_object_id;
        m_schedule_update = true;
    }
    return true;
} catch (const std::bad_alloc&) {
    return false;
}

bool GLGizmoPainterBase::try_reconcile_gpu_paint_page_history_navigation()
{
    if (!gpu_paint_page_authority_enabled(
            gpu_paint_requested_page_authority_rollout_stage()) ||
        !m_gpu_paint_history_snapshot_time_valid ||
        wxGetApp().plater() == nullptr ||
        m_gpu_paint_stroke_session.active ||
        gpu_paint_finalization_active() ||
        m_gpu_paint_resources == nullptr ||
        m_gpu_paint_stroke_pipeline == nullptr ||
        m_gpu_paint_stroke_resources.empty())
        return m_gpu_paint_page_history_navigation_pending;

    const size_t observed_snapshot_time =
        wxGetApp().plater()->get_active_snapshot_time();
    const auto baseline_exact = [](
        const GpuPaintCanonicalPageBaseline& lhs,
        const GpuPaintCanonicalPageBaseline& rhs) {
        return lhs.valid() && rhs.valid() && lhs.revision == rhs.revision &&
            lhs.semantic_identity == rhs.semantic_identity &&
            lhs.root_count == rhs.root_count &&
            lhs.default_state == rhs.default_state &&
            lhs.receipt == rhs.receipt && lhs.archive == rhs.archive &&
            lhs.canonical_source == rhs.canonical_source;
    };
    const uint64_t history_guard_started_us = PaintProfiling::timestamp_us();
    SparseHierarchyHistoryDirection direction =
        SparseHierarchyHistoryDirection::None;
    size_t transition_time = 0u;
    if (observed_snapshot_time < m_gpu_paint_history_snapshot_time) {
        direction = SparseHierarchyHistoryDirection::Undo;
        transition_time = m_gpu_paint_history_snapshot_time;
    } else if (observed_snapshot_time >
               m_gpu_paint_history_snapshot_time) {
        direction = SparseHierarchyHistoryDirection::Redo;
        transition_time = observed_snapshot_time;
    } else if (m_gpu_paint_history_reconcile_progress.source_restored) {
        const auto& rollback = m_gpu_paint_history_reconcile_progress;
        const auto* object = m_c && m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
        const bool exact_source = object && object->get_model() &&
            rollback.source_snapshot_time == observed_snapshot_time &&
            rollback.project_identity == object->get_model()->id().id && rollback.object_id == object->id().id;
        m_gpu_paint_history_reconcile_progress = {};
        if (exact_source) {
            m_gpu_paint_page_history_navigation_pending = false;
            m_gpu_paint_history_reconcile_retry_pending = false;
            m_schedule_update = false;
            m_parent.set_as_dirty();
            return true;
        }
        return false;
    } else if (!m_gpu_paint_history_reconcile_progress.terminal_proof_rejected) {
        return m_gpu_paint_page_history_navigation_pending;
    }

    ModelObject* object =
        m_c != nullptr && m_c->selection_info() != nullptr ?
            m_c->selection_info()->model_object() : nullptr;
    if (object == nullptr || object->get_model() == nullptr)
        return m_gpu_paint_page_history_navigation_pending;
    const Model* model = object->get_model();
    const int8_t direction_code =
        direction == SparseHierarchyHistoryDirection::Undo ? -1 : 1;
    const uint64_t project_identity = model->id().id;
    const uint64_t object_id = object->id().id;

    if (direction == SparseHierarchyHistoryDirection::None) {
        // A rejected Undo never moved the live owner. Redo back to its source
        // needs no history commit, but must prove the restored Model, Registry
        // and installed residency all name that same exact current value.
        const auto& rejected = m_gpu_paint_history_reconcile_progress;
        if (!rejected.transition_valid || !rejected.terminal_proof_rejected ||
            rejected.project_identity != project_identity || rejected.object_id != object_id ||
            rejected.source_snapshot_time != observed_snapshot_time)
            return m_gpu_paint_page_history_navigation_pending;
        const auto source_volumes = history_model_part_volumes(object);
        for (size_t index = 0u; index < source_volumes.size(); ++index) {
            const auto* volume = source_volumes[index];
            if (!volume || volume->id().id != rejected.volume_id ||
                index >= m_gpu_paint_stroke_resources.size()) continue;
            auto* mesh = m_gpu_paint_resources->mesh(static_cast<int>(index));
            auto& source_stroke = m_gpu_paint_stroke_resources[index];
            if (!mesh || !mesh->initialized || !source_stroke.initialized || !mesh->paged_store_residency ||
                !source_stroke.authority_mesh_hash_valid || !source_stroke.authority_mesh_hash ||
                source_stroke.authority_mesh_identity != volume->mesh_ptr() ||
                source_stroke.authority_mesh_identity.owner_before(volume->mesh_ptr()) ||
                volume->mesh_ptr().owner_before(source_stroke.authority_mesh_identity) ||
                source_stroke.authority_mesh_hash_volume_id != volume->id().id ||
                source_stroke.authority_mesh_hash_mesh_revision != mesh->mesh_revision ||
                source_stroke.mesh_revision != mesh->mesh_revision || source_stroke.domain_revision != mesh->domain_revision ||
                mesh->source_facet_count != volume->mesh().facets_count())
                break;
            uint64_t model_token = 0u;
            if (!gpu_paint_authority_annotation_token(gpu_paint_target_annotation(*volume).get_data(), model_token) || !model_token)
                break;
            GpuPaintAuthorityModelVolumeKey key;
            key.annotation_target = gpu_paint_annotation_target(); key.project_identity = project_identity;
            key.object_id = object_id; key.volume_id = volume->id().id; key.mesh_hash = source_stroke.authority_mesh_hash;
            std::shared_ptr<GpuPaintCanonicalStoreOwner> source_owner;
            GpuPaintCanonicalPageBaseline source_baseline;
            GpuPaintAuthorityCompatibilityReceipt source_receipt;
            GpuPaintAuthorityProjectReport source_report;
            if (gpu_paint_authority_project_registry(key.annotation_target).lease_canonical_page_for_painter(
                    key, mesh->source_facet_count, mesh->mesh_revision, mesh->domain_revision, model_token,
                    source_owner, source_baseline, source_receipt, source_report) != GpuPaintAuthorityProjectStatus::Ready ||
                source_owner != mesh->paged_store_residency->canonical_store_owner() ||
                !baseline_exact(source_baseline, mesh->paged_store_residency->staged_page_baseline()))
                break;
            mesh->page_authority_residency_pending.reset();
            m_gpu_paint_history_reconcile_progress = {};
            m_gpu_paint_page_history_navigation_pending = false;
            m_gpu_paint_history_reconcile_retry_pending = false;
            m_schedule_update = false;
            m_parent.set_as_dirty(); m_parent.request_extra_frame();
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_page_history_fast_path result=rejected_transition_cancelled_at_exact_source"
                    << " mesh_idx=" << index << " snapshot_time=" << observed_snapshot_time
                    << " owner_switched=0 model_annotation_mutated=0 registry_mutated=0";
            });
            return true;
        }
        return m_gpu_paint_page_history_navigation_pending;
    }

    const bool transition_changed =
        m_gpu_paint_history_reconcile_progress.transition_valid &&
        (m_gpu_paint_history_reconcile_progress.source_snapshot_time !=
             m_gpu_paint_history_snapshot_time ||
         m_gpu_paint_history_reconcile_progress.observed_snapshot_time !=
             observed_snapshot_time ||
         m_gpu_paint_history_reconcile_progress.direction != direction_code ||
         m_gpu_paint_history_reconcile_progress.project_identity !=
             project_identity ||
         m_gpu_paint_history_reconcile_progress.object_id != object_id);
    if (!transition_changed && m_gpu_paint_history_reconcile_progress.transition_valid &&
        m_gpu_paint_history_reconcile_progress.terminal_proof_rejected)
        return true; // Preserve the old owner; no frame-driven permanent-proof retry.
    if (!transition_changed && m_gpu_paint_history_reconcile_progress.transition_valid &&
        m_gpu_paint_history_reconcile_progress.cpu_snapshot_route)
        return false;
    if (wxGetApp().plater()->gpu_paint_history_crosses_application_boundary(
            m_gpu_paint_history_snapshot_time, observed_snapshot_time)) {
        m_gpu_paint_history_reconcile_progress = {};
        m_gpu_paint_history_reconcile_progress.transition_valid = true;
        m_gpu_paint_history_reconcile_progress.cpu_snapshot_route = true;
        m_gpu_paint_history_reconcile_progress.source_snapshot_time =
            m_gpu_paint_history_snapshot_time;
        m_gpu_paint_history_reconcile_progress.observed_snapshot_time = observed_snapshot_time;
        m_gpu_paint_history_reconcile_progress.direction = direction_code;
        m_gpu_paint_history_reconcile_progress.project_identity = project_identity;
        m_gpu_paint_history_reconcile_progress.object_id = object_id;
        return false;
    }
    if (transition_changed && m_gpu_paint_page_history_navigation_pending &&
        !m_gpu_paint_history_reconcile_progress.terminal_proof_rejected)
        return true;
    if (transition_changed) {
        if (m_gpu_paint_history_reconcile_progress.terminal_proof_rejected) {
            m_gpu_paint_page_history_navigation_pending = false;
            m_gpu_paint_history_reconcile_retry_pending = false;
        }
        m_gpu_paint_history_reconcile_progress = {};
    }
    cancel_gpu_paint_page_preparation("page_history_navigation");
    cancel_gpu_paint_idle_cold_history("page_history_navigation");
    if (paint_option_step(wxGetApp().plater()->undo_redo_stack_main().snapshots(),
            m_gpu_paint_history_snapshot_time, observed_snapshot_time, project_identity, object_id, gpu_paint_annotation_target())) {
        m_gpu_paint_history_snapshot_time = observed_snapshot_time;
        m_gpu_paint_history_reconcile_progress = {};
        m_gpu_paint_history_reconcile_retry_pending = false;
        m_gpu_paint_page_history_navigation_pending = false;
        m_seed_fill_last_mesh_id = -1;
        m_parent.set_as_dirty();
        return true;
    }

    const auto transition =
        m_gpu_paint_history_paint_snapshot_volumes.find(transition_time);
    if (transition == m_gpu_paint_history_paint_snapshot_volumes.end() ||
        transition->second == kSurfacePaintAuthorityInvalidVolumeId)
        return m_gpu_paint_page_history_navigation_pending;
    const uint64_t transition_volume_id = transition->second;
    // A restored cursor must still name the original directed Page edge.
    // GC adjacency and a matching mesh cannot qualify a different action.
    if (!gpu_paint_history_transition_is_exact(m_gpu_paint_history_transition_predecessors,
            m_gpu_paint_history_paint_snapshot_volumes,
            m_gpu_paint_history_snapshot_time, observed_snapshot_time))
        return false;

    const std::vector<const ModelVolume*> volumes =
        history_model_part_volumes(object);
    if (volumes.empty() ||
        volumes.size() != m_gpu_paint_history_volume_ids.size() ||
        volumes.size() != m_gpu_paint_history_mesh_signatures.size() ||
        volumes.size() != m_triangle_selectors.size() ||
        volumes.size() != m_gpu_paint_stroke_resources.size() ||
        volumes.size() != m_gpu_paint_resources->mesh_count())
        return m_gpu_paint_page_history_navigation_pending;

    size_t target_mesh_index = volumes.size();
    for (size_t mesh_index = 0u; mesh_index < volumes.size(); ++mesh_index) {
        const ModelVolume* volume = volumes[mesh_index];
        const GpuPaintStrokeMeshResources& stroke =
            m_gpu_paint_stroke_resources[mesh_index];
        const GpuPaintMeshResources* render_mesh =
            m_gpu_paint_resources->mesh(static_cast<int>(mesh_index));
        // Keep this an O(1) immutable-owner proof. Falling back to a geometry
        // hash would rescan an 8M-facet mesh before Page history can win.
        const bool topology_exact = volume != nullptr &&
            render_mesh != nullptr && m_triangle_selectors[mesh_index] != nullptr &&
            volume->id().id == m_gpu_paint_history_volume_ids[mesh_index] &&
            stroke.authority_mesh_hash_valid && stroke.authority_mesh_hash != 0u &&
            stroke.authority_mesh_identity != nullptr &&
            stroke.authority_mesh_identity.get() == volume->mesh_ptr().get() &&
            stroke.authority_mesh_hash_volume_id == volume->id().id &&
            stroke.authority_mesh_hash_mesh_revision == stroke.mesh_revision &&
            stroke.authority_mesh_hash ==
                m_gpu_paint_history_mesh_signatures[mesh_index] &&
            stroke.initialized && render_mesh->initialized &&
            stroke.render_mesh_resources == render_mesh &&
            stroke.source_facet_count == render_mesh->source_facet_count &&
            stroke.source_facet_count == volume->mesh().facets_count();
        if (!topology_exact)
            return m_gpu_paint_page_history_navigation_pending;
        if (volume->id().id == transition_volume_id) {
            if (target_mesh_index != volumes.size())
                return m_gpu_paint_page_history_navigation_pending;
            target_mesh_index = mesh_index;
        }
    }
    if (target_mesh_index == volumes.size())
        return m_gpu_paint_page_history_navigation_pending;

    GpuPaintStrokeMeshResources& stroke =
        m_gpu_paint_stroke_resources[target_mesh_index];
    GpuPaintMeshResources* render_mesh =
        m_gpu_paint_resources->mesh(static_cast<int>(target_mesh_index));
    CpuFacetStateMirror::MeshState* page_mesh_state =
        m_cpu_facet_state_mirror != nullptr ?
            m_cpu_facet_state_mirror->mesh(
                static_cast<int>(target_mesh_index)) : nullptr;
    if (page_mesh_state == nullptr)
        return m_gpu_paint_page_history_navigation_pending;
    if (render_mesh == nullptr || render_mesh->paged_store_residency == nullptr)
        return m_gpu_paint_page_history_navigation_pending;
    std::shared_ptr<GpuPaintCanonicalStoreOwner> page_owner =
        render_mesh->paged_store_residency->canonical_store_owner();
    if (page_owner == nullptr || !page_owner->initialized() ||
        page_owner->page_authority_circuit_broken())
        return m_gpu_paint_page_history_navigation_pending;

    const bool already_switched =
        m_gpu_paint_history_reconcile_progress.transition_valid &&
        m_gpu_paint_history_reconcile_progress.valid &&
        !m_gpu_paint_history_reconcile_progress.cpu_snapshot_route &&
        m_gpu_paint_history_reconcile_progress.source_snapshot_time ==
            m_gpu_paint_history_snapshot_time &&
        m_gpu_paint_history_reconcile_progress.observed_snapshot_time ==
            observed_snapshot_time &&
        m_gpu_paint_history_reconcile_progress.direction == direction_code &&
        m_gpu_paint_history_reconcile_progress.project_identity ==
            project_identity &&
        m_gpu_paint_history_reconcile_progress.object_id == object_id &&
        m_gpu_paint_history_reconcile_progress.volume_id ==
            transition_volume_id;

    const auto remember_transition = [&](bool owner_switched) {
        m_gpu_paint_history_reconcile_progress.transition_valid = true;
        m_gpu_paint_history_reconcile_progress.valid = owner_switched;
        m_gpu_paint_history_reconcile_progress.cpu_snapshot_route = false;
        m_gpu_paint_history_reconcile_progress.source_snapshot_time =
            m_gpu_paint_history_snapshot_time;
        m_gpu_paint_history_reconcile_progress.observed_snapshot_time =
            observed_snapshot_time;
        m_gpu_paint_history_reconcile_progress.direction = direction_code;
        m_gpu_paint_history_reconcile_progress.project_identity =
            project_identity;
        m_gpu_paint_history_reconcile_progress.object_id = object_id;
        m_gpu_paint_history_reconcile_progress.volume_id =
            transition_volume_id;
    };

    if (m_gpu_page_gap_session) {
        m_gpu_page_gap_session->deactivate();
        const auto retirement = m_gpu_page_gap_session->poll_retirement();
        if (retirement != PageFill::ContourRetirement::Ready) {
            // Model's history cursor has moved, but the Page transition stays
            // private until the previous display allocation has actually retired.
            remember_transition(false);
            m_gpu_paint_page_history_navigation_pending = true;
            m_gpu_paint_history_reconcile_retry_pending = true;
            if (retirement == PageFill::ContourRetirement::Rejected)
                m_gpu_paint_history_reconcile_progress.terminal_proof_rejected = true;
            m_parent.set_as_dirty(); m_parent.request_extra_frame();
            return true;
        }
    }

    const auto edge = m_gpu_paint_history_transition_predecessors.find(transition_time);
    if (edge != m_gpu_paint_history_transition_predecessors.end() && !edge->second.companions.empty()) {
        remember_transition(false);
        return reconcile_gpu_height_group(volumes, edge->second, observed_snapshot_time,
            observed_snapshot_time < m_gpu_paint_history_snapshot_time);
    }

    GpuPaintCanonicalPageBaseline target_baseline;
    const uint64_t history_started_us = PaintProfiling::timestamp_us();
    uint64_t history_phase_started_us = history_started_us;
    const auto log_history_stage = [&](const char* boundary) {
        const uint64_t now_us = PaintProfiling::timestamp_us();
        const uint64_t elapsed_us = now_us - history_phase_started_us;
        history_phase_started_us = now_us;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_page_history_timing boundary=" << boundary
                << " direction=" << sparse_hierarchy_history_direction_name(direction)
                << " snapshot_time=" << observed_snapshot_time
                << " mesh_idx=" << target_mesh_index
                << " commit_revision=" << target_baseline.revision.commit_revision
                << " identity_guard_us=" << history_started_us - history_guard_started_us
                << " elapsed_us=" << elapsed_us
                << " poll_total_us=" << now_us - history_started_us;
        });
    };
    // An application Undo has already replaced Model's annotation. Cancel all
    // producers from the preceding cursor before a new branch can be accepted.
    stroke.hierarchy_compatibility_materialization.request_cancel();
    stroke.hierarchy_compatibility_materialization.reset();
    stroke.hierarchy_compatibility_pending.reset();
    reset_sparse_hierarchy_history_materialization(stroke);

    GpuPaintHierarchyCompatibilityOwner private_compatibility;
    std::unique_ptr<GpuPaintAuthorityProjectRegistry> private_registry;
    bool annotation_baseline_prepared = false;
    bool annotation_baseline_rebound = false;
    GpuPaintHierarchyCompatibilityAdmission annotation_admission =
        GpuPaintHierarchyCompatibilityAdmission::NotApplicable;
    const char* annotation_failure = "not_attempted";
    GpuPaintAuthorityProjectReport annotation_project_report;
    GpuPaintHierarchyCompatibilityStatus annotation_compatibility_status =
        GpuPaintHierarchyCompatibilityStatus::CandidateNotReady;
    GpuPaintPageHistoryAnnotationPreparationReport annotation_preparation_report;
    const auto prepare_annotation_baseline = [&]() {
        if (annotation_baseline_prepared) return true;
        const auto& annotation = gpu_paint_target_annotation(*volumes[target_mesh_index]);
        // The directed Page edge and live stroke/mesh owners were proved above.
        // Retain the existing exact local predecessor shortcut only in that
        // scope; the shared preparation API always revalidates Registry proof.
        if (stroke.hierarchy_compatibility.has_published_compatibility() &&
            stroke.hierarchy_compatibility.published_annotation_timestamp() == annotation.timestamp() &&
            stroke.hierarchy_compatibility.published_annotation_matches(annotation)) {
            annotation_baseline_prepared = true;
            annotation_admission = GpuPaintHierarchyCompatibilityAdmission::Ready;
            annotation_failure = "local_predecessor_exact";
            return true;
        }
        GpuPaintAuthorityModelVolumeKey key;
        key.annotation_target = gpu_paint_annotation_target();
        key.project_identity = project_identity; key.object_id = object_id;
        key.volume_id = volumes[target_mesh_index]->id().id;
        key.mesh_hash = stroke.authority_mesh_hash;
        auto& registry = gpu_paint_authority_project_registry(key.annotation_target);
        GpuPaintHierarchyCompatibilityReport compatibility_report;
        annotation_admission = gpu_paint_prepare_page_history_annotation_baseline(
            registry, key, page_owner, target_baseline, *volumes[target_mesh_index],
            stroke.authority_mesh_identity, gpu_paint_target_annotation(*volumes[target_mesh_index]).timestamp(),
            stroke.hierarchy_compatibility, private_compatibility, private_registry,
            annotation_preparation_report, annotation_project_report, compatibility_report);
        annotation_failure = annotation_preparation_report.reason;
        annotation_compatibility_status = compatibility_report.status;
        annotation_baseline_prepared = annotation_admission == GpuPaintHierarchyCompatibilityAdmission::Ready;
        annotation_baseline_rebound = annotation_preparation_report.baseline_rebound;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_page_history_annotation_baseline result="
                << (annotation_baseline_prepared ? "prepared" :
                    annotation_admission == GpuPaintHierarchyCompatibilityAdmission::Deferred ? "deferred" : "rejected")
                << " mesh_idx=" << target_mesh_index << " snapshot_time=" << observed_snapshot_time
                << " predecessor_route=" << (annotation_preparation_report.annotation_receipt_only ?
                    "published_annotation_receipt" : annotation_preparation_report.current_published_predecessor ?
                    "current_published_record" : annotation_failure)
                << " source_commit_revision=" << annotation_preparation_report.source_revision.commit_revision
                << " target_commit_revision=" << target_baseline.revision.commit_revision
                << " registry_rebound=" << annotation_preparation_report.registry_rebound
                << " model_mutated=0 authority_retained=1";
        });
        return annotation_baseline_prepared;
    };
    GpuPaintPageResidencyTransitionStatus residency_status =
        GpuPaintPageResidencyTransitionStatus::Rejected;
    bool owner_switched = already_switched;
    if (already_switched) {
        target_baseline = page_owner->current_page_baseline();
        log_history_stage("current_baseline");
        residency_status =
            m_gpu_paint_stroke_pipeline->
                stage_or_poll_page_authority_residency(
                    *render_mesh, stroke, target_baseline,
                    target_baseline.revision,
                    render_mesh->page_authority_residency_pending, false);
        log_history_stage("residency_poll");
    } else {
        GpuPaintCanonicalStoreHistoryPreflight preflight;
        GpuPaintCanonicalStoreShadowReport prepare_report;
        const auto page_direction =
            direction == SparseHierarchyHistoryDirection::Undo ?
                GpuPaintCanonicalStoreHistoryDirection::Undo :
                GpuPaintCanonicalStoreHistoryDirection::Redo;
        const auto prepare_status =
            page_owner->prepare_page_history_transition(
                page_direction, preflight, target_baseline, prepare_report);
        log_history_stage("history_preflight");
        gpu_paint_log_canonical_store_shadow(
            "page_history_fast_preflight", target_baseline.revision,
            prepare_report);
        if (prepare_status !=
                GpuPaintCanonicalStoreShadowStatus::HistoryPrepared ||
            !preflight.armed() || !target_baseline.valid())
            return m_gpu_paint_page_history_navigation_pending;
        if (target_baseline.root_count != render_mesh->source_facet_count ||
            target_baseline.revision.mesh_revision != render_mesh->mesh_revision ||
            target_baseline.revision.domain_revision != render_mesh->domain_revision ||
            target_baseline.semantic_identity.root_count !=
                render_mesh->source_facet_count)
            return m_gpu_paint_page_history_navigation_pending;

        // Keep the current owner and renderer visible while the private target
        // residency uploads. Prepared is the only point at which both proofs
        // exist, so owner commit and pointer swap then run in this same stack.
        residency_status =
            m_gpu_paint_stroke_pipeline->
                stage_or_poll_page_authority_residency(
                    *render_mesh, stroke, target_baseline,
                    target_baseline.revision,
                    render_mesh->page_authority_residency_pending, true);
        log_history_stage("residency_prepare");
        const bool target_residency_prepared = residency_status ==
                GpuPaintPageResidencyTransitionStatus::Prepared ||
            (residency_status ==
                 GpuPaintPageResidencyTransitionStatus::Ready &&
             render_mesh->paged_store_residency != nullptr &&
             baseline_exact(render_mesh->paged_store_residency->
                                staged_page_baseline(), target_baseline));
        if (target_residency_prepared && prepare_annotation_baseline()) {
            GpuPaintCanonicalStoreShadowReport apply_report;
            const auto apply_status = page_owner->commit_history_transition(
                preflight, apply_report);
            log_history_stage("owner_commit");
            gpu_paint_log_canonical_store_shadow(
                "page_history_fast_apply", target_baseline.revision,
                apply_report);
            if (apply_status ==
                    GpuPaintCanonicalStoreShadowStatus::HistorySwitched) {
                owner_switched = true;
                residency_status =
                    m_gpu_paint_stroke_pipeline->
                        stage_or_poll_page_authority_residency(
                            *render_mesh, stroke, target_baseline,
                            target_baseline.revision,
                            render_mesh->page_authority_residency_pending,
                            false);
                log_history_stage("residency_install");
            } else {
                render_mesh->page_authority_residency_pending.reset();
                residency_status =
                    GpuPaintPageResidencyTransitionStatus::Rejected;
            }
        }
    }

    const GpuPaintCanonicalPageBaseline current_baseline =
        page_owner->current_page_baseline();
    const GpuPaintCanonicalPageBaseline resident_baseline =
        render_mesh->paged_store_residency != nullptr ?
            render_mesh->paged_store_residency->staged_page_baseline() :
            GpuPaintCanonicalPageBaseline {};
    const bool owner_target_exact = owner_switched &&
        baseline_exact(current_baseline, target_baseline);
    const bool residency_target_exact =
        residency_status == GpuPaintPageResidencyTransitionStatus::Ready &&
        baseline_exact(resident_baseline, target_baseline);
    if (!owner_target_exact || !residency_target_exact || !prepare_annotation_baseline()) {
        // Before owner commit the old residency remains usable. After commit,
        // an unexpected final swap failure must quarantine every stale legacy
        // derivative and retry the exact Page target; never fall through to a
        // CPU snapshot which has not caught up yet.
        if (owner_switched) {
            gpu_paint_persistent_hierarchy_invalidate_renderer_qualification(
                render_mesh->persistent_hierarchy);
            gpu_paint_invalidate_committed_active_roots(*render_mesh);
            render_mesh->hover_frame_cache_valid = false;
            render_mesh->hover_frame_cache_adoption_receipt = {};
            stroke.preview_copy_required = true;
            stroke.preview_matches_committed = false;
            stroke.preview_commit_revision = 0u;
        }
        const bool proof_rejected = !gpu_paint_page_history_annotation_automatic_retry(annotation_admission);
        if (proof_rejected && !owner_switched)
            render_mesh->page_authority_residency_pending.reset(); // Only the private target; keep the visible predecessor.
        m_gpu_paint_page_history_navigation_pending = true;
        remember_transition(owner_switched);
        m_gpu_paint_history_reconcile_progress.terminal_proof_rejected = proof_rejected;
        m_gpu_paint_history_reconcile_retry_pending = !proof_rejected;
        m_schedule_update = !proof_rejected;
        m_parent.set_as_dirty();
        if (!proof_rejected) m_parent.request_extra_frame();
        PaintProfiling::log_info([&](auto& log) {
            const char* result = proof_rejected ? "annotation_baseline_rejected_owner_retained" :
                owner_switched ? "owner_switched_residency_not_ready_fail_closed" :
                residency_status ==
                        GpuPaintPageResidencyTransitionStatus::Pending ?
                    "residency_pending_owner_unchanged" :
                residency_status == GpuPaintPageResidencyTransitionStatus::Prepared ?
                    "residency_prepared_annotation_deferred_owner_unchanged" :
                    "residency_rejected_owner_unchanged";
            log << "phase=gpu_paint_page_history_fast_path"
                << " mesh_idx=" << target_mesh_index
                << " result=" << result
                << " direction="
                << sparse_hierarchy_history_direction_name(direction)
                << " snapshot_time=" << observed_snapshot_time
                << " commit_revision="
                << target_baseline.revision.commit_revision
                << " semantic_visible_hash="
                << target_baseline.semantic_identity.visible_hash
                << " target_page_authority="
                << PaintProfiling::bool_flag(target_baseline.page_authority)
                << " target_store_projection="
                << PaintProfiling::bool_flag(target_baseline.receipt &&
                       target_baseline.receipt->provenance() ==
                           GpuPaintCanonicalPageReceiptProvenance::CanonicalStoreProjection)
                << " owner_switched="
                << PaintProfiling::bool_flag(owner_switched)
                << " annotation_preparation=" << static_cast<unsigned>(annotation_admission)
                << " annotation_failure=" << annotation_failure
                << " annotation_source_commit_revision=" << annotation_preparation_report.source_revision.commit_revision
                << " annotation_predecessor_current_record=" << annotation_preparation_report.current_published_predecessor
                << " annotation_registry_status=" << static_cast<unsigned>(annotation_project_report.status)
                << " annotation_registry_core_status=" << static_cast<unsigned>(annotation_project_report.core_status)
                << " annotation_compatibility_status=" << gpu_paint_hierarchy_compatibility_status_name(annotation_compatibility_status)
                << " automatic_retry=" << PaintProfiling::bool_flag(!proof_rejected)
                << " cpu_store_mutated=0 model_annotation_mutated=0"
                << " selector_rebuild=0 gl_wait=0";
        });
        log_history_stage(proof_rejected ? "annotation_proof_rejected" : "target_pending");
        if (proof_rejected) {
            // One warning per rejected transition. The old Page is retained,
            // but this is error isolation, not a completed application Undo.
            wxGetApp().plater()->get_notification_manager()->push_notification(
                NotificationType::GpuPaintPreviewIncomplete,
                NotificationManager::NotificationLevel::WarningNotificationLevel,
                _u8L("The painting preview is incomplete. Your painting is retained."));
        }
        return true;
    }

    if (annotation_baseline_rebound) {
        // All payload allocation and exact checkpoint validation preceded the
        // Page epoch commit. No callback or allocation may separate these swaps.
        static_assert(std::is_nothrow_move_assignable<GpuPaintHierarchyCompatibilityOwner>::value,
            "History local annotation baseline commit must not throw");
        stroke.hierarchy_compatibility = std::move(private_compatibility);
        if (private_registry)
            gpu_paint_authority_project_registry(gpu_paint_annotation_target()).swap(*private_registry);
        stroke.model_annotation_timestamp = gpu_paint_target_annotation(*volumes[target_mesh_index]).timestamp();
        stroke.authority_annotation_token = stroke.hierarchy_compatibility.published_annotation_token();
        stroke.authority_annotation_token_valid = true;
        stroke.authority_annotation_token_volume_id = volumes[target_mesh_index]->id().id;
        stroke.authority_annotation_token_commit_revision =
            stroke.hierarchy_compatibility.published_barrier_token()->commit_revision;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_page_history_annotation_baseline result=rebound"
                << " target_checkpoint_exact=" << (private_registry ? 1 : 0)
                << " annotation_predecessor_only=" << (private_registry ? 0 : 1)
                << " mesh_idx=" << target_mesh_index << " snapshot_time=" << observed_snapshot_time
                << " commit_revision=" << target_baseline.revision.commit_revision
                << " source_commit_revision=" << annotation_preparation_report.source_revision.commit_revision
                << " predecessor_route=" << (annotation_preparation_report.annotation_receipt_only ?
                    "published_annotation_receipt" : annotation_preparation_report.current_published_predecessor ?
                    "current_published_record" : "historical_checkpoint")
                << " annotation_timestamp=" << stroke.model_annotation_timestamp
                << " annotation_token=" << stroke.authority_annotation_token
                << " cpu_store_materialized=0 model_mutated=0 history_owner_exact=1";
        });
    }

    // The Page owner and renderer now name the exact same immutable target.
    // Invalidate only older derived caches; invalidating the mesh hierarchy
    // here would also invalidate the newly installed Page residency.
    page_mesh_state->commit_revision =
        target_baseline.revision.commit_revision;
    page_mesh_state->domain_cell_states_authoritative = false;
    render_mesh->uploaded_domain_cell_states_exact = false;
    gpu_paint_persistent_hierarchy_invalidate_renderer_qualification(
        render_mesh->persistent_hierarchy);
    gpu_paint_invalidate_committed_active_roots(*render_mesh);
    render_mesh->hover_frame_cache_valid = false;
    render_mesh->hover_frame_cache_adoption_receipt = {};
    if (stroke.persistent_hierarchy_commit_handoff_pending)
        m_gpu_paint_stroke_pipeline->
            complete_persistent_hierarchy_commit_handoff(stroke);
    stroke.preview_copy_required = true;
    stroke.preview_matches_committed = false;
    stroke.preview_commit_revision = 0u;
    m_gpu_paint_page_history_navigation_pending = false;
    // Recheck every part: a restored Page may need a new CPU-consumer handoff,
    // while the original Store baseline already matches the loaded Model.
    m_gpu_paint_page_legacy_materialization_required =
        gpu_paint_page_compatibility_close_required();
    m_gpu_paint_history_reconcile_retry_pending = false;
    m_seed_fill_last_mesh_id = -1;
    const uint64_t i1_history_source_snapshot_time=uint64_t(m_gpu_paint_history_snapshot_time);
    m_gpu_paint_history_reconcile_progress = {};
    m_gpu_paint_history_snapshot_time = observed_snapshot_time;
    m_gpu_paint_history_snapshot_time_valid = true;
    wxGetApp().plater()->get_notification_manager()->clear_paint_operation_feedback();
    m_parent.set_as_dirty();
    m_parent.request_extra_frame();
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_page_history_fast_path"
            << " mesh_idx=" << target_mesh_index
            << " result=page_owner_and_residency_switched"
            << " direction="
            << sparse_hierarchy_history_direction_name(direction)
            << " snapshot_time=" << observed_snapshot_time
            << " commit_revision="
            << target_baseline.revision.commit_revision
            << " semantic_visible_hash="
            << target_baseline.semantic_identity.visible_hash
            << " target_page_authority="
            << PaintProfiling::bool_flag(target_baseline.page_authority)
            << " target_store_projection="
            << PaintProfiling::bool_flag(target_baseline.receipt &&
                   target_baseline.receipt->provenance() ==
                       GpuPaintCanonicalPageReceiptProvenance::CanonicalStoreProjection)
            << " history_size=" << page_owner->history_size()
            << " history_cursor=" << page_owner->history_cursor()
            << " resident_bytes="
            << (render_mesh->paged_store_residency != nullptr ?
                    render_mesh->paged_store_residency->resident_bytes() : 0u)
            << " cpu_store_mutated=0 model_annotation_mutated=0"
            << " selector_rebuild=0 phase1_rebuild=0 gl_wait=0";
        if (gpu_paint_i1_opted_in()) {
            try {
                log.imbue(std::locale::classic());
                const auto* actual_plater=wxGetApp().plater();
                const auto& active_stack=actual_plater->undo_redo_stack_active();
                const auto& actual_annotation=gpu_paint_target_annotation(*volumes[target_mesh_index]);
                const auto* published_barrier=stroke.hierarchy_compatibility.published_barrier_token();
                // The old source cursor was saved before assigning the target.
                // A published annotation can legitimately precede this Page;
                // record its actual commit rather than forcing target equality.
                log << " i1_history_schema=page_history_installed_v1"
                    << " i1_native_pid=" << gpu_paint_i1_hex(PaintProfiling::process_id()).data()
                    << " i1_source_snapshot_time=" << gpu_paint_i1_hex(i1_history_source_snapshot_time).data()
                    << " i1_target_snapshot_time=" << gpu_paint_i1_hex(uint64_t(observed_snapshot_time)).data()
                    << " i1_active_stack_identity=" << gpu_paint_i1_hex(uint64_t(reinterpret_cast<uintptr_t>(&active_stack))).data()
                    << " i1_active_stack_kind=" << (&active_stack==&actual_plater->undo_redo_stack_main()?"main":"gizmo")
                    << " i1_active_snapshot_time=" << gpu_paint_i1_hex(uint64_t(active_stack.active_snapshot_time())).data()
                    << " i1_project=" << gpu_paint_i1_hex(project_identity).data()
                    << " i1_object=" << gpu_paint_i1_hex(object_id).data()
                    << " i1_volume=" << gpu_paint_i1_hex(volumes[target_mesh_index]->id().id).data()
                    << " i1_annotation_target=" << unsigned(gpu_paint_annotation_target())
                    << " i1_source_mesh_owner=" << gpu_paint_i1_hex(uint64_t(reinterpret_cast<uintptr_t>(&volumes[target_mesh_index]->mesh()))).data()
                    << " i1_cached_source_mesh_owner=" << gpu_paint_i1_hex(uint64_t(reinterpret_cast<uintptr_t>(stroke.cpu_mesh))).data()
                    << " i1_source_tree_owner=" << gpu_paint_i1_hex(uint64_t(reinterpret_cast<uintptr_t>(stroke.cpu_chunk_tree))).data()
                    << " i1_source_mesh_hash=" << gpu_paint_i1_hex(stroke.authority_mesh_hash).data()
                    << " i1_source_mesh_revision=" << gpu_paint_i1_hex(stroke.mesh_revision).data()
                    << " i1_source_domain_revision=" << gpu_paint_i1_hex(stroke.domain_revision).data()
                    << " i1_source_facets=" << gpu_paint_i1_hex(stroke.source_facet_count).data()
                    << " i1_page_owner=" << gpu_paint_i1_hex(uint64_t(reinterpret_cast<uintptr_t>(page_owner.get()))).data()
                    << " i1_annotation_id=" << gpu_paint_i1_hex(actual_annotation.id().id).data()
                    << " i1_annotation_timestamp=" << gpu_paint_i1_hex(actual_annotation.timestamp()).data()
                    << " i1_annotation_empty=" << int(actual_annotation.empty())
                    << " i1_annotation_baseline_prepared=" << int(annotation_baseline_prepared)
                    << " i1_annotation_baseline_rebound=" << int(annotation_baseline_rebound)
                    << " i1_annotation_preparation_reason=" << annotation_failure
                    << " i1_annotation_current_published_predecessor=" << int(annotation_preparation_report.current_published_predecessor)
                    << " i1_annotation_compatibility_available=" << int(published_barrier!=nullptr)
                    << " i1_owner_target_exact=" << int(owner_target_exact)
                    << " i1_residency_target_exact=" << int(residency_target_exact)
                    << " i1_active_target_cursor_exact=" << int(active_stack.active_snapshot_time()==observed_snapshot_time);
                gpu_paint_i1_history_annotation_cache(log,stroke,volumes[target_mesh_index]->id().id,actual_annotation.timestamp());
                gpu_paint_i1_terminal_baseline(log,"history_target",target_baseline);
                if (published_barrier) {
                    log << " i1_published_annotation_token=" << gpu_paint_i1_hex(stroke.hierarchy_compatibility.published_annotation_token()).data()
                        << " i1_published_annotation_timestamp=" << gpu_paint_i1_hex(stroke.hierarchy_compatibility.published_annotation_timestamp()).data()
                        << " i1_annotation_barrier_version=" << published_barrier->barrier_version
                        << " i1_annotation_barrier_volume=" << gpu_paint_i1_hex(published_barrier->volume_id).data()
                        << " i1_annotation_barrier_mesh=" << gpu_paint_i1_hex(published_barrier->mesh_revision).data()
                        << " i1_annotation_barrier_domain=" << gpu_paint_i1_hex(published_barrier->domain_revision).data()
                        << " i1_annotation_barrier_commit=" << gpu_paint_i1_hex(published_barrier->commit_revision).data()
                        << " i1_annotation_barrier_store_logical=" << gpu_paint_i1_hex(published_barrier->store_logical_hash).data()
                        << " i1_annotation_barrier_hierarchy=" << gpu_paint_i1_hex(published_barrier->hierarchy_hash).data()
                        << " i1_annotation_barrier_plan=" << gpu_paint_i1_hex(published_barrier->materialization_plan_hash).data()
                        << " i1_annotation_barrier_facets=" << gpu_paint_i1_hex(published_barrier->facet_count).data()
                        << " i1_annotation_barrier_selector_bits=" << gpu_paint_i1_hex(published_barrier->selector_bit_count).data()
                        << " i1_annotation_barrier_input=" << gpu_paint_i1_hex(published_barrier->input_hash).data();
                }
                log << " i1_history_fields_complete=1 I1_verified=0 acceptance_complete=0";
            } catch (...) {
                // Missing/partial evidence never changes actual paint/history.
            }
        }
    });
    log_history_stage("target_switched");
    schedule_gpu_paint_page_preparation(static_cast<int>(target_mesh_index));
    log_history_stage("preparation_scheduled");
    return true;
}

bool GLGizmoPainterBase::reconcile_gpu_height_group(const std::vector<const ModelVolume*>& volumes,
    const GpuPaintApplicationHistoryProof& proof, size_t observed, bool undo)
{
    using Status = GpuPaintPageResidencyTransitionStatus;
    using Direction = GpuPaintCanonicalStoreHistoryDirection;
    using Admission = GpuPaintHierarchyCompatibilityAdmission;
    struct Part {
        int index;
        GpuPaintCanonicalPageBaseline target;
        GpuPaintHierarchyCompatibilityOwner compatibility;
        bool rebound = false;
    };
    auto defer = [&](bool rejected) {
        m_gpu_paint_page_history_navigation_pending = true;
        m_gpu_paint_history_reconcile_progress.terminal_proof_rejected = rejected;
        m_gpu_paint_history_reconcile_retry_pending = !rejected;
        if (rejected) {
            for (size_t j = 0; j < volumes.size(); ++j)
                m_gpu_paint_resources->mesh(int(j))->page_authority_residency_pending.reset();
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_multipart_history result=rejected snapshot=" << observed;
            });
        }
        m_parent.set_as_dirty();
        m_parent.request_extra_frame();
        return true;
    };

    std::vector<Part> parts;
    std::unique_ptr<GpuPaintAuthorityProjectRegistry> registry;
    try {
        GpuPaintCanonicalPageBatch batch;
        parts.reserve(proof.companions.size() + 1u);
        for (size_t j = 0; j < volumes.size(); ++j) {
            const auto* volume = volumes[j];
            const auto id = volume->id().id;
            if (id != proof.volume_id &&
                std::find(proof.companions.begin(), proof.companions.end(), id) == proof.companions.end()) continue;
            auto& part = parts.emplace_back();
            part.index = int(j);
            auto& stroke = m_gpu_paint_stroke_resources[j];
            auto& render = *stroke.render_mesh_resources;
            const auto owner = render.paged_store_residency ?
                render.paged_store_residency->canonical_store_owner() : nullptr;
            if (!owner || !m_cpu_facet_state_mirror->mesh(int(j)) ||
                !batch.navigate(owner, undo ? Direction::Undo : Direction::Redo, part.target) ||
                part.target.revision.mesh_revision != render.mesh_revision ||
                part.target.revision.domain_revision != render.domain_revision ||
                part.target.root_count != render.source_facet_count) return defer(true);

            const auto status = m_gpu_paint_stroke_pipeline->stage_or_poll_page_authority_residency(
                render, stroke, part.target, part.target.revision, render.page_authority_residency_pending,
                true, gpu_height_sibling_bytes(j));
            if (status == Status::Pending) return defer(false);
            if (status != Status::Prepared || !render.page_authority_residency_pending) return defer(true);

            const auto& annotation = gpu_paint_target_annotation(*volume);
            if (stroke.hierarchy_compatibility.has_published_compatibility() &&
                stroke.hierarchy_compatibility.published_annotation_timestamp() == annotation.timestamp() &&
                stroke.hierarchy_compatibility.published_annotation_matches(annotation)) continue;

            // Each rebind starts with the preceding private registry so the
            // second part cannot overwrite the first part's restored proof.
            GpuPaintAuthorityModelVolumeKey key;
            key.annotation_target = gpu_paint_annotation_target();
            key.project_identity = m_gpu_paint_history_project_identity;
            key.object_id = m_gpu_paint_history_object_id;
            key.volume_id = id;
            key.mesh_hash = stroke.authority_mesh_hash;
            GpuPaintPageHistoryAnnotationPreparationReport prepared;
            GpuPaintAuthorityProjectReport project;
            GpuPaintHierarchyCompatibilityReport compatibility;
            std::unique_ptr<GpuPaintAuthorityProjectRegistry> next;
            const auto admission = gpu_paint_prepare_page_history_annotation_baseline(
                registry ? *registry : gpu_paint_authority_project_registry(key.annotation_target),
                key, owner, part.target, *volume, stroke.authority_mesh_identity, annotation.timestamp(),
                stroke.hierarchy_compatibility, part.compatibility, next, prepared, project, compatibility);
            if (admission != Admission::Ready) return defer(admission != Admission::Deferred);
            part.rebound = prepared.baseline_rebound;
            if (next) registry = std::move(next);
        }
        if (parts.size() != proof.companions.size() + 1u ||
            !batch.commit([] { return true; })) return defer(true);
    } catch (...) { return defer(true); }

    for (auto& part : parts) {
        auto& render = *m_gpu_paint_resources->mesh(part.index);
        render.paged_store_residency.swap(render.page_authority_residency_pending);
    }
    if (registry) gpu_paint_authority_project_registry(gpu_paint_annotation_target()).swap(*registry);
    for (auto& part : parts) {
        auto& stroke = m_gpu_paint_stroke_resources[part.index];
        stroke.render_mesh_resources->page_authority_residency_pending.reset();
        reset_sparse_hierarchy_history_materialization(stroke);
        if (part.rebound) {
            const auto& volume = *volumes[part.index];
            stroke.hierarchy_compatibility = std::move(part.compatibility);
            stroke.model_annotation_timestamp = gpu_paint_target_annotation(volume).timestamp();
            stroke.authority_annotation_token = stroke.hierarchy_compatibility.published_annotation_token();
            stroke.authority_annotation_token_valid = true;
            stroke.authority_annotation_token_volume_id = volume.id().id;
            stroke.authority_annotation_token_commit_revision =
                stroke.hierarchy_compatibility.published_barrier_token()->commit_revision;
        }
        install_gpu_height_part(part.index, part.target.revision.commit_revision);
    }
    m_gpu_paint_page_history_navigation_pending = false;
    m_gpu_paint_page_legacy_materialization_required = gpu_paint_page_compatibility_close_required();
    m_gpu_paint_history_reconcile_retry_pending = false;
    m_gpu_paint_history_reconcile_progress = {};
    m_gpu_paint_history_snapshot_time = observed;
    m_gpu_paint_history_snapshot_time_valid = true;
    wxGetApp().plater()->get_notification_manager()->clear_paint_operation_feedback();
    m_seed_fill_last_mesh_id = -1;
    m_parent.set_as_dirty();
    m_parent.request_extra_frame();
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_multipart_history result=switched snapshot=" << observed
            << " parts=" << parts.size() << " undo=" << undo;
    });
    schedule_gpu_paint_page_preparation(parts.front().index);
    return true;
}

bool GLGizmoPainterBase::reconcile_gpu_paint_history_after_model_reload(
    bool undo_redo_serialization)
{
    if (undo_redo_serialization) {
        cancel_gpu_paint_page_preparation("model_history_reload");
        cancel_gpu_paint_idle_cold_history("model_history_reload");
    }
    const GpuPaintHierarchyRolloutStage hierarchy_stage =
        gpu_paint_requested_hierarchy_rollout_stage();
    const bool hierarchy_preview_requested =
        gpu_paint_hierarchy_authority_enabled(hierarchy_stage);
    const bool hierarchy_authority_requested =
        gpu_paint_hierarchy_authority_enabled(hierarchy_stage);
    const size_t observed_history_snapshot_time =
        wxGetApp().plater() != nullptr ?
            wxGetApp().plater()->get_active_snapshot_time() : 0u;
    SparseHierarchyHistoryDirection application_history_direction =
        SparseHierarchyHistoryDirection::None;
    if ((undo_redo_serialization ||
         m_gpu_paint_history_reconcile_retry_pending) &&
        m_gpu_paint_history_snapshot_time_valid) {
        if (observed_history_snapshot_time <
            m_gpu_paint_history_snapshot_time) {
            application_history_direction =
                SparseHierarchyHistoryDirection::Undo;
        } else if (observed_history_snapshot_time >
                   m_gpu_paint_history_snapshot_time) {
            application_history_direction =
                SparseHierarchyHistoryDirection::Redo;
        }
    }
    ModelObject* history_object =
        m_c->selection_info() != nullptr ?
            m_c->selection_info()->model_object() : nullptr;
    if (hierarchy_authority_requested && history_object == nullptr)
        return false;

    const int8_t application_history_direction_code =
        application_history_direction ==
                SparseHierarchyHistoryDirection::Undo ? -1 :
        application_history_direction ==
                SparseHierarchyHistoryDirection::Redo ? 1 : 0;
    const uint64_t history_project_identity =
        history_object != nullptr && history_object->get_model() != nullptr ?
            history_object->get_model()->id().id : 0u;
    const uint64_t history_object_id =
        history_object != nullptr ? history_object->id().id : 0u;
    if (m_gpu_paint_history_reconcile_progress.transition_valid &&
        (m_gpu_paint_history_reconcile_progress.source_snapshot_time !=
             m_gpu_paint_history_snapshot_time ||
         m_gpu_paint_history_reconcile_progress.observed_snapshot_time !=
             observed_history_snapshot_time ||
         m_gpu_paint_history_reconcile_progress.direction !=
             application_history_direction_code ||
         m_gpu_paint_history_reconcile_progress.project_identity !=
             history_project_identity ||
         m_gpu_paint_history_reconcile_progress.object_id !=
             history_object_id)) {
        // A retry receipt is scoped to one exact project/object/cursor move.
        // A repeated serialization notification for the same tuple must retain
        // it, while a different cursor/direction/owner proves a new transition
        // and discards the old consumed-volume marker.
        m_gpu_paint_history_reconcile_progress = {};
    }
    if (!m_gpu_paint_history_reconcile_progress.transition_valid &&
        application_history_direction !=
            SparseHierarchyHistoryDirection::None) {
        // Arm the scalar transition receipt before any producer cancellation,
        // lane wait, or exact materialization can defer. data_changed(true)
        // uses the same tuple to distinguish a duplicate notification from a
        // genuinely newer Undo/Redo while this request is still in flight.
        m_gpu_paint_history_reconcile_progress.transition_valid = true;
        m_gpu_paint_history_reconcile_progress.source_snapshot_time =
            m_gpu_paint_history_snapshot_time;
        m_gpu_paint_history_reconcile_progress.observed_snapshot_time =
            observed_history_snapshot_time;
        m_gpu_paint_history_reconcile_progress.direction =
            application_history_direction_code;
        m_gpu_paint_history_reconcile_progress.project_identity =
            history_project_identity;
        m_gpu_paint_history_reconcile_progress.object_id = history_object_id;
    }

    bool history_render_quarantined = false;
    const auto quarantine_history_render_state = [&]() {
        if (history_render_quarantined || !hierarchy_preview_requested)
            return;
        history_render_quarantined = true;
        size_t renderer_count = 0u;
        size_t handoff_count = 0u;
        if (m_gpu_paint_resources != nullptr) {
            for (size_t mesh_index = 0u;
                 mesh_index < m_gpu_paint_resources->mesh_count();
                 ++mesh_index) {
                GpuPaintMeshResources* render_mesh =
                    m_gpu_paint_resources->mesh(
                        static_cast<int>(mesh_index));
                if (render_mesh == nullptr)
                    continue;
                gpu_paint_invalidate_mesh_hierarchy(*render_mesh);
                gpu_paint_invalidate_committed_active_roots(*render_mesh);
                ++renderer_count;
            }
        }
        if (m_gpu_paint_stroke_pipeline != nullptr) {
            for (GpuPaintStrokeMeshResources& stroke :
                 m_gpu_paint_stroke_resources) {
                if (!stroke.persistent_hierarchy_commit_handoff_pending)
                    continue;
                m_gpu_paint_stroke_pipeline->
                    complete_persistent_hierarchy_commit_handoff(stroke);
                ++handoff_count;
            }
        }
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_hierarchy_history_render_quarantine"
                << " renderer_count=" << renderer_count
                << " commit_handoff_retired_count=" << handoff_count
                << " committed_active_roots_invalidated=1"
                << " synchronous_wait=0";
        });
    };

    const bool application_history_navigation_in_progress =
        undo_redo_serialization ||
        application_history_direction != SparseHierarchyHistoryDirection::None ||
        m_gpu_paint_history_reconcile_progress.transition_valid;
    if (application_history_navigation_in_progress)
        quarantine_history_render_state();

    if (hierarchy_authority_requested &&
        (undo_redo_serialization ||
         m_gpu_paint_history_reconcile_retry_pending)) {
        bool waiting_for_cancelled_producer = false;
        size_t cancelled_producer_count = 0u;
        for (size_t mesh_index = 0u;
             mesh_index < m_gpu_paint_stroke_resources.size();
             ++mesh_index) {
            GpuPaintStrokeMeshResources& stroke =
                m_gpu_paint_stroke_resources[mesh_index];
            if (undo_redo_serialization && history_object != nullptr &&
                history_object->get_model() != nullptr &&
                stroke.authority_mesh_hash_valid &&
                stroke.authority_mesh_hash != 0u) {
                ModelVolume* volume = history_model_part_volume(
                    history_object, mesh_index);
                if (volume == nullptr ||
                    stroke.authority_mesh_hash_volume_id != volume->id().id)
                    return false;

                // Undo/Redo has already replaced the Model annotation. Cancel
                // a project-owned producer before waiting on the common keyed
                // lane; otherwise an off-gizmo producer for the preceding
                // revision can consume several seconds before History gets a
                // chance to start its exact target projection.
                GpuPaintAuthorityModelVolumeKey key;
                key.annotation_target = gpu_paint_annotation_target();
                key.project_identity = history_object->get_model()->id().id;
                key.object_id = history_object->id().id;
                key.volume_id = volume->id().id;
                key.mesh_hash = stroke.authority_mesh_hash;
                gpu_paint_invalidate_project_compatibility(key);
                stroke.hierarchy_compatibility_lane_wait.reset();
                if (!gpu_paint_capture_hierarchy_compatibility_lane(
                        key.volume_id, key.mesh_hash,
                        stroke.hierarchy_compatibility_lane_wait))
                    return false;
            }
            // A candidate for the pre-history Store must never cross the Model
            // publication boundary after Undo/Redo loaded a different
            // annotation. It owns only a private derived value, so retirement
            // is allocation-free and leaves both authorities unchanged.
            stroke.hierarchy_compatibility_pending.reset();
            stroke.hierarchy_compatibility_auto_publish_suppressed = false;
            if (stroke.hierarchy_compatibility_history_materialization.valid()) {
                GpuPaintHierarchyCompatibilityMaterializationSnapshot
                    history_observation;
                const GpuPaintHierarchyCompatibilityPrewarmStatus
                    history_status =
                        gpu_paint_poll_hierarchy_compatibility_materialization(
                            stroke
                                .hierarchy_compatibility_history_materialization,
                            history_observation);
                if (history_status ==
                    GpuPaintHierarchyCompatibilityPrewarmStatus::Running) {
                    if (undo_redo_serialization)
                        stroke
                            .hierarchy_compatibility_history_materialization
                            .request_cancel();
                    // A normal retry owns this exact producer and must only
                    // poll it. A new Undo/Redo has requested cancellation, but
                    // also retains the handle until the shared lane is free.
                    waiting_for_cancelled_producer = true;
                    ++cancelled_producer_count;
                } else if (undo_redo_serialization) {
                    reset_sparse_hierarchy_history_materialization(stroke);
                }
            }
            if (stroke.hierarchy_compatibility_lane_wait.valid()) {
                const GpuPaintHierarchyCompatibilityLaneStatus lane_status =
                    gpu_paint_poll_hierarchy_compatibility_lane(
                        stroke.hierarchy_compatibility_lane_wait);
                if (lane_status ==
                    GpuPaintHierarchyCompatibilityLaneStatus::Busy) {
                    waiting_for_cancelled_producer = true;
                    ++cancelled_producer_count;
                } else {
                    // Invalid is a failed observation, not evidence that a
                    // producer still owns the lane. Drop the ticket so a rare
                    // system error cannot trap history reconciliation forever.
                    stroke.hierarchy_compatibility_lane_wait.reset();
                }
            }
            if (!stroke.hierarchy_compatibility_materialization.valid())
                continue;
            GpuPaintHierarchyCompatibilityMaterializationSnapshot observation;
            const GpuPaintHierarchyCompatibilityPrewarmStatus status =
                gpu_paint_poll_hierarchy_compatibility_materialization(
                    stroke.hierarchy_compatibility_materialization,
                    observation);
            if (status ==
                GpuPaintHierarchyCompatibilityPrewarmStatus::Running) {
                stroke.hierarchy_compatibility_materialization
                    .request_cancel();
                waiting_for_cancelled_producer = true;
                ++cancelled_producer_count;
            } else {
                // Ready/Failed is published only after the worker has released
                // the keyed lane, so it is now safe for the owner thread to
                // retire this obsolete generation and perform exact history
                // reconciliation once.
                stroke.hierarchy_compatibility_materialization.reset();
            }
        }
        if (waiting_for_cancelled_producer) {
            m_gpu_paint_history_reconcile_retry_pending = true;
            m_parent.set_as_dirty();
            m_parent.request_extra_frame();
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_hierarchy_history_reconcile"
                    << " result=deferred"
                    << " reason=history_waiting_for_producer_cancel"
                    << " producer_count=" << cancelled_producer_count
                    << " phase1_rebuild=0"
                    << " authority_retained=1"
                    << " gui_materialization=0";
            });
            return true;
        }
        m_gpu_paint_history_reconcile_retry_pending = false;
    }

    // Page history navigation is handled separately. Other Model reloads use
    // the ordinary selector/resource rebuild from the loaded annotation.
    return false;
}

void GLGizmoPainterBase::close_gpu_paint_transaction_state()
{
    const bool page_was_published = m_gpu_paint_finalization_page_authority_published;
    clear_gpu_paint_queue();
    reset_gpu_paint_working_preview_tick();
    ++m_gpu_paint_callback_generation;
    if (m_gpu_paint_callback_generation == 0u)
        ++m_gpu_paint_callback_generation;
    m_gpu_paint_compatibility_publish_queued = false;
    m_gpu_paint_history_reconcile_retry_queued = false;
    m_gpu_paint_page_history_navigation_pending = false;
    m_gpu_paint_history_reconcile_retry_pending = false;
    m_gpu_paint_history_reconcile_progress = {};
    if (m_gpu_paint_finalization_page_authority_published && m_gpu_paint_stroke_session.active) {
        // Prepublication can precede Working cleanup by one queued callback.
        m_gpu_paint_finalization_state = GpuPaintFinalizationState::CommitQueued;
        complete_gpu_paint_finalization(m_gpu_paint_finalization_stroke_id);
    }
    const bool durability_needed = gpu_paint_finalization_needs_durable_history(
        m_gpu_paint_finalization_state, m_gpu_paint_finalization_page_authority_published,
        m_gpu_paint_finalization_commit_result);
    if ((page_was_published || durability_needed) &&
        (!m_gpu_paint_finalization_commit_result || m_gpu_paint_stroke_session.active)) {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_finalization result=forced_close_failed_closed"
                << " stroke_id=" << m_gpu_paint_finalization_stroke_id
                << " reason=authority_cleanup_not_verified"
                << " complete_frame_ack=" << m_gpu_paint_finalization_complete_frame_ack
                << " authority_retained=1 undo_snapshot_created=0 forced_teardown=1";
        });
    } else if (durability_needed) {
        // Authority publication is the irreversible transaction boundary. A
        // gizmo-close event may run between the two queued GUI phases, but it
        // must not cancel the already-published Store before its Model/undo
        // projection is made durable. Complete only this owner-thread phase
        // synchronously while selectors and the derived gizmo still exist.
        // This forced teardown follows the existing durability exception;
        // ordinary Undo/exit still waits for a complete current-value frame.
        // Unpublished Draining/CommitQueued work remains cancellable below.
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_finalization result=forced_close_durability"
                << " stroke_id=" << m_gpu_paint_finalization_stroke_id
                << " complete_frame_ack=" << m_gpu_paint_finalization_complete_frame_ack
                << " authority_retained=1 forced_teardown=1";
        });
        m_gpu_paint_finalization_state =
            GpuPaintFinalizationState::ModelUpdateDispatchQueued;
        complete_gpu_paint_finalization(
            m_gpu_paint_finalization_stroke_id);
    }
    reset_gpu_paint_finalization();
    const bool cancelled_working_stroke = m_gpu_paint_stroke_session.active;
    if (cancelled_working_stroke) {
        accumulate_gpu_preview_stroke_profile(m_gpu_paint_stroke_session);
        cancel_gpu_paint_preview_stroke();
        if (m_paint_stroke_active)
            finish_stroke_profile("gizmo_close_cancel", 0u);
    }
    m_button_down = Button::None;
    m_last_mouse_click = Vec2d::Zero();

    // Keep canonical/history owners for reopen, but retire optional screen
    // images when this painter closes. This module runs with the GL context
    // current; no model-sized allocation or authority value is released here.
    if (m_gpu_paint_renderer && m_gpu_paint_resources)
        for (size_t idx = 0; idx < m_gpu_paint_resources->mesh_count(); ++idx)
            if (auto* mesh = m_gpu_paint_resources->mesh(static_cast<int>(idx)))
                m_gpu_paint_renderer->release_page_height_snapshot(*mesh);

    // A committed Store may still have one exact legacy projection running on
    // the detached worker. Phase-1 render heartbeats stop as soon as this gizmo
    // becomes Off, so leaving the move-only handle here strands a successful
    // result indefinitely (the observed close-vs-worker race was only 46 ms).
    // Transfer it to the project-lifetime CPU coordinator before selectors are
    // cleared by on_shutdown(). The coordinator copies only shared immutable
    // topology and a history-free Store view; no hierarchy scan, legacy
    // materialization, GL work, or authority mutation occurs at close.
    size_t compatibility_handoff_count = 0u;
    size_t compatibility_handoff_rejected = 0u;
    bool project_store_available = false;
    ModelObject* object =
        m_c != nullptr && m_c->selection_info() != nullptr ?
            m_c->selection_info()->model_object() : nullptr;
    Model* model = object != nullptr ? object->get_model() : nullptr;
    if (model != nullptr) {
        size_t mesh_index = 0u;
        for (ModelVolume* volume : object->volumes) {
            if (volume == nullptr || !volume->is_model_part())
                continue;
            if (mesh_index >= m_gpu_paint_stroke_resources.size())
                break;
            GpuPaintStrokeMeshResources& resources =
                m_gpu_paint_stroke_resources[mesh_index++];
            if (!resources.sparse_hierarchy_store.initialized ||
                !resources.authority_mesh_hash_valid ||
                resources.authority_mesh_hash == 0u ||
                resources.authority_mesh_hash_volume_id != volume->id().id)
                continue;
            project_store_available = true;
            if (!resources.hierarchy_compatibility_materialization.valid() &&
                resources.hierarchy_compatibility_pending == nullptr)
                continue;

            GpuPaintAuthorityModelVolumeKey key;
            key.annotation_target = gpu_paint_annotation_target();
            key.project_identity = model->id().id;
            key.object_id = object->id().id;
            key.volume_id = volume->id().id;
            key.mesh_hash = resources.authority_mesh_hash;
            if (gpu_paint_handoff_compatibility_to_project(
                    key, resources.sparse_hierarchy_store,
                    resources.hierarchy_compatibility,
                    resources.hierarchy_compatibility_materialization,
                    resources.hierarchy_compatibility_pending)) {
                ++compatibility_handoff_count;
                resources.hierarchy_compatibility_auto_publish_suppressed =
                    false;
            } else {
                ++compatibility_handoff_rejected;
            }
        }
    }
    // A candidate that completed while a newer paint session was active was
    // intentionally held at project scope. Closing is the safe point to arm
    // its GUI-thread legacy publication again.
    gpu_paint_resume_project_compatibility_publication();
    if (project_store_available) {
        // Guarantee an ordinary-scene frame after the gizmo state becomes Off.
        // That frame renders the already-committed project Store immediately;
        // it does not wait for the transferred legacy projection.
        m_parent.set_as_dirty();
        m_parent.request_extra_frame();
    }
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_store_close_flush"
            << " result=complete"
            << " committed_queue=synchronous"
            << " cancelled_working_stroke=" << PaintProfiling::bool_flag(cancelled_working_stroke)
            << " compatibility_handoff_count="
            << compatibility_handoff_count
            << " compatibility_handoff_rejected="
            << compatibility_handoff_rejected
            << " project_store_available="
            << PaintProfiling::bool_flag(project_store_available);
    });
}

} // namespace Slic3r::GUI
