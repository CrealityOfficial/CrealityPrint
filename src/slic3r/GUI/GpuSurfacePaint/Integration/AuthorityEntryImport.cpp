#include "AuthorityEntryImport.hpp"
#include "LegacyConversionSelector.hpp"
#include "libslic3r/SurfacePaint/PaintProfiling.hpp"
#include <algorithm>
#include <thread>
#include <system_error>

namespace Slic3r::GUI {
namespace {
std::atomic<bool> entry_import_slot{false};

template<class Stream>
void append_entry_budget_diagnostics(Stream& log, const GpuPaintEntryBudgetPlan& plan)
{
    const auto& b = plan.host_budget;
    const auto& r = plan.reserve;
    log << " host_total_bytes=" << b.telemetry.total_bytes
        << " host_available_bytes=" << b.telemetry.available_bytes
        << " host_available_valid=" << b.telemetry.available_valid
        << " host_reserve_bytes=" << b.reserve_bytes
        << " host_dynamic_headroom_bytes=" << b.headroom_bytes
        << " host_dynamic_cap_bytes=" << b.cap_bytes
        << " host_dynamic_limit_bytes=" << b.limit_bytes
        << " host_ledger_limit_bytes=" << plan.host_ledger_limit_bytes
        << " host_used_bytes=" << plan.host_used_bytes
        << " host_selected_limit_bytes=" << plan.host_selected_limit_bytes
        << " host_limit_binding=" << gpu_paint_entry_host_limit_binding_name(plan)
        << " host_policy_version=" << kSurfacePaintHostMemoryBudgetPolicyVersion
        << " host_fixed_reserve_bytes=" << r.host_fixed_bytes
        << " host_root_records_reserve_bytes=" << r.root_records_bytes
        << " host_source_facet_reserve_bytes=" << r.source_facet_bytes
        << " physical_compact_row_bytes=" << r.physical_compact_row_bytes
        << " compact_row_reserve_bytes=" << r.compact_row_reserve_bytes
        << " host_compact_root_reserve_bytes=" << r.compact_root_bytes
        << " host_rank_reserve_bytes=" << r.rank_bytes
        << " gpu_fixed_reserve_bytes=" << r.gpu_fixed_bytes
        << " gpu_facet_reserve_bytes=" << r.gpu_facet_bytes
        << " gpu_root_reserve_bytes=" << r.gpu_root_bytes;
}

struct EntryDecodeBudgetContext {
    GpuPaintEntryBudgetPlan* latest_plan = nullptr;
    uint64_t facets = 0u, hard_limit = 0u, gpu_headroom = UINT64_MAX;
    uint64_t volume_id = 0u, annotation_token = 0u, sample_failures = 0u;
    const std::atomic<bool>* cancel = nullptr;
};

uint64_t refresh_entry_decode_budget(void* opaque,
    const GpuPaintEntryDecodeCheckpoint& checkpoint) noexcept
{
    auto& context = *static_cast<EntryDecodeBudgetContext*>(opaque);
    const uint64_t frozen_limit = std::min(checkpoint.private_limit_bytes,
        checkpoint.private_live_bytes);
    if (context.cancel && context.cancel->load(std::memory_order_relaxed))
        return frozen_limit;
    try {
        const uint64_t sample_started_us = PaintProfiling::timestamp_us();
        // Reuse the only global publisher. Candidate and immutable input owners
        // remain charged; this worker never credits their bytes as free memory.
        gpu_paint_refresh_host_memory_budget("entry_decode_checkpoint", 0u);
        const auto telemetry = surface_paint_query_host_memory();
        const auto ledger = surface_paint_host_memory().stats();
        const uint64_t sample_finished_us = PaintProfiling::timestamp_us();
        const auto plan = gpu_paint_plan_entry_continuation(telemetry, ledger,
            context.facets, checkpoint.private_live_bytes, context.hard_limit,
            context.gpu_headroom);
        *context.latest_plan = plan;
        try { PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_entry_import result=decode_budget_sample admission_stage=decode"
                << " decode_checkpoint_policy=1 volume_id=" << context.volume_id
                << " annotation_token=" << context.annotation_token
                << " sample_started_us=" << sample_started_us
                << " sample_finished_us=" << sample_finished_us
                << " completed_roots=" << checkpoint.completed_root_count
                << " source_nodes=" << checkpoint.source_node_count
                << " private_live_bytes=" << checkpoint.private_live_bytes
                << " private_peak_bytes=" << checkpoint.private_peak_bytes
                << " private_previous_limit_bytes=" << checkpoint.private_limit_bytes
                << " private_limit_bytes=" << plan.private_limit
                << " private_hard_limit_bytes=" << context.hard_limit
                << " downstream_host_reserve=" << plan.downstream_host_reserve
                << " input_already_in_ledger=1 quota_is_total_private=1";
            append_entry_budget_diagnostics(log, plan);
        }); } catch (...) {} // Diagnostic allocation cannot change admission.
        return plan.private_limit;
    } catch (...) {
        // Keep already-owned data intact while refusing additional growth if
        // live sampling/publication fails. Never turn a failed hint into credit.
        ++context.sample_failures;
        return frozen_limit;
    }
}
}

struct GpuPaintAuthorityEntryImport::State {
    // Declared first, destroyed last: even cancelled states retain the lane
    // until every result/input owner has actually been destroyed.
    struct SlotLease {
        bool owned = false;
        ~SlotLease() { if (owned) entry_import_slot.store(false, std::memory_order_release); }
    } lease;
    GpuPaintAuthorityModelVolumeKey key;
    GpuPaintAuthorityReloadImportRequest request;
    uint64_t timestamp = 0u, token = 0u, started_us = 0u;
    std::atomic<bool> cancel{false}, done{false};
    std::atomic<size_t> completed{0u};
    std::atomic<bool> validating{false};
    std::atomic<uint64_t> processed{0u};
    size_t total = 0u;
    bool started = false;
    uint64_t input_charge = 0u;
    GpuPaintEntryBudgetPlan plan;
    GpuPaintSparseHierarchyStoreOwner owner;
    GpuPaintAuthorityReloadImportReport report;
    bool legacy_conversion = false, cpu_recovery = false;
    std::shared_ptr<TriangleSelector> cpu_selector;
    std::shared_ptr<const TriangleMesh> conversion_mesh;
    Transform3d conversion_metric = Transform3d::Identity();
    SurfacePaintLegacyApprox::Result conversion;
    ~State() {
        if (input_charge) surface_paint_host_memory().release(size_t(input_charge), SurfacePaintHostMemoryKind::Scratch);
    }
};

GpuPaintAuthorityEntryImport::GpuPaintAuthorityEntryImport(
    const GpuPaintAuthorityModelVolumeKey& key, const GpuPaintAuthorityReloadImportRequest& request,
    uint64_t timestamp, uint64_t token) : m_state(std::make_shared<State>())
{
    m_state->key = key; m_state->request = request;
    m_state->timestamp = timestamp; m_state->token = token;
}
GpuPaintAuthorityEntryImport::GpuPaintAuthorityEntryImport(
    const GpuPaintAuthorityModelVolumeKey& key, const SurfacePaintRevision& revision,
    uint64_t timestamp, uint64_t token, std::shared_ptr<const TriangleMesh> mesh,
    const Transform3d& metric) : m_state(std::make_shared<State>())
{
    m_state->key = key; m_state->timestamp = timestamp; m_state->token = token;
    m_state->request.new_epoch_revision = revision;
    m_state->legacy_conversion = true;
    m_state->conversion_mesh = std::move(mesh);
    m_state->conversion_metric = metric;
}
GpuPaintAuthorityEntryImport::GpuPaintAuthorityEntryImport(
    const GpuPaintAuthorityModelVolumeKey& key, const SurfacePaintRevision& revision,
    uint64_t timestamp, uint64_t token, std::shared_ptr<const TriangleMesh> mesh,
    uint32_t max_state, uint64_t gpu_headroom_bytes) : m_state(std::make_shared<State>())
{
    m_state->key = key; m_state->timestamp = timestamp; m_state->token = token;
    m_state->request.new_epoch_revision = revision;
    m_state->request.max_state = max_state;
    m_state->request.gpu_headroom_bytes = gpu_headroom_bytes;
    m_state->cpu_recovery = true;
    m_state->conversion_mesh = std::move(mesh);
}
GpuPaintAuthorityEntryImport::~GpuPaintAuthorityEntryImport() { cancel(); }
void GpuPaintAuthorityEntryImport::cancel() noexcept { m_state->cancel.store(true, std::memory_order_relaxed); }
uint64_t GpuPaintAuthorityEntryImport::annotation_token() const { return m_state->token; }
size_t GpuPaintAuthorityEntryImport::completed_roots() const noexcept
{
    const auto completed = std::min(m_state->total, m_state->completed.load(std::memory_order_relaxed));
    return (m_state->validating.load(std::memory_order_relaxed) ? m_state->total : 0u) + completed;
}
size_t GpuPaintAuthorityEntryImport::total_roots() const noexcept
{ return m_state->total * (m_state->legacy_conversion ? 2u : 1u); }
bool GpuPaintAuthorityEntryImport::validating_conversion() const noexcept
{ return m_state->validating.load(std::memory_order_relaxed); }
uint64_t GpuPaintAuthorityEntryImport::processed_nodes() const noexcept
{ return m_state->processed.load(std::memory_order_relaxed); }
bool GpuPaintAuthorityEntryImport::worker_pending() noexcept
{ return entry_import_slot.load(std::memory_order_acquire); }
bool GpuPaintAuthorityEntryImport::matches(const GpuPaintAuthorityModelVolumeKey& key,
    const SurfacePaintRevision& revision, uint64_t timestamp) const
{
    const auto& saved = m_state->key;
    return saved.annotation_target == key.annotation_target && saved.project_identity == key.project_identity &&
        saved.object_id == key.object_id && saved.volume_id == key.volume_id && saved.mesh_hash == key.mesh_hash &&
        m_state->request.new_epoch_revision == revision && m_state->timestamp == timestamp &&
        !m_state->cancel.load(std::memory_order_relaxed);
}
bool GpuPaintAuthorityEntryImport::advance(const TriangleSelector::TriangleSplittingData& annotation)
{
    const auto state = m_state;
    if (state->done.load(std::memory_order_acquire)) return true;
    if (state->started) return false;
    if (state->cancel.load(std::memory_order_relaxed)) {
        state->conversion.failure = SurfacePaintLegacyApprox::Failure::Cancelled;
        state->done.store(true, std::memory_order_release);
        return true;
    }
    bool free = false;
    if (!entry_import_slot.compare_exchange_strong(free, true, std::memory_order_acq_rel)) return false;
    state->lease.owned = true; state->started = true;
    state->started_us = PaintProfiling::timestamp_us();
    state->total = annotation.triangles_to_split.size();
    if (state->legacy_conversion) return advance_legacy_conversion(annotation);
    if (state->cpu_recovery) return advance_cpu_recovery(annotation);
    try {
        if (state->request.refresh_host_budget && !state->request.history_identity_only)
            gpu_paint_refresh_host_memory_budget("entry_decode", 0u);
        const auto telemetry = surface_paint_query_host_memory();
        const auto stats = surface_paint_host_memory().stats();
        const uint64_t input_bytes = gpu_paint_entry_add(4096u,
            gpu_paint_entry_add(gpu_paint_entry_mul(annotation.triangles_to_split.size(), sizeof(TriangleSelector::TriangleBitStreamMapping)),
                gpu_paint_entry_add((uint64_t(annotation.bitstream.size()) + 7u) / 8u,
                    (uint64_t(annotation.used_states.size()) + 7u) / 8u)));
        uint64_t largest_root_work = 0u;
        for (size_t root = 0u; root < annotation.triangles_to_split.size(); ++root) {
            const auto begin = annotation.triangles_to_split[root].bitstream_start_idx;
            const auto next = root + 1u < annotation.triangles_to_split.size() ?
                annotation.triangles_to_split[root + 1u].bitstream_start_idx : -1;
            const uint64_t end = root + 1u < annotation.triangles_to_split.size() ?
                (next < 0 ? UINT64_MAX : uint64_t(next)) : uint64_t(annotation.bitstream.size());
            const uint64_t bound = begin < 0 ? 0u : gpu_paint_entry_root_work_bound(
                uint64_t(begin), end, annotation.bitstream.size(), state->request.max_root_nodes);
            if (!bound) {
                state->report.status = GpuPaintAuthorityReloadImportStatus::PreflightRejected;
                state->report.failure = GpuPaintEntryFailure::InvalidInput;
                state->done.store(true, std::memory_order_release);
                return true;
            }
            largest_root_work = std::max(largest_root_work, bound);
        }
        state->report.root_work_limit = largest_root_work;
        state->plan = gpu_paint_plan_entry_preparation(telemetry, stats, input_bytes,
            state->request.facet_count, annotation.triangles_to_split.size(), annotation.bitstream.size() / 4u,
            sizeof(SurfacePaintHierarchyNodeSnapshot), largest_root_work,
            state->request.max_output_bytes, state->request.gpu_headroom_bytes, state->request.history_identity_only);
        state->report.private_limit_bytes = state->plan.private_limit;
        state->report.downstream_host_reserve = state->plan.downstream_host_reserve;
        state->report.downstream_gpu_reserve = state->plan.downstream_gpu_reserve;
        if (state->cancel.load(std::memory_order_relaxed)) {
            state->report.status = GpuPaintAuthorityReloadImportStatus::Cancelled;
            state->report.failure = GpuPaintEntryFailure::Cancelled;
            state->done.store(true, std::memory_order_release);
            return true;
        }
        if (!state->plan.admitted()) {
            state->report.status = GpuPaintAuthorityReloadImportStatus::BudgetExceeded;
            state->report.failure = !state->plan.host_admitted ?
                GpuPaintEntryFailure::HostAdmission : GpuPaintEntryFailure::GpuAdmission;
            PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_entry_import result=admission_rejected admission_stage=decode volume_id=" << state->key.volume_id
                    << " failure=" << gpu_paint_entry_failure_name(state->report.failure)
                    << " host_headroom=" << state->plan.host_headroom
                    << " downstream_host_reserve=" << state->plan.downstream_host_reserve
                    << " downstream_gpu_reserve=" << state->plan.downstream_gpu_reserve
                    << " gpu_headroom=" << state->plan.gpu_headroom
                    << " host_admitted=" << state->plan.host_admitted
                    << " gpu_admitted=" << state->plan.gpu_admitted
                    << " host_shortfall=" << (state->plan.host_admitted ? 0u :
                        state->plan.downstream_host_reserve > state->plan.host_headroom ?
                            state->plan.downstream_host_reserve - state->plan.host_headroom : 0u)
                    << " gpu_shortfall=" << (state->plan.gpu_admitted ? 0u :
                        state->plan.downstream_gpu_reserve > state->plan.gpu_headroom ?
                            state->plan.downstream_gpu_reserve - state->plan.gpu_headroom : 0u)
                    << " reserve_basis=minimum_canonical budget_policy=" << kGpuPaintEntryBudgetPolicyVersion
                    << " input_copy_bytes=0 auto_retry=0";
                append_entry_budget_diagnostics(log, state->plan);
            });
            state->done.store(true, std::memory_order_release);
            return true;
        }
        // Preserve the caller/task/wire ceiling before narrowing the initial
        // quota. A later live checkpoint may grow only up to this finite value.
        state->request.decode_output_hard_limit_bytes = gpu_paint_entry_private_hard_limit(
            annotation.bitstream.size() / 4u, sizeof(SurfacePaintHierarchyNodeSnapshot),
            largest_root_work, state->request.max_output_bytes);
        state->request.max_output_bytes = state->plan.private_limit;
        surface_paint_host_memory().acquire(size_t(input_bytes), SurfacePaintHostMemoryKind::Scratch);
        state->input_charge = input_bytes;
        auto frozen = std::make_shared<const TriangleSelector::TriangleSplittingData>(annotation);
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_entry_import result=cpu_started admission_stage=decode project_id=" << state->key.project_identity
                << " object_id=" << state->key.object_id << " volume_id=" << state->key.volume_id
                << " target=" << unsigned(state->key.annotation_target)
                << " annotation_token=" << state->token << " roots=" << state->total
                << " input_accounted_bytes=" << input_bytes
                << " output_limit_bytes=" << state->request.max_output_bytes
                << " private_hard_limit_bytes=" << state->request.decode_output_hard_limit_bytes
                << " decode_checkpoint_policy=" << (state->request.refresh_host_budget && !state->request.history_identity_only ? 1u : 0u)
                << " root_work_limit=" << largest_root_work
                << " explicit_root_cap=" << state->request.max_root_nodes
                << " paint_owned_bytes=" << stats.used_bytes
                << " budget_policy=" << kGpuPaintEntryBudgetPolicyVersion
                << " history_identity_only=" << state->request.history_identity_only
                << " downstream_host_reserve=" << state->plan.downstream_host_reserve
                << " downstream_gpu_reserve=" << state->plan.downstream_gpu_reserve
                << " reserve_basis=minimum_canonical shared_blocks_charged_once=1";
            append_entry_budget_diagnostics(log, state->plan);
        });
        state->request.cancel = &state->cancel; state->request.completed_roots = &state->completed;
        std::thread([state, frozen = std::move(frozen)]() mutable {
            auto final_plan = state->plan;
            // The callback context and request copy are worker-local and live
            // through the synchronous decoder call; State retains no stack ptr.
            EntryDecodeBudgetContext decode_context{&final_plan,
                state->request.facet_count, state->request.decode_output_hard_limit_bytes,
                state->request.gpu_headroom_bytes, state->key.volume_id,
                state->token, 0u, &state->cancel};
            auto decode_request = state->request;
            if (decode_request.refresh_host_budget && !decode_request.history_identity_only) {
                decode_request.decode_budget_refresh = refresh_entry_decode_budget;
                decode_request.decode_budget_context = &decode_context;
            }
            bool publication_checked = false;
            const bool observe_candidate_memory = PaintProfiling::enabled();
            uint64_t candidate_retained_bytes = 0u, candidate_peak_bytes = 0u;
            bool candidate_memory_observed = false, candidate_memory_valid = false;
            uint64_t input_released_us = 0u, publication_sample_started_us = 0u;
            uint64_t publication_sample_finished_us = 0u;
            const auto release_input = [&]() noexcept {
                const bool had_input = bool(frozen) || state->input_charge != 0u;
                frozen.reset();
                if (state->input_charge) {
                    surface_paint_host_memory().release(size_t(state->input_charge), SurfacePaintHostMemoryKind::Scratch);
                    state->input_charge = 0u;
                }
                if (had_input) input_released_us = PaintProfiling::timestamp_us();
            };
            try {
                // The worker owns this candidate privately until both stages
                // pass. Natural destruction on rejection needs no allocation
                // of a replacement empty Store under memory pressure.
                // Include the default empty owner: import replaces it after
                // its private scope closes, so its retirement is charged to
                // this outer scope as well as the new candidate allocation.
                SurfacePaintHostMemoryScope observation(UINT64_MAX);
                if (!observe_candidate_memory) observation.close();
                GpuPaintSparseHierarchyStoreOwner candidate;
                {
                    // Observe the real retained charge AFTER the decoder's
                    // local root scratch is destroyed. This optional outer
                    // scope does not replace the decoder's finite private
                    // quota or the global ledger. Close before releasing the
                    // input, which was acquired outside this scope, and before
                    // transferring/releasing the privately produced candidate.
                    const auto finish_observation = [&]() noexcept {
                        if (observe_candidate_memory) {
                            candidate_retained_bytes = observation.used_bytes;
                            candidate_peak_bytes = observation.peak_bytes;
                            candidate_memory_valid = observation.valid;
                            candidate_memory_observed = true;
                        }
                        observation.close();
                    };
                    try {
                        gpu_paint_import_authority_store_from_annotation(*frozen, decode_request, candidate, state->report);
                    } catch (...) {
                        finish_observation();
                        throw;
                    }
                    finish_observation();
                }
                // Query NEW host headroom only after the immutable input copy
                // is actually gone. Candidate bytes remain in the live ledger;
                // never credit them back or use the decoder's scratch peak as
                // a retained-size estimate. The GL-owner headroom stays frozen.
                release_input();
                if (state->report.status == GpuPaintAuthorityReloadImportStatus::Imported &&
                    !state->cancel.load(std::memory_order_relaxed)) {
                    publication_checked = true;
                    // The frozen input is gone and the exact candidate
                    // remains charged. Reuse the single policy publisher
                    // so an earlier absolute cap does not hide this new
                    // live headroom. Explicit/reference and history quotas
                    // never opt into this GUI boundary refresh.
                    if (state->request.refresh_host_budget && !state->request.history_identity_only)
                        gpu_paint_refresh_host_memory_budget("entry_publication", 0u);
                    publication_sample_started_us = PaintProfiling::timestamp_us();
                    const auto publication_telemetry = surface_paint_query_host_memory();
                    const auto publication_ledger = surface_paint_host_memory().stats();
                    publication_sample_finished_us = PaintProfiling::timestamp_us();
                    final_plan = gpu_paint_plan_entry_publication(publication_telemetry,
                        publication_ledger, state->request.facet_count,
                        state->report.retained_counts(),
                        state->request.gpu_headroom_bytes, state->request.history_identity_only);
                    if (!final_plan.admitted()) {
                        state->report.status = GpuPaintAuthorityReloadImportStatus::BudgetExceeded;
                        state->report.failure = !final_plan.host_admitted ?
                            GpuPaintEntryFailure::HostAdmission : GpuPaintEntryFailure::GpuAdmission;
                    }
                    // Log before this candidate is transferred or destroyed;
                    // cpu_finished below is a different, post-cleanup sample.
                    PaintProfiling::log_info([&](auto& log) {
                        log << "phase=gpu_paint_entry_import result=admission_sample admission_stage=publication"
                            << " project_id=" << state->key.project_identity
                            << " object_id=" << state->key.object_id << " volume_id=" << state->key.volume_id
                            << " target=" << unsigned(state->key.annotation_target)
                            << " annotation_token=" << state->token
                            << " sample_started_us=" << publication_sample_started_us
                            << " sample_finished_us=" << publication_sample_finished_us
                            << " input_released_us=" << input_released_us
                            << " input_copy_released=" << (!frozen && state->input_charge == 0u)
                            << " input_charge_remaining_bytes=" << state->input_charge
                            << " candidate_initialized=" << candidate.initialized
                            << " candidate_memory_observed=" << candidate_memory_observed
                            << " candidate_memory_valid=" << candidate_memory_valid
                            << " candidate_retained_bytes=" << candidate_retained_bytes
                            << " candidate_peak_bytes=" << candidate_peak_bytes
                            << " decoder_report_live_bytes=" << state->report.private_live_bytes
                            << " decoder_report_peak_bytes=" << state->report.private_peak_bytes
                            << " private_limit_bytes=" << state->report.private_limit_bytes
                            << " canonical_nodes=" << state->report.explicit_node_count
                            << " retained_roots=" << state->report.explicit_root_count
                            << " host_ledger_peak_bytes=" << publication_ledger.peak_bytes
                            << " host_ledger_last_rejected_bytes=" << publication_ledger.rejected_bytes
                            << " host_ledger_nodes_bytes=" << publication_ledger.by_kind[size_t(SurfacePaintHostMemoryKind::Nodes)]
                            << " host_ledger_directory_bytes=" << publication_ledger.by_kind[size_t(SurfacePaintHostMemoryKind::Directory)]
                            << " host_ledger_reference_tree_bytes=" << publication_ledger.by_kind[size_t(SurfacePaintHostMemoryKind::ReferenceTree)]
                            << " host_ledger_archive_bytes=" << publication_ledger.by_kind[size_t(SurfacePaintHostMemoryKind::Archive)]
                            << " host_ledger_scratch_bytes=" << publication_ledger.by_kind[size_t(SurfacePaintHostMemoryKind::Scratch)]
                            << " host_headroom=" << final_plan.host_headroom
                            << " gpu_headroom=" << final_plan.gpu_headroom
                            << " downstream_host_reserve=" << final_plan.downstream_host_reserve
                            << " downstream_gpu_reserve=" << final_plan.downstream_gpu_reserve
                            << " host_admitted=" << final_plan.host_admitted
                            << " gpu_admitted=" << final_plan.gpu_admitted
                            << " status=" << gpu_paint_authority_reload_import_status_name(state->report.status)
                            << " failure=" << gpu_paint_entry_failure_name(state->report.failure)
                            << " history_identity_only=" << state->request.history_identity_only
                            << " reserve_basis=retained_canonical budget_policy=" << kGpuPaintEntryBudgetPolicyVersion;
                        append_entry_budget_diagnostics(log, final_plan);
                    });
                }
                if (state->cancel.load(std::memory_order_relaxed)) {
                    state->report.status = GpuPaintAuthorityReloadImportStatus::Cancelled;
                    state->report.failure = GpuPaintEntryFailure::Cancelled;
                }
                if (state->report.status == GpuPaintAuthorityReloadImportStatus::Imported)
                    state->owner = std::move(candidate);
            } catch (const SurfacePaintHostMemoryExceeded&) {
                state->report.status = GpuPaintAuthorityReloadImportStatus::BudgetExceeded;
                state->report.failure = GpuPaintEntryFailure::HostLedger;
            } catch (const std::bad_alloc&) {
                state->report.status = GpuPaintAuthorityReloadImportStatus::BudgetExceeded;
                state->report.failure = GpuPaintEntryFailure::Allocation;
            } catch (...) {
                state->report.status = GpuPaintAuthorityReloadImportStatus::PreflightRejected;
                state->report.failure = GpuPaintEntryFailure::Verification;
            }
            // All failed candidate/scratch owners are already destroyed here.
            // Keep the observed private peak, but do not report it as still live.
            release_input();
            if (state->report.status != GpuPaintAuthorityReloadImportStatus::Imported) {
                state->report.private_live_bytes = 0u;
                if (state->cancel.load(std::memory_order_relaxed)) {
                    state->report.status = GpuPaintAuthorityReloadImportStatus::Cancelled;
                    state->report.failure = GpuPaintEntryFailure::Cancelled;
                }
            }
            state->report.downstream_host_reserve = final_plan.downstream_host_reserve;
            state->report.downstream_gpu_reserve = final_plan.downstream_gpu_reserve;
            try { PaintProfiling::log_info([&](auto& log) {
                log << "phase=gpu_paint_entry_import result=cpu_finished volume_id=" << state->key.volume_id
                    << " target=" << unsigned(state->key.annotation_target)
                    << " admission_stage=" << (publication_checked ? "publication" : "decode")
                    << " status=" << gpu_paint_authority_reload_import_status_name(state->report.status)
                    << " failure=" << gpu_paint_entry_failure_name(state->report.failure)
                    << " completed_roots=" << state->report.completed_root_count
                    << " partial_nodes=" << state->report.partial_node_count
                    << " private_peak_bytes=" << state->report.private_peak_bytes
                    << " private_live_bytes=" << state->report.private_live_bytes
                    << " private_limit_bytes=" << state->report.private_limit_bytes
                    << " private_initial_limit_bytes=" << state->request.max_output_bytes
                    << " private_hard_limit_bytes=" << state->request.decode_output_hard_limit_bytes
                    << " private_limit_min_bytes=" << state->report.private_limit_min_bytes
                    << " private_limit_max_bytes=" << state->report.private_limit_max_bytes
                    << " decode_budget_refresh_count=" << state->report.decode_budget_refresh_count
                    << " decode_budget_sample_failures=" << decode_context.sample_failures
                    << " decode_checkpoint_policy=" << (decode_request.decode_budget_refresh && decode_request.refresh_host_budget && !decode_request.history_identity_only ? 1u : 0u)
                    << " rejected_allocation_bytes=" << state->report.rejected_allocation_bytes
                    << " source_nodes=" << state->report.legacy_source_node_count
                    << " canonical_nodes=" << state->report.explicit_node_count
                    << " retained_roots=" << state->report.explicit_root_count
                    << " peak_root_nodes=" << state->report.peak_root_nodes
                    << " root_work_limit=" << state->report.root_work_limit
                    << " host_headroom=" << final_plan.host_headroom
                    << " gpu_headroom=" << final_plan.gpu_headroom
                    << " downstream_host_reserve=" << final_plan.downstream_host_reserve
                    << " downstream_gpu_reserve=" << final_plan.downstream_gpu_reserve
                    << " host_admitted=" << final_plan.host_admitted
                    << " gpu_admitted=" << final_plan.gpu_admitted
                    << " reserve_basis=" << (publication_checked ? "retained_canonical" : "minimum_canonical")
                    << " budget_policy=" << kGpuPaintEntryBudgetPolicyVersion
                    << " elapsed_us=" << PaintProfiling::timestamp_us() - state->started_us
                    << " input_copy_released=" << (!frozen && state->input_charge == 0u)
                    << " input_released_us=" << input_released_us
                    << " input_charge_remaining_bytes=" << state->input_charge
                    << " candidate_memory_observed=" << candidate_memory_observed
                    << " candidate_memory_valid=" << candidate_memory_valid
                    << " candidate_retained_bytes=" << candidate_retained_bytes
                    << " candidate_peak_bytes=" << candidate_peak_bytes
                    << " candidate_scope_retired=1 candidate_transferred_to_ticket=" << state->owner.initialized
                    << " bounded_workers=1";
                append_entry_budget_diagnostics(log, final_plan);
                const auto cleanup_telemetry = surface_paint_query_host_memory();
                const auto cleanup_ledger = surface_paint_host_memory().stats();
                log << " cleanup_sample_us=" << PaintProfiling::timestamp_us()
                    << " cleanup_host_available_bytes=" << cleanup_telemetry.available_bytes
                    << " cleanup_host_available_valid=" << cleanup_telemetry.available_valid
                    << " cleanup_ledger_used_bytes=" << cleanup_ledger.used_bytes
                    << " cleanup_ledger_peak_bytes=" << cleanup_ledger.peak_bytes
                    << " cleanup_ledger_limit_bytes=" << cleanup_ledger.limit_bytes
                    << " cleanup_ledger_last_rejected_bytes=" << cleanup_ledger.rejected_bytes;
            }); } catch (...) {} // Telemetry must not kill a low-memory worker.
            // Publish completion only after every rejected private owner and
            // the frozen copy are gone. The State lease still owns the lane.
            state->done.store(true, std::memory_order_release);
        }).detach();
        return state->done.load(std::memory_order_acquire);
    } catch (const SurfacePaintHostMemoryExceeded&) {
        state->report.status = GpuPaintAuthorityReloadImportStatus::BudgetExceeded;
        state->report.failure = GpuPaintEntryFailure::HostLedger;
    } catch (const std::bad_alloc&) {
        state->report.status = GpuPaintAuthorityReloadImportStatus::BudgetExceeded;
        state->report.failure = GpuPaintEntryFailure::Allocation;
    } catch (const std::system_error&) {
        state->report.status = GpuPaintAuthorityReloadImportStatus::PreflightRejected;
        state->report.failure = GpuPaintEntryFailure::ThreadLaunch;
    } catch (...) {
        state->report.status = GpuPaintAuthorityReloadImportStatus::PreflightRejected;
        state->report.failure = GpuPaintEntryFailure::Verification;
    }
    // Only launch/admission failure reaches this branch. A successfully launched
    // worker owns both the input charge and completion flag until it retires.
    if (state->report.failure != GpuPaintEntryFailure::None) {
        if (state->input_charge) {
            surface_paint_host_memory().release(size_t(state->input_charge), SurfacePaintHostMemoryKind::Scratch);
            state->input_charge = 0u;
        }
        state->done.store(true, std::memory_order_release);
    }
    return state->done.load(std::memory_order_acquire);
}

bool GpuPaintAuthorityEntryImport::is_cpu_recovery() const noexcept { return m_state->cpu_recovery; }
std::shared_ptr<TriangleSelector> GpuPaintAuthorityEntryImport::take_cpu_selector()
{
    if (!m_state->cpu_recovery || !m_state->done.load(std::memory_order_acquire)) return {};
    if (m_state->cancel.load(std::memory_order_relaxed)) m_state->cpu_selector.reset();
    return std::move(m_state->cpu_selector);
}

bool GpuPaintAuthorityEntryImport::advance_cpu_recovery(const TriangleSelector::TriangleSplittingData& annotation)
{
    const auto state = m_state;
    try {
        if (!state->cancel.load(std::memory_order_relaxed) && state->conversion_mesh) {
            gpu_paint_refresh_host_memory_budget("cpu_entry_capture", 0u);
            const uint64_t charge = gpu_paint_entry_add(4096u,
                gpu_paint_entry_add(gpu_paint_entry_mul(annotation.triangles_to_split.size(),
                    sizeof(TriangleSelector::TriangleBitStreamMapping)),
                    gpu_paint_entry_add((uint64_t(annotation.bitstream.size()) + 7u) / 8u,
                        (uint64_t(annotation.used_states.size()) + 7u) / 8u)));
            if (charge > SIZE_MAX) throw std::bad_alloc();
            surface_paint_host_memory().acquire(size_t(charge), SurfacePaintHostMemoryKind::Scratch);
            state->input_charge = charge;
            auto frozen = std::make_shared<const TriangleSelector::TriangleSplittingData>(annotation);
            std::thread([state, frozen = std::move(frozen)]() mutable {
                const char* reason = "cancelled";
                const auto cancelled = [&] { return state->cancel.load(std::memory_order_relaxed); };
                try {
                    if (!cancelled())
                        state->cpu_selector = gpu_paint_prepare_legacy_conversion_selector(state->conversion_mesh,
                            *frozen, state->request.max_state, reason, state->request.gpu_headroom_bytes, true, cancelled);
                } catch (...) { reason = "allocation_or_preparation_failed"; }
                if (cancelled()) state->cpu_selector.reset();
                frozen.reset();
                surface_paint_host_memory().release(size_t(state->input_charge), SurfacePaintHostMemoryKind::Scratch);
                state->input_charge = 0u;
                try { PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_cpu_entry_recovery result=" << (state->cpu_selector ? "ready" : "rejected")
                        << " reason=" << reason << " annotation_unchanged=1 history_mutated=0 bounded_workers=1";
                }); } catch (...) {}
                state->completed.store(state->total, std::memory_order_relaxed);
                state->done.store(true, std::memory_order_release);
            }).detach();
            return state->done.load(std::memory_order_acquire);
        }
    } catch (...) {
        // No publication occurred. The exact compact source remains in Model.
    }
    if (state->input_charge) {
        surface_paint_host_memory().release(size_t(state->input_charge), SurfacePaintHostMemoryKind::Scratch);
        state->input_charge = 0u;
    }
    state->done.store(true, std::memory_order_release);
    return true;
}

bool GpuPaintAuthorityEntryImport::is_legacy_conversion() const noexcept
{
    return m_state->legacy_conversion;
}

bool GpuPaintAuthorityEntryImport::conversion_source_matches(
    const std::shared_ptr<const TriangleMesh>& mesh, const Transform3d& metric) const noexcept
{
    return m_state->legacy_conversion && m_state->conversion_mesh == mesh &&
        (m_state->conversion_metric.matrix().array() == metric.matrix().array()).all();
}

SurfacePaintLegacyApprox::Result GpuPaintAuthorityEntryImport::take_conversion()
{
    if (!m_state->legacy_conversion || !m_state->done.load(std::memory_order_acquire)) return {};
    if (m_state->cancel.load(std::memory_order_relaxed) &&
        m_state->conversion.failure == SurfacePaintLegacyApprox::Failure::None) {
        m_state->conversion.annotation.reset();
        m_state->conversion.failure = SurfacePaintLegacyApprox::Failure::Cancelled;
        m_state->conversion.detail.clear();
    }
    return std::move(m_state->conversion);
}

bool GpuPaintAuthorityEntryImport::advance_legacy_conversion(
    const TriangleSelector::TriangleSplittingData& annotation)
{
    using Failure = SurfacePaintLegacyApprox::Failure;
    const auto state = m_state;
    const auto reject = [&](Failure failure, const char* detail) {
        state->conversion.failure = failure;
        state->conversion.detail = detail;
    };
    try {
        if (state->cancel.load(std::memory_order_relaxed)) {
            reject(Failure::Cancelled, "conversion cancelled before input capture");
        } else if (!state->conversion_mesh || state->conversion_mesh->facets_count() > UINT32_MAX ||
                   !state->conversion_metric.matrix().allFinite()) {
            reject(Failure::InvalidInput, "missing mesh or invalid physical metric");
        } else {
            gpu_paint_refresh_host_memory_budget("legacy_conversion_capture", 0u);
            const uint64_t input_bytes = gpu_paint_entry_add(4096u,
                gpu_paint_entry_add(gpu_paint_entry_mul(annotation.triangles_to_split.size(),
                    sizeof(TriangleSelector::TriangleBitStreamMapping)),
                    gpu_paint_entry_add((uint64_t(annotation.bitstream.size()) + 7u) / 8u,
                        (uint64_t(annotation.used_states.size()) + 7u) / 8u)));
            if (input_bytes > SIZE_MAX) throw std::bad_alloc();
            surface_paint_host_memory().acquire(size_t(input_bytes), SurfacePaintHostMemoryKind::Scratch);
            state->input_charge = input_bytes;
            auto frozen = std::make_shared<const TriangleSelector::TriangleSplittingData>(annotation);
            std::thread([state, frozen = std::move(frozen)]() mutable {
                SurfacePaintLegacyApprox::Options options;
                // Conversion and exact validation have independent memory
                // phases. A healthy interactive worker has no wall deadline;
                // cancellation and finite wire/depth/allocation bounds remain.
                uint64_t polls = 0u, sampled_us = 0u;
                const auto release_input = [&]() noexcept {
                    frozen.reset();
                    if (state->input_charge) {
                        surface_paint_host_memory().release(size_t(state->input_charge), SurfacePaintHostMemoryKind::Scratch);
                        state->input_charge = 0u;
                    }
                };
                try {
                    // Use actual available bytes for this producer, reserving
                    // downstream entry headroom. The core's batch default is
                    // not a universal limit for large interactive conversions.
                    gpu_paint_refresh_host_memory_budget("legacy_conversion_prepare", 0u);
                    options.max_scratch_bytes = gpu_paint_plan_entry_continuation(surface_paint_query_host_memory(),
                        surface_paint_host_memory().stats(), state->conversion_mesh->facets_count(),
                        0u, kGpuPaintEntryTaskCap).private_limit;
                    options.cancelled = [&] {
                        if (state->cancel.load(std::memory_order_relaxed)) return true;
                        if ((polls++ & 1023u) == 0u) {
                            const uint64_t now = PaintProfiling::timestamp_us();
                            if (now - sampled_us >= 250000u) {
                                gpu_paint_refresh_host_memory_budget("legacy_conversion_checkpoint", 0u);
                                sampled_us = now;
                            }
                        }
                        return false;
                    };
                    options.progress = [&](const SurfacePaintLegacyApprox::Progress& progress) {
                        state->completed.store(size_t(progress.completed_roots), std::memory_order_relaxed);
                        state->processed.store(progress.source_nodes + progress.output_nodes, std::memory_order_relaxed);
                    };
                    state->conversion = SurfacePaintLegacyApprox::convert(*frozen,
                        state->conversion_mesh->its, state->conversion_metric, options);
                    release_input();
                    if (state->conversion) {
                        state->completed.store(0u, std::memory_order_relaxed);
                        state->processed.store(0u, std::memory_order_relaxed);
                        state->validating.store(true, std::memory_order_relaxed);
                        // This stage builds a canonical Store, not the compact
                        // converter output. Reuse entry's actual-byte policy;
                        // the retained annotation is already charged globally.
                        struct ValidationBudget {
                            State* state;
                            uint64_t hard_limit;
                        } budget{state.get(), kGpuPaintEntryTaskCap};
                        GpuPaintAuthorityReloadImportRequest request;
                        request.volume_id = state->key.volume_id;
                        request.facet_count = uint32_t(state->conversion_mesh->facets_count());
                        request.new_epoch_revision = state->request.new_epoch_revision;
                        request.structural_node_budget = size_t(options.max_nodes);
                        request.allow_empty_value = true;
                        request.cancel = &state->cancel;
                        request.completed_roots = &state->completed;
                        request.max_output_bytes = budget.hard_limit;
                        request.decode_output_hard_limit_bytes = budget.hard_limit;
                        request.refresh_host_budget = true;
                        request.decode_budget_context = &budget;
                        request.decode_budget_refresh = [](void* opaque, const GpuPaintEntryDecodeCheckpoint& checkpoint) noexcept {
                            auto& current = *static_cast<ValidationBudget*>(opaque);
                            current.state->processed.store(checkpoint.source_node_count, std::memory_order_relaxed);
                            if (current.state->cancel.load(std::memory_order_relaxed)) return checkpoint.private_live_bytes;
                            try {
                                gpu_paint_refresh_host_memory_budget("legacy_conversion_validation", 0u);
                                return gpu_paint_plan_entry_continuation(surface_paint_query_host_memory(),
                                    surface_paint_host_memory().stats(), current.state->conversion_mesh->facets_count(),
                                    checkpoint.private_live_bytes, current.hard_limit).private_limit;
                            } catch (...) { return checkpoint.private_live_bytes; }
                        };
                        GpuPaintSparseHierarchyStoreOwner verified;
                        GpuPaintAuthorityReloadImportReport report;
                        gpu_paint_import_authority_store_from_annotation(*state->conversion.annotation, request, verified, report);
                        if (state->cancel.load(std::memory_order_relaxed)) {
                            state->conversion.failure = Failure::Cancelled;
                            state->conversion.detail = "conversion cancelled during strict validation";
                        } else if (report.status != GpuPaintAuthorityReloadImportStatus::Imported ||
                            !report.semantic_equivalence_verified || !report.exact_legacy_value_validated) {
                            state->conversion.failure = report.status == GpuPaintAuthorityReloadImportStatus::BudgetExceeded ?
                                Failure::ScratchBudget : Failure::InvalidInput;
                            state->conversion.detail = "converted candidate rejected by strict importer";
                        }
                    }
                } catch (const std::bad_alloc&) {
                    state->conversion.failure = Failure::ScratchBudget;
                    state->conversion.detail.clear();
                } catch (...) {
                    state->conversion.failure = Failure::InvalidInput;
                    state->conversion.detail.clear();
                }
                release_input();
                if (state->cancel.load(std::memory_order_relaxed) && state->conversion.failure == Failure::None) {
                    state->conversion.failure = Failure::Cancelled;
                    state->conversion.detail.clear();
                }
                if (state->conversion.failure != Failure::None) state->conversion.annotation.reset();
                try { PaintProfiling::log_info([&](auto& log) {
                    std::string detail = state->conversion.detail;
                    std::replace(detail.begin(), detail.end(), ' ', '_');
                    log << "phase=gpu_paint_legacy_conversion result=" << (state->conversion ? "candidate_ready" : "rejected")
                        << " failure=" << SurfacePaintLegacyApprox::failure_name(state->conversion.failure)
                        << " failure_detail=" << (detail.empty() ? "none" : detail)
                        << " source_nodes=" << state->conversion.metrics.source_nodes
                        << " output_nodes=" << state->conversion.metrics.output_nodes
                        << " node_limit=" << options.max_nodes
                        << " scratch_limit_bytes=" << options.max_scratch_bytes
                        << " time_limit_ms=" << options.max_time_ms
                        << " depth_limit=" << options.max_depth
                        << " project_id=" << state->key.project_identity << " object_id=" << state->key.object_id
                        << " volume_id=" << state->key.volume_id << " annotation_token=" << state->token
                        << " exact_roots=" << state->conversion.metrics.exact_roots
                        << " approximate_roots=" << state->conversion.metrics.approximate_roots
                        << " max_cell_mm=" << state->conversion.metrics.max_approx_cell_mm
                        << " mismatch_mm2=" << state->conversion.metrics.mismatch_mm2
                        << " private_peak_bytes=" << state->conversion.metrics.peak_scratch_bytes
                        << " elapsed_us=" << PaintProfiling::timestamp_us() - state->started_us
                        << " original_unchanged=1 strict_validation=" << bool(state->conversion)
                        << " bounded_workers=1";
                }); } catch (...) {}
                state->done.store(true, std::memory_order_release);
            }).detach();
            return state->done.load(std::memory_order_acquire);
        }
    } catch (const std::bad_alloc&) {
        state->conversion.failure = Failure::ScratchBudget;
    } catch (const std::system_error&) {
        state->conversion.failure = Failure::InvalidInput;
    } catch (...) {
        state->conversion.failure = Failure::InvalidInput;
    }
    if (state->input_charge) {
        surface_paint_host_memory().release(size_t(state->input_charge), SurfacePaintHostMemoryKind::Scratch);
        state->input_charge = 0u;
    }
    state->done.store(true, std::memory_order_release);
    return true;
}

void GpuPaintAuthorityEntryImport::take(GpuPaintSparseHierarchyStoreOwner& owner,
    GpuPaintAuthorityReloadImportReport& report)
{
    if (!m_state->done.load(std::memory_order_acquire)) return;
    report = m_state->report;
    if (report.status == GpuPaintAuthorityReloadImportStatus::Imported && m_state->owner.initialized)
        owner = std::move(m_state->owner);
}
} // namespace Slic3r::GUI
