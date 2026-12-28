// Speculative Page consumer preparation. Only the normal close path publishes.
#include "slic3r/GUI/Gizmos/GLGizmoPainterBase.hpp"
#include "PagePreparationPolicy.hpp"
#include "BackgroundPreparation.hpp"
#include "CompatibilityProjectCoordinator.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/Gizmos/GLGizmosCommon.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/PagedStoreResidency.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/PaintProfiling.hpp"
#include <chrono>
#include <array>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <future>
#include <mutex>
#include <thread>

namespace Slic3r::GUI {
namespace {
// Accessed only by the GUI thread. Workers retain the token, never this weak
// pointer, so cancelling a handle cannot admit a second still-retiring job.
std::weak_ptr<const void> preparation_slot;
constexpr uint64_t quiet_us = 1'000'000u;
constexpr uint64_t prerequisite_wait_us = 30'000'000u;
constexpr size_t max_root_scratch_nodes = 512u * 1024u;

uint64_t optional_store_retention_limit(uint64_t total_bytes) noexcept
{
    const char* value = std::getenv("CREALITY_GPU_PAINT_OPTIONAL_STORE_MIB");
    if (value && *value) {
        uint64_t mib = 0;
        const char* end = value + std::strlen(value);
        const auto parsed = std::from_chars(value, end, mib);
        // Zero disables optional projection. 4096 restores the old retained
        // ceiling; mandatory close and the existing 4 GiB peak stay unchanged.
        if (parsed.ec == std::errc{} && parsed.ptr == end)
            return std::min(mib, uint64_t(4096u)) << 20u;
    }
    return gpu_paint_page_preparation_store_retention_limit(total_bytes);
}

// Pure CPU payload. A cancelled optional value may own a large Store and
// packed annotation; their destruction must not run in the next mouse event.
struct PagePreparationRetirement {
    // Destroy after the actual payloads, keeping the global lane unavailable.
    std::shared_ptr<const void> slot;
    GpuPaintCanonicalPageBaseline baseline;
    std::shared_ptr<const GpuPaintCanonicalStoreValue> page_value;
    std::shared_ptr<const TriangleMesh> mesh;
    std::unique_ptr<GpuPaintSparseHierarchyStoreOwner> store;
    std::unique_ptr<GpuPaintHierarchyCompatibilityCandidate> candidate;
    GpuPaintHierarchyCompatibilityMaterializationTask materialization;
    // The typed derived owner below retires the future before this base.
};

// Worker-owned counters only. Admission is recorded by the individual warm
// call, never inferred from concurrent process-cache statistics.
struct PagePreparationFragmentDiagnostics {
    SurfacePaintCompatibilityResidentFacetHintStatus hint_status =
        SurfacePaintCompatibilityResidentFacetHintStatus::InvalidInput;
    uint64_t hint_count = 0u, hint_examined_entries = 0u, hint_bytes = 0u, hint_us = 0u;
    bool hint_completed = false;
    SurfacePaintCompatibilityRootWarmReport warm;
    SurfacePaintCompatibilityFragmentCacheAuditReport audit;
    static constexpr size_t outcome_count =
        size_t(SurfacePaintCompatibilityRootWarmOutcome::ProofRejected) + 1u;
    std::array<uint64_t, outcome_count> outcomes{};
    uint64_t resident_warm_calls = 0u, resident_stored_roots = 0u, resident_stored_nodes = 0u;
    uint64_t resident_exact_roots = 0u, resident_exact_nodes = 0u, default_uniform_refreshes = 0u;
    uint64_t metadata_refresh_calls = 0u, metadata_refresh_incomplete = 0u;
    uint64_t kind_resolution_records_skipped = 0u;

    // Count-only retirement runs before optional decode. Classify its unknown
    // diagnostics only when the same current root has subsequently been folded.
    void classify_metadata(const SurfacePaintCompatibilityFragmentCacheAuditCount& resolved,
        uint64_t current_nodes, uint32_t facet, SurfacePaintHierarchyNodeKind kind) noexcept {
        auto& known = kind == SurfacePaintHierarchyNodeKind::Uniform ?
            audit.count_changed_now_uniform : audit.count_changed_now_mixed;
        known.roots += resolved.roots; known.nodes += resolved.nodes; known.bytes += resolved.bytes;
        audit.count_changed_kind_unknown.roots -= resolved.roots;
        audit.count_changed_kind_unknown.nodes -= resolved.nodes;
        audit.count_changed_kind_unknown.bytes -= resolved.bytes;
        audit.count_changed_unknown_current_nodes -= current_nodes;
        auto& nodes = kind == SurfacePaintHierarchyNodeKind::Uniform ?
            audit.count_changed_uniform_current_nodes : audit.count_changed_mixed_current_nodes;
        nodes += current_nodes;
        for (uint32_t i = 0u; i < audit.count_changed_sample_count; ++i) {
            auto& sample = audit.count_changed_samples[i];
            if (sample.facet == facet && !sample.current_kind_known) {
                sample.current_kind = kind; sample.current_kind_known = true;
            }
        }
    }

    void observe(const SurfacePaintCompatibilityRootWarmReport& call,
        const SurfacePaintCompatibilityFragmentCacheAuditReport& examined,
        bool resident) noexcept {
        if (call.calls) { warm.outcome = call.outcome; warm.facet = call.facet; }
        warm.cancelled = warm.cancelled || call.cancelled;
        warm.calls += call.calls; warm.uniform_calls += call.uniform_calls;
        warm.mixed_calls += call.mixed_calls; warm.current_nodes += call.current_nodes;
        warm.exact_reused_roots += call.exact_reused_roots;
        warm.exact_reused_nodes += call.exact_reused_nodes;
        warm.stored_roots += call.stored_roots; warm.stored_nodes += call.stored_nodes;
        if (size_t(call.outcome) < outcomes.size()) outcomes[size_t(call.outcome)] += call.calls;
        if (resident) {
            resident_warm_calls += call.calls;
            resident_stored_roots += call.stored_roots; resident_stored_nodes += call.stored_nodes;
            resident_exact_roots += call.exact_reused_roots; resident_exact_nodes += call.exact_reused_nodes;
        }
        const auto add = [](auto& total, const auto& delta) {
            total.roots += delta.roots; total.nodes += delta.nodes; total.bytes += delta.bytes;
        };
        audit.valid_input = audit.valid_input || examined.valid_input;
        audit.cancelled = audit.cancelled || examined.cancelled;
        audit.compared_nodes += examined.compared_nodes; audit.elapsed_us += examined.elapsed_us;
        audit.retired_leased_bytes += examined.retired_leased_bytes;
        audit.retire_raced_roots += examined.retire_raced_roots;
        add(audit.examined, examined.examined); add(audit.exact_match, examined.exact_match);
        add(audit.missing_root, examined.missing_root);
        add(audit.node_count_changed, examined.node_count_changed);
        add(audit.key_changed, examined.key_changed); add(audit.kind_changed, examined.kind_changed);
        add(audit.state_changed, examined.state_changed); add(audit.retired, examined.retired);
        add(audit.scope_skipped, examined.scope_skipped); add(audit.non_root_skipped, examined.non_root_skipped);
        add(audit.count_changed_now_uniform, examined.count_changed_now_uniform);
        add(audit.count_changed_now_mixed, examined.count_changed_now_mixed);
        add(audit.count_changed_kind_unknown, examined.count_changed_kind_unknown);
        add(audit.count_only_unchanged, examined.count_only_unchanged);
        audit.count_changed_unknown_current_nodes += examined.count_changed_unknown_current_nodes;
        audit.count_changed_current_nodes += examined.count_changed_current_nodes;
        audit.count_changed_uniform_current_nodes += examined.count_changed_uniform_current_nodes;
        audit.count_changed_mixed_current_nodes += examined.count_changed_mixed_current_nodes;
        for (uint32_t i = 0u; i < examined.count_changed_sample_count &&
            audit.count_changed_sample_count < audit.count_changed_samples.size(); ++i)
            audit.count_changed_samples[audit.count_changed_sample_count++] = examined.count_changed_samples[i];
    }
};

template<class Log>
void log_preparation_fragment_diagnostics(Log& log, const GpuPaintPageMaterializationReport& report,
    const PagePreparationFragmentDiagnostics& diagnostics) {
    const auto& warm = diagnostics.warm;
    const auto& audit = diagnostics.audit;
    log << " resident_hint_status=" << surface_paint_compatibility_resident_facet_hint_status_name(diagnostics.hint_status)
        << " resident_hint_count=" << diagnostics.hint_count
        << " resident_hint_examined_entries=" << diagnostics.hint_examined_entries
        << " resident_hint_bytes=" << diagnostics.hint_bytes << " resident_hint_us=" << diagnostics.hint_us
        << " resident_hint_completed=" << diagnostics.hint_completed
        << " resident_total=" << report.root_fragment_resident_total
        << " resident_cursor=" << report.root_fragment_resident_cursor
        << " resident_metadata_cursor=" << report.root_fragment_resident_metadata_cursor
        << " resident_metadata_visited=" << report.root_fragment_resident_metadata_visited
        << " resident_visited=" << report.root_fragment_resident_visited
        << " resident_metadata_uniform=" << report.root_fragment_resident_metadata_uniform
        << " resident_metadata_mixed=" << report.root_fragment_resident_metadata_mixed
        << " resident_metadata_calls=" << report.root_fragment_resident_metadata_calls
        << " resident_metadata_succeeded=" << report.root_fragment_resident_metadata_succeeded
        << " resident_projected=" << report.root_fragment_resident_projected
        << " resident_consumer_calls=" << report.root_fragment_resident_consumer_calls
        << " resident_consumer_succeeded=" << report.root_fragment_resident_consumer_succeeded
        << " consumer_calls=" << report.root_fragment_consumer_calls
        << " consumer_succeeded=" << report.root_fragment_consumer_succeeded
        << " current_root_kind=" << (report.root_fragment_current_kind == 1u ? "uniform" :
            report.root_fragment_current_kind == 3u ? "mixed" : "unknown")
        << " current_root_kind_code=" << report.root_fragment_current_kind
        << " current_root_state=" << report.root_fragment_current_state
        << " current_root_nodes=" << report.root_fragment_current_node_count
        << " current_root_resident_phase=" << report.root_fragment_current_resident_phase
        << " compatibility_warm_calls=" << warm.calls
        << " compatibility_warm_uniform_calls=" << warm.uniform_calls
        << " compatibility_warm_mixed_calls=" << warm.mixed_calls
        << " compatibility_warm_current_nodes=" << warm.current_nodes
        << " compatibility_warm_stored_roots=" << warm.stored_roots
        << " compatibility_warm_stored_nodes=" << warm.stored_nodes
        << " compatibility_warm_exact_roots=" << warm.exact_reused_roots
        << " compatibility_warm_exact_nodes=" << warm.exact_reused_nodes
        << " compatibility_warm_last_outcome=" << surface_paint_compatibility_root_warm_outcome_name(warm.outcome)
        << " compatibility_warm_last_facet=" << warm.facet
        << " resident_warm_calls=" << diagnostics.resident_warm_calls
        << " resident_stored_roots=" << diagnostics.resident_stored_roots
        << " resident_stored_nodes=" << diagnostics.resident_stored_nodes
        << " resident_exact_roots=" << diagnostics.resident_exact_roots
        << " resident_exact_nodes=" << diagnostics.resident_exact_nodes
        << " default_uniform_refreshes=" << diagnostics.default_uniform_refreshes
        << " metadata_refresh_calls=" << diagnostics.metadata_refresh_calls
        << " metadata_refresh_incomplete=" << diagnostics.metadata_refresh_incomplete
        << " kind_resolution_records_skipped=" << diagnostics.kind_resolution_records_skipped
        << " warm_audit_count_only_unchanged_roots=" << audit.count_only_unchanged.roots
        << " warm_audit_unknown_kind_roots=" << audit.count_changed_kind_unknown.roots
        << " warm_audit_unknown_kind_cached_nodes=" << audit.count_changed_kind_unknown.nodes
        << " warm_audit_unknown_kind_current_nodes=" << audit.count_changed_unknown_current_nodes
        << " warm_audit_examined_roots=" << audit.examined.roots
        << " warm_audit_retired_roots=" << audit.retired.roots
        << " warm_audit_retired_nodes=" << audit.retired.nodes
        << " warm_audit_retired_bytes=" << audit.retired.bytes
        << " warm_audit_count_changed_roots=" << audit.node_count_changed.roots
        << " warm_audit_count_changed_cached_nodes=" << audit.node_count_changed.nodes
        << " warm_audit_count_changed_current_nodes=" << audit.count_changed_current_nodes
        << " warm_audit_now_uniform_roots=" << audit.count_changed_now_uniform.roots
        << " warm_audit_now_uniform_cached_nodes=" << audit.count_changed_now_uniform.nodes
        << " warm_audit_now_uniform_current_nodes=" << audit.count_changed_uniform_current_nodes
        << " warm_audit_now_mixed_roots=" << audit.count_changed_now_mixed.roots
        << " warm_audit_now_mixed_cached_nodes=" << audit.count_changed_now_mixed.nodes
        << " warm_audit_now_mixed_current_nodes=" << audit.count_changed_mixed_current_nodes
        << " warm_audit_us=" << audit.elapsed_us << " warm_audit_cancelled=" << audit.cancelled
        << " reader_cold_unique_blocks=" << report.reader_cold_unique_blocks
        << " reader_cold_reload_blocks=" << report.reader_cold_reload_blocks
        << " reader_cold_unique_read_bytes=" << report.reader_cold_unique_read_bytes
        << " reader_cold_reload_read_bytes=" << report.reader_cold_reload_read_bytes
        << " reader_cold_read_us=" << report.reader_cold_read_us
        << " reader_cold_read_diagnostics_complete=" << report.reader_cold_read_diagnostics_complete
        << " warm_counts_per_worker=1 warm_counts_actual_admission=1 resident_before_manifest=1";
    for (size_t i = 1u; i < diagnostics.outcomes.size(); ++i)
        log << " compatibility_warm_" << surface_paint_compatibility_root_warm_outcome_name(
            static_cast<SurfacePaintCompatibilityRootWarmOutcome>(i)) << "_calls=" << diagnostics.outcomes[i];
    for (uint32_t i = 0u; i < audit.count_changed_sample_count; ++i) {
        const auto& sample = audit.count_changed_samples[i];
        log << " warm_audit_sample" << i << "_facet=" << sample.facet
            << " warm_audit_sample" << i << "_cached_nodes=" << sample.cached_nodes
            << " warm_audit_sample" << i << "_current_nodes=" << sample.current_nodes
            << " warm_audit_sample" << i << "_current_kind=" << (!sample.current_kind_known ? "unknown" :
                sample.current_kind == SurfacePaintHierarchyNodeKind::Uniform ? "uniform" : "mixed")
            << " warm_audit_sample" << i << "_current_kind_known=" << sample.current_kind_known;
    }
}

struct PagePreparationProjection {
    std::unique_ptr<GpuPaintSparseHierarchyStoreOwner> store;
    GpuPaintPageStoreProjectionWitness projection_witness;
    std::unique_ptr<GpuPaintHierarchyCompatibilityCandidate> final_candidate;
    GpuPaintHierarchyCompatibilityReport final_report;
    uint64_t final_worker_us = 0;
    uint64_t host_bytes = 0, peak_host_bytes = 0, scope_rejected_bytes = 0;
    bool scope_valid = true, retention_limit_exceeded = false;
    bool fragments_ready = false;
    GpuPaintPageMaterializationReport fragments;
    SurfacePaintCompatibilityFragmentCacheStats fragment_cache;
    PagePreparationFragmentDiagnostics fragment_diagnostics;
};
// This explicit member order keeps the lane token alive through the last
// immutable Page lease release, independent of closure capture layout.
struct PagePreparationWorkerOwners {
    std::shared_ptr<const void> slot;
    std::shared_ptr<const GpuPaintCanonicalPageReceipt> receipt;
    std::unique_ptr<GpuPaintHierarchyCompatibilityOwner> compatibility;
    GpuPaintCanonicalPageBaseline baseline;
    std::shared_ptr<const TriangleMesh> mesh;
};
// Only counters cross this channel. No Page, Store or node payload is held.
struct PagePreparationFragmentProgressSnapshot {
    GpuPaintPageMaterializationReport report;
    SurfacePaintCompatibilityFragmentCacheStats cache;
    PagePreparationFragmentDiagnostics diagnostics;
    uint64_t sequence = 0u, peak_host_bytes = 0u, scope_rejected_bytes = 0u;
    bool scope_valid = true;
};
struct PagePreparationFragmentProgress {
    mutable std::mutex mutex;
    PagePreparationFragmentProgressSnapshot latest;
    void publish(const GpuPaintPageMaterializationReport& report,
        const SurfacePaintCompatibilityFragmentCacheStats& cache,
        const PagePreparationFragmentDiagnostics& diagnostics,
        const SurfacePaintHostMemoryScope& scope) {
        std::lock_guard<std::mutex> lock(mutex);
        latest.report = report; latest.cache = cache; latest.diagnostics = diagnostics;
        latest.peak_host_bytes = scope.peak_bytes;
        latest.scope_rejected_bytes = scope.rejected_bytes;
        latest.scope_valid = scope.valid;
        ++latest.sequence;
    }
    bool try_read(PagePreparationFragmentProgressSnapshot& out) const {
        std::unique_lock<std::mutex> lock(mutex, std::try_to_lock);
        if (!lock.owns_lock() || !latest.sequence) return false;
        out = latest;
        return true;
    }
};
struct PagePreparationRetirementOutput : PagePreparationRetirement {
    std::future<PagePreparationProjection> projection;
};
}

struct GLGizmoPainterBase::GpuPaintPagePreparationState {
    // Last member destroyed, after all Page leases and completed future output.
    std::shared_ptr<const void> slot;
    int mesh_index = -1;
    uint64_t generation = 0, not_before_us = 0, started_us = 0, ready_us = 0, memory_probe_us = 0;
    bool captured = false, keyed = false, fragments_only = false, final_output_mode = false;
    size_t fragment_cursor = 0;
    uint64_t fragment_progress_sequence = 0u, fragment_progress_observations = 0u;
    std::shared_ptr<PagePreparationFragmentProgress> fragment_progress;
    GpuPaintRootFragmentPrewarmOptions fragment_options;
    bool full_plan_rebuild = false;
    uint64_t selected_quiet_us = GpuPaintPagePreparationCadence::initial_quiet_us;
    uint64_t prerequisite_started_us = 0;
    bool resource_wait_logged = false;
    bool schedule_merge_logged = false;
    GpuPaintPagePreparationResourceQuiet resource_quiet;
    GpuPaintPagePreparationMemoryWait memory_wait;
    GpuPaintPagePreparationKey key;
    GpuPaintPagePreparationBudget budget;
    GpuPaintPagePreparationAdmission full_store_admission = GpuPaintPagePreparationAdmission::InvalidEstimate;
    uint64_t store_host_bytes = 0, projection_peak_host_bytes = 0;
    GpuPaintCanonicalPageBaseline baseline;
    std::shared_ptr<const GpuPaintCanonicalStoreValue> page_value;
    std::shared_ptr<const TriangleMesh> mesh;
    std::shared_ptr<std::atomic<bool>> cancel = std::make_shared<std::atomic<bool>>(false);
    std::future<PagePreparationProjection> projection;
    std::unique_ptr<GpuPaintSparseHierarchyStoreOwner> store;
    GpuPaintPageStoreProjectionWitness projection_witness;
    GpuPaintHierarchyCompatibilityMaterializationTask materialization;
    std::unique_ptr<GpuPaintHierarchyCompatibilityCandidate> candidate;
    std::unique_ptr<GpuPaintProgressWakeup> wakeup;
    ~GpuPaintPagePreparationState() {
        cancel->store(true, std::memory_order_relaxed);
        materialization.request_cancel();
        candidate.reset(); materialization.reset(); store.reset();
        projection = std::future<PagePreparationProjection>{};
        // A detached worker retains its slot and real charges until completion.
        // This boundary only observes retirement of this state's GUI owners.
        try {
            const auto ledger = surface_paint_host_memory().stats();
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_page_prepare_memory boundary=gui_owners_retired"
                    << " volume_id=" << key.volume << " commit_revision=" << key.revision.commit_revision
                    << " known_store_host_bytes_before=" << store_host_bytes
                    << " host_ledger_used_bytes=" << ledger.used_bytes
                    << " detached_worker_may_still_own_allocations=1 ledger_not_additive=1";
            });
        } catch (...) {}
    }
    void log_retained_memory(const char* boundary) const noexcept {
        try {
            const auto memory = candidate ? candidate->retained_memory() :
                GpuPaintHierarchyCompatibilityCandidateMemory{};
            const auto ledger = surface_paint_host_memory().stats();
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_page_prepare_memory boundary=" << boundary
                    << " volume_id=" << key.volume << " commit_revision=" << key.revision.commit_revision
                    << " store_host_bytes=" << store_host_bytes
                    << " projection_peak_host_bytes=" << projection_peak_host_bytes
                    << " plan_capacity_bytes=" << memory.plan_capacity_bytes
                    << " selector_capacity_bytes=" << memory.selector_capacity_bytes
                    << " annotation_capacity_bytes=" << memory.annotation_capacity_bytes
                    << " shared_previous_annotation_capacity_bytes=" << memory.shared_previous_annotation_capacity_bytes
                    << " optional_store_retention_limit_bytes=" << budget.optional_store_retention_limit_bytes
                    << " page_final_output=" << final_output_mode
                    << " final_output_retention_limit_bytes=" << budget.final_output_retention_limit_bytes
                    << " final_output_process_charged_bytes="
                    << SurfacePaintCompatibilityEncodedMemoryLease::process_charged_bytes()
                    << " host_ledger_used_bytes=" << ledger.used_bytes
                    << " host_nodes_bytes=" << ledger.by_kind[size_t(SurfacePaintHostMemoryKind::Nodes)]
                    << " host_directory_bytes=" << ledger.by_kind[size_t(SurfacePaintHostMemoryKind::Directory)]
                    << " mutable_worker_payload_observed=0 capacity_not_additive_to_process=1";
            });
        } catch (...) {}
    }
};

struct GLGizmoPainterBase::GpuPaintPagePreparationCadenceState {
    uint64_t generation = 0;
    GpuPaintPagePreparationCadence cadence;
    // Scheduling hints only: no old receipt or Page payload is retained.
    uint64_t fragment_project = 0u, fragment_object = 0u, fragment_volume = 0u, fragment_mesh_hash = 0u;
    uint32_t fragment_roots = 0u;
    size_t checkpoint_next_index = 0u, canonical_next_index = 0u;
};

void GLGizmoPainterBase::cancel_gpu_paint_page_preparation(const char* reason, uint64_t* interrupted_not_before_us)
{
    auto state = std::move(m_gpu_paint_page_preparation);
    if (state && interrupted_not_before_us)
        *interrupted_not_before_us = state->not_before_us;
    const bool history = std::strcmp(reason, "undo_requested") == 0 ||
        std::strcmp(reason, "redo_requested") == 0 || std::strcmp(reason, "page_history_navigation") == 0;
    const bool input = std::strcmp(reason, "queued_input") == 0 || std::strcmp(reason, "new_stroke") == 0 ||
        std::strcmp(reason, "region_operation") == 0;
    if ((history || input) && (m_gpu_paint_page_legacy_materialization_required || state)) {
        try {
            if (!m_gpu_paint_page_preparation_cadence ||
                m_gpu_paint_page_preparation_cadence->generation != m_gpu_paint_callback_generation) {
                m_gpu_paint_page_preparation_cadence = std::make_shared<GpuPaintPagePreparationCadenceState>();
                m_gpu_paint_page_preparation_cadence->generation = m_gpu_paint_callback_generation;
            }
            m_gpu_paint_page_preparation_cadence->cadence.observe(PaintProfiling::timestamp_us(),
                history ? GpuPaintPagePreparationInteraction::History : GpuPaintPagePreparationInteraction::Input,
                state && state->captured && !state->candidate);
        } catch (...) { /* Optional cadence must not prevent cancellation. */ }
    }
    if (std::strcmp(reason, "resources_released") == 0 || std::strcmp(reason, "cpu_demotion") == 0 ||
        std::strcmp(reason, "model_history_reload") == 0)
        m_gpu_paint_page_preparation_cadence.reset();
    if (!state) return;
    state->cancel->store(true, std::memory_order_relaxed);
    state->materialization.request_cancel();
    if (state->fragments_only && state->fragment_progress &&
        m_gpu_paint_page_preparation_cadence &&
        m_gpu_paint_page_preparation_cadence->generation == state->generation) {
        PagePreparationFragmentProgressSnapshot progress;
        if (state->fragment_progress->try_read(progress)) {
            auto& cadence = *m_gpu_paint_page_preparation_cadence;
            if (std::tie(cadence.fragment_project, cadence.fragment_object, cadence.fragment_volume,
                    cadence.fragment_mesh_hash, cadence.fragment_roots) ==
                std::tie(state->key.project, state->key.object, state->key.volume,
                    state->key.mesh_hash, state->key.roots)) {
                if (progress.report.root_fragment_checkpoint_visited)
                    cadence.checkpoint_next_index = static_cast<size_t>(progress.report.root_fragment_checkpoint_next_index);
                if (progress.report.root_fragment_canonical_visited)
                    cadence.canonical_next_index = static_cast<size_t>(progress.report.root_fragment_canonical_next_index);
            }
        }
    }
    state->log_retained_memory("cancel_requested");
    if (state->slot) m_gpu_paint_page_preparation_retiring = state->slot;
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_page_prepare result=cancelled reason=" << reason
            << " mesh_idx=" << state->mesh_index
            << " commit_revision=" << state->key.revision.commit_revision
            << " candidate_ready=" << (state->candidate ? 1 : 0)
            << " captured=" << state->captured << " worker_started=" << (state->started_us != 0u)
            << " model_mutated=0 history_mutated=0";
    });
    // Retire timers on their GUI owner thread. Move every substantial CPU
    // owner out of state, so other GUI-local shared_ptrs cannot defer payload
    // destruction back to the event handler after this function returns.
    state->wakeup.reset();
    if (state->captured) {
        try {
            auto retired = std::make_shared<PagePreparationRetirementOutput>();
            retired->slot = std::move(state->slot);
            retired->baseline = std::move(state->baseline);
            retired->page_value = std::move(state->page_value);
            retired->mesh = std::move(state->mesh);
            retired->store = std::move(state->store);
            retired->candidate = std::move(state->candidate);
            retired->materialization = std::move(state->materialization);
            retired->projection = std::move(state->projection);
            std::thread([retired = std::move(retired)]() mutable {
                gpu_paint_lower_optional_thread_priority();
                retired.reset();
            }).detach();
        } catch (...) {
            // Thread/allocation failure still releases only derived values;
            // cancellation and the committed Page remain authoritative.
        }
    }
    // Promise futures do not join; workers retain immutable inputs and the lane.
}

void GLGizmoPainterBase::schedule_gpu_paint_page_preparation(int mesh_idx, uint64_t interrupted_not_before_us)
{
    if (mesh_idx < 0 || m_state != On || !m_gpu_paint_page_legacy_materialization_required ||
        m_gpu_paint_queue_deactivation || m_gpu_paint_page_close ||
        gpu_paint_finalization_active() || !m_gpu_paint_queue.pending.empty()) return;
    try {
        const auto now = PaintProfiling::timestamp_us();
        if (!m_gpu_paint_page_preparation_cadence ||
            m_gpu_paint_page_preparation_cadence->generation != m_gpu_paint_callback_generation) {
            m_gpu_paint_page_preparation_cadence = std::make_shared<GpuPaintPagePreparationCadenceState>();
            m_gpu_paint_page_preparation_cadence->generation = m_gpu_paint_callback_generation;
        }
        const auto& cadence = m_gpu_paint_page_preparation_cadence->cadence;
        const auto* schedule_render = m_gpu_paint_resources ? m_gpu_paint_resources->mesh(mesh_idx) : nullptr;
        const auto schedule_owner = schedule_render && schedule_render->paged_store_residency ?
            schedule_render->paged_store_residency->canonical_store_owner() : nullptr;
        const auto schedule_page = schedule_owner ? schedule_owner->current_page_baseline() : GpuPaintCanonicalPageBaseline{};
        const bool final_output_schedule = gpu_paint_page_final_eligible(schedule_page);
        const auto selected_delay = [&] { return final_output_schedule ?
            cadence.final_output_delay_us(now) : cadence.delay_us(now); };
        const auto selected_deadline = [&] { return final_output_schedule ?
            cadence.final_output_deadline_us(now, interrupted_not_before_us) :
            cadence.deadline_us(now, interrupted_not_before_us); };
        const bool resumed_after_cold = interrupted_not_before_us != 0u;
        const auto arm_wait = [&](GpuPaintPagePreparationState& request) {
            const uint64_t remaining = request.not_before_us > now ? request.not_before_us - now : 0u;
            const uint64_t bounded = std::min<uint64_t>(30'000'000u, remaining);
            const int milliseconds = static_cast<int>(std::max<uint64_t>(1u, (bounded + 999u) / 1000u));
            return request.wakeup->StartOnce(milliseconds);
        };
        if (m_gpu_paint_page_preparation && m_gpu_paint_page_preparation->mesh_index == mesh_idx &&
            m_gpu_paint_page_preparation->generation == m_gpu_paint_callback_generation) {
            // Validation precedes the quiet check, so merging never adopts a
            // changed Page/mesh/history tuple just because its index matches.
            advance_gpu_paint_page_preparation();
            if (auto existing = m_gpu_paint_page_preparation) {
                if (!existing->captured) {
                    existing->selected_quiet_us = selected_delay();
                    existing->not_before_us = std::max(existing->not_before_us, selected_deadline());
                    if (!arm_wait(*existing))
                        { cancel_gpu_paint_page_preparation("wakeup_failed"); return; }
                }
                if (!existing->schedule_merge_logged) PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_page_prepare result=schedule_merged mesh_idx=" << mesh_idx
                        << " quiet_ms=" << existing->selected_quiet_us / 1000u
                        << " cadence_reason=" << cadence.reason(now)
                        << " exact_tuple_checked=1 captured=" << existing->captured;
                });
                existing->schedule_merge_logged = true;
                return;
            }
        }
        cancel_gpu_paint_page_preparation("superseded");
        auto state = std::make_shared<GpuPaintPagePreparationState>();
        state->mesh_index = mesh_idx;
        state->generation = m_gpu_paint_callback_generation;
        state->final_output_mode = final_output_schedule;
        state->selected_quiet_us = selected_delay();
        state->not_before_us = selected_deadline();
        state->resource_quiet.observe(now,
            surface_paint_host_memory().stats().used_bytes, false);
        const std::weak_ptr<uint8_t> lifetime = m_gpu_paint_finalization_lifetime;
        const std::weak_ptr<GpuPaintPagePreparationState> weak = state;
        state->wakeup = std::make_unique<GpuPaintProgressWakeup>(
            [this, lifetime, weak](const GpuPaintProgressDelivery&) {
                if (lifetime.expired() || weak.expired()) return;
                wxGetApp().CallAfter([this, lifetime, weak] {
                    if (lifetime.expired()) return;
                    auto expected = weak.lock();
                    if (!expected || m_gpu_paint_page_preparation != expected) return;
                    advance_gpu_paint_page_preparation();
                });
            });
        m_gpu_paint_page_preparation = std::move(state);
        if (!arm_wait(*m_gpu_paint_page_preparation))
            cancel_gpu_paint_page_preparation("wakeup_failed");
        else PaintProfiling::log_info([&](auto& log) {
            const uint64_t remaining = m_gpu_paint_page_preparation->not_before_us - now;
            log << "phase=gpu_paint_page_prepare result="
                << (resumed_after_cold ? "rescheduled_after_cold_migration" : "scheduled")
                << " mesh_idx=" << mesh_idx
                << " quiet_ms=" << m_gpu_paint_page_preparation->selected_quiet_us / 1000u
                << " remaining_quiet_ms=" << remaining / 1000u + (remaining % 1000u != 0u)
                << " interrupted_deadline_preserved=" << resumed_after_cold
                << " cadence_reason=" << cadence.reason(now)
                << " cadence_policy=" << (final_output_schedule ? "incremental_page_final_v1" : "whole_store_v1")
                << " after_committed_queue_empty=1";
        });
    } catch (...) { cancel_gpu_paint_page_preparation("schedule_failed"); }
}

void GLGizmoPainterBase::advance_gpu_paint_page_preparation()
{
    const auto state = m_gpu_paint_page_preparation;
    if (!state) return;
    const auto stop = [&](const char* reason) { cancel_gpu_paint_page_preparation(reason); };
    const auto wait = [&](int milliseconds) {
        if (!state->wakeup->StartOnce(milliseconds)) stop("wakeup_failed");
    };
    try {
        if (m_state != On || state->generation != m_gpu_paint_callback_generation ||
            !m_gpu_paint_page_legacy_materialization_required ||
            m_gpu_paint_stroke_session.active || gpu_paint_finalization_active() ||
            !m_gpu_paint_queue.pending.empty() || m_gpu_paint_page_history_navigation_pending) {
            stop("foreground_or_scope_changed"); return;
        }
        const bool closing = bool(m_gpu_paint_queue_deactivation);
        if (closing) m_gpu_paint_background_work->resume();
        const auto now = PaintProfiling::timestamp_us();
        auto* plater = wxGetApp().plater();
        auto* object = m_c && m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
        if (!plater || !object || !object->get_model() || object->id() != m_old_mo_id) {
            stop("object_changed"); return;
        }
        ModelVolume* volume = nullptr;
        int index = 0;
        for (auto* part : object->volumes) {
            if (part && part->is_model_part() && index++ == state->mesh_index) { volume = part; break; }
        }
        auto* resources = gpu_paint_stroke_mesh(state->mesh_index);
        auto* render = m_gpu_paint_resources ? m_gpu_paint_resources->mesh(state->mesh_index) : nullptr;
        auto owner = render && render->paged_store_residency ? render->paged_store_residency->canonical_store_owner() : nullptr;
        const auto current = owner ? owner->current_page_baseline() : GpuPaintCanonicalPageBaseline{};
        if (!volume || !resources || !current.valid() || !current.receipt ||
            !resources->authority_mesh_hash_valid || resources->authority_mesh_hash == 0u ||
            resources->authority_mesh_hash_volume_id != volume->id().id ||
            resources->authority_mesh_hash_mesh_revision != resources->mesh_revision ||
            resources->authority_mesh_identity.get() != volume->mesh_ptr().get() ||
            resources->source_facet_count != current.root_count) {
            stop("page_or_mesh_unavailable"); return;
        }
        GpuPaintPagePreparationKey key;
        key.generation = state->generation; key.project = object->get_model()->id().id;
        key.object = object->id().id; key.volume = volume->id().id;
        key.snapshot = plater->get_active_snapshot_time(); key.mesh_hash = resources->authority_mesh_hash;
        key.annotation_timestamp = gpu_paint_target_annotation(*volume).timestamp();
        key.annotation_target = static_cast<uint32_t>(gpu_paint_annotation_target());
        key.revision = current.revision;
        key.visible_hash = current.semantic_identity.visible_hash;
        key.structure_hash = current.semantic_identity.structure_hash;
        key.logical_nodes = current.semantic_identity.logical_node_count;
        key.roots = current.root_count; key.default_state = static_cast<uint32_t>(current.default_state);
        key.mesh = volume->mesh_ptr().get(); key.archive = current.archive.get();
        key.receipt = current.receipt.get(); key.page_owner = owner->current().get();
        // Bind lightweight waiting requests too. They own no Page/Store lease,
        // and must not follow a different Undo/Redo target silently.
        if (state->keyed && !(state->key == key)) { stop("exact_value_changed"); return; }
        if (!state->keyed) { state->key = key; state->keyed = true; }
        if (!closing && !state->captured && now < state->not_before_us) {
            const uint64_t remaining = std::min(GpuPaintPagePreparationCadence::maximum_quiet_us,
                state->not_before_us - now);
            wait(static_cast<int>((remaining + 999u) / 1000u)); return;
        }
        if (state->captured && !closing && now >= state->memory_probe_us) {
            state->memory_probe_us = now + quiet_us;
            const auto headroom = gpu_paint_page_preparation_stage_headroom(
                surface_paint_query_host_memory(), surface_paint_host_memory().stats(), 0u);
            if (!headroom.admitted && headroom.reason != GpuPaintPagePreparationAdmission::MemoryUnavailable) {
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_page_prepare result=pressure_yield"
                        << " reason=" << gpu_paint_page_preparation_admission_name(headroom.reason)
                        << " available_bytes=" << headroom.available_bytes
                        << " system_reserve_bytes=" << headroom.system_reserve_bytes
                        << " interaction_reserve_bytes=" << headroom.interaction_reserve_bytes
                        << " ledger_available_bytes=" << headroom.ledger_available_bytes
                        << " candidate_ready=" << (state->candidate ? 1 : 0);
                });
                stop("memory_pressure"); return;
            }
        }
        if (state->candidate) {
            if (state->candidate->requires_full_plan_rebuild()) {
                if (state->final_output_mode) { stop("page_final_diagnostic_requires_regular_projection"); return; }
                state->candidate.reset();
                state->materialization.reset();
                state->full_plan_rebuild = true;
                state->ready_us = 0;
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_page_prepare result=diagnostic_plan_rebuild"
                        << " volume_id=" << key.volume
                        << " commit_revision=" << key.revision.commit_revision
                        << " store_retained=1 exact_page_match=1 model_mutated=0 history_mutated=0";
                });
            } else {
                // A completed exact value does not age out. Its frozen inputs
                // still retire on a live tuple change or foreground pressure.
                if (!closing) wait(1000);
                return;
            }
        }
        const auto select_budget = [&](const SurfacePaintHostMemoryTelemetry& memory,
                                       const SurfacePaintHostMemoryStats& ledger) {
            if (state->final_output_mode) {
                state->fragments_only = false;
                state->budget = gpu_paint_page_preparation_final_budget(memory, ledger,
                    SurfacePaintCompatibilityEncodedMemoryLease::process_limit_bytes(),
                    SurfacePaintCompatibilityEncodedMemoryLease::process_charged_bytes());
                return;
            }
            const auto retention = optional_store_retention_limit(memory.total_bytes);
            gpu_paint_page_preparation_limit_retained_store(state->budget, retention);
            // A model-sized duplicate is optional. Work on bounded roots when
            // the existing full-store admission rejects it instead.
            state->full_store_admission = state->budget.reason;
            state->fragments_only = !state->budget.admitted && retention != 0u &&
                state->budget.reason != GpuPaintPagePreparationAdmission::InvalidEstimate;
            if (state->fragments_only) {
                state->budget = gpu_paint_page_preparation_fragment_budget(memory, ledger);
                state->budget.optional_store_retention_limit_bytes = retention;
            }
        };
        const auto launch_final_output = [&] {
            auto worker_owners = std::make_shared<PagePreparationWorkerOwners>();
            worker_owners->slot = state->slot;
            worker_owners->receipt = state->baseline.receipt;
            worker_owners->baseline = state->baseline;
            worker_owners->mesh = state->mesh;
            worker_owners->compatibility = std::make_unique<GpuPaintHierarchyCompatibilityOwner>(
                resources->hierarchy_compatibility);
            const auto cancel = state->cancel;
            const auto busy = m_gpu_paint_page_close_worker_busy;
            const uint64_t scratch_limit = state->budget.projection_bytes;
            GpuPaintHierarchyCompatibilityPrepareRequest request;
            request.rollout_stage = gpu_paint_requested_hierarchy_rollout_stage();
            request.volume_id = key.volume; request.revision = key.revision;
            request.mesh_hash = key.mesh_hash; request.source_annotation_timestamp = key.annotation_timestamp;
            request.structural_store_published = true; request.has_pending_work = false;
            request.require_live_selector_repair = false; request.immutable_worker_inputs = true;
            request.publication_only_candidate = true;
            request.budget = gpu_paint_hierarchy_compatibility_consumer_budget();
            request.budget.max_accounted_bytes = state->budget.final_output_retention_limit_bytes;
            request.preparation_byte_limit = scratch_limit;
            request.cancellation_requested = cancel.get();
            request.preparation_lifetime = state->slot;
            request.background_work = m_gpu_paint_background_work;
            std::promise<PagePreparationProjection> promise;
            state->projection = promise.get_future();
            busy->store(true, std::memory_order_release);
            try {
                std::thread([promise = std::move(promise), worker_owners = std::move(worker_owners),
                             cancel, busy, request, scratch_limit]() mutable {
                    auto owners = std::move(worker_owners);
                    struct Release {
                        std::shared_ptr<std::atomic<bool>> busy;
                        bool active = true;
                        ~Release() { if (active) busy->store(false, std::memory_order_release); }
                    } release{busy};
                    auto output = std::move(promise);
                    try {
                        gpu_paint_lower_optional_thread_priority();
                        SurfacePaintHostMemoryScope scope(scratch_limit);
                        PagePreparationProjection result;
                        result.final_candidate = std::make_unique<GpuPaintHierarchyCompatibilityCandidate>();
                        const uint64_t started = PaintProfiling::timestamp_us();
                        const auto status = gpu_paint_prepare_page_final_compatibility(*owners->compatibility,
                            owners->baseline, *owners->mesh, request, *result.final_candidate, result.final_report);
                        result.final_worker_us = PaintProfiling::timestamp_us() - started;
                        const bool ready = status == GpuPaintHierarchyCompatibilityStatus::Prepared &&
                            result.final_candidate->ready() && !cancel->load(std::memory_order_relaxed);
                        result.peak_host_bytes = scope.peak_bytes;
                        result.scope_valid = scope.valid;
                        result.scope_rejected_bytes = scope.rejected_bytes;
                        // Persistent encoded allocations have their own process
                        // lease. Never retire old input leases inside this scope.
                        scope.close();
                        if (!ready || !result.scope_valid) result.final_candidate.reset();
                        const auto memory = result.final_candidate ? result.final_candidate->retained_memory() :
                            GpuPaintHierarchyCompatibilityCandidateMemory{};
                        PaintProfiling::log_info([&](auto& log) {
                            log << "phase=gpu_paint_page_prepare_memory boundary=final_output_terminal"
                                << " volume_id=" << request.volume_id << " commit_revision=" << request.revision.commit_revision
                                << " result_ready=" << bool(result.final_candidate)
                                << " compatibility_status=" << gpu_paint_hierarchy_compatibility_status_name(status)
                                << " background_total_us=" << result.final_worker_us
                                << " scratch_limit_bytes=" << scratch_limit << " scratch_peak_bytes=" << result.peak_host_bytes
                                << " scope_valid=" << result.scope_valid << " scope_rejected_bytes=" << result.scope_rejected_bytes
                                << " plan_capacity_bytes=" << memory.plan_capacity_bytes
                                << " selector_capacity_bytes=" << memory.selector_capacity_bytes
                                << " annotation_capacity_bytes=" << memory.annotation_capacity_bytes
                                << " shared_previous_annotation_capacity_bytes=" << memory.shared_previous_annotation_capacity_bytes
                                << " process_final_output_bytes=" << SurfacePaintCompatibilityEncodedMemoryLease::process_charged_bytes()
                                << " process_final_output_limit_bytes=" << SurfacePaintCompatibilityEncodedMemoryLease::process_limit_bytes()
                                << " cancelled=" << cancel->load(std::memory_order_relaxed)
                                << " full_store_retained=0 capacity_not_additive_to_process=1";
                        });
                        owners.reset();
                        busy->store(false, std::memory_order_release); release.active = false;
                        output.set_value(std::move(result));
                    } catch (...) {
                        owners.reset();
                        output.set_exception(std::current_exception());
                    }
                }).detach();
            } catch (...) { busy->store(false, std::memory_order_release); throw; }
        };
        const auto launch_fragments = [&] {
            auto worker_owners = std::make_shared<PagePreparationWorkerOwners>();
            worker_owners->slot = state->slot;
            worker_owners->receipt = state->baseline.receipt;
            const auto cancel = state->cancel;
            const auto busy = m_gpu_paint_page_close_worker_busy;
            const auto work = m_gpu_paint_background_work;
            const auto cursor = state->fragment_cursor;
            GpuPaintRootFragmentWorkerOptions worker_options;
            worker_options.root_limit = GpuPaintPagePreparationFragmentWork::maximum_slice_roots;
            worker_options.slice_time_us = GpuPaintPagePreparationFragmentWork::slice_us;
            worker_options.progress_interval_us = GpuPaintPagePreparationFragmentWork::progress_interval_us;
            worker_options.reader_cache_blocks = GpuPaintPagePreparationFragmentWork::reader_cache_blocks;
            state->fragment_progress = std::make_shared<PagePreparationFragmentProgress>();
            const auto progress = state->fragment_progress;
            const auto options = state->fragment_options;
            const auto roots = state->baseline.root_count;
            const auto byte_limit = state->budget.projection_bytes;
            std::promise<PagePreparationProjection> promise;
            state->projection = promise.get_future();
            busy->store(true, std::memory_order_release);
            try {
                std::thread([promise = std::move(promise), worker_owners = std::move(worker_owners), cancel, busy,
                             work, cursor, roots, byte_limit, worker_options, options, progress]() mutable {
                    auto owners = std::move(worker_owners);
                    struct Release {
                        std::shared_ptr<std::atomic<bool>> busy;
                        bool active = true;
                        ~Release() { if (active) busy->store(false, std::memory_order_release); }
                    } release{busy};
                    auto output = std::move(promise);
                    try {
                        gpu_paint_lower_optional_thread_priority();
                        SurfacePaintHostMemoryScope scope(byte_limit);
                        PagePreparationProjection result;
                        const auto cache = surface_paint_shared_compatibility_fragment_cache();
                        SurfacePaintCompatibilityBudget root_budget;
                        root_budget.max_accounted_bytes = 16u << 20u;
                        {
                            // A cache-sized scheduling observation, charged in this
                            // worker scope and released before its lane retires.
                            SurfacePaintCompatibilityResidentFacetHintRequest request;
                            request.facet_count = roots;
                            request.default_state = owners->receipt->default_state();
                            auto hints = surface_paint_collect_compatibility_resident_facet_hints(
                                request, *cache, cancel.get(), work.get());
                            auto& diagnostics = result.fragment_diagnostics;
                            diagnostics.hint_status = hints.status;
                            diagnostics.hint_count = hints.facets.size();
                            diagnostics.hint_examined_entries = hints.examined_entries;
                            diagnostics.hint_bytes = hints.accounted_bytes;
                            diagnostics.hint_us = hints.elapsed_us;
                            diagnostics.hint_completed = hints.completed;
                            auto session_options = options;
                            session_options.resident_facets = hints.facets.data();
                            session_options.resident_facet_count = hints.facets.size();
                            struct MetadataClassification {
                                uint32_t facet;
                                SurfacePaintCompatibilityFragmentCacheAuditCount unknown;
                                uint64_t current_nodes;
                            };
                            // At most one tiny diagnostic record per resident hint;
                            // no node payload. Charge and retire in this scope too.
                            SurfacePaintHostVector<MetadataClassification> classifications;
                            session_options.current_root_metadata_consumer = [&](uint32_t facet, uint64_t current_nodes) {
                                const auto audit = surface_paint_refresh_compatibility_root_count_fragments(
                                    request, facet, current_nodes, *cache, cancel.get(), work.get());
                                ++diagnostics.metadata_refresh_calls;
                                const bool complete = audit.valid_input && audit.completed && !audit.cancelled;
                                if (!complete) ++diagnostics.metadata_refresh_incomplete;
                                diagnostics.observe({}, audit, true);
                                if (audit.count_changed_kind_unknown.roots) {
                                    try {
                                        classifications.push_back({facet, audit.count_changed_kind_unknown,
                                            audit.count_changed_unknown_current_nodes});
                                    } catch (const std::bad_alloc&) {
                                        ++diagnostics.kind_resolution_records_skipped;
                                    }
                                }
                                return complete;
                            };
                            session_options.current_root_consumer = [&](const SurfacePaintHierarchySnapshot& root,
                                uint32_t facet, bool resident) {
                                const auto classified = std::lower_bound(classifications.begin(), classifications.end(),
                                    facet, [](const auto& entry, uint32_t value) { return entry.facet < value; });
                                if (classified != classifications.end() && classified->facet == facet &&
                                    classified->unknown.roots) {
                                    const auto kind = root.nodes.empty() ? SurfacePaintHierarchyNodeKind::Uniform :
                                        root.nodes.front().kind;
                                    diagnostics.classify_metadata(classified->unknown, classified->current_nodes, facet, kind);
                                    classified->unknown = {}; classified->current_nodes = 0u;
                                }
                                // Empty current input is a verified implicit default
                                // root, not an invalid explicit-default snapshot.
                                if (root.nodes.empty()) {
                                    const auto audit = surface_paint_refresh_compatibility_uniform_root_fragments(
                                        request, facet, root.default_state, *cache, cancel.get(), work.get());
                                    SurfacePaintCompatibilityRootWarmReport call;
                                    call.calls = call.uniform_calls = 1u; call.facet = facet;
                                    call.current_nodes = 1u; // Implicit default is one logical root node.
                                    call.cancelled = audit.cancelled;
                                    call.outcome = audit.cancelled ? SurfacePaintCompatibilityRootWarmOutcome::Cancelled :
                                        audit.valid_input && audit.completed ?
                                        SurfacePaintCompatibilityRootWarmOutcome::UniformNoRetention :
                                        SurfacePaintCompatibilityRootWarmOutcome::InvalidInput;
                                    ++diagnostics.default_uniform_refreshes;
                                    diagnostics.observe(call, audit, resident);
                                    return audit.valid_input && audit.completed && !audit.cancelled;
                                }
                                SurfacePaintCompatibilityBuildReport report;
                                const auto result = surface_paint_warm_compatibility_root_cache(root, roots,
                                    root_budget, *cache, report, cancel.get(), work.get());
                                diagnostics.observe(report.root_warm, report.cache_audit, resident);
                                const auto outcome = report.root_warm.outcome;
                                // A complete proof can still be refused by optional
                                // retention. Leave that facet eligible for manifest
                                // retry after other stale roots have freed capacity.
                                return result == SurfacePaintCompatibilityResult::Success &&
                                    (outcome == SurfacePaintCompatibilityRootWarmOutcome::UniformNoRetention ||
                                     outcome == SurfacePaintCompatibilityRootWarmOutcome::ExactReused ||
                                     outcome == SurfacePaintCompatibilityRootWarmOutcome::Stored);
                            };
                            const auto publish = [&](const GpuPaintPageMaterializationReport& report) {
                                progress->publish(report, cache->stats(), diagnostics, scope);
                            };
                            // Priority roots finish before rotated manifests. Their
                            // current proof still uses this worker's bounded reader.
                            result.fragments_ready = owners->receipt->prewarm_root_fragments_continuous(cursor,
                                cancel.get(), 32u * 1024u, worker_options, &result.fragments,
                                work.get(), {}, session_options, publish);
                        }
                        result.fragment_cache = cache->stats();
                        result.peak_host_bytes = scope.peak_bytes;
                        result.scope_valid = scope.valid;
                        result.scope_rejected_bytes = scope.rejected_bytes;
                        scope.close();
                        owners.reset(); // Scalar output holds no input payload.
                        busy->store(false, std::memory_order_release);
                        release.active = false;
                        output.set_value(std::move(result));
                    } catch (...) {
                        owners.reset();
                        output.set_exception(std::current_exception());
                    }
                }).detach();
            } catch (...) { busy->store(false, std::memory_order_release); throw; }
        };
        const auto observe_fragments = [&](const GpuPaintPageMaterializationReport& report) {
            state->fragment_cursor = static_cast<size_t>(report.root_fragment_cursor);
            if (auto cadence = m_gpu_paint_page_preparation_cadence) {
                if (report.root_fragment_checkpoint_visited)
                    cadence->checkpoint_next_index = static_cast<size_t>(report.root_fragment_checkpoint_next_index);
                if (report.root_fragment_canonical_visited)
                    cadence->canonical_next_index = static_cast<size_t>(report.root_fragment_canonical_next_index);
            }
        };
        if (state->captured && state->final_output_mode) {
            if (!state->projection.valid() ||
                state->projection.wait_for(std::chrono::seconds(0)) != std::future_status::ready) { wait(50); return; }
            auto output = state->projection.get();
            state->projection_peak_host_bytes = output.peak_host_bytes;
            state->candidate = std::move(output.final_candidate);
            if (!output.scope_valid || !state->candidate || !state->candidate->ready() ||
                !state->candidate->page_native() || !state->candidate->page_baseline_matches(state->baseline) ||
                state->candidate->volume_id() != key.volume || state->candidate->mesh_hash() != key.mesh_hash ||
                state->candidate->source_annotation_timestamp() != key.annotation_timestamp) {
                stop("page_final_output_rejected_regular_fallback"); return;
            }
            state->ready_us = PaintProfiling::timestamp_us();
            if (m_gpu_paint_page_preparation_cadence) m_gpu_paint_page_preparation_cadence->cadence.reset();
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_page_prepare result=ready volume_id=" << key.volume
                    << " commit_revision=" << key.revision.commit_revision
                    << " elapsed_us=" << state->ready_us - state->started_us
                    << " materialization_us=" << output.final_worker_us
                    << " preparation_mode=page_final_packed full_store_retained=0"
                    << " model_mutated=0 history_mutated=0 retention_policy=exact_value_until_foreground_reserve_pressure";
            });
            state->log_retained_memory("ready");
            if (!closing) wait(1000);
            return;
        }
        if (state->captured && state->fragments_only) {
            if (closing) { stop("close_uses_regular_projection"); return; }
            if (!state->projection.valid()) { wait(1000); return; }
            PagePreparationFragmentProgressSnapshot progress;
            if (state->fragment_progress && state->fragment_progress->try_read(progress) &&
                progress.sequence != state->fragment_progress_sequence) {
                state->fragment_progress_sequence = progress.sequence;
                ++state->fragment_progress_observations;
                observe_fragments(progress.report);
                PaintProfiling::log_info([&](auto& log) {
                    const auto& report = progress.report;
                    log << "phase=gpu_paint_page_prepare result=fragment_worker_progress"
                        << " volume_id=" << key.volume << " commit_revision=" << key.revision.commit_revision
                        << " cursor=" << report.root_fragment_cursor << " total=" << report.root_fragment_total
                        << " visited=" << report.root_fragment_visited << " skipped=" << report.root_fragment_skipped
                        << " projected_roots=" << report.root_fragment_projected
                        << " attempted_roots=" << report.root_fragment_attempted
                        << " worker_slices=" << report.root_fragment_worker_slices
                        << " progress_publications=" << report.root_fragment_progress_publications
                        << " progress_sequence=" << progress.sequence
                        << " progress_observations=" << state->fragment_progress_observations
                        << " checkpoint_next_index=" << report.root_fragment_checkpoint_next_index
                        << " canonical_next_index=" << report.root_fragment_canonical_next_index
                        << " uniform_skipped=" << report.root_fragment_uniform_skipped
                        << " duplicate_skipped=" << report.root_fragment_duplicate_skipped
                        << " scratch_skipped=" << report.root_fragment_root_scratch_skipped
                        << " host_memory_skipped=" << report.root_fragment_host_memory_skipped
                        << " allocation_skipped=" << report.root_fragment_allocation_skipped
                        << " consumer_skipped=" << report.root_fragment_consumer_skipped
                        << " root_projection_us=" << report.root_projection_us
                        << " reader_cold_read_bytes=" << report.reader_cold_read_bytes
                        << " reader_cache_peak_bytes=" << report.reader_cache_peak_bytes
                        << " reader_cache_selected_blocks=" << report.reader_cache_selected_blocks
                        << " process_root_cache_bytes=" << report.root_cache_global_retained_bytes
                        << " process_compatibility_cache_bytes=" << progress.cache.process_charged_bytes
                        << " compatibility_cached_roots=" << progress.cache.retained_roots
                        << " compatibility_cached_nodes=" << progress.cache.retained_nodes
                        << " compatibility_audit_retired_roots=" << progress.cache.audit_retired_roots
                        << " compatibility_audit_retired_nodes=" << progress.cache.audit_retired_nodes
                        << " compatibility_audit_retired_bytes=" << progress.cache.audit_retired_bytes
                        << " scratch_peak_bytes=" << progress.peak_host_bytes
                        << " scope_valid=" << progress.scope_valid
                        << " scope_rejected_bytes=" << progress.scope_rejected_bytes
                        << " compatibility_value_evicted_roots=" << progress.cache.value_evicted_roots
                        << " compatibility_value_evicted_nodes=" << progress.cache.value_evicted_nodes
                        << " compatibility_value_rejected_roots=" << progress.cache.value_rejected_roots
                        << " cumulative_counters=1 gui_drives_next_slice=0 worker_thread_starts=1";
                    log_preparation_fragment_diagnostics(log, report, progress.diagnostics);
                });
                if (!progress.scope_valid) { stop("fragment_progress_scope_invalid"); return; }
            }
            if (state->projection.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
                wait(GpuPaintPagePreparationFragmentWork::poll_ms); return;
            }
            auto result = state->projection.get();
            if (!result.scope_valid || !result.fragments_ready) {
                const auto& failed = result.fragments;
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_page_prepare result=fragment_chunk_rejected"
                        << " volume_id=" << key.volume << " commit_revision=" << key.revision.commit_revision
                        << " scope_valid=" << result.scope_valid
                        << " fragments_ready=" << result.fragments_ready
                        << " scope_limit_bytes=" << state->budget.projection_bytes
                        << " scope_peak_bytes=" << result.peak_host_bytes
                        << " scope_rejected_bytes=" << result.scope_rejected_bytes
                        << " failure=" << gpu_paint_page_materialization_failure_name(failed.failure)
                        << " failure_detail=" << gpu_paint_page_materialization_failure_name(failed.detail)
                        << " failure_stage=" << failed.stage
                        << " failure_facet=" << failed.facet << " failure_page=" << failed.page
                        << " host_rejections=" << failed.host_rejections
                        << " cursor=" << failed.root_fragment_cursor << " total=" << failed.root_fragment_total
                        << " visited=" << failed.root_fragment_visited
                        << " reader_cache_peak_bytes=" << failed.reader_cache_peak_bytes
                        << " reader_cold_read_bytes=" << failed.reader_cold_read_bytes
                        << " reader_failed_blocks=" << failed.reader_failed_blocks
                        << " reader_memory_denied_blocks=" << failed.reader_memory_denied_blocks
                        << " reader_allocation_failed_blocks=" << failed.reader_allocation_failed_blocks;
                    log_preparation_fragment_diagnostics(log, failed, result.fragment_diagnostics);
                });
                stop("fragment_preparation_rejected"); return;
            }
            const auto& report = result.fragments;
            observe_fragments(report);
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_page_prepare result=fragment_worker_complete"
                    << " volume_id=" << key.volume << " commit_revision=" << key.revision.commit_revision
                    << " cursor=" << report.root_fragment_cursor << " total=" << report.root_fragment_total
                    << " visited=" << report.root_fragment_visited << " skipped=" << report.root_fragment_skipped
                    << " projected_roots=" << report.root_fragment_projected
                    << " attempted_roots=" << report.root_fragment_attempted
                    << " checkpoint_next_index=" << report.root_fragment_checkpoint_next_index
                    << " canonical_next_index=" << report.root_fragment_canonical_next_index
                    << " uniform_skipped=" << report.root_fragment_uniform_skipped
                    << " duplicate_skipped=" << report.root_fragment_duplicate_skipped
                    << " scratch_skipped=" << report.root_fragment_root_scratch_skipped
                    << " host_memory_skipped=" << report.root_fragment_host_memory_skipped
                    << " allocation_skipped=" << report.root_fragment_allocation_skipped
                    << " consumer_skipped=" << report.root_fragment_consumer_skipped
                    << " last_skipped_failure=" << gpu_paint_page_materialization_failure_name(report.root_fragment_last_skipped_failure)
                    << " last_skipped_facet=" << report.root_fragment_last_skipped_facet
                    << " last_skipped_page=" << report.root_fragment_last_skipped_page
                    << " root_projection_us=" << report.root_projection_us
                    << " worker_slices=" << report.root_fragment_worker_slices
                    << " progress_publications=" << report.root_fragment_progress_publications
                    << " slice_root_limit=" << GpuPaintPagePreparationFragmentWork::maximum_slice_roots
                    << " slice_time_us=" << GpuPaintPagePreparationFragmentWork::slice_us
                    << " progress_interval_us=" << GpuPaintPagePreparationFragmentWork::progress_interval_us
                    << " metadata_visit_limit=" << state->fragment_options.max_metadata_visits
                    << " poll_ms=" << GpuPaintPagePreparationFragmentWork::poll_ms
                    << " cache_reused_roots=" << report.root_cache_reused_roots
                    << " cache_stored_roots=" << report.root_cache_stored_roots
                    << " process_root_cache_bytes=" << report.root_cache_global_retained_bytes
                    << " process_compatibility_cache_bytes=" << result.fragment_cache.process_charged_bytes
                    << " compatibility_cached_roots=" << result.fragment_cache.retained_roots
                    << " compatibility_cached_nodes=" << result.fragment_cache.retained_nodes
                    << " compatibility_audit_retired_roots=" << result.fragment_cache.audit_retired_roots
                    << " compatibility_audit_retired_nodes=" << result.fragment_cache.audit_retired_nodes
                    << " compatibility_audit_retired_bytes=" << result.fragment_cache.audit_retired_bytes
                    << " compatibility_value_evicted_roots=" << result.fragment_cache.value_evicted_roots
                    << " compatibility_value_evicted_nodes=" << result.fragment_cache.value_evicted_nodes
                    << " compatibility_value_rejected_roots=" << result.fragment_cache.value_rejected_roots
                    << " scratch_peak_bytes=" << result.peak_host_bytes
                    << " scope_rejected_bytes=" << result.scope_rejected_bytes
                    << " host_rejections=" << report.host_rejections
                    << " reader_memory_denied_blocks=" << report.reader_memory_denied_blocks
                    << " reader_allocation_failed_blocks=" << report.reader_allocation_failed_blocks
                    << " cumulative_counters=1 gui_drives_next_slice=0 worker_thread_starts=1"
                    << " full_store_retained=0 model_mutated=0 history_mutated=0";
                log_preparation_fragment_diagnostics(log, report, result.fragment_diagnostics);
            });
            wait(1000); // Completed worker remains an optional cache owner.

            return;
        }
        if (!state->captured) {
            // A mandatory close must not wait for speculative RAM admission.
            // Once captured, the same running task is still consumed below.
            if (closing) { stop("close_uses_regular_admission"); return; }
            if (!gpu_paint_streamed_compatibility_enabled()) {
                stop("streamed_preparation_disabled"); return;
            }
            const auto wait_prerequisite = [&] {
                if (!state->prerequisite_started_us) state->prerequisite_started_us = now;
                if (now - state->prerequisite_started_us >= prerequisite_wait_us)
                    stop("prerequisites_timed_out");
                else wait(250);
            };
            // Inherited composition has a different, potentially much larger
            // intermediate footprint. Keep its mandatory close path unchanged.
            if (!state->final_output_mode && current.default_state != SurfacePaintState::Unpainted) {
                stop("inherited_requires_consumer_budget"); return;
            }
            if (!preparation_slot.expired() || !m_gpu_paint_page_preparation_retiring.expired() ||
                !m_gpu_paint_cold_history_retiring.expired() ||
                m_gpu_paint_page_close_worker_busy->load(std::memory_order_acquire)) { wait_prerequisite(); return; }
            const auto& working = resources->persistent_hierarchy_working;
            const bool working_busy = working.candidate.dispatch_pending ||
                working.candidate.completion_fence || working.append_rebase_relocation_in_flight;
            const bool residency_busy = render && render->page_authority_residency_pending;
            bool projection_busy = false, upload_busy = false;
            if (render && render->root_display_projection &&
                render->root_display_projection->archive == current.archive) {
                const auto& projection = *render->root_display_projection;
                if (!projection.failed.load(std::memory_order_acquire) &&
                    !projection.cancelled.load(std::memory_order_acquire)) {
                    const bool ready = projection.ready.load(std::memory_order_acquire);
                    projection_busy = !ready;
                    if (ready) {
                        const bool labels_uploaded = render->root_display_publication_serial == projection.publication_serial &&
                            render->root_display_working_revision == projection.working_revision &&
                            render->root_display_logical_hash == projection.logical_hash &&
                            render->root_display_uploaded_bytes == resources->source_facet_count;
                        const bool compact_uploaded = render->compact_mixed_ready &&
                            render->compact_mixed_publication_serial == projection.publication_serial &&
                            render->compact_mixed_working_revision == projection.working_revision &&
                            render->compact_mixed_logical_hash == projection.logical_hash;
                        upload_busy = !labels_uploaded ||
                            (projection.compact_build_complete && !projection.compact_build_failed && !compact_uploaded);
                    }
                }
            }
            const bool legacy_projection_busy = render && render->legacy_compact_projection &&
                !render->legacy_compact_projection->ready.load(std::memory_order_acquire) &&
                !render->legacy_compact_projection->failed.load(std::memory_order_acquire) &&
                !render->legacy_compact_projection->cancelled.load(std::memory_order_acquire);
            const auto quiet_ledger = surface_paint_host_memory().stats();
            if (!state->resource_quiet.observe(now, quiet_ledger.used_bytes,
                    working_busy || residency_busy || projection_busy || upload_busy || legacy_projection_busy)) {
                if (!state->resource_wait_logged) PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_page_prepare result=resource_wait"
                        << " working_busy=" << working_busy << " residency_busy=" << residency_busy
                        << " projection_busy=" << projection_busy << " upload_busy=" << upload_busy
                        << " legacy_projection_busy=" << legacy_projection_busy
                        << " observed_host_used_bytes=" << quiet_ledger.used_bytes
                        << " quiet_us=" << GpuPaintPagePreparationResourceQuiet::quiet_us
                        << " captured_page_lease=0 projected_store=0";
                });
                state->resource_wait_logged = true;
                wait_prerequisite(); return;
            }
            state->resource_wait_logged = false;
            // Share already-frozen topology. Speculation never creates another
            // model-sized topology owner or races an existing consumer job.
            if (!gpu_paint_hierarchy_compatibility_has_prewarmed_topology(resources->hierarchy_compatibility, key.mesh_hash)) {
                GpuPaintHierarchyCompatibilityPrewarmSnapshot topology;
                const auto status = gpu_paint_poll_hierarchy_compatibility_prewarm(
                    resources->hierarchy_compatibility_prewarm, topology);
                if (status == GpuPaintHierarchyCompatibilityPrewarmStatus::Running) { wait_prerequisite(); return; }
                // Consume an existing completed prewarm even when no redraw is
                // scheduled. No new topology task is admitted by speculation.
                if (status != GpuPaintHierarchyCompatibilityPrewarmStatus::Ready ||
                    topology.volume_id != key.volume || topology.mesh_hash != key.mesh_hash ||
                    topology.mesh_revision != resources->mesh_revision || topology.facet_count != key.roots ||
                    gpu_paint_install_hierarchy_compatibility_prewarm(resources->hierarchy_compatibility, topology) !=
                        GpuPaintHierarchyCompatibilityStatus::Prepared) {
                    stop("topology_unavailable"); return;
                }
                resources->hierarchy_compatibility_prewarm.reset();
            }
            if (resources->hierarchy_compatibility_materialization.valid() || resources->hierarchy_compatibility_pending) {
                stop("consumer_already_owned"); return;
            }
            state->prerequisite_started_us = 0;
            if (!state->memory_wait.due(now)) {
                wait(state->memory_wait.remaining_ms(now)); return;
            }
            // An idle probe only observes. In particular it must not lower the
            // shared host limit while an unrelated render/archive worker is
            // still using that admission. Predict the launch policy locally.
            auto decision_memory = surface_paint_query_host_memory();
            auto decision_ledger = surface_paint_host_memory().stats();
            const auto probe = gpu_paint_page_preparation_probe(decision_memory,
                decision_ledger, key.logical_nodes, sizeof(SurfacePaintHierarchyNodeSnapshot));
            state->budget = probe.budget;
            auto projected_ledger = decision_ledger;
            projected_ledger.limit_bytes = probe.projected_ledger_limit_bytes;
            select_budget(decision_memory, projected_ledger);
            bool ledger_refreshed = false;
            const auto log_admission = [&](const char* result, int delay_ms) {
                const auto& b = state->budget;
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_page_prepare result=" << result << " admission_policy=stage_peak_v2"
                        << " reason=" << gpu_paint_page_preparation_admission_name(b.reason)
                        << " admission_phase=" << (ledger_refreshed ? "launch" : "probe")
                        << " probe_policy=read_only_projected_host_v1"
                        << " ledger_limit_refreshed=" << (ledger_refreshed ? 1 : 0)
                        << " observed_host_used_bytes=" << decision_ledger.used_bytes
                        << " observed_host_limit_bytes=" << decision_ledger.limit_bytes
                        << " probe_observed_host_limit_bytes=" << probe.observed_ledger_limit_bytes
                        << " probe_projected_host_limit_bytes=" << probe.projected_ledger_limit_bytes
                        << " volume_id=" << key.volume << " commit_revision=" << key.revision.commit_revision
                        << " stroke_id=" << key.revision.stroke_id << " logical_nodes=" << key.logical_nodes
                        << " available_bytes=" << b.available_bytes << " system_reserve_bytes=" << b.system_reserve_bytes
                        << " interaction_reserve_bytes=" << b.interaction_reserve_bytes
                        << " ledger_available_bytes=" << b.ledger_available_bytes << " ceiling_bytes=" << b.ceiling_bytes
                        << " store_budget_bytes=" << b.store_bytes << " projection_peak_bytes=" << b.projection_bytes
                        << " minimum_peak_bytes=" << b.minimum_bytes << " plan_budget_bytes=" << b.plan_bytes
                        << " total_peak_bytes=" << b.total_bytes << " probe_attempts=" << state->memory_wait.attempts
                        << " optional_store_retention_limit_bytes=" << b.optional_store_retention_limit_bytes
                        << " preparation_mode=" << (state->final_output_mode ? "page_final_packed" : state->fragments_only ? "root_fragments" : "whole_store")
                        << " final_output_retention_limit_bytes=" << b.final_output_retention_limit_bytes
                        << " final_output_already_charged_bytes=" << b.final_output_already_charged_bytes
                        << " final_output_new_capacity_bytes=" << b.final_output_new_capacity_bytes
                        << " captured_page_lease=0 worker_started=0 close_regular_admission=1"
                        << " next_probe_ms=" << delay_ms << " workspace_and_encoding_in_plan=1";
                });
            };
            const auto defer_admission = [&] {
                if (!state->budget.retryable()) {
                    log_admission("admission_rejected", 0);
                    stop(gpu_paint_page_preparation_admission_name(state->budget.reason)); return;
                }
                const auto retry_now = PaintProfiling::timestamp_us();
                const int delay_ms = state->memory_wait.defer(retry_now);
                const bool log_due = state->memory_wait.should_log(retry_now, state->budget.reason);
                if (ledger_refreshed || log_due) log_admission("memory_wait", delay_ms);
                // Neither a denied probe nor a denied launch creates a Store,
                // captured Page lease or global slot. Retry only observation.
                wait(delay_ms);
            };
            if (!state->budget.admitted) { defer_admission(); return; }
            // This may initialize the global resource policy once, so keep it
            // on the launch side of the read-only probe, never a memory wait.
            if (!state->final_output_mode && !state->fragments_only && key.logical_nodes > gpu_paint_sparse_hierarchy_node_budget()) {
                stop("node_limit"); return;
            }
            // There is no GUI yield between the slot/scope checks and launch.
            // Worker allocations may still race telemetry; only the refreshed
            // real ledger can authorize them, never the probe's predicted cap.
            gpu_paint_refresh_host_memory_budget("page_prepare_launch", current.revision.stroke_id);
            ledger_refreshed = true;
            decision_memory = surface_paint_query_host_memory();
            decision_ledger = surface_paint_host_memory().stats();
            state->budget = gpu_paint_page_preparation_budget(decision_memory,
                decision_ledger, key.logical_nodes, sizeof(SurfacePaintHierarchyNodeSnapshot));
            select_budget(decision_memory, decision_ledger);
            if (!state->budget.admitted) { defer_admission(); return; }
            log_admission("admitted", 0);
            state->slot = std::make_shared<uint8_t>(0u); preparation_slot = state->slot;
            state->key = key; state->baseline = current; state->mesh = volume->mesh_ptr();
            state->page_value = owner->current();
            state->captured = true; state->started_us = now;
            if (state->final_output_mode) {
                launch_final_output();
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_page_prepare result=final_output_started"
                        << " volume_id=" << key.volume << " commit_revision=" << key.revision.commit_revision
                        << " scratch_limit_bytes=" << state->budget.projection_bytes
                        << " process_final_output_limit_bytes=" << state->budget.final_output_retention_limit_bytes
                        << " process_final_output_already_charged_bytes=" << state->budget.final_output_already_charged_bytes
                        << " worker_thread_starts=1 maximum_candidates=1 gui_drives_next_slice=0 full_store_retained=0";
                });
                wait(50); return;
            }
            if (state->fragments_only) {
                auto& cadence = *m_gpu_paint_page_preparation_cadence;
                if (std::tie(cadence.fragment_project, cadence.fragment_object, cadence.fragment_volume,
                        cadence.fragment_mesh_hash, cadence.fragment_roots) !=
                    std::tie(key.project, key.object, key.volume, key.mesh_hash, key.roots)) {
                    cadence.fragment_project = key.project; cadence.fragment_object = key.object;
                    cadence.fragment_volume = key.volume; cadence.fragment_mesh_hash = key.mesh_hash;
                    cadence.fragment_roots = key.roots;
                    cadence.checkpoint_next_index = cadence.canonical_next_index = 0u;
                }
                state->fragment_options.checkpoint_start_index = cadence.checkpoint_next_index;
                state->fragment_options.canonical_start_index = cadence.canonical_next_index;
                state->fragment_options.max_metadata_visits = GpuPaintPagePreparationFragmentWork::maximum_metadata_visits;
                state->fragment_options.skip_uniform_roots = true;
                state->fragment_options.skip_checkpoint_duplicates = true;
                launch_fragments();
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_page_prepare result=fragments_started"
                        << " volume_id=" << key.volume << " commit_revision=" << key.revision.commit_revision
                        << " scratch_limit_bytes=" << state->budget.projection_bytes
                        << " process_cache_limit_bytes=" << (64u << 20u)
                        << " full_store_rejection=" << gpu_paint_page_preparation_admission_name(state->full_store_admission)
                        << " checkpoint_start_index=" << state->fragment_options.checkpoint_start_index
                        << " canonical_start_index=" << state->fragment_options.canonical_start_index
                        << " metadata_visit_limit=" << state->fragment_options.max_metadata_visits
                        << " slice_root_limit=" << GpuPaintPagePreparationFragmentWork::maximum_slice_roots
                        << " slice_time_us=" << GpuPaintPagePreparationFragmentWork::slice_us
                        << " progress_interval_us=" << GpuPaintPagePreparationFragmentWork::progress_interval_us
                        << " reader_cache_selected_blocks=" << GpuPaintPagePreparationFragmentWork::reader_cache_blocks
                        << " continuous_worker=1 gui_drives_next_slice=0"
                        << " poll_ms=" << GpuPaintPagePreparationFragmentWork::poll_ms
                        << " maximum_candidates=1 full_store_retained=0";
                });
                wait(GpuPaintPagePreparationFragmentWork::poll_ms); return;
            }
            const auto busy = m_gpu_paint_page_close_worker_busy;
            const auto cancel = state->cancel;
            auto worker_owners = std::make_shared<PagePreparationWorkerOwners>();
            worker_owners->slot = state->slot;
            worker_owners->receipt = current.receipt;
            const auto revision = current.revision;
            const auto roots = current.root_count;
            const size_t node_budget = static_cast<size_t>(key.logical_nodes);
            const auto projection_budget = state->budget.projection_bytes;
            const auto retention_limit = state->budget.optional_store_retention_limit_bytes;
            const auto volume_id = key.volume;
            const auto work = m_gpu_paint_background_work;
            std::promise<PagePreparationProjection> promise;
            state->projection = promise.get_future();
            busy->store(true, std::memory_order_release);
            try {
                std::thread([promise = std::move(promise), worker_owners = std::move(worker_owners), busy, cancel, revision, roots,
                             node_budget, projection_budget, retention_limit, volume_id, work]() mutable {
                    auto owners = std::move(worker_owners);
                    gpu_paint_lower_optional_thread_priority();
                    struct Release {
                        std::shared_ptr<std::atomic<bool>> busy;
                        uint64_t volume;
                        SurfacePaintRevision revision;
                        ~Release() {
                            busy->store(false, std::memory_order_release);
                            try {
                                PaintProfiling::log_info([&](auto& log) {
                                    log << "phase=gpu_paint_page_prepare_memory boundary=projection_worker_retired"
                                        << " volume_id=" << volume << " commit_revision=" << revision.commit_revision
                                        << " host_ledger_used_bytes=" << surface_paint_host_memory().stats().used_bytes
                                        << " result_may_be_gui_owned=1 lane_token_held_until_payload_retired=1";
                                });
                            } catch (...) {}
                        }
                    } release{busy, volume_id, revision};
                    // Destroy the promise/result before the lane/slot: when
                    // the GUI cancelled its future, it may be the last owner
                    // of a completed, multi-GiB projection.
                    auto output = std::move(promise);
                    try {
                        SurfacePaintHostMemoryScope allocation_scope(projection_budget);
                        SurfacePaintSparseStructuralStore projected;
                        GpuPaintPageMaterializationReport projection_report;
                        GpuPaintPageStoreProjectionWitness projection_witness;
                        bool ready = owners->receipt->materialize_store(node_budget, projected, cancel.get(),
                            max_root_scratch_nodes, &projection_report, true, work.get(), false,
                            &projection_witness, owners->receipt);
                        ready = ready && !cancel->load(std::memory_order_relaxed);
                        if (ready && projected.revision() != revision) {
                            SurfacePaintSparseStructuralStore rebound;
                            ready = SurfacePaintSparseStructuralStore::build_shared_verified(revision, node_budget,
                                projected.hierarchy_shared(), projected.identity(), rebound) == SurfacePaintSparseStructuralStoreStatus::Applied;
                            if (ready) projected = std::move(rebound);
                        }
                        PagePreparationProjection result;
                        if (ready && !cancel->load(std::memory_order_relaxed)) {
                            result.store = std::make_unique<GpuPaintSparseHierarchyStoreOwner>();
                            result.store->initialized = true; result.store->facet_count = roots;
                            result.store->last_stroke_id = revision.stroke_id;
                            result.store->store = std::move(projected);
                            result.projection_witness = std::move(projection_witness);
                        }
                        result.host_bytes = result.store ? allocation_scope.used_bytes : 0u;
                        result.peak_host_bytes = allocation_scope.peak_bytes;
                        result.scope_valid = allocation_scope.valid;
                        result.retention_limit_exceeded = result.store && result.host_bytes > retention_limit;
                        // Scope charges follow actual allocation lifetimes. Close
                        // it before a result can be adopted/released on another thread.
                        allocation_scope.close();
                        if (!result.scope_valid || result.retention_limit_exceeded)
                            result.store.reset();
                        PaintProfiling::log_info([&](auto& log) {
                            log << "phase=gpu_paint_page_prepare_memory boundary=projection_terminal"
                                << " volume_id=" << volume_id << " commit_revision=" << revision.commit_revision
                                << " result_ready=" << bool(result.store)
                                << " measured_store_host_bytes=" << result.host_bytes
                                << " projection_peak_host_bytes=" << result.peak_host_bytes
                                << " projection_scope_valid=" << result.scope_valid
                                << " root_cache_reused_roots=" << projection_report.root_cache_reused_roots
                                << " root_cache_reused_nodes=" << projection_report.root_cache_reused_nodes
                                << " root_cache_stored_roots=" << projection_report.root_cache_stored_roots
                                << " process_root_cache_bytes=" << projection_report.root_cache_global_retained_bytes
                                << " private_archive_read_cache=1 private_cache_retired_before_store_measurement=1"
                                << " optional_store_retention_limit_bytes=" << retention_limit
                                << " optional_retention_limit_exceeded=" << result.retention_limit_exceeded
                                << " cancelled=" << cancel->load(std::memory_order_relaxed)
                                << " measured_host_charges_not_process_rss=1";
                        });
                        output.set_value(std::move(result));
                    } catch (...) { output.set_exception(std::current_exception()); }
                }).detach();
            } catch (...) { busy->store(false, std::memory_order_release); throw; }
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_page_prepare result=started mesh_idx=" << state->mesh_index
                    << " volume_id=" << key.volume << " commit_revision=" << key.revision.commit_revision
                    << " stroke_id=" << key.revision.stroke_id << " semantic_visible_hash=" << key.visible_hash
                    << " projection_budget_bytes=" << state->budget.projection_bytes
                    << " plan_budget_bytes=" << state->budget.plan_bytes
                    << " total_budget_bytes=" << state->budget.total_bytes << " maximum_candidates=1"
                    << " quiet_ms=" << state->selected_quiet_us / 1000u
                    << " admission_policy=stage_peak_v2 memory_probe_attempts=" << state->memory_wait.attempts;
            });
            wait(100); return;
        }
        if (!state->store) {
            if (state->projection.wait_for(std::chrono::seconds(0)) != std::future_status::ready) { wait(100); return; }
            auto projection = state->projection.get();
            state->store_host_bytes = projection.host_bytes;
            state->projection_peak_host_bytes = projection.peak_host_bytes;
            if (projection.retention_limit_exceeded) { stop("optional_retention_limit"); return; }
            if (!projection.scope_valid) { stop("projection_accounting_invalid"); return; }
            state->store = std::move(projection.store);
            state->projection_witness = std::move(projection.projection_witness);
            if (!state->store || state->store->store.revision() != key.revision) { stop("projection_rejected"); return; }
            state->log_retained_memory("store_ready");
        }
        if (!state->materialization.valid()) {
            if (!closing) {
                const auto headroom = gpu_paint_page_preparation_stage_headroom(
                    surface_paint_query_host_memory(), surface_paint_host_memory().stats(), state->budget.plan_bytes);
                if (!headroom.admitted) {
                    PaintProfiling::log_info([&](auto& log) {
                        log << "phase=gpu_paint_page_prepare result=stage_admission_rejected"
                            << " reason=" << gpu_paint_page_preparation_admission_name(headroom.reason)
                            << " volume_id=" << key.volume << " commit_revision=" << key.revision.commit_revision
                            << " available_bytes=" << headroom.available_bytes
                            << " system_reserve_bytes=" << headroom.system_reserve_bytes
                            << " interaction_reserve_bytes=" << headroom.interaction_reserve_bytes
                            << " ledger_available_bytes=" << headroom.ledger_available_bytes
                            << " next_stage_bytes=" << headroom.next_stage_bytes
                            << " projected_store_already_charged=1";
                    });
                    stop("plan_headroom_changed"); return;
                }
            }
            GpuPaintHierarchyCompatibilityPrepareRequest request;
            request.rollout_stage = gpu_paint_requested_hierarchy_rollout_stage();
            request.volume_id = key.volume; request.revision = key.revision;
            request.store_identity = state->store->store.identity(); request.mesh_hash = key.mesh_hash;
            request.source_annotation_timestamp = key.annotation_timestamp;
            request.structural_store_published = true; request.has_pending_work = false;
            request.require_live_selector_repair = false; request.prefer_streamed_plan = true;
            request.publication_only_candidate = !state->full_plan_rebuild;
            request.budget = gpu_paint_hierarchy_compatibility_consumer_budget();
            request.budget.max_accounted_bytes = state->budget.plan_bytes;
            request.preparation_byte_limit = state->budget.plan_bytes;
            request.preparation_lifetime = state->slot;
            request.background_work = m_gpu_paint_background_work;
            if (!gpu_paint_start_hierarchy_compatibility_materialization(state->materialization,
                    resources->hierarchy_compatibility, state->store->store, std::nullopt, request)) {
                stop("materialization_start_rejected"); return;
            }
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_page_prepare result=store_ready volume_id=" << key.volume
                    << " commit_revision=" << key.revision.commit_revision
                    << " elapsed_us=" << PaintProfiling::timestamp_us() - state->started_us;
            });
        }
        GpuPaintHierarchyCompatibilityReport report;
        uint64_t worker_us = 0;
        const auto status = gpu_paint_take_hierarchy_compatibility_materialization(
            state->materialization, state->candidate, report, worker_us);
        if (status == GpuPaintHierarchyCompatibilityPrewarmStatus::Running) { wait(100); return; }
        if (status != GpuPaintHierarchyCompatibilityPrewarmStatus::Ready || !state->candidate ||
            !state->candidate->ready() || state->candidate->revision() != key.revision ||
            state->candidate->volume_id() != key.volume || state->candidate->mesh_hash() != key.mesh_hash ||
            state->candidate->source_annotation_timestamp() != key.annotation_timestamp ||
            state->candidate->store_identity() != state->store->store.identity()) {
            stop("materialization_rejected"); return;
        }
        state->ready_us = PaintProfiling::timestamp_us();
        state->materialization.reset();
        if (m_gpu_paint_page_preparation_cadence) m_gpu_paint_page_preparation_cadence->cadence.reset();
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_page_prepare result=ready volume_id=" << key.volume
                << " commit_revision=" << key.revision.commit_revision
                << " elapsed_us=" << state->ready_us - state->started_us
                << " materialization_us=" << worker_us << " model_mutated=0 history_mutated=0"
                << " retention_policy=exact_value_until_foreground_reserve_pressure";
        });
        state->log_retained_memory("ready");
        if (!closing) wait(1000);
    } catch (...) { stop("preparation_exception"); }
}

bool GLGizmoPainterBase::consume_gpu_paint_page_preparation(int mesh_idx, bool& pending)
{
    pending = false;
    m_gpu_paint_background_work->resume();
    if (!m_gpu_paint_page_preparation) return false;
    // Save keeps the painter, so it can publish the exact packed annotation
    // without transferring the display to the Scene or rebuilding a Store.
    if (m_gpu_paint_page_preparation->final_output_mode &&
        m_gpu_paint_queue_deactivation.purpose() != GpuPaintDeferredActionPurpose::SaveProject &&
        gpu_paint_annotation_target() == SurfacePaintAnnotationTarget::MmuSegmentation) {
        cancel_gpu_paint_page_preparation("non_scene_close_uses_regular_projection"); return false;
    }
    if (m_gpu_paint_page_preparation->fragments_only) {
        cancel_gpu_paint_page_preparation("close_uses_regular_projection"); return false;
    }
    if (m_gpu_paint_page_preparation->mesh_index != mesh_idx) {
        cancel_gpu_paint_page_preparation("close_volume_changed"); return false;
    }
    advance_gpu_paint_page_preparation(); // Rechecks the complete live tuple.
    auto state = m_gpu_paint_page_preparation;
    if (!state) return false;
    if (!state->captured) {
        cancel_gpu_paint_page_preparation("close_uses_regular_admission"); return false;
    }
    if (!state->candidate) { pending = true; return false; }
    auto* resources = gpu_paint_stroke_mesh(mesh_idx);
    if (!resources || resources->hierarchy_compatibility_materialization.valid() || resources->hierarchy_compatibility_pending) {
        cancel_gpu_paint_page_preparation("consumer_changed"); return false;
    }
    state->log_retained_memory("adopted");
    if (state->final_output_mode) {
        if (!state->candidate->page_baseline_matches(state->baseline)) {
            cancel_gpu_paint_page_preparation("page_final_changed"); return false;
        }
    } else {
        resources->sparse_hierarchy_store = std::move(*state->store);
        resources->sparse_hierarchy_page_projection_witness = std::move(state->projection_witness);
    }
    resources->hierarchy_compatibility_pending = std::move(state->candidate);
    resources->hierarchy_compatibility_auto_publish_suppressed = false;
    gpu_paint_require_hierarchy_compatibility_publication(resources->hierarchy_compatibility,
        gpu_paint_requested_hierarchy_rollout_stage());
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_page_prepare result=adopted volume_id=" << state->key.volume
            << " commit_revision=" << state->key.revision.commit_revision
            << " cache_age_us=" << PaintProfiling::timestamp_us() - state->ready_us
            << " exact_page_match=1 publication_deferred_to_close=1"
            << " page_final=" << state->final_output_mode;
    });
    m_gpu_paint_page_preparation.reset();
    return true;
}

bool GLGizmoPainterBase::take_gpu_paint_page_preparation_for_scene(
    int mesh_idx, GpuPaintPreparedPageCompatibility& out)
{
    cancel_gpu_paint_idle_cold_history("scene_handoff");
    m_gpu_paint_background_work->resume();
    // Capture the process-wide weak lane before advance() can cancel a chunk.
    // Even an older volume/revision must retire before another full producer.
    const auto retiring = preparation_slot;
    const auto retiring_cold = m_gpu_paint_cold_history_retiring;
    const auto handoff_retirement = [&] {
        if (retiring.expired() && retiring_cold.expired()) return false;
        auto* render = m_gpu_paint_resources ? m_gpu_paint_resources->mesh(mesh_idx) : nullptr;
        auto owner = render && render->paged_store_residency ?
            render->paged_store_residency->canonical_store_owner() : nullptr;
        const auto baseline = owner ? owner->current_page_baseline() : GpuPaintCanonicalPageBaseline{};
        if (!baseline.valid()) return false;
        out.baseline = baseline;
        out.retiring_preparation = retiring;
        out.retiring_cold_history = retiring_cold;
        return true;
    };
    if (!m_gpu_paint_page_preparation || m_gpu_paint_page_preparation->mesh_index != mesh_idx)
        return handoff_retirement();
    advance_gpu_paint_page_preparation(); // Revalidate the frozen complete tuple.
    auto state = m_gpu_paint_page_preparation;
    if (!state || !state->captured) return handoff_retirement();
    if (!state->candidate) {
        out.baseline = state->baseline;
        out.retiring_preparation = state->slot;
        out.retiring_cold_history = retiring_cold;
        // The coordinator holds only a weak retirement barrier. Cancellation
        // retains completed fragments; no new full producer overlaps this one.
        cancel_gpu_paint_page_preparation("scene_handoff_superseded");
        return true;
    }
    if ((!state->store && !state->candidate->page_native()) || !state->candidate->ready() ||
        (state->candidate->page_native() && !state->candidate->page_baseline_matches(state->baseline)) ||
        state->candidate->requires_full_plan_rebuild()) return false;
    out.baseline = state->baseline;
    out.store = std::move(state->store);
    out.projection_witness = std::move(state->projection_witness);
    out.candidate = std::move(state->candidate);
    out.preparation_lifetime = state->slot;
    state->log_retained_memory("scene_handoff");
    m_gpu_paint_page_preparation.reset();
    return true;
}

} // namespace Slic3r::GUI
