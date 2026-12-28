#pragma once

#include "PageRegionEdit.hpp"
#include "../Authority/CanonicalStoreValue.hpp"
#include "../Fill/CpuPageFillLimits.hpp"
#include <chrono>
#include <thread>

namespace Slic3r::GUI {

// Produces a private, immutable candidate. Only the normal owner-thread
// history/residency transaction may publish it. No GL context or gizmo pointer
// crosses the worker boundary.
struct GpuPaintPageRegionEditResult {
    GpuPaintTerminalPageCandidateStatus status = GpuPaintTerminalPageCandidateStatus::Rejected;
    std::shared_ptr<const GpuPaintCanonicalPageReceipt> receipt;
    GpuPaintPageRegionEditStats stats;
    uint64_t elapsed_us = 0, peak_bytes = 0, limit_bytes = 0;
    SurfacePaintHostMemoryRejection memory_rejection;
    const char* failure_stage = "none";
    std::string error;
};

inline GpuPaintPageRegionEditResult gpu_paint_prepare_page_region_edit(
    const GpuPaintCanonicalPageBaseline& baseline,
    const GpuPaintRegionEdit& edit, const SurfacePaintRevision& target,
    const std::shared_ptr<std::atomic<bool>>& cancel,
    uint64_t limit = PageFill::cpu_sparse::kFillCommitHostLimitBytes)
{
    GpuPaintPageRegionEditResult result;
    const auto started = std::chrono::steady_clock::now();
    result.limit_bytes = std::min(limit, PageFill::cpu_sparse::kFillCommitHostLimitBytes);
    SurfacePaintHostMemoryScope scope(result.limit_bytes);
    GpuPaintArchivePrepareReport archive_report;
    const char* stage = "admission";
    const auto reject = [&](const char* reason) {
        result.status = GpuPaintTerminalPageCandidateStatus::Rejected;
        result.failure_stage = archive_report.failure != GpuPaintArchivePrepareFailure::None ? archive_report.stage : stage;
        result.error = reason;
        result.receipt.reset();
    };
    try {
        if (!baseline.valid() || edit.base_revision != baseline.revision ||
            edit.validated_source_facets != baseline.root_count || edit.empty() ||
            target.mesh_revision != baseline.revision.mesh_revision ||
            target.domain_revision != baseline.revision.domain_revision ||
            baseline.revision.commit_revision == UINT64_MAX ||
            target.commit_revision != baseline.revision.commit_revision + 1u || !target.stroke_id)
            throw std::runtime_error("Page fill frozen revision mismatch");
        // Existing immutable members are shared, not copied or globally charged
        // twice. Include their retention in this task's hard private budget.
        const uint64_t retained = edit.member_source ? edit.member_source->retained_bytes() :
            uint64_t(edit.cells.capacity()) * sizeof(GpuPaintRegionCell);
        stage = "retained_members";
        scope.check(retained);
        scope.acquired(retained);
        struct BorrowedReservation {
            SurfacePaintHostMemoryScope& scope;
            uint64_t bytes;
            ~BorrowedReservation() { scope.released(bytes); }
        } reservation{scope, retained};
        stage = "edit_pages";
        const auto archive = gpu_paint_edit_page_region(baseline.archive,
            static_cast<uint32_t>(baseline.default_state), edit, cancel, result.stats, &archive_report);
        stage = "terminal_receipt";
        GpuPaintCanonicalPageReceipt value;
        result.status = GpuPaintCanonicalPageReceipt::prepare_terminal_page_semantic_candidate(
            archive, target, baseline.root_count, baseline.default_state,
            baseline.revision.commit_revision, 1u, baseline.semantic_identity,
            GpuPaintCanonicalPageAuthorityOperation::RegionCells, value);
        if (result.status == GpuPaintTerminalPageCandidateStatus::Prepared)
            result.receipt = surface_paint_host_shared<GpuPaintCanonicalPageReceipt>(std::move(value));
        else if (result.status != GpuPaintTerminalPageCandidateStatus::NoChange)
            throw std::runtime_error("Page fill semantic candidate rejected");
        page_region_edit_detail::checkpoint(cancel);
        if (!scope.valid) throw std::runtime_error("Page fill memory ownership mismatch");
    } catch (const SurfacePaintHostMemoryScopeExceeded& error) {
        result.memory_rejection = error.rejection;
        reject(error.what());
    } catch (const SurfacePaintHostMemoryExceeded& error) {
        result.memory_rejection = error.rejection;
        reject(error.what());
    } catch (const std::exception& error) {
        reject(error.what());
    } catch (...) {
        reject("Page fill preparation failed");
    }
    result.peak_bytes = scope.peak_bytes;
    // Result/parent/members may outlive this worker. Their final destruction
    // belongs to the global ledger, never this thread-local preparation scope.
    scope.close();
    result.elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - started).count();
    return result;
}

class GpuPaintPageRegionEditJob {
    struct State {
        std::shared_ptr<std::atomic<bool>> cancel = std::make_shared<std::atomic<bool>>(false);
        std::atomic<bool> done{false};
        GpuPaintPageRegionEditResult result;
    };
    std::shared_ptr<State> m_state = std::make_shared<State>();
public:
    // Unique GUI owner cancels even if a detached worker retains the state.
    ~GpuPaintPageRegionEditJob() { m_state->cancel->store(true, std::memory_order_relaxed); }
    GpuPaintPageRegionEditJob(const GpuPaintPageRegionEditJob&) = delete;
    GpuPaintPageRegionEditJob& operator=(const GpuPaintPageRegionEditJob&) = delete;
    GpuPaintPageRegionEditJob() = default;
    static std::unique_ptr<GpuPaintPageRegionEditJob> start(
        GpuPaintCanonicalPageBaseline baseline, std::shared_ptr<const GpuPaintRegionEdit> edit,
        SurfacePaintRevision target)
    {
        auto job = std::make_unique<GpuPaintPageRegionEditJob>();
        std::thread([state = job->m_state, baseline = std::move(baseline), edit = std::move(edit), target] {
            try {
                state->result = gpu_paint_prepare_page_region_edit(baseline, *edit, target, state->cancel);
            } catch (...) {
                // Even an allocation failure while formatting a diagnostic must
                // finish the worker without terminating the process.
                state->result.status = GpuPaintTerminalPageCandidateStatus::Rejected;
                state->result.receipt.reset();
            }
            state->done.store(true, std::memory_order_release);
        }).detach();
        return job;
    }
    const GpuPaintPageRegionEditResult* result() const noexcept {
        return m_state->done.load(std::memory_order_acquire) ? &m_state->result : nullptr;
    }
};
}
