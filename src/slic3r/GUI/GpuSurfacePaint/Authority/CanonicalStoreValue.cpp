#include "CanonicalStoreValue.hpp"
#include "CanonicalPageBatch.hpp"

#include "../Archive/CanonicalPageSource.hpp"
#include "../Policy/HierarchyRollout.hpp"
#include "SparseHierarchyStoreBridge.hpp"
#include "libslic3r/PaintProfiling.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <limits>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace Slic3r::GUI {
namespace {

bool revision_domain_matches(const SurfacePaintRevision& lhs,
                             const SurfacePaintRevision& rhs) noexcept
{
    return lhs.mesh_revision == rhs.mesh_revision &&
        lhs.domain_revision == rhs.domain_revision;
}

GpuPaintCanonicalStoreValueKind value_kind(
    GpuPaintCanonicalPageReceiptProvenance provenance) noexcept
{
    switch (provenance) {
    case GpuPaintCanonicalPageReceiptProvenance::CanonicalStoreProjection:
        return GpuPaintCanonicalStoreValueKind::StoreProjection;
    case GpuPaintCanonicalPageReceiptProvenance::UniformReset:
    case GpuPaintCanonicalPageReceiptProvenance::TerminalWorkingCandidate:
        return GpuPaintCanonicalStoreValueKind::
            TerminalWorkingCandidate;
    case GpuPaintCanonicalPageReceiptProvenance::TerminalWorkingShadow:
        return GpuPaintCanonicalStoreValueKind::TerminalWorking;
    default:
        return GpuPaintCanonicalStoreValueKind::Empty;
    }
}

uint64_t saturating_add(uint64_t lhs, uint64_t rhs) noexcept
{
    return rhs > std::numeric_limits<uint64_t>::max() - lhs ?
        std::numeric_limits<uint64_t>::max() : lhs + rhs;
}

uint64_t saturating_multiply(uint64_t lhs, uint64_t rhs) noexcept
{
    return lhs != 0u && rhs > std::numeric_limits<uint64_t>::max() / lhs ?
        std::numeric_limits<uint64_t>::max() : lhs * rhs;
}

// Serializes frozen-graph preparation across owners. Task retains the token
// until its last raw/cold owner retires, including after GUI cancellation.
std::shared_ptr<const void> claim_cold_history_slot()
{
    static std::mutex mutex;
    static std::weak_ptr<const void> active;
    std::lock_guard<std::mutex> lock(mutex);
    if (!active.expired()) return {};
    auto token = std::make_shared<const uint8_t>(0u);
    active = token;
    return token;
}

struct RetainedEstimate {
    uint64_t page_bytes = 0u;
    uint64_t cpu_bytes = 0u;
    uint64_t archive_metadata_bytes = 0u;
    uint64_t unique_page_block_bytes = 0u;
    uint64_t unique_raw_page_block_bytes = 0u;
    uint64_t unique_root_directory_bytes = 0u;
    uint64_t unique_root_block_bytes = 0u;
    uint64_t canonical_source_bytes = 0u;
};

void copy_retained_accounting(const GpuPaintCanonicalStoreShadowReport& source,
    GpuPaintCanonicalStoreShadowReport& target) noexcept
{
    target.retained_page_estimate_bytes = source.retained_page_estimate_bytes;
    target.retained_archive_metadata_estimate_bytes = source.retained_archive_metadata_estimate_bytes;
    target.retained_unique_page_block_estimate_bytes = source.retained_unique_page_block_estimate_bytes;
    target.retained_unique_raw_page_block_estimate_bytes = source.retained_unique_raw_page_block_estimate_bytes;
    target.retained_unique_root_directory_estimate_bytes = source.retained_unique_root_directory_estimate_bytes;
    target.retained_canonical_source_estimate_bytes = source.retained_canonical_source_estimate_bytes;
    target.retained_current_page_estimate_bytes = source.retained_current_page_estimate_bytes;
    target.retained_cpu_projection_estimate_bytes = source.retained_cpu_projection_estimate_bytes;
    target.history_page_estimate_bytes = source.history_page_estimate_bytes;
    target.retained_budget_exceeded_by_current = source.retained_budget_exceeded_by_current;
    target.current_retained_unconditionally = source.current_retained_unconditionally;
    target.predecessor_available = source.predecessor_available;
    target.predecessor_retained = source.predecessor_retained;
    // Without a cursor predecessor, retain the caller's publication-preflight fields.
    if (source.predecessor_available) {
        target.predecessor_incremental_page_estimate_bytes = source.predecessor_incremental_page_estimate_bytes;
        target.predecessor_fits_budget = source.predecessor_fits_budget;
    }
}

RetainedEstimate retained_estimate(
    const std::vector<std::shared_ptr<const GpuPaintCanonicalStoreValue>>&
        values, std::vector<size_t>* incremental = nullptr)
{
    RetainedEstimate result;
    uint64_t charged = 0;
    std::unordered_set<const void*> value_owners;
    std::unordered_set<const void*> receipt_owners;
    std::unordered_set<const void*> archive_owners;
    std::unordered_set<const void*> source_owners;
    std::unordered_set<const void*> page_block_owners;
    std::unordered_set<const void*> cold_block_owners;
    std::unordered_set<const void*> cold_storage_owners;
    std::unordered_set<const void*> root_directory_owners;
    std::unordered_set<const void*> root_block_owners;
    std::unordered_set<const void*> semantic_tree_owners;
    std::unordered_set<const void*> cpu_owners;

    for (const auto& value : values) {
        if (incremental) incremental->push_back(0);
        if (value == nullptr || !value_owners.insert(value.get()).second)
            continue;
        const uint64_t value_bytes = saturating_add(
            sizeof(GpuPaintCanonicalStoreValue),
            value->kind() ==
                    GpuPaintCanonicalStoreValueKind::ImplicitDefaultPage ?
                sizeof(GpuPaintCanonicalPageBaseline) : 0u);
        result.archive_metadata_bytes = saturating_add(
            result.archive_metadata_bytes, value_bytes);
        result.page_bytes = saturating_add(
            result.page_bytes, value_bytes);
        const auto& receipt = value->page_receipt_owner();
        const GpuPaintCanonicalPageBaseline direct_baseline =
            receipt == nullptr ? value->page_baseline() :
                GpuPaintCanonicalPageBaseline {};
        if (receipt != nullptr && receipt_owners.insert(receipt.get()).second) {
            const uint64_t receipt_bytes = saturating_add(
                sizeof(GpuPaintCanonicalPageReceipt),
                receipt->root_digest_tree().retained_bytes());
            result.archive_metadata_bytes = saturating_add(
                result.archive_metadata_bytes, receipt_bytes);
            result.page_bytes = saturating_add(result.page_bytes,
                                               receipt_bytes);
        }
        const auto archive = receipt != nullptr ? receipt->archive() :
            direct_baseline.archive;
        if (archive != nullptr && archive_owners.insert(archive.get()).second) {
            // Root-record pages, directory pages and payload blocks are
            // immutable shared owners. Charge their small owner directories
            // here and their payloads separately below, only once across the
            // whole Page history.
            uint64_t materialized_directory_pages = 0u;
            for (const auto& directory_page : archive->root_directory)
                if (directory_page != nullptr)
                    ++materialized_directory_pages;
            const uint64_t conservative_directory_bytes =
                saturating_multiply(materialized_directory_pages,
                    sizeof(GpuPaintArchiveRootDirectoryPage));
            const uint64_t intrinsic_metadata_bytes = saturating_add(
                sizeof(GpuPaintWorkingPageArchive),
                archive->retained_metadata_bytes >
                        conservative_directory_bytes ?
                    archive->retained_metadata_bytes -
                        conservative_directory_bytes :
                    0u);
            result.archive_metadata_bytes = saturating_add(
                result.archive_metadata_bytes, intrinsic_metadata_bytes);
            result.page_bytes = saturating_add(result.page_bytes,
                                               intrinsic_metadata_bytes);

            for (const auto& directory_page : archive->root_directory) {
                if (directory_page != nullptr &&
                    root_directory_owners.insert(
                        directory_page.get()).second) {
                    result.unique_root_directory_bytes = saturating_add(
                        result.unique_root_directory_bytes,
                        sizeof(GpuPaintArchiveRootDirectoryPage));
                }
            }
            for (const auto& root_block :
                 archive->roots.block_owners()) {
                if (root_block != nullptr &&
                    root_block_owners.insert(root_block.get()).second) {
                    result.unique_root_block_bytes = saturating_add(
                        result.unique_root_block_bytes,
                        saturating_add(
                            sizeof(GpuPaintArchiveRootTable::Block),
                            saturating_multiply(root_block->capacity(),
                                sizeof(GpuPaintArchiveRoot))));
                }
            }
            for (const auto& block : archive->blocks) {
                if (block != nullptr &&
                    page_block_owners.insert(block.get()).second) {
                    const uint64_t raw_bytes = saturating_add(
                        sizeof(GpuPaintWorkingPageArchive::Block),
                        saturating_multiply(block->capacity(), sizeof(GpuPaintArchivePage)));
                    result.unique_raw_page_block_bytes = saturating_add(
                        result.unique_raw_page_block_bytes, raw_bytes);
                    result.unique_page_block_bytes = saturating_add(
                        result.unique_page_block_bytes, raw_bytes);
                }
            }
            for (const auto& block : archive->cold_blocks) {
                if (!block || !cold_block_owners.insert(block.get()).second)
                    continue;
                result.unique_page_block_bytes = saturating_add(
                    result.unique_page_block_bytes, block->retained_bytes());
                if (cold_storage_owners.insert(block->storage_identity()).second)
                    result.unique_page_block_bytes = saturating_add(
                        result.unique_page_block_bytes, block->storage_retained_bytes());
            }
            if (archive->page_semantic_tree != nullptr &&
                (archive->canonical_source == nullptr ||
                 archive->canonical_source->page_semantic_tree().get() !=
                     archive->page_semantic_tree.get()) &&
                semantic_tree_owners.insert(
                    archive->page_semantic_tree.get()).second) {
                const uint64_t semantic_tree_bytes =
                    archive->page_semantic_tree->retained_bytes();
                result.archive_metadata_bytes = saturating_add(
                    result.archive_metadata_bytes, semantic_tree_bytes);
                result.page_bytes = saturating_add(
                    result.page_bytes, semantic_tree_bytes);
            }
            if (archive->canonical_source != nullptr &&
                source_owners.insert(archive->canonical_source.get()).second) {
                result.canonical_source_bytes = saturating_add(
                    result.canonical_source_bytes,
                    archive->canonical_source->retained_bytes());
            }
        }

        const auto& cpu = value->cpu_hierarchy_owner();
        if (cpu != nullptr && cpu_owners.insert(cpu.get()).second) {
            result.cpu_bytes = saturating_add(result.cpu_bytes,
                saturating_multiply(value->identity().explicit_node_count,
                    sizeof(SurfacePaintHierarchyNodeSnapshot)));
        }
        if (incremental) {
            auto bytes = saturating_add(result.page_bytes, result.unique_page_block_bytes);
            bytes = saturating_add(bytes, result.unique_root_block_bytes);
            bytes = saturating_add(bytes, result.unique_root_directory_bytes);
            bytes = saturating_add(bytes, result.canonical_source_bytes);
            bytes = saturating_add(bytes, result.cpu_bytes);
            incremental->back() = bytes - charged;
            charged = bytes;
        }
    }
    result.page_bytes = saturating_add(
        result.page_bytes, result.unique_page_block_bytes);
    result.archive_metadata_bytes = saturating_add(
        result.archive_metadata_bytes, result.unique_root_block_bytes);
    result.page_bytes = saturating_add(
        result.page_bytes, result.unique_root_block_bytes);
    result.page_bytes = saturating_add(
        result.page_bytes, result.unique_root_directory_bytes);
    result.page_bytes = saturating_add(
        result.page_bytes, result.canonical_source_bytes);
    return result;
}

RetainedEstimate retained_estimate(
    const std::shared_ptr<const GpuPaintCanonicalStoreValue>& value)
{
    return retained_estimate(
        std::vector<std::shared_ptr<const GpuPaintCanonicalStoreValue>> {
            value});
}

bool receipt_matches_target(
    const GpuPaintCanonicalPageReceipt& receipt,
    const SurfacePaintRevision& revision,
    const SurfacePaintSparseStructuralIdentity& compatibility_identity)
    noexcept
{
    return receipt.compatibility_identity_available() ?
        receipt.matches(revision, compatibility_identity,
                        receipt.root_count(), receipt.default_state()) :
        receipt.matches_page_semantic(
            revision, receipt.page_semantic_identity(),
            receipt.root_count(), receipt.default_state());
}

bool value_links_terminal_receipt(
    const std::shared_ptr<const GpuPaintCanonicalStoreValue>& current,
    const GpuPaintCanonicalPageReceipt& receipt,
    const SurfacePaintRevision& target_revision) noexcept
{
    if (current == nullptr ||
        !revision_domain_matches(current->logical_revision(),
                                 target_revision) ||
        current->logical_revision().commit_revision !=
            receipt.base_commit_revision())
        return false;
    // Every pre-publication candidate is linked to the exact Page value frozen
    // at pointer-down. Compatibility identity is additional evidence for a
    // terminal shadow; it must never substitute for the Page predecessor.
    if (receipt.provenance() ==
            GpuPaintCanonicalPageReceiptProvenance::TerminalWorkingCandidate ||
        receipt.provenance() == GpuPaintCanonicalPageReceiptProvenance::UniformReset)
        return current->page_backed() &&
            receipt.predecessor_page_semantic_identity().valid() &&
            current->page_semantic_identity() ==
                receipt.predecessor_page_semantic_identity();
    return receipt.compatibility_identity_available() &&
        current->compatibility_identity_available() &&
        current->identity() == receipt.baseline_identity();
}

} // namespace

std::vector<size_t> gpu_paint_checkpoint_costs(
    const std::vector<std::shared_ptr<const GpuPaintCanonicalStoreValue>>& values)
{
    std::vector<size_t> costs;
    costs.reserve(values.size());
    retained_estimate(values, &costs);
    return costs;
}

struct GpuPaintCanonicalStoreColdHistoryPreparation::Task {
    // Declared first so the live-worker slot is returned after all Page owners.
    std::shared_ptr<const void> slot;
    std::shared_ptr<std::atomic<bool>> cancelled = std::make_shared<std::atomic<bool>>(false);
    const GpuPaintCanonicalStoreOwner* owner = nullptr;
    uint64_t epoch = 0u, retained_budget = 0u, started_us = 0u;
    size_t cursor = 0u, horizon = 0u;
    std::vector<std::shared_ptr<const GpuPaintCanonicalStoreValue>> original;
    std::vector<std::shared_ptr<const GpuPaintCanonicalStoreValue>> prepared;
    std::vector<std::shared_ptr<const GpuPaintWorkingPageArchive>> archives;
    std::vector<std::shared_ptr<const GpuPaintWorkingPageArchive>> cold_archives;
    std::atomic<GpuPaintCanonicalStoreColdHistoryStatus> status{GpuPaintCanonicalStoreColdHistoryStatus::Pending};
    mutable std::mutex report_mutex;
    GpuPaintCanonicalStoreColdHistoryReport report;
    std::atomic<bool> consumer_retired{false};
    std::mutex retirement_mutex;
    std::condition_variable retirement_ready;
    ~Task() {
        if (!slot) return;
        try { PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_cold_history result=retiring"
                << " owner_epoch=" << epoch << " source_page_bytes=" << report.source_page_bytes
                << " cold_page_bytes=" << report.cold_page_bytes
                << " disk_payload_bytes=" << report.disk_payload_bytes
                << " elapsed_us=" << PaintProfiling::timestamp_us() - started_us
                << " charges_released_only_by_owner_destruction=1";
        }); } catch (...) {}
    }
};

GpuPaintCanonicalStoreColdHistoryPreparation::~GpuPaintCanonicalStoreColdHistoryPreparation()
{
    cancel("handle_retired");
    if (m_task) {
        {
            std::lock_guard<std::mutex> lock(m_task->retirement_mutex);
            m_task->consumer_retired.store(true, std::memory_order_release);
        }
        m_task->retirement_ready.notify_one();
    }
}

std::weak_ptr<const void> GpuPaintCanonicalStoreColdHistoryPreparation::retirement_slot() const noexcept
{
    const auto task = m_task;
    if (!task) return {};
    std::lock_guard<std::mutex> lock(task->report_mutex);
    return task->slot;
}

void GpuPaintCanonicalStoreColdHistoryPreparation::cancel(const char* reason) noexcept
{
    const auto task = m_task;
    if (!task) return;
    // Serialize with the worker's Ready publication and the owner's adoption.
    std::lock_guard<std::mutex> lock(task->report_mutex);
    if (task->cancelled->exchange(true, std::memory_order_relaxed)) return;
    try { PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_cold_history result=cancelled reason=" << reason
            << " owner_epoch=" << task->epoch
            << " worker_terminal=" << (task->status.load(std::memory_order_acquire) != GpuPaintCanonicalStoreColdHistoryStatus::Pending)
            << " slot_retained_until_retirement=1 authority_mutated=0";
    }); } catch (...) {}
}

GpuPaintCanonicalStorePublicationToken::
GpuPaintCanonicalStorePublicationToken(
    GpuPaintCanonicalStorePublicationToken&& other) noexcept
{
    *this = std::move(other);
}

GpuPaintCanonicalStorePublicationToken&
GpuPaintCanonicalStorePublicationToken::operator=(
    GpuPaintCanonicalStorePublicationToken&& other) noexcept
{
    if (this == &other)
        return *this;
    m_armed = std::exchange(other.m_armed, false);
    m_owner = std::exchange(other.m_owner, nullptr);
    m_published_epoch = std::exchange(other.m_published_epoch, 0u);
    m_previous_cursor = std::exchange(other.m_previous_cursor, 0u);
    m_previous_horizon = std::exchange(other.m_previous_horizon, 0u);
    m_previous_circuit_broken =
        std::exchange(other.m_previous_circuit_broken, false);
    m_previous_failure_mask =
        std::exchange(other.m_previous_failure_mask, 0u);
    m_previous_failure_commit_revision =
        std::exchange(other.m_previous_failure_commit_revision, 0u);
    m_previous_current = std::move(other.m_previous_current);
    m_published_current = std::move(other.m_published_current);
    m_previous_history = std::move(other.m_previous_history);
    return *this;
}

struct GpuPaintCanonicalStoreOwner::ProjectionTask {
    std::mutex mutex;
    std::condition_variable ready;
    std::atomic<bool> cancel_requested {false};
    GpuPaintCanonicalStoreProjectionStatus status =
        GpuPaintCanonicalStoreProjectionStatus::Pending;
    std::shared_ptr<const GpuPaintCanonicalStoreValue> source;
    std::shared_ptr<const SurfacePaintSparseHierarchy> hierarchy;
    std::shared_ptr<const SurfacePaintSparseStructuralStore> store;
    GpuPaintPageMaterializationReport materialization_report;
};

const char* gpu_paint_canonical_store_shadow_status_name(
    GpuPaintCanonicalStoreShadowStatus status) noexcept
{
    switch (status) {
    case GpuPaintCanonicalStoreShadowStatus::Seeded: return "seeded";
    case GpuPaintCanonicalStoreShadowStatus::Published: return "published";
    case GpuPaintCanonicalStoreShadowStatus::ReseededAfterGap:
        return "reseeded_after_gap";
    case GpuPaintCanonicalStoreShadowStatus::HistoryPrepared:
        return "history_prepared";
    case GpuPaintCanonicalStoreShadowStatus::HistorySwitched:
        return "history_switched";
    case GpuPaintCanonicalStoreShadowStatus::RepresentationUpgraded:
        return "representation_upgraded";
    case GpuPaintCanonicalStoreShadowStatus::NoChange: return "no_change";
    case GpuPaintCanonicalStoreShadowStatus::Stale: return "stale";
    case GpuPaintCanonicalStoreShadowStatus::MissingHistory:
        return "missing_history";
    case GpuPaintCanonicalStoreShadowStatus::IdentityMismatch:
        return "identity_mismatch";
    case GpuPaintCanonicalStoreShadowStatus::AuthorityCircuitBroken:
        return "authority_circuit_broken";
    case GpuPaintCanonicalStoreShadowStatus::AllocationFailed:
        return "allocation_failed";
    default: return "invalid_input";
    }
}

const char* gpu_paint_canonical_store_projection_status_name(
    GpuPaintCanonicalStoreProjectionStatus status) noexcept
{
    switch (status) {
    case GpuPaintCanonicalStoreProjectionStatus::Pending: return "pending";
    case GpuPaintCanonicalStoreProjectionStatus::Ready: return "ready";
    case GpuPaintCanonicalStoreProjectionStatus::Adopted: return "adopted";
    case GpuPaintCanonicalStoreProjectionStatus::Cancelled:
        return "cancelled";
    case GpuPaintCanonicalStoreProjectionStatus::Rejected: return "rejected";
    case GpuPaintCanonicalStoreProjectionStatus::Stale: return "stale";
    default: return "empty";
    }
}

void gpu_paint_log_canonical_store_shadow(
    const char* source,
    const SurfacePaintRevision& revision,
    const GpuPaintCanonicalStoreShadowReport& report) noexcept
{
    try {
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_canonical_store_shadow"
                << " stroke_id=" << revision.stroke_id
                << " result="
                << gpu_paint_canonical_store_shadow_status_name(report.status)
                << " source=" << (source != nullptr ? source : "unknown")
                << " commit_revision=" << revision.commit_revision
                << " source_commit_revision="
                << report.source_commit_revision
                << " target_commit_revision="
                << report.target_commit_revision
                << " logical_hash=" << report.logical_hash
                << " page_owner_retained="
                << PaintProfiling::bool_flag(report.page_owner_retained)
                << " cpu_owner_retained="
                << PaintProfiling::bool_flag(report.cpu_owner_retained)
                << " raw_exact="
                << PaintProfiling::bool_flag(report.raw_exact)
                << " folded_semantic_exact="
                << PaintProfiling::bool_flag(
                       report.folded_semantic_exact)
                << " history_horizon=" << report.history_horizon
                << " history_size=" << report.history_size
                << " history_cursor=" << report.history_cursor
                << " history_gap="
                << PaintProfiling::bool_flag(report.history_gap)
                << " retained_budget_bytes="
                << report.retained_budget_bytes
                << " retained_budget_scope=history_increment_over_current"
                << " retained_accounting_us=" << report.retained_accounting_us
                << " retained_accounting_cache_hit="
                << PaintProfiling::bool_flag(report.retained_accounting_cache_hit)
                << " retained_page_estimate_bytes="
                << report.retained_page_estimate_bytes
                << " retained_archive_metadata_estimate_bytes="
                << report.retained_archive_metadata_estimate_bytes
                << " retained_unique_page_block_estimate_bytes="
                << report.retained_unique_page_block_estimate_bytes
                << " retained_unique_root_directory_estimate_bytes="
                << report.retained_unique_root_directory_estimate_bytes
                << " retained_canonical_source_estimate_bytes="
                << report.retained_canonical_source_estimate_bytes
                << " retained_current_page_estimate_bytes="
                << report.retained_current_page_estimate_bytes
                << " history_page_estimate_bytes="
                << report.history_page_estimate_bytes
                << " predecessor_incremental_page_estimate_bytes="
                << report.predecessor_incremental_page_estimate_bytes
                << " predecessor_preflight_required_bytes="
                << report.predecessor_preflight_required_bytes
                << " retained_cpu_projection_estimate_bytes="
                << report.retained_cpu_projection_estimate_bytes
                << " evicted_history_entries="
                << report.evicted_history_entries
                << " retained_budget_exceeded_by_current="
                << PaintProfiling::bool_flag(
                       report.retained_budget_exceeded_by_current)
                << " current_retained_unconditionally="
                << PaintProfiling::bool_flag(
                       report.current_retained_unconditionally)
                << " predecessor_available="
                << PaintProfiling::bool_flag(report.predecessor_available)
                << " predecessor_retained="
                << PaintProfiling::bool_flag(report.predecessor_retained)
                << " predecessor_fits_budget="
                << PaintProfiling::bool_flag(
                       report.predecessor_fits_budget)
                << " predecessor_preflight_available="
                << PaintProfiling::bool_flag(
                       report.predecessor_preflight_available)
                << " predecessor_preflight_fits_budget="
                << PaintProfiling::bool_flag(
                       report.predecessor_preflight_fits_budget)
                << " cpu_projection_status="
                << gpu_paint_canonical_store_projection_status_name(
                       report.projection_status)
                << " owner_first_prepared="
                << PaintProfiling::bool_flag(report.owner_first_prepared)
                << " owner_first_switched="
                << PaintProfiling::bool_flag(report.owner_first_switched)
                << " history_page_owner_reused="
                << PaintProfiling::bool_flag(
                       report.history_page_owner_reused)
                << " retained_accounting=unique_archive_block_directory_owner_v2"
                << " authority_requested="
                << PaintProfiling::bool_flag(report.authority_requested)
                << " authority_eligible="
                << PaintProfiling::bool_flag(report.authority_eligible)
                << " authority_published="
                << PaintProfiling::bool_flag(report.authority_published)
                << " page_authority_active="
                << PaintProfiling::bool_flag(report.page_authority_active)
                << " authority_circuit_broken="
                << PaintProfiling::bool_flag(
                       report.authority_circuit_broken)
                << " authority_failure_mask="
                << report.authority_failure_mask
                << " authority_failure_reasons=";
            if (report.authority_failure_mask == 0u) {
                log << "none";
            } else {
                bool wrote_reason = false;
                const auto append_reason = [&](uint64_t flag,
                                               const char* reason) {
                    if ((report.authority_failure_mask & flag) == 0u)
                        return;
                    if (wrote_reason) log << ',';
                    log << reason;
                    wrote_reason = true;
                };
                append_reason(
                    GpuPaintCanonicalPageAuthorityFailureSemanticMismatch,
                    "semantic_mismatch");
                append_reason(
                    GpuPaintCanonicalPageAuthorityFailureReceiptRejected,
                    "receipt_rejected");
                append_reason(
                    GpuPaintCanonicalPageAuthorityFailureOwnerRejected,
                    "owner_rejected");
            }
            log << " authority_failure_commit_revision="
                << report.authority_failure_commit_revision
                << " authority_unchanged="
                << PaintProfiling::bool_flag(report.authority_unchanged)
                << " structural_history_unchanged=1";
        });
    } catch (...) {
    }
}

const GpuPaintPageSemanticIdentityV2&
GpuPaintCanonicalStoreValue::page_semantic_identity() const noexcept
{
    static const GpuPaintPageSemanticIdentityV2 empty;
    if (m_page_receipt != nullptr)
        return m_page_receipt->page_semantic_identity();
    return m_direct_page_baseline != nullptr ?
        m_direct_page_baseline->semantic_identity : empty;
}

bool GpuPaintCanonicalStoreValue::valid() const noexcept
{
    if (m_version != kGpuPaintCanonicalStoreValueVersion ||
        m_kind == GpuPaintCanonicalStoreValueKind::Empty ||
        m_root_count == 0u ||
        !surface_paint_hierarchy_state_is_valid(m_default_state))
        return false;
    if (m_kind ==
        GpuPaintCanonicalStoreValueKind::ImplicitDefaultPage) {
        return m_direct_page_baseline != nullptr &&
            m_direct_page_baseline->valid() &&
            m_page_receipt == nullptr && m_cpu_hierarchy == nullptr &&
            !m_compatibility_identity_available && !m_raw_exact &&
            m_folded_semantic_exact && !m_authority_eligible &&
            m_logical_revision == m_direct_page_baseline->revision &&
            m_evidence_revision == m_logical_revision &&
            m_root_count == m_direct_page_baseline->root_count &&
            m_default_state == m_direct_page_baseline->default_state;
    }
    if (m_page_receipt == nullptr || !m_page_receipt->valid() ||
        !revision_domain_matches(m_logical_revision, m_evidence_revision) ||
        m_compatibility_identity_available !=
            m_page_receipt->compatibility_identity_available())
        return false;

    if (m_compatibility_identity_available) {
        if (m_identity.identity_version !=
                kSurfacePaintSparseStructuralHashVersion ||
            m_identity.visible_hash == 0u ||
            m_identity.structure_hash == 0u ||
            !m_page_receipt->matches(
                m_evidence_revision, m_identity,
                m_root_count, m_default_state))
            return false;
    } else if (!m_page_receipt->matches_page_semantic(
                   m_evidence_revision,
                   m_page_receipt->page_semantic_identity(),
                   m_root_count, m_default_state)) {
        return false;
    }

    const bool terminal_candidate = m_kind ==
        GpuPaintCanonicalStoreValueKind::TerminalWorkingCandidate;
    const auto receipt_cpu =
        m_page_receipt->store_receipt().hierarchy_shared();
    if ((!terminal_candidate && m_cpu_hierarchy != nullptr &&
         m_cpu_hierarchy != receipt_cpu) ||
        (terminal_candidate && m_cpu_hierarchy != nullptr &&
         m_cpu_hierarchy->default_state() != m_default_state))
        return false;

    if (m_kind == GpuPaintCanonicalStoreValueKind::StoreProjection)
        return m_page_receipt->provenance() ==
                   GpuPaintCanonicalPageReceiptProvenance::
                       CanonicalStoreProjection &&
            m_raw_exact && m_folded_semantic_exact &&
            !m_authority_eligible;

    if (terminal_candidate)
        return (m_page_receipt->provenance() ==
                   GpuPaintCanonicalPageReceiptProvenance::TerminalWorkingCandidate ||
                m_page_receipt->provenance() ==
                   GpuPaintCanonicalPageReceiptProvenance::UniformReset) &&
            m_page_receipt->page_evidence_complete() &&
            !m_page_receipt->shadow_evidence_complete() &&
            !m_raw_exact && m_folded_semantic_exact &&
            m_authority_eligible == m_page_receipt->authority_eligible();

    return m_page_receipt->provenance() ==
               GpuPaintCanonicalPageReceiptProvenance::TerminalWorkingShadow &&
        m_page_receipt->shadow_evidence_complete() &&
        m_page_receipt->canonical_shadow_matches_store() &&
        m_folded_semantic_exact &&
        m_authority_eligible == m_page_receipt->authority_eligible();
}

bool GpuPaintCanonicalStoreValue::matches(
    const SurfacePaintRevision& revision,
    const SurfacePaintSparseStructuralIdentity& identity) const noexcept
{
    return m_compatibility_identity_available && valid() &&
        m_logical_revision == revision &&
        m_identity == identity;
}

bool GpuPaintCanonicalStoreValue::matches(
    const SurfacePaintRevision& revision,
    const GpuPaintPageSemanticIdentityV2& identity) const noexcept
{
    return valid() && m_logical_revision == revision &&
        page_semantic_identity() == identity;
}

GpuPaintCanonicalPageBaseline
GpuPaintCanonicalStoreValue::PageBaseline::from_implicit_default(
    std::shared_ptr<const GpuPaintWorkingPageArchive> archive_owner,
    const SurfacePaintRevision& logical_revision) noexcept
{
    GpuPaintCanonicalPageBaseline result;
    if (archive_owner == nullptr ||
        archive_owner->page_semantic_tree == nullptr ||
        !archive_owner->page_semantic_tree->valid())
        return result;
    const auto& identity = archive_owner->page_semantic_tree->identity;
    const auto default_state =
        static_cast<SurfacePaintState>(identity.default_state);
    if (!surface_paint_hierarchy_state_is_valid(default_state) ||
        archive_owner->canonical_source == nullptr ||
        !archive_owner->canonical_source->matches_implicit_default(
            identity.root_count, default_state, identity) ||
        !archive_owner->canonical_source->matches_archive(*archive_owner))
        return result;
    result.version = kGpuPaintCanonicalPageBaselineVersion;
    result.revision = logical_revision;
    result.semantic_identity = identity;
    result.root_count = identity.root_count;
    result.default_state = default_state;
    result.archive = std::move(archive_owner);
    result.canonical_source = result.archive->canonical_source;
    return result.valid() ? std::move(result) :
        GpuPaintCanonicalPageBaseline {};
}

GpuPaintCanonicalPageBaseline
GpuPaintCanonicalStoreValue::PageBaseline::from_receipt(
    std::shared_ptr<const GpuPaintCanonicalPageReceipt> receipt_owner,
    const SurfacePaintRevision& logical_revision) noexcept
{
    GpuPaintCanonicalPageBaseline result;
    if (receipt_owner == nullptr || !receipt_owner->valid() ||
        receipt_owner->archive() == nullptr)
        return result;
    const auto& archive = receipt_owner->archive();
    if (archive->page_semantic_tree == nullptr ||
        !archive->page_semantic_tree->valid())
        return result;
    result.version = kGpuPaintCanonicalPageBaselineVersion;
    result.revision = logical_revision;
    result.semantic_identity = archive->page_semantic_tree->identity;
    result.compatibility_identity = receipt_owner->identity();
    result.compatibility_identity_available =
        receipt_owner->compatibility_identity_available();
    result.root_count = receipt_owner->root_count();
    result.default_state = receipt_owner->default_state();
    result.receipt = std::move(receipt_owner);
    result.archive = archive;
    result.canonical_source = archive->canonical_source;
    result.page_authority = result.receipt->authority_eligible();
    result.cpu_store_fallback_available =
        result.receipt->provenance() !=
            GpuPaintCanonicalPageReceiptProvenance::
                TerminalWorkingCandidate &&
        result.receipt->store_receipt().valid() &&
        result.receipt->store_receipt().hierarchy_shared() != nullptr;
    return result.valid() ? std::move(result) :
        GpuPaintCanonicalPageBaseline {};
}

bool GpuPaintCanonicalStoreValue::PageBaseline::valid() const noexcept
{
    if (version != kGpuPaintCanonicalPageBaselineVersion ||
        archive == nullptr ||
        archive->page_semantic_tree == nullptr ||
        !archive->page_semantic_tree->valid() ||
        archive->page_semantic_tree->identity != semantic_identity ||
        !semantic_identity.valid() ||
        semantic_identity.root_count != root_count ||
        semantic_identity.default_state !=
            static_cast<uint32_t>(default_state) ||
        canonical_source != archive->canonical_source ||
        canonical_source == nullptr)
        return false;
    if (receipt == nullptr) {
        // Trusted implicit-default baseline created by CanonicalPageSource.
        // It has no Store receipt and is valid only before Page authority is
        // published for the first stroke.
        return !page_authority && !compatibility_identity_available &&
            !cpu_store_fallback_available && archive->revision == 1u &&
            archive->roots.empty() && archive->blocks.empty() &&
            canonical_source->matches_implicit_default(
                root_count, default_state, semantic_identity) &&
            canonical_source->matches_archive(*archive) &&
            canonical_source->page_semantic_tree().get() ==
                archive->page_semantic_tree.get();
    }
    if (!receipt->valid() || receipt->archive() != archive ||
        receipt->page_semantic_identity() != semantic_identity ||
        receipt->root_count() != root_count ||
        receipt->default_state() != default_state ||
        compatibility_identity_available !=
            receipt->compatibility_identity_available() ||
        (compatibility_identity_available &&
         compatibility_identity != receipt->identity()) ||
        !revision_domain_matches(revision, receipt->revision()))
        return false;
    return page_authority ? receipt->authority_eligible() :
        receipt->renderer_eligible();
}

GpuPaintCanonicalPageBaseline
GpuPaintCanonicalStoreValue::page_baseline() const noexcept
{
    if (m_kind == GpuPaintCanonicalStoreValueKind::ImplicitDefaultPage &&
        valid() && m_direct_page_baseline != nullptr)
        return *m_direct_page_baseline;
    if (!valid() || m_page_receipt == nullptr ||
        m_page_receipt->archive() == nullptr)
        return {};
    return PageBaseline::from_receipt(m_page_receipt,
                                      m_logical_revision);
}

std::shared_ptr<const GpuPaintCanonicalStoreValue>
GpuPaintCanonicalStoreOwner::make_value(
    std::shared_ptr<const GpuPaintCanonicalPageReceipt> receipt,
    const SurfacePaintRevision& logical_revision,
    std::shared_ptr<const SurfacePaintSparseHierarchy> cpu_hierarchy)
{
    if (receipt == nullptr || !receipt->valid() ||
        !revision_domain_matches(logical_revision, receipt->revision()))
        return {};

    const GpuPaintCanonicalStoreValueKind kind =
        value_kind(receipt->provenance());
    const bool store_projection =
        kind == GpuPaintCanonicalStoreValueKind::StoreProjection;
    const bool terminal_candidate =
        kind == GpuPaintCanonicalStoreValueKind::TerminalWorkingCandidate &&
        receipt->page_evidence_complete() &&
        receipt->authority_eligible();
    const bool terminal_semantic_match =
        kind == GpuPaintCanonicalStoreValueKind::TerminalWorking &&
        receipt->shadow_evidence_complete() &&
        receipt->canonical_shadow_matches_store();
    if (!store_projection && !terminal_candidate &&
        !terminal_semantic_match)
        return {};

    const auto receipt_cpu = receipt->store_receipt().hierarchy_shared();
    if ((terminal_candidate && cpu_hierarchy != nullptr) ||
        (!terminal_candidate && cpu_hierarchy != nullptr &&
         cpu_hierarchy != receipt_cpu))
        return {};

    auto value = std::make_shared<GpuPaintCanonicalStoreValue>();
    value->m_version = kGpuPaintCanonicalStoreValueVersion;
    value->m_kind = kind;
    value->m_logical_revision = logical_revision;
    value->m_evidence_revision = receipt->revision();
    value->m_identity = receipt->identity();
    value->m_compatibility_identity_available =
        receipt->compatibility_identity_available();
    value->m_root_count = receipt->root_count();
    value->m_default_state = receipt->default_state();
    value->m_page_receipt = std::move(receipt);
    value->m_cpu_hierarchy = std::move(cpu_hierarchy);
    value->m_raw_exact = store_projection ||
        value->m_page_receipt->shadow_matches_store();
    value->m_folded_semantic_exact = store_projection || terminal_candidate ||
        value->m_page_receipt->canonical_shadow_matches_store();
    value->m_authority_eligible =
        value->m_page_receipt->authority_eligible();
    return value->valid() ? std::move(value) : nullptr;
}

std::shared_ptr<const GpuPaintCanonicalStoreValue>
GpuPaintCanonicalStoreOwner::relabel_value(
    const std::shared_ptr<const GpuPaintCanonicalStoreValue>& source,
    const SurfacePaintRevision& logical_revision)
{
    if (source == nullptr || !source->valid() ||
        !revision_domain_matches(source->logical_revision(),
                                 logical_revision))
        return {};
    if (source->logical_revision() == logical_revision)
        return source;
    auto value = std::make_shared<GpuPaintCanonicalStoreValue>(*source);
    value->m_logical_revision = logical_revision;
    return value->valid() ? std::move(value) : nullptr;
}

std::shared_ptr<const GpuPaintCanonicalStoreValue>
GpuPaintCanonicalStoreOwner::merge_value(
    const std::shared_ptr<const GpuPaintCanonicalStoreValue>& current,
    const std::shared_ptr<const GpuPaintCanonicalStoreValue>& incoming)
{
    if (current == nullptr || incoming == nullptr || !current->valid() ||
        !incoming->valid() ||
        current->logical_revision() != incoming->logical_revision() ||
        current->page_semantic_identity() !=
            incoming->page_semantic_identity() ||
        (current->compatibility_identity_available() &&
         incoming->compatibility_identity_available() &&
         current->identity() != incoming->identity()))
        return {};

    const auto rank = [](GpuPaintCanonicalStoreValueKind kind) {
        return kind == GpuPaintCanonicalStoreValueKind::TerminalWorking ? 3u :
            (kind == GpuPaintCanonicalStoreValueKind::
                    TerminalWorkingCandidate ? 2u :
             (kind == GpuPaintCanonicalStoreValueKind::StoreProjection ?
                    1u : 0u));
    };
    const auto preferred = rank(incoming->kind()) >= rank(current->kind()) ?
        incoming : current;
    if (preferred->kind() ==
        GpuPaintCanonicalStoreValueKind::ImplicitDefaultPage)
        return preferred;
    if (preferred->kind() ==
        GpuPaintCanonicalStoreValueKind::TerminalWorkingCandidate)
        return make_value(preferred->page_receipt_owner(),
                          preferred->logical_revision(), nullptr);
    const auto preferred_cpu =
        preferred->page_receipt_owner()->store_receipt().hierarchy_shared();
    std::shared_ptr<const SurfacePaintSparseHierarchy> cpu;
    if (incoming->cpu_hierarchy_owner() == preferred_cpu)
        cpu = incoming->cpu_hierarchy_owner();
    else if (current->cpu_hierarchy_owner() == preferred_cpu)
        cpu = current->cpu_hierarchy_owner();
    return make_value(preferred->page_receipt_owner(),
                      preferred->logical_revision(), std::move(cpu));
}

void GpuPaintCanonicalStoreOwner::advance_epoch_unlocked() noexcept
{
    m_retained_accounting_epoch = 0u;
    ++m_epoch;
    if (m_epoch == 0u)
        m_epoch = 1u;
}

void GpuPaintCanonicalStoreOwner::replace_value_references_unlocked(
    const std::shared_ptr<const GpuPaintCanonicalStoreValue>& old_value,
    const std::shared_ptr<const GpuPaintCanonicalStoreValue>& new_value)
    noexcept
{
    if (old_value == nullptr || new_value == nullptr || old_value == new_value)
        return;
    if (m_current == old_value)
        m_current = new_value;
    for (auto& entry : m_history) {
        if (entry.before == old_value)
            entry.before = new_value;
        if (entry.after == old_value)
            entry.after = new_value;
    }
}

void GpuPaintCanonicalStoreOwner::fill_report_unlocked(
    GpuPaintCanonicalStoreShadowReport& report) const noexcept
{
    report.history_horizon = m_history_horizon;
    report.history_size = m_history.size();
    report.history_cursor = m_history_cursor;
    report.retained_budget_bytes = m_retained_budget_bytes;
    if (m_current != nullptr) {
        report.target_commit_revision =
            m_current->logical_revision().commit_revision;
        report.logical_hash = m_current->compatibility_identity_available() ?
            m_current->identity().visible_hash :
            m_current->page_semantic_identity().visible_hash;
        report.page_owner_retained = m_current->page_backed();
        report.cpu_owner_retained = m_current->cpu_backed();
        report.raw_exact = m_current->raw_exact();
        report.folded_semantic_exact =
            m_current->folded_semantic_exact();
        const auto& current_receipt = m_current->page_receipt_owner();
        report.authority_requested = report.authority_requested ||
            (current_receipt != nullptr &&
             gpu_paint_canonical_page_authority_operation_enabled(
                 current_receipt->authority_operation()));
        report.authority_eligible = report.authority_eligible ||
            m_current->authority_eligible();
    }
    report.authority_circuit_broken =
        m_page_authority_circuit_broken;
    report.authority_failure_mask = m_page_authority_failure_mask;
    report.authority_failure_commit_revision =
        m_page_authority_failure_commit_revision;
    report.page_authority_active =
        !m_page_authority_circuit_broken && m_current != nullptr &&
        m_current->authority_eligible();
    if (m_projection != nullptr) {
        std::lock_guard<std::mutex> task_lock(m_projection->mutex);
        report.projection_status = m_projection->status;
    }
    const uint64_t accounting_started_us = PaintProfiling::timestamp_us();
    report.retained_accounting_cache_hit = m_retained_accounting_epoch == m_epoch;
    if (report.retained_accounting_cache_hit) {
        copy_retained_accounting(m_retained_accounting_cache, report);
        report.retained_accounting_us = PaintProfiling::timestamp_us() - accounting_started_us;
        return;
    }
    try {
        std::vector<std::shared_ptr<const GpuPaintCanonicalStoreValue>> all;
        all.reserve(m_history.size() * 2u + 1u);
        if (m_current != nullptr)
            all.push_back(m_current);
        for (const auto& entry : m_history) {
            all.push_back(entry.before);
            all.push_back(entry.after);
        }
        const RetainedEstimate total = retained_estimate(all);
        const RetainedEstimate current = retained_estimate(m_current);
        report.retained_page_estimate_bytes = total.page_bytes;
        report.retained_archive_metadata_estimate_bytes =
            total.archive_metadata_bytes;
        report.retained_unique_page_block_estimate_bytes =
            total.unique_page_block_bytes;
        report.retained_unique_raw_page_block_estimate_bytes =
            total.unique_raw_page_block_bytes;
        report.retained_unique_root_directory_estimate_bytes =
            total.unique_root_directory_bytes;
        report.retained_canonical_source_estimate_bytes =
            total.canonical_source_bytes;
        report.retained_current_page_estimate_bytes = current.page_bytes;
        report.retained_cpu_projection_estimate_bytes = total.cpu_bytes;
        report.history_page_estimate_bytes =
            total.page_bytes >= current.page_bytes ?
                total.page_bytes - current.page_bytes : 0u;
        report.retained_budget_exceeded_by_current =
            current.page_bytes > m_retained_budget_bytes;
        report.current_retained_unconditionally = true;

        std::shared_ptr<const GpuPaintCanonicalStoreValue> predecessor;
        if (m_history_cursor != 0u &&
            m_history_cursor <= m_history.size())
            predecessor = m_history[m_history_cursor - 1u].before;
        report.predecessor_available = predecessor != nullptr;
        report.predecessor_retained = predecessor != nullptr;
        if (predecessor != nullptr) {
            const RetainedEstimate with_predecessor = retained_estimate(
                std::vector<std::shared_ptr<
                    const GpuPaintCanonicalStoreValue>> {
                        m_current, predecessor});
            report.predecessor_incremental_page_estimate_bytes =
                with_predecessor.page_bytes >= current.page_bytes ?
                    with_predecessor.page_bytes - current.page_bytes : 0u;
            report.predecessor_fits_budget =
                report.predecessor_incremental_page_estimate_bytes <=
                    m_retained_budget_bytes;
        }
        copy_retained_accounting(report, m_retained_accounting_cache);
        m_retained_accounting_epoch = m_epoch;
    } catch (...) {
        // Accounting is diagnostic and must never affect shadow publication.
    }
    report.retained_accounting_us = PaintProfiling::timestamp_us() - accounting_started_us;
}

bool GpuPaintCanonicalStoreOwner::cold_history_matches_unlocked(
    const GpuPaintCanonicalStoreColdHistoryPreparation::Task& task) const noexcept
{
    if (task.owner != this || task.epoch != m_epoch ||
        task.cursor != m_history_cursor || task.horizon != m_history_horizon ||
        task.retained_budget != m_retained_budget_bytes ||
        task.cancelled->load(std::memory_order_relaxed) || task.original.empty())
        return false;
    size_t index = 0u;
    if (m_current == nullptr || index >= task.original.size() ||
        m_current != task.original[index++])
        return false;
    for (const auto& entry : m_history) {
        if (index + 1u >= task.original.size() ||
            entry.before != task.original[index++] ||
            entry.after != task.original[index++])
            return false;
    }
    return index == task.original.size();
}

std::shared_ptr<GpuPaintCanonicalStoreColdHistoryPreparation>
GpuPaintCanonicalStoreOwner::prepare_cold_history(
    GpuPaintCanonicalStoreColdHistoryReport& report,
    std::function<void()> completed) noexcept
{
    report = {};
    try {
        std::shared_ptr<GpuPaintCanonicalStoreColdHistoryPreparation::Task> task =
            std::make_shared<GpuPaintCanonicalStoreColdHistoryPreparation::Task>();
        std::vector<std::shared_ptr<const GpuPaintCanonicalStoreValue>> frozen;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_page_publication_in_flight || m_current == nullptr) {
                report.status = GpuPaintCanonicalStoreColdHistoryStatus::Rejected;
                report.reason = m_page_publication_in_flight ? "publication_in_flight" : "empty_owner";
                return {};
            }
            if (const auto active = m_cold_history_task.lock()) {
                if (active->slot != nullptr) {
                    report.reason = "worker_in_flight";
                    report.retryable = true;
                    return {};
                }
            }
            task->slot = claim_cold_history_slot();
            if (!task->slot) {
                report.reason = "worker_in_flight";
                report.retryable = true;
                return {};
            }
            m_cold_history_task = task;
            frozen.reserve(m_history.size() * 2u + 1u);
            frozen.push_back(m_current);
            for (const auto& entry : m_history) {
                frozen.push_back(entry.before);
                frozen.push_back(entry.after);
            }
            task->owner = this;
            task->epoch = m_epoch;
            task->cursor = m_history_cursor;
            task->horizon = m_history_horizon;
            task->retained_budget = m_retained_budget_bytes;
            task->original = frozen;
            task->started_us = PaintProfiling::timestamp_us();
            if (m_retained_accounting_epoch == m_epoch) {
                report.source_page_bytes = m_retained_accounting_cache.retained_page_estimate_bytes;
                report.source_page_bytes_known = true;
            }
        }
        {
            std::unordered_set<const void*> seen;
            for (const auto& value : frozen) {
                if (!value) continue;
                const auto receipt = value->page_receipt_owner();
                const auto archive = receipt ? receipt->archive() : value->page_baseline().archive;
                if (archive && seen.insert(archive.get()).second)
                    task->archives.push_back(archive);
            }
        }
        const auto handle = std::make_shared<GpuPaintCanonicalStoreColdHistoryPreparation>();
        handle->m_task = task;
        report.status = GpuPaintCanonicalStoreColdHistoryStatus::Pending;
        report.reason = "started";
        task->report = report;
        PaintProfiling::log_info([&](auto& log) {
            log << "phase=gpu_paint_cold_history result=started owner_epoch="
                << task->epoch << " source_page_bytes=" << report.source_page_bytes
                << " source_page_bytes_known=" << report.source_page_bytes_known
                << " archive_count=" << task->archives.size();
        });
        std::thread([task, completed = std::move(completed)]() mutable {
            struct Completion {
                std::function<void()>& notify;
                GpuPaintCanonicalStoreColdHistoryPreparation::Task& task;
                ~Completion() {
                    try { if (notify) notify(); } catch (...) {}
                    // The GUI handle only signals retirement. Keep the real
                    // slot and raw graph here until that signal, then release
                    // model-sized CPU payloads on this same worker thread.
                    std::unique_lock<std::mutex> lock(task.retirement_mutex);
                    task.retirement_ready.wait(lock, [&] {
                        return task.consumer_retired.load(std::memory_order_acquire);
                    });
                    lock.unlock();
                    task.original.clear();
                    task.prepared.clear();
                    task.archives.clear();
                    task.cold_archives.clear();
                    try { PaintProfiling::log_info([&](auto& log) {
                        log << "phase=gpu_paint_cold_history result=graph_retired"
                            << " owner_epoch=" << task.epoch
                            << " ledger_after_graph_retirement_bytes=" << surface_paint_host_memory().stats().used_bytes
                            << " elapsed_us=" << PaintProfiling::timestamp_us() - task.started_us
                            << " frozen_owners_released=1 other_live_owners_still_charged=1";
                    }); } catch (...) {}
                }
            } completion {completed, *task};
            try {
                if (task->cancelled->load(std::memory_order_relaxed)) {
                    { std::lock_guard<std::mutex> lock(task->report_mutex); task->report.reason = "cancelled_before_start"; task->report.elapsed_us = PaintProfiling::timestamp_us() - task->started_us; }
                    task->status.store(GpuPaintCanonicalStoreColdHistoryStatus::Cancelled, std::memory_order_release);
                    return;
                }
                if (!task->report.source_page_bytes_known) {
                    const uint64_t source_bytes = retained_estimate(task->original).page_bytes;
                    std::lock_guard<std::mutex> lock(task->report_mutex);
                    task->report.source_page_bytes = source_bytes;
                    task->report.source_page_bytes_known = true;
                }
                if (!GpuPaintWorkingPageArchive::prepare_cold_history(
                        task->archives, task->cancelled, task->cold_archives)) {
                    const auto status = task->cancelled->load(std::memory_order_relaxed) ?
                        GpuPaintCanonicalStoreColdHistoryStatus::Cancelled :
                        GpuPaintCanonicalStoreColdHistoryStatus::Rejected;
                    { std::lock_guard<std::mutex> lock(task->report_mutex); task->report.status = status; task->report.reason = status == GpuPaintCanonicalStoreColdHistoryStatus::Cancelled ? "cancelled" : "archive_prepare_failed"; task->report.elapsed_us = PaintProfiling::timestamp_us() - task->started_us; }
                    task->status.store(status, std::memory_order_release);
                    return;
                }
                std::unordered_map<const void*, std::shared_ptr<const GpuPaintWorkingPageArchive>> map;
                for (size_t i = 0u; i < task->archives.size() && i < task->cold_archives.size(); ++i)
                    map.emplace(task->archives[i].get(), task->cold_archives[i]);
                task->prepared.reserve(task->original.size());
                std::unordered_map<const GpuPaintCanonicalStoreValue*,
                    std::shared_ptr<const GpuPaintCanonicalStoreValue>> rebound_values;
                for (const auto& value : task->original) {
                    if (task->cancelled->load(std::memory_order_relaxed)) break;
                    if (!value || !value->page_backed() || value->page_receipt_owner() == nullptr) {
                        task->prepared.push_back(value);
                        continue;
                    }
                    const auto found_value = rebound_values.find(value.get());
                    if (found_value != rebound_values.end()) {
                        task->prepared.push_back(found_value->second);
                        continue;
                    }
                    const auto receipt = value->page_receipt_owner();
                    const auto it = map.find(receipt->archive().get());
                    if (it == map.end() || it->second == receipt->archive()) {
                        task->prepared.push_back(value);
                        continue;
                    }
                    GpuPaintCanonicalPageReceipt rebound;
                    if (!receipt->rebind_cold_archive(it->second, rebound)) break;
                    auto rebound_receipt = std::make_shared<GpuPaintCanonicalPageReceipt>(std::move(rebound));
                    // Change only the physical Page backing. Preserve optional
                    // CPU projections, evidence and relabelled history revisions.
                    auto rebound_value = std::make_shared<GpuPaintCanonicalStoreValue>(*value);
                    rebound_value->m_page_receipt = std::move(rebound_receipt);
                    if (!rebound_value->valid()) break;
                    rebound_values.emplace(value.get(), rebound_value);
                    task->prepared.push_back(std::move(rebound_value));
                }
                // Accounting may walk many immutable roots. Keep it outside
                // the report/cancellation mutex so GUI polling never waits for
                // this CPU scan.
                GpuPaintCanonicalStoreColdHistoryReport completed_report;
                {
                    std::lock_guard<std::mutex> report_lock(task->report_mutex);
                    completed_report = task->report;
                }
                const bool complete = !task->cancelled->load(std::memory_order_relaxed) &&
                    task->prepared.size() == task->original.size();
                auto status = complete ? GpuPaintCanonicalStoreColdHistoryStatus::Ready :
                    GpuPaintCanonicalStoreColdHistoryStatus::Rejected;
                completed_report.reason = complete ? "ready" : "rebind_failed";
                if (complete) {
                    const auto estimate = retained_estimate(task->prepared);
                    std::unordered_set<const void*> files;
                    uint64_t disk = 0u;
                    for (const auto& archive : task->cold_archives)
                        if (archive) for (const auto& block : archive->cold_blocks)
                            if (block && files.insert(block->storage_identity()).second)
                                disk = saturating_add(disk, block->storage_disk_bytes());
                    completed_report.cold_page_bytes = estimate.page_bytes;
                    completed_report.page_estimate_reduction_bytes =
                        completed_report.source_page_bytes > estimate.page_bytes ?
                            completed_report.source_page_bytes - estimate.page_bytes : 0u;
                    completed_report.disk_payload_bytes = disk;
                    completed_report.host_retained_estimate_bytes = estimate.page_bytes;
                    completed_report.graph_overlap_estimate_bytes = saturating_add(
                        completed_report.source_page_bytes, estimate.page_bytes);
                }
                completed_report.elapsed_us = PaintProfiling::timestamp_us() - task->started_us;
                {
                    std::lock_guard<std::mutex> report_lock(task->report_mutex);
                    if (task->cancelled->load(std::memory_order_relaxed)) {
                        status = GpuPaintCanonicalStoreColdHistoryStatus::Cancelled;
                        completed_report.reason = "cancelled";
                    }
                    completed_report.status = status;
                    task->report = completed_report;
                    task->status.store(status, std::memory_order_release);
                }
                try { PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_cold_history result="
                        << (status == GpuPaintCanonicalStoreColdHistoryStatus::Ready ? "ready" :
                            status == GpuPaintCanonicalStoreColdHistoryStatus::Cancelled ? "cancelled" : "rejected")
                        << " owner_epoch=" << task->epoch
                        << " source_page_bytes=" << completed_report.source_page_bytes
                        << " cold_page_bytes=" << completed_report.cold_page_bytes
                        << " disk_payload_bytes=" << completed_report.disk_payload_bytes
                        << " graph_overlap_estimate_bytes=" << completed_report.graph_overlap_estimate_bytes
                        << " page_estimate_reduction_bytes=" << completed_report.page_estimate_reduction_bytes
                        << " host_retained_estimate_bytes=" << completed_report.host_retained_estimate_bytes
                        << " elapsed_us=" << completed_report.elapsed_us;
                }); } catch (...) {}
            } catch (...) {
                std::lock_guard<std::mutex> lock(task->report_mutex);
                task->report.status = GpuPaintCanonicalStoreColdHistoryStatus::Rejected;
                task->report.reason = "exception";
                task->report.elapsed_us = PaintProfiling::timestamp_us() - task->started_us;
                task->status.store(GpuPaintCanonicalStoreColdHistoryStatus::Rejected, std::memory_order_release);
            }
        }).detach();
        return handle;
    } catch (...) {
        report.status = GpuPaintCanonicalStoreColdHistoryStatus::Rejected;
        report.reason = "allocation_failed";
        return {};
    }
}

GpuPaintCanonicalStoreColdHistoryStatus
GpuPaintCanonicalStoreOwner::poll_cold_history(
    const std::shared_ptr<GpuPaintCanonicalStoreColdHistoryPreparation>& preparation,
    GpuPaintCanonicalStoreColdHistoryReport& report) const noexcept
{
    report = {};
    if (!preparation || !preparation->m_task) {
        report.reason = "missing_handle";
        return report.status;
    }
    const auto task = preparation->m_task;
    {
        std::lock_guard<std::mutex> lock(task->report_mutex);
        report = task->report;
        report.status = task->status.load(std::memory_order_acquire);
        if (task->cancelled->load(std::memory_order_relaxed)) {
            report.status = GpuPaintCanonicalStoreColdHistoryStatus::Cancelled;
            report.reason = "cancelled";
        }
    }
    const auto status = report.status;
    if (status == GpuPaintCanonicalStoreColdHistoryStatus::Ready) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!cold_history_matches_unlocked(*task)) {
            report.status = GpuPaintCanonicalStoreColdHistoryStatus::Stale;
            report.reason = "owner_changed";
        }
    }
    return report.status;
}

void GpuPaintCanonicalStoreOwner::retained_report(
    GpuPaintCanonicalStoreShadowReport& report) const noexcept
{
    std::lock_guard<std::mutex> lock(m_mutex);
    report = {};
    fill_report_unlocked(report);
}

bool GpuPaintCanonicalPageBatch::use_cold_history(Owner& copy, Owner& source,
    const std::shared_ptr<GpuPaintCanonicalStoreColdHistoryPreparation>& cold)
{
    const auto task = cold->m_task;
    if (!task) return false;
    std::lock_guard<std::mutex> lock(source.m_mutex);
    std::lock_guard<std::mutex> task_lock(task->report_mutex);
    if (copy.m_epoch != source.m_epoch || !source.cold_history_matches_unlocked(*task) ||
        task->status.load(std::memory_order_acquire) != GpuPaintCanonicalStoreColdHistoryStatus::Ready ||
        task->prepared.size() != task->original.size() || task->prepared.empty()) return false;
    // Validate against the real owner. Only its private fork adopts the cold
    // references, so a failed second member leaves the first graph untouched.
    for (size_t j = 0; j < task->prepared.size(); ++j)
        copy.replace_value_references_unlocked(task->original[j], task->prepared[j]);
    return true;
}

bool GpuPaintCanonicalStoreOwner::adopt_cold_history(
    const std::shared_ptr<GpuPaintCanonicalStoreColdHistoryPreparation>& preparation,
    GpuPaintCanonicalStorePublicationToken& transaction,
    GpuPaintCanonicalStoreColdHistoryReport& report) noexcept
{
    report = {};
    if (!preparation || !preparation->m_task || transaction.armed()) {
        report.reason = "invalid_transaction";
        return false;
    }
    const auto task = preparation->m_task;
    std::lock_guard<std::mutex> owner_lock(m_mutex);
    std::lock_guard<std::mutex> task_lock(task->report_mutex);
    report = task->report;
    if (m_page_publication_in_flight || m_page_authority_circuit_broken ||
        task->status.load(std::memory_order_acquire) != GpuPaintCanonicalStoreColdHistoryStatus::Ready ||
        !cold_history_matches_unlocked(*task) ||
        task->prepared.size() != task->original.size() || task->prepared.empty()) {
        report.status = GpuPaintCanonicalStoreColdHistoryStatus::Stale;
        report.reason = "owner_changed";
        return false;
    }
    if (std::equal(task->original.begin(), task->original.end(), task->prepared.begin())) {
        report.reason = "no_materialized_blocks";
        return false;
    }
    try {
        GpuPaintCanonicalStorePublicationToken rollback;
        rollback.m_previous_history = m_history;
        rollback.m_previous_current = m_current;
        rollback.m_previous_cursor = m_history_cursor;
        rollback.m_previous_horizon = m_history_horizon;
        rollback.m_previous_circuit_broken = m_page_authority_circuit_broken;
        rollback.m_previous_failure_mask = m_page_authority_failure_mask;
        rollback.m_previous_failure_commit_revision = m_page_authority_failure_commit_revision;
        // Every replacement was validated against the frozen immutable graph
        // by the worker. Only these bounded pointer swaps run on the GUI thread.
        size_t index = 0u;
        m_current = task->prepared[index++];
        for (auto& entry : m_history) {
            entry.before = task->prepared[index++];
            entry.after = task->prepared[index++];
        }
        advance_epoch_unlocked();
        m_page_publication_in_flight = true;
        rollback.m_armed = true;
        rollback.m_owner = this;
        rollback.m_published_epoch = m_epoch;
        rollback.m_published_current = m_current;
        transaction = std::move(rollback);
        report.status = GpuPaintCanonicalStoreColdHistoryStatus::Ready;
        report.reason = "adoption_prepared";
        return true;
    } catch (...) {
        report.status = GpuPaintCanonicalStoreColdHistoryStatus::Rejected;
        report.reason = "transaction_allocation_failed";
        return false;
    }
}

void GpuPaintCanonicalStoreOwner::set_horizon_unlocked(
    size_t structural_history_horizon,
    GpuPaintCanonicalStoreShadowReport& report) noexcept
{
    m_history_horizon = std::min(
        structural_history_horizon,
        kGpuPaintCanonicalStoreShadowHistoryHorizon);
    if (m_history_cursor > m_history.size()) {
        m_history.clear();
        m_history_cursor = 0u;
        advance_epoch_unlocked();
    }
    while (m_history.size() > m_history_horizon) {
        if (m_history_cursor != 0u) {
            m_history.erase(m_history.begin());
            --m_history_cursor;
        } else {
            m_history.pop_back();
        }
        ++report.evicted_history_entries;
        advance_epoch_unlocked();
    }
}

void GpuPaintCanonicalStoreOwner::trim_budget_unlocked(
    GpuPaintCanonicalStoreShadowReport& report) noexcept
{
    try {
        for (;;) {
            std::vector<std::shared_ptr<const GpuPaintCanonicalStoreValue>> all;
            all.reserve(m_history.size() * 2u + 1u);
            if (m_current != nullptr)
                all.push_back(m_current);
            for (const auto& entry : m_history) {
                all.push_back(entry.before);
                all.push_back(entry.after);
            }
            const RetainedEstimate total = retained_estimate(all);
            const RetainedEstimate current = retained_estimate(m_current);
            const uint64_t history_increment =
                total.page_bytes >= current.page_bytes ?
                    total.page_bytes - current.page_bytes : 0u;
            if (history_increment <= m_retained_budget_bytes ||
                m_history.empty())
                break;
            if (m_history_cursor != 0u) {
                m_history.erase(m_history.begin());
                --m_history_cursor;
            } else {
                m_history.pop_back();
            }
            ++report.evicted_history_entries;
            advance_epoch_unlocked();
        }
    } catch (...) {
        // A temporary accounting allocation failure must not discard history.
    }
}

void GpuPaintCanonicalStoreOwner::cancel_projection_unlocked() noexcept
{
    if (m_projection == nullptr)
        return;
    m_projection->cancel_requested.store(true, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(m_projection->mutex);
        if (m_projection->status ==
                GpuPaintCanonicalStoreProjectionStatus::Pending)
            m_projection->status =
                GpuPaintCanonicalStoreProjectionStatus::Cancelled;
    }
    m_projection->ready.notify_all();
}

bool GpuPaintCanonicalStoreOwner::start_projection_unlocked(
    const std::shared_ptr<const GpuPaintCanonicalStoreValue>& source) noexcept
{
    if (source == nullptr || !source->valid() || source->cpu_backed() ||
        source->kind() ==
            GpuPaintCanonicalStoreValueKind::ImplicitDefaultPage)
        return false;
    if (m_projection != nullptr && m_projection->source == source) {
        std::lock_guard<std::mutex> lock(m_projection->mutex);
        // An immutable source has one terminal outcome. Polling/history/save
        // must not restart a rejected or cancelled whole-model conversion.
        return m_projection->status == GpuPaintCanonicalStoreProjectionStatus::Pending ||
            m_projection->status == GpuPaintCanonicalStoreProjectionStatus::Ready;
    }
    cancel_projection_unlocked();
    try {
        auto task = std::make_shared<ProjectionTask>();
        task->source = source;
        m_projection = task;
        const auto receipt = source->page_receipt_owner();
        const SurfacePaintRevision revision = source->logical_revision();
        const SurfacePaintSparseStructuralIdentity identity =
            source->identity();
        const SurfacePaintState default_state = source->default_state();
        const bool terminal_page_candidate = source->kind() ==
            GpuPaintCanonicalStoreValueKind::TerminalWorkingCandidate;
        const size_t node_budget = gpu_paint_sparse_hierarchy_node_budget();
        std::thread([task, receipt, revision, identity, default_state,
                     terminal_page_candidate, node_budget]() {
            const uint64_t started_us = PaintProfiling::timestamp_us();
            std::shared_ptr<const SurfacePaintSparseHierarchy> hierarchy;
            bool accepted = false;
            if (receipt != nullptr && terminal_page_candidate) {
                // A Page-native terminal candidate deliberately has no target
                // Store receipt yet. Materialize the exact immutable archive
                // on the projection worker so compatibility consumers can
                // catch up without weakening the Page predecessor proof.
                SurfacePaintSparseStructuralStore materialized;
                accepted = node_budget != 0u &&
                    receipt->materialize_store(node_budget, materialized,
                        &task->cancel_requested,
                        std::numeric_limits<size_t>::max(),
                        &task->materialization_report,
                        true);
                if (accepted) {
                    try {
                        auto store = std::make_shared<
                            SurfacePaintSparseStructuralStore>(
                                std::move(materialized));
                        hierarchy = store->hierarchy_shared();
                        task->store = std::move(store);
                    } catch (...) {
                        accepted = false;
                    }
                }
            } else {
                hierarchy = receipt != nullptr ?
                    receipt->store_receipt().hierarchy_shared() : nullptr;
                accepted = hierarchy != nullptr &&
                    hierarchy->default_state() == default_state &&
                    hierarchy->explicit_node_count() ==
                        identity.explicit_node_count;
                if (accepted) {
                    // Keep the projected Store value as the same immutable
                    // hierarchy lease. Page handoff consumers need the Store
                    // metadata as well as its hierarchy, but must not rebuild
                    // or copy millions of roots merely to populate that view.
                    SurfacePaintSparseStructuralStore materialized;
                    const auto store_status =
                        SurfacePaintSparseStructuralStore::build_shared_verified(
                            revision, node_budget, hierarchy, identity,
                            materialized);
                    accepted = store_status ==
                        SurfacePaintSparseStructuralStoreStatus::Applied;
                    if (accepted) {
                        try {
                            task->store = std::make_shared<
                                SurfacePaintSparseStructuralStore>(
                                    std::move(materialized));
                        } catch (...) {
                            accepted = false;
                        }
                    }
                }
            }
            accepted = accepted && hierarchy != nullptr &&
                hierarchy->default_state() == default_state;
            const bool cancelled =
                task->cancel_requested.load(std::memory_order_relaxed);
            {
                std::lock_guard<std::mutex> lock(task->mutex);
                if (cancelled) {
                    task->status =
                        GpuPaintCanonicalStoreProjectionStatus::Cancelled;
                } else if (!accepted) {
                    task->status =
                        GpuPaintCanonicalStoreProjectionStatus::Rejected;
                } else {
                    task->hierarchy = std::move(hierarchy);
                    task->status =
                        GpuPaintCanonicalStoreProjectionStatus::Ready;
                }
            }
            task->ready.notify_all();
            try {
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_canonical_store_cpu_projection"
                        << " stroke_id=" << revision.stroke_id
                        << " commit_revision=" << revision.commit_revision
                        << " result=" << (cancelled ? "cancelled" :
                            (accepted ? "ready" : "rejected"))
                        << " provider=" << (terminal_page_candidate ?
                            "terminal_page_receipt" :
                            "validated_store_receipt")
                        << " decode_required=" <<
                            (terminal_page_candidate ? 1 : 0)
                        << " failure="
                        << gpu_paint_page_materialization_failure_name(
                               task->materialization_report.failure)
                        << " failure_detail="
                        << gpu_paint_page_materialization_failure_name(
                               task->materialization_report.detail)
                        << " failure_stage="
                        << task->materialization_report.stage
                        << " failure_facet="
                        << task->materialization_report.facet
                        << " failure_page="
                        << task->materialization_report.page
                        << " completed_nodes="
                        << task->materialization_report.completed_nodes
                        << " host_rejections="
                        << task->materialization_report.host_rejections
                        << " private_reader_used="
                        << PaintProfiling::bool_flag(
                               task->materialization_report.private_reader_used)
                        << " reader_cache_peak_bytes="
                        << task->materialization_report.reader_cache_peak_bytes
                        << " reader_cold_read_bytes="
                        << task->materialization_report.reader_cold_read_bytes
                        << " root_cache_reused_roots=" << task->materialization_report.root_cache_reused_roots
                        << " root_cache_reused_nodes=" << task->materialization_report.root_cache_reused_nodes
                        << " root_cache_stored_roots=" << task->materialization_report.root_cache_stored_roots
                        << " process_root_cache_bytes=" << task->materialization_report.root_cache_global_retained_bytes
                        << " background=1 elapsed_us="
                        << (PaintProfiling::timestamp_us() - started_us)
                        << " authority_unchanged=1";
                });
            } catch (...) {
            }
        }).detach();
        return true;
    } catch (...) {
        if (m_projection != nullptr) {
            std::lock_guard<std::mutex> lock(m_projection->mutex);
            m_projection->status =
                GpuPaintCanonicalStoreProjectionStatus::Rejected;
        }
        return false;
    }
}

GpuPaintCanonicalStoreProjectionStatus
GpuPaintCanonicalStoreOwner::poll_projection_unlocked() noexcept
{
    if (m_projection == nullptr)
        return GpuPaintCanonicalStoreProjectionStatus::Empty;
    try {
        std::shared_ptr<const SurfacePaintSparseHierarchy> hierarchy;
        std::shared_ptr<const SurfacePaintSparseStructuralStore> store;
        GpuPaintCanonicalStoreProjectionStatus status;
        {
            std::lock_guard<std::mutex> task_lock(m_projection->mutex);
            status = m_projection->status;
            hierarchy = m_projection->hierarchy;
            store = m_projection->store;
        }
        if (status != GpuPaintCanonicalStoreProjectionStatus::Ready)
            return status;
        const auto source = m_projection->source;
        bool retained = m_current == source;
        if (!retained) {
            for (const auto& entry : m_history) {
                retained = entry.before == source || entry.after == source;
                if (retained)
                    break;
            }
        }
        if (!retained || hierarchy == nullptr) {
            std::lock_guard<std::mutex> task_lock(m_projection->mutex);
            m_projection->status =
                GpuPaintCanonicalStoreProjectionStatus::Stale;
            m_projection->hierarchy.reset();
            return m_projection->status;
        }
        auto upgraded = std::make_shared<GpuPaintCanonicalStoreValue>(*source);
        upgraded->m_cpu_hierarchy = std::move(hierarchy);
        upgraded->m_cpu_store = std::move(store);
        if (!upgraded->valid()) {
            std::lock_guard<std::mutex> task_lock(m_projection->mutex);
            m_projection->status =
                GpuPaintCanonicalStoreProjectionStatus::Rejected;
            return m_projection->status;
        }
        replace_value_references_unlocked(source, upgraded);
        advance_epoch_unlocked();
        {
            std::lock_guard<std::mutex> task_lock(m_projection->mutex);
            m_projection->source = upgraded;
            m_projection->hierarchy.reset();
            m_projection->status =
                GpuPaintCanonicalStoreProjectionStatus::Adopted;
        }
        return GpuPaintCanonicalStoreProjectionStatus::Adopted;
    } catch (...) {
        std::lock_guard<std::mutex> task_lock(m_projection->mutex);
        m_projection->status =
            GpuPaintCanonicalStoreProjectionStatus::Rejected;
        return m_projection->status;
    }
}

GpuPaintCanonicalStoreOwner::~GpuPaintCanonicalStoreOwner()
{
    reset();
}

GpuPaintCanonicalStoreShadowStatus
GpuPaintCanonicalStoreOwner::seed_page_baseline(
    const GpuPaintCanonicalPageBaseline& baseline,
    size_t structural_history_horizon,
    GpuPaintCanonicalStoreShadowReport& out_report) noexcept
{
    std::lock_guard<std::mutex> lock(m_mutex);
    GpuPaintCanonicalStoreShadowReport report;
    report.source_commit_revision = baseline.revision.commit_revision;
    try {
        (void)poll_projection_unlocked();
        if (!baseline.valid() || baseline.receipt != nullptr ||
            baseline.page_authority) {
            report.status =
                GpuPaintCanonicalStoreShadowStatus::InvalidInput;
        } else {
            set_horizon_unlocked(structural_history_horizon, report);
            auto baseline_owner =
                std::make_shared<GpuPaintCanonicalPageBaseline>(baseline);
            auto value = std::make_shared<GpuPaintCanonicalStoreValue>();
            value->m_version = kGpuPaintCanonicalStoreValueVersion;
            value->m_kind = GpuPaintCanonicalStoreValueKind::
                ImplicitDefaultPage;
            value->m_logical_revision = baseline.revision;
            value->m_evidence_revision = baseline.revision;
            value->m_root_count = baseline.root_count;
            value->m_default_state = baseline.default_state;
            value->m_direct_page_baseline = std::move(baseline_owner);
            value->m_folded_semantic_exact = true;
            if (!value->valid()) {
                report.status =
                    GpuPaintCanonicalStoreShadowStatus::InvalidInput;
            } else if (m_current == nullptr) {
                m_current = std::move(value);
                m_history.clear();
                m_history_cursor = 0u;
                cancel_projection_unlocked();
                advance_epoch_unlocked();
                report.status = GpuPaintCanonicalStoreShadowStatus::Seeded;
            } else if (m_current->matches(
                           baseline.revision,
                           baseline.semantic_identity)) {
                report.status =
                    GpuPaintCanonicalStoreShadowStatus::NoChange;
            } else {
                report.status = GpuPaintCanonicalStoreShadowStatus::Stale;
            }
            trim_budget_unlocked(report);
        }
    } catch (...) {
        report.status = GpuPaintCanonicalStoreShadowStatus::AllocationFailed;
    }
    fill_report_unlocked(report);
    out_report = report;
    return report.status;
}

GpuPaintCanonicalStoreShadowStatus
GpuPaintCanonicalStoreOwner::seed_store_projection(
    std::shared_ptr<const GpuPaintCanonicalPageReceipt> receipt,
    const SurfacePaintRevision& current_revision,
    const SurfacePaintSparseStructuralIdentity& current_identity,
    std::shared_ptr<const SurfacePaintSparseHierarchy> cpu_hierarchy,
    size_t structural_history_horizon,
    GpuPaintCanonicalStoreShadowReport& out_report) noexcept
{
    std::lock_guard<std::mutex> lock(m_mutex);
    GpuPaintCanonicalStoreShadowReport report;
    report.source_commit_revision = current_revision.commit_revision;
    try {
        (void)poll_projection_unlocked();
        if (receipt == nullptr || receipt->provenance() !=
                GpuPaintCanonicalPageReceiptProvenance::
                    CanonicalStoreProjection ||
            !receipt->matches(current_revision, current_identity,
                              receipt->root_count(), receipt->default_state())) {
            report.status = GpuPaintCanonicalStoreShadowStatus::Stale;
        } else {
            set_horizon_unlocked(structural_history_horizon, report);
            auto value = make_value(std::move(receipt),
                                    current_revision,
                                    std::move(cpu_hierarchy));
            if (value == nullptr) {
                report.status =
                    GpuPaintCanonicalStoreShadowStatus::InvalidInput;
            } else if (m_current == nullptr) {
                m_current = std::move(value);
                m_history.clear();
                m_history_cursor = 0u;
                cancel_projection_unlocked();
                advance_epoch_unlocked();
                report.status = GpuPaintCanonicalStoreShadowStatus::Seeded;
            } else if (m_current->matches(current_revision,
                                          current_identity)) {
                auto merged = merge_value(m_current, value);
                if (merged != nullptr &&
                    (merged->kind() != m_current->kind() ||
                     merged->cpu_backed() != m_current->cpu_backed())) {
                    const auto old = m_current;
                    replace_value_references_unlocked(old, merged);
                    advance_epoch_unlocked();
                    report.status = GpuPaintCanonicalStoreShadowStatus::
                        RepresentationUpgraded;
                } else {
                    report.status =
                        GpuPaintCanonicalStoreShadowStatus::NoChange;
                }
            } else {
                report.status = GpuPaintCanonicalStoreShadowStatus::Stale;
            }
            trim_budget_unlocked(report);
        }
    } catch (...) {
        report.status = GpuPaintCanonicalStoreShadowStatus::AllocationFailed;
    }
    fill_report_unlocked(report);
    out_report = report;
    return report.status;
}

GpuPaintCanonicalStoreShadowStatus
GpuPaintCanonicalStoreOwner::publish_terminal_shadow_impl(
    std::shared_ptr<const GpuPaintCanonicalPageReceipt> receipt,
    const SurfacePaintRevision& current_revision,
    const SurfacePaintSparseStructuralIdentity& current_identity,
    std::shared_ptr<const SurfacePaintSparseHierarchy> cpu_hierarchy,
    size_t structural_history_horizon,
    uint64_t required_owner_epoch,
    uint64_t required_retained_budget_bytes,
    GpuPaintCanonicalStorePublicationToken* transaction,
    GpuPaintCanonicalStoreShadowReport& out_report,
    const std::shared_ptr<GpuPaintCanonicalStoreColdHistoryPreparation>& cold) noexcept
{
    std::lock_guard<std::mutex> lock(m_mutex);
    GpuPaintCanonicalStoreShadowReport report;
    const bool authority_was_active =
        !m_page_authority_circuit_broken && m_current != nullptr &&
        m_current->authority_eligible();
    report.source_commit_revision = receipt != nullptr ?
        receipt->base_commit_revision() : 0u;
    report.authority_requested = receipt != nullptr &&
        gpu_paint_canonical_page_authority_operation_enabled(
            receipt->authority_operation());
    if (m_page_publication_in_flight) {
        report.status = GpuPaintCanonicalStoreShadowStatus::Stale;
        fill_report_unlocked(report);
        out_report = report;
        return report.status;
    }
    GpuPaintCanonicalStorePublicationToken rollback;
    std::unique_lock<std::mutex> cold_lock;
    try {
        if (cold && cold->m_task)
            cold_lock = std::unique_lock<std::mutex>(cold->m_task->report_mutex);
        const bool transactional = transaction != nullptr;
        // Optional CPU representation adoption must not invalidate an already
        // proved Page retention decision in the publication call itself.
        if (!transactional)
            (void)poll_projection_unlocked();
        if (transactional &&
            (transaction->m_armed || required_owner_epoch == 0u ||
             required_owner_epoch != m_epoch ||
             required_retained_budget_bytes != m_retained_budget_bytes ||
             structural_history_horizon == 0u)) {
            report.status = GpuPaintCanonicalStoreShadowStatus::Stale;
            fill_report_unlocked(report);
            out_report = report;
            return report.status;
        }
        if (transactional) {
            rollback.m_previous_history = m_history;
            rollback.m_previous_current = m_current;
            rollback.m_previous_cursor = m_history_cursor;
            rollback.m_previous_horizon = m_history_horizon;
            rollback.m_previous_circuit_broken =
                m_page_authority_circuit_broken;
            rollback.m_previous_failure_mask =
                m_page_authority_failure_mask;
            rollback.m_previous_failure_commit_revision =
                m_page_authority_failure_commit_revision;
            rollback.m_armed = true;
        }
        // A ready cold task is an immutable replacement for the complete
        // predecessor graph. Apply it only inside the same rollback window as
        // the terminal publication; any validation or renderer failure can
        // therefore restore the exact raw owners.
        if (cold != nullptr && cold->m_task != nullptr) {
            const auto task = cold->m_task;
            if (task->status.load(std::memory_order_acquire) !=
                    GpuPaintCanonicalStoreColdHistoryStatus::Ready ||
                !transactional || !cold_history_matches_unlocked(*task)) {
                report.status = GpuPaintCanonicalStoreShadowStatus::Stale;
                if (rollback.m_armed) {
                    m_current = std::move(rollback.m_previous_current);
                    m_history.swap(rollback.m_previous_history);
                    m_history_cursor = rollback.m_previous_cursor;
                    m_history_horizon = rollback.m_previous_horizon;
                }
                fill_report_unlocked(report);
                out_report = report;
                return report.status;
            }
            for (size_t i = 0u; i < task->original.size() &&
                                i < task->prepared.size(); ++i)
                replace_value_references_unlocked(task->original[i], task->prepared[i]);
        }
        const bool terminal_shadow = receipt != nullptr &&
            receipt->provenance() ==
                GpuPaintCanonicalPageReceiptProvenance::
                    TerminalWorkingShadow &&
            receipt->canonical_shadow_matches_store();
        const bool terminal_candidate = receipt != nullptr &&
            (receipt->provenance() == GpuPaintCanonicalPageReceiptProvenance::TerminalWorkingCandidate ||
             receipt->provenance() == GpuPaintCanonicalPageReceiptProvenance::UniformReset) &&
            receipt->page_evidence_complete() &&
            receipt->authority_eligible();
        if ((!terminal_shadow && !terminal_candidate) ||
            !receipt_matches_target(*receipt, current_revision,
                                    current_identity)) {
            report.status = GpuPaintCanonicalStoreShadowStatus::Stale;
        } else if (transaction == nullptr && terminal_shadow &&
                   report.authority_requested &&
                   gpu_paint_page_authority_enabled(
                       gpu_paint_requested_page_authority_rollout_stage()) &&
                   (m_current == nullptr ||
                    m_current->logical_revision() != current_revision)) {
            // Qualified operation Store work is compatibility for the
            // Page-native path. It may upgrade an already-published revision, but
            // must never advance owner/history ahead of the Page+renderer
            // transaction.
            report.status = GpuPaintCanonicalStoreShadowStatus::Stale;
        } else {
            set_horizon_unlocked(structural_history_horizon, report);
            auto target = make_value(std::move(receipt), current_revision,
                                     std::move(cpu_hierarchy));
            const bool authority_candidate =
                target != nullptr && target->authority_eligible();
            if (target != nullptr) {
                const auto& evidence = target->page_receipt_owner();
                const bool predecessor_linked =
                    m_history_horizon != 0u && evidence != nullptr &&
                    value_links_terminal_receipt(
                        m_current, *evidence, current_revision);
                const RetainedEstimate candidate_estimate =
                    retained_estimate(target);
                report.predecessor_preflight_available =
                    predecessor_linked;
                report.predecessor_preflight_required_bytes =
                    candidate_estimate.page_bytes;
                if (predecessor_linked) {
                    const RetainedEstimate required = retained_estimate(
                        std::vector<std::shared_ptr<
                            const GpuPaintCanonicalStoreValue>> {
                                target, m_current});
                    report.predecessor_preflight_required_bytes =
                        required.page_bytes;
                    const uint64_t predecessor_increment =
                        required.page_bytes >=
                                candidate_estimate.page_bytes ?
                            required.page_bytes -
                                candidate_estimate.page_bytes : 0u;
                    report.predecessor_preflight_fits_budget =
                        predecessor_increment <=
                            m_retained_budget_bytes;
                }
            }
            if (target == nullptr) {
                report.status =
                    GpuPaintCanonicalStoreShadowStatus::InvalidInput;
            } else if (m_current != nullptr &&
                       revision_domain_matches(
                           m_current->logical_revision(), current_revision) &&
                       m_current->logical_revision().commit_revision >
                           current_revision.commit_revision) {
                // A detached validator may finish after a subsequent stroke or
                // history navigation. It must never regress the shared owner.
                report.status = GpuPaintCanonicalStoreShadowStatus::Stale;
            } else if (m_current != nullptr &&
                       m_current->logical_revision() == current_revision &&
                       m_current->page_semantic_identity() ==
                           target->page_semantic_identity() &&
                       (!m_current->compatibility_identity_available() ||
                        !target->compatibility_identity_available() ||
                        m_current->identity() == target->identity())) {
                auto merged = merge_value(m_current, target);
                if (merged == nullptr) {
                    report.status =
                        GpuPaintCanonicalStoreShadowStatus::InvalidInput;
                } else if (merged->kind() != m_current->kind() ||
                           merged->cpu_backed() != m_current->cpu_backed() ||
                           merged->page_receipt_owner() !=
                               m_current->page_receipt_owner()) {
                    const auto old = m_current;
                    replace_value_references_unlocked(old, merged);
                    advance_epoch_unlocked();
                    report.status = GpuPaintCanonicalStoreShadowStatus::
                        RepresentationUpgraded;
                } else {
                    report.status =
                        GpuPaintCanonicalStoreShadowStatus::NoChange;
                }
            } else if (target->kind() ==
                           GpuPaintCanonicalStoreValueKind::
                               TerminalWorkingCandidate &&
                       m_current != nullptr &&
                       m_current->logical_revision() == current_revision) {
                // A cancelled detached candidate may reach this mutex just
                // after the exact Store value for the same revision. It must
                // never reseed the owner back to speculative page evidence.
                // Different identities are a real reconciliation failure, so
                // retain the exact current value and trip the sticky breaker.
                m_page_authority_circuit_broken = true;
                m_page_authority_failure_mask |=
                    GpuPaintCanonicalPageAuthorityFailureSemanticMismatch;
                m_page_authority_failure_commit_revision =
                    current_revision.commit_revision;
                // Invalidate any Page-only history preflight prepared before
                // this sticky reconciliation failure became visible.
                advance_epoch_unlocked();
                report.status =
                    GpuPaintCanonicalStoreShadowStatus::IdentityMismatch;
                report.authority_unchanged = false;
            } else {
                const auto evidence = target->page_receipt_owner();
                const bool linked =
                    value_links_terminal_receipt(
                        m_current, *evidence, current_revision);
                if (target->kind() ==
                        GpuPaintCanonicalStoreValueKind::
                            TerminalWorkingCandidate &&
                    (!linked || m_history_horizon == 0u)) {
                    report.status =
                        GpuPaintCanonicalStoreShadowStatus::Stale;
                } else if (!linked || m_history_horizon == 0u) {
                    m_current = std::move(target);
                    m_history.clear();
                    m_history_cursor = 0u;
                    cancel_projection_unlocked();
                    advance_epoch_unlocked();
                    report.history_gap = !linked;
                    report.status = linked ?
                        GpuPaintCanonicalStoreShadowStatus::Published :
                        GpuPaintCanonicalStoreShadowStatus::
                            ReseededAfterGap;
                } else {
                    m_history.erase(
                        m_history.begin() +
                            static_cast<std::ptrdiff_t>(m_history_cursor),
                        m_history.end());
                    m_history.push_back(
                        {m_current, target, current_revision.stroke_id});
                    m_history_cursor = m_history.size();
                    m_current = std::move(target);
                    // Keep the predecessor's projection alive until renderer
                    // hand-off accepts the new Page residency. Abort can then
                    // restore the exact owner without reviving a cancelled task.
                    if (!transactional)
                        cancel_projection_unlocked();
                    advance_epoch_unlocked();
                    report.status =
                        GpuPaintCanonicalStoreShadowStatus::Published;
                }
            }
            // Page authority and Page history need no CPU tree. Materializing
            // every committed height/brush result eagerly retains another
            // model-sized representation even without a compatibility reader.
            // Explicit require_cpu_* and legacy history preflights still start
            // the same exact projection; shadow reconciliation keeps its path.
            if (m_current != nullptr && !m_current->cpu_backed() &&
                !m_current->authority_eligible())
                (void)start_projection_unlocked(m_current);
            else if (m_current != nullptr && !m_current->cpu_backed())
                PaintProfiling::log_info([&](auto& log) {
                    log << "phase=gpu_paint_canonical_store_cpu_projection"
                        << " result=deferred reason=page_authority_on_demand"
                        << " stroke_id=" << current_revision.stroke_id
                        << " commit_revision=" << current_revision.commit_revision;
                });
            set_horizon_unlocked(structural_history_horizon, report);
            trim_budget_unlocked(report);
            if (authority_candidate) {
                report.authority_eligible = true;
                if (m_page_authority_circuit_broken) {
                    report.status =
                        GpuPaintCanonicalStoreShadowStatus::
                            AuthorityCircuitBroken;
                }
            }
        }
    } catch (...) {
        report.status = GpuPaintCanonicalStoreShadowStatus::AllocationFailed;
    }
    if (transaction != nullptr) {
        const bool published = rollback.m_armed &&
            report.status == GpuPaintCanonicalStoreShadowStatus::Published &&
            m_current != nullptr &&
            m_current != rollback.m_previous_current &&
            m_current->kind() ==
                GpuPaintCanonicalStoreValueKind::TerminalWorkingCandidate &&
            m_current->authority_eligible() &&
            !m_page_authority_circuit_broken;
        if (published) {
            m_page_publication_in_flight = true;
            rollback.m_owner = this;
            rollback.m_published_current = m_current;
            rollback.m_published_epoch = m_epoch;
            *transaction = std::move(rollback);
        } else if (rollback.m_armed) {
            m_current = std::move(rollback.m_previous_current);
            m_history.swap(rollback.m_previous_history);
            m_history_cursor = rollback.m_previous_cursor;
            m_history_horizon = rollback.m_previous_horizon;
            m_page_authority_circuit_broken =
                rollback.m_previous_circuit_broken;
            m_page_authority_failure_mask =
                rollback.m_previous_failure_mask;
            m_page_authority_failure_commit_revision =
                rollback.m_previous_failure_commit_revision;
            advance_epoch_unlocked();
            report.evicted_history_entries = 0u;
            report.history_gap = false;
            report.authority_published = false;
            report.authority_unchanged = true;
        }
    }
    fill_report_unlocked(report);
    report.authority_published =
        !authority_was_active && report.page_authority_active;
    if (authority_was_active != report.page_authority_active)
        report.authority_unchanged = false;
    out_report = report;
    return report.status;
}

GpuPaintCanonicalStoreShadowStatus
GpuPaintCanonicalStoreOwner::publish_terminal_shadow(
    std::shared_ptr<const GpuPaintCanonicalPageReceipt> receipt,
    const SurfacePaintRevision& current_revision,
    const SurfacePaintSparseStructuralIdentity& current_identity,
    std::shared_ptr<const SurfacePaintSparseHierarchy> cpu_hierarchy,
    size_t structural_history_horizon,
    GpuPaintCanonicalStoreShadowReport& out_report) noexcept
{
    return publish_terminal_shadow_impl(
        std::move(receipt), current_revision, current_identity,
        std::move(cpu_hierarchy), structural_history_horizon, 0u, 0u,
        nullptr, out_report);
}

GpuPaintCanonicalStoreShadowStatus
GpuPaintCanonicalStoreOwner::publish_terminal_shadow(
    std::shared_ptr<const GpuPaintCanonicalPageReceipt> receipt,
    const SurfacePaintRevision& current_revision,
    const GpuPaintPageSemanticIdentityV2& current_identity,
    std::shared_ptr<const SurfacePaintSparseHierarchy> cpu_hierarchy,
    size_t structural_history_horizon,
    GpuPaintCanonicalStoreShadowReport& out_report) noexcept
{
    if (receipt == nullptr || !current_identity.valid() ||
        !receipt->matches_page_semantic(
            current_revision, current_identity, receipt->root_count(),
            receipt->default_state())) {
        GpuPaintCanonicalStoreShadowReport report;
        report.status = GpuPaintCanonicalStoreShadowStatus::Stale;
        report.source_commit_revision = receipt != nullptr ?
            receipt->base_commit_revision() : 0u;
        out_report = report;
        return report.status;
    }
    const SurfacePaintSparseStructuralIdentity compatibility_identity =
        receipt->identity();
    return publish_terminal_shadow(
        std::move(receipt), current_revision,
        compatibility_identity, std::move(cpu_hierarchy),
        structural_history_horizon, out_report);
}

GpuPaintCanonicalStoreShadowStatus
GpuPaintCanonicalStoreOwner::publish_terminal_page_transaction(
    std::shared_ptr<const GpuPaintCanonicalPageReceipt> receipt,
    const SurfacePaintRevision& current_revision,
    const GpuPaintPageSemanticIdentityV2& current_identity,
    size_t structural_history_horizon,
    const GpuPaintCanonicalStoreRetentionPreflight& preflight,
    GpuPaintCanonicalStorePublicationToken& transaction,
    GpuPaintCanonicalStoreShadowReport& out_report,
    const std::shared_ptr<GpuPaintCanonicalStoreColdHistoryPreparation>& cold) noexcept
{
    if (receipt == nullptr || transaction.armed() ||
        !current_identity.valid() || !preflight.valid ||
        !preflight.predecessor_available ||
        !preflight.predecessor_fits_budget ||
        preflight.m_cold_history != cold ||
        preflight.m_receipt != receipt ||
        preflight.m_target_revision != current_revision ||
        preflight.m_target_page_identity != current_identity ||
        !receipt->matches_page_semantic(
            current_revision, current_identity, receipt->root_count(),
            receipt->default_state())) {
        GpuPaintCanonicalStoreShadowReport report;
        report.status = GpuPaintCanonicalStoreShadowStatus::Stale;
        report.source_commit_revision = receipt != nullptr ?
            receipt->base_commit_revision() : 0u;
        report.authority_requested = true;
        out_report = report;
        return report.status;
    }
    return publish_terminal_shadow_impl(
        std::move(receipt), current_revision,
        preflight.m_receipt->identity(), nullptr,
        structural_history_horizon, preflight.owner_epoch,
        preflight.retained_budget_bytes, &transaction, out_report, cold);
}

bool GpuPaintCanonicalStoreOwner::matches_publication_unlocked(
    const GpuPaintCanonicalStorePublicationToken& transaction) const noexcept
{
    return transaction.m_armed &&
        transaction.m_owner == this &&
        m_page_publication_in_flight &&
        transaction.m_published_epoch == m_epoch &&
        transaction.m_published_current != nullptr &&
        transaction.m_published_current == m_current;
}

std::shared_ptr<const GpuPaintCanonicalStoreValue> GpuPaintCanonicalStoreOwner::publication_predecessor(
    const GpuPaintCanonicalStorePublicationToken& transaction) const noexcept
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!matches_publication_unlocked(transaction) || !m_history_cursor || m_history_cursor > m_history.size())
        return {};
    const auto& edge = m_history[m_history_cursor - 1];
    // A physical-only migration also uses a token, but it did not append an edit.
    if (edge.after != m_current || !edge.before || !transaction.m_previous_current ||
        !(edge.before->logical_revision() == transaction.m_previous_current->logical_revision()))
        return {};
    return edge.before;
}

bool GpuPaintCanonicalStoreOwner::commit_page_publication(
    GpuPaintCanonicalStorePublicationToken& transaction) noexcept
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const bool exact = matches_publication_unlocked(transaction);
    if (exact && m_projection != nullptr &&
        m_projection->source != m_current)
        cancel_projection_unlocked();
    if (transaction.m_owner == this)
        m_page_publication_in_flight = false;
    transaction = {};
    return exact;
}

bool GpuPaintCanonicalStoreOwner::abort_page_publication(
    GpuPaintCanonicalStorePublicationToken& transaction,
    GpuPaintCanonicalStoreShadowReport& out_report) noexcept
{
    std::lock_guard<std::mutex> lock(m_mutex);
    GpuPaintCanonicalStoreShadowReport report;
    report.authority_requested = true;
    report.source_commit_revision =
        transaction.m_published_current != nullptr ?
            transaction.m_published_current->logical_revision().commit_revision :
            0u;
    const bool exact = matches_publication_unlocked(transaction);
    if (exact) {
        m_current = std::move(transaction.m_previous_current);
        m_history.swap(transaction.m_previous_history);
        m_history_cursor = transaction.m_previous_cursor;
        m_history_horizon = transaction.m_previous_horizon;
        m_page_authority_circuit_broken =
            transaction.m_previous_circuit_broken;
        m_page_authority_failure_mask =
            transaction.m_previous_failure_mask;
        m_page_authority_failure_commit_revision =
            transaction.m_previous_failure_commit_revision;
        advance_epoch_unlocked();
        report.status = GpuPaintCanonicalStoreShadowStatus::NoChange;
    } else {
        report.status = GpuPaintCanonicalStoreShadowStatus::Stale;
    }
    if (transaction.m_owner == this)
        m_page_publication_in_flight = false;
    transaction = {};
    fill_report_unlocked(report);
    out_report = report;
    return exact;
}

GpuPaintCanonicalStoreRetentionPreflight
GpuPaintCanonicalStoreOwner::preflight_page_publication(
    const std::shared_ptr<const GpuPaintCanonicalPageReceipt>& receipt,
    const SurfacePaintRevision& target_revision,
    const SurfacePaintSparseStructuralIdentity& target_identity,
    const std::shared_ptr<GpuPaintCanonicalStoreColdHistoryPreparation>& cold) const
    noexcept
{
    std::lock_guard<std::mutex> lock(m_mutex);
    GpuPaintCanonicalStoreRetentionPreflight result;
    result.owner_epoch = m_epoch;
    result.retained_budget_bytes = m_retained_budget_bytes;
    result.current_retained_unconditionally = true;
    try {
        if (receipt == nullptr ||
            !receipt_matches_target(*receipt, target_revision,
                                    target_identity))
            return result;
        auto candidate = make_value(receipt, target_revision, nullptr);
        if (candidate == nullptr || !candidate->page_backed())
            return result;

        const RetainedEstimate candidate_estimate =
            retained_estimate(candidate);
        result.candidate_page_estimate_bytes =
            candidate_estimate.page_bytes;
        result.required_page_estimate_bytes =
            candidate_estimate.page_bytes;
        result.valid = true;
        result.m_receipt = receipt;
        result.m_cold_history = cold;
        result.m_target_revision = target_revision;
        result.m_target_page_identity =
            receipt->page_semantic_identity();

        const bool linked = m_history_horizon != 0u &&
            value_links_terminal_receipt(
                m_current, *receipt, target_revision);
        result.predecessor_available = linked;
        if (!linked)
            return result;

        std::shared_ptr<const GpuPaintCanonicalStoreValue> predecessor = m_current;
        if (cold != nullptr && cold->m_task != nullptr &&
            cold->m_task->status.load(std::memory_order_acquire) ==
                GpuPaintCanonicalStoreColdHistoryStatus::Ready &&
            cold_history_matches_unlocked(*cold->m_task) &&
            !cold->m_task->prepared.empty())
            predecessor = cold->m_task->prepared.front();
        const RetainedEstimate required = retained_estimate(
            std::vector<std::shared_ptr<
                const GpuPaintCanonicalStoreValue>> {
                    candidate, predecessor});
        result.required_page_estimate_bytes = required.page_bytes;
        result.predecessor_incremental_page_estimate_bytes =
            required.page_bytes >= candidate_estimate.page_bytes ?
                required.page_bytes - candidate_estimate.page_bytes : 0u;
        result.predecessor_fits_budget =
            result.predecessor_incremental_page_estimate_bytes <=
                m_retained_budget_bytes;
    } catch (...) {
        result.valid = false;
        result.predecessor_fits_budget = false;
    }
    return result;
}

GpuPaintCanonicalStoreRetentionPreflight
GpuPaintCanonicalStoreOwner::preflight_page_publication(
    const std::shared_ptr<const GpuPaintCanonicalPageReceipt>& receipt,
    const SurfacePaintRevision& target_revision,
    const GpuPaintPageSemanticIdentityV2& target_identity,
    const std::shared_ptr<GpuPaintCanonicalStoreColdHistoryPreparation>& cold) const noexcept
{
    if (receipt == nullptr || !target_identity.valid() ||
        !receipt->matches_page_semantic(
            target_revision, target_identity, receipt->root_count(),
            receipt->default_state()))
        return {};
    return preflight_page_publication(
        receipt, target_revision, receipt->identity(), cold);
}

GpuPaintCanonicalStoreShadowStatus
GpuPaintCanonicalStoreOwner::reject_terminal_page_authority(
    const SurfacePaintRevision& rejected_revision,
    uint64_t failure_mask,
    GpuPaintCanonicalStoreShadowReport& out_report) noexcept
{
    std::lock_guard<std::mutex> lock(m_mutex);
    GpuPaintCanonicalStoreShadowReport report;
    report.authority_requested = true;
    report.source_commit_revision = rejected_revision.commit_revision;
    const bool stale = m_page_publication_in_flight || failure_mask == 0u ||
        (m_current != nullptr &&
         (!revision_domain_matches(m_current->logical_revision(),
                                   rejected_revision) ||
          m_current->logical_revision().commit_revision >
              rejected_revision.commit_revision));
    if (stale) {
        report.status = GpuPaintCanonicalStoreShadowStatus::Stale;
    } else {
        m_page_authority_circuit_broken = true;
        m_page_authority_failure_mask |= failure_mask;
        m_page_authority_failure_commit_revision =
            rejected_revision.commit_revision;
        advance_epoch_unlocked();
        report.status =
            GpuPaintCanonicalStoreShadowStatus::AuthorityCircuitBroken;
        report.authority_unchanged = false;
    }
    fill_report_unlocked(report);
    out_report = report;
    return report.status;
}

GpuPaintCanonicalStoreShadowStatus
GpuPaintCanonicalStoreOwner::publish_store_projection_shadow(
    std::shared_ptr<const GpuPaintCanonicalPageReceipt> receipt,
    const SurfacePaintRevision& current_revision,
    const SurfacePaintSparseStructuralIdentity& current_identity,
    std::shared_ptr<const SurfacePaintSparseHierarchy> cpu_hierarchy,
    size_t structural_history_horizon,
    GpuPaintCanonicalStoreShadowReport& out_report) noexcept
{
    std::lock_guard<std::mutex> lock(m_mutex);
    GpuPaintCanonicalStoreShadowReport report;
    const bool authority_was_active =
        !m_page_authority_circuit_broken && m_current != nullptr &&
        m_current->authority_eligible();
    report.source_commit_revision = m_current != nullptr ?
        m_current->logical_revision().commit_revision :
        current_revision.commit_revision;
    if (m_page_publication_in_flight) {
        report.status = GpuPaintCanonicalStoreShadowStatus::Stale;
        fill_report_unlocked(report);
        out_report = report;
        return report.status;
    }
    try {
        (void)poll_projection_unlocked();
        if (receipt == nullptr || receipt->provenance() !=
                GpuPaintCanonicalPageReceiptProvenance::
                    CanonicalStoreProjection ||
            !receipt->matches(current_revision, current_identity,
                              receipt->root_count(), receipt->default_state())) {
            report.status = GpuPaintCanonicalStoreShadowStatus::Stale;
        } else {
            set_horizon_unlocked(structural_history_horizon, report);
            auto target = make_value(std::move(receipt),
                                     current_revision,
                                     std::move(cpu_hierarchy));
            if (target == nullptr) {
                report.status =
                    GpuPaintCanonicalStoreShadowStatus::InvalidInput;
            } else if (m_current != nullptr &&
                       revision_domain_matches(
                           m_current->logical_revision(), current_revision) &&
                       m_current->logical_revision().commit_revision >
                           current_revision.commit_revision) {
                report.status = GpuPaintCanonicalStoreShadowStatus::Stale;
            } else if (m_current == nullptr) {
                m_current = std::move(target);
                m_history.clear();
                m_history_cursor = 0u;
                cancel_projection_unlocked();
                advance_epoch_unlocked();
                report.status = GpuPaintCanonicalStoreShadowStatus::Seeded;
            } else if (m_current->matches(current_revision,
                                          current_identity)) {
                auto merged = merge_value(m_current, target);
                if (merged != nullptr &&
                    (merged->kind() != m_current->kind() ||
                     merged->cpu_backed() != m_current->cpu_backed() ||
                     merged->page_receipt_owner() !=
                         m_current->page_receipt_owner())) {
                    const auto old = m_current;
                    replace_value_references_unlocked(old, merged);
                    advance_epoch_unlocked();
                    report.status = GpuPaintCanonicalStoreShadowStatus::
                        RepresentationUpgraded;
                } else {
                    report.status =
                        GpuPaintCanonicalStoreShadowStatus::NoChange;
                }
            } else if (m_current->kind() ==
                           GpuPaintCanonicalStoreValueKind::
                               TerminalWorkingCandidate &&
                       m_current->logical_revision() == current_revision) {
                if (m_current->page_semantic_identity() ==
                        target->page_semantic_identity()) {
                    // Fast Page candidates intentionally have no Store FNV.
                    // Equal PageSemanticIdentityV2 is not a mismatch; retain
                    // the Page owner until the terminal shadow supplies a
                    // receipt-bound CPU representation upgrade.
                    report.status =
                        GpuPaintCanonicalStoreShadowStatus::NoChange;
                } else {
                    // The independently derived Page target and later CPU
                    // Store disagree for the same logical revision. Fail
                    // closed and replace speculative history with Store.
                    const auto old = m_current;
                    replace_value_references_unlocked(old, target);
                    cancel_projection_unlocked();
                    m_page_authority_circuit_broken = true;
                    m_page_authority_failure_mask |=
                        GpuPaintCanonicalPageAuthorityFailureSemanticMismatch;
                    m_page_authority_failure_commit_revision =
                        current_revision.commit_revision;
                    advance_epoch_unlocked();
                    report.status = GpuPaintCanonicalStoreShadowStatus::
                        IdentityMismatch;
                    report.authority_unchanged = false;
                }
            } else {
                bool history_switched = false;
                if (current_revision.stroke_id ==
                        m_current->logical_revision().stroke_id) {
                    const bool can_undo = m_history_cursor != 0u;
                    const bool can_redo =
                        m_history_cursor != m_history.size();
                    const auto undo_target = can_undo ?
                        m_history[m_history_cursor - 1u].before : nullptr;
                    const auto redo_target = can_redo ?
                        m_history[m_history_cursor].after : nullptr;
                    const auto historical =
                        undo_target != nullptr &&
                                undo_target->identity() == current_identity ?
                            undo_target :
                        redo_target != nullptr &&
                                redo_target->identity() == current_identity ?
                            redo_target : nullptr;
                    if (historical != nullptr) {
                        auto relabelled = relabel_value(
                            historical, current_revision);
                        auto merged = merge_value(relabelled, target);
                        if (merged != nullptr) {
                            m_current = merged;
                            m_history_cursor = historical == undo_target ?
                                m_history_cursor - 1u :
                                m_history_cursor + 1u;
                            cancel_projection_unlocked();
                            advance_epoch_unlocked();
                            history_switched = true;
                            report.status =
                                GpuPaintCanonicalStoreShadowStatus::
                                    HistorySwitched;
                        }
                    }
                }
                if (!history_switched) {
                    const bool linked = revision_domain_matches(
                            m_current->logical_revision(), current_revision) &&
                        m_current->logical_revision().commit_revision !=
                            std::numeric_limits<uint64_t>::max() &&
                        current_revision.commit_revision ==
                            m_current->logical_revision().commit_revision + 1u;
                    if (!linked || m_history_horizon == 0u) {
                        m_current = std::move(target);
                        m_history.clear();
                        m_history_cursor = 0u;
                        cancel_projection_unlocked();
                        advance_epoch_unlocked();
                        report.history_gap = !linked;
                        report.status = linked ?
                            GpuPaintCanonicalStoreShadowStatus::Published :
                            GpuPaintCanonicalStoreShadowStatus::
                                ReseededAfterGap;
                    } else {
                        m_history.erase(
                            m_history.begin() + static_cast<std::ptrdiff_t>(
                                m_history_cursor),
                            m_history.end());
                        m_history.push_back(
                            {m_current, target, current_revision.stroke_id});
                        m_history_cursor = m_history.size();
                        m_current = std::move(target);
                        cancel_projection_unlocked();
                        advance_epoch_unlocked();
                        report.status =
                            GpuPaintCanonicalStoreShadowStatus::Published;
                    }
                }
            }
            set_horizon_unlocked(structural_history_horizon, report);
            trim_budget_unlocked(report);
        }
    } catch (...) {
        report.status = GpuPaintCanonicalStoreShadowStatus::AllocationFailed;
    }
    fill_report_unlocked(report);
    if (authority_was_active != report.page_authority_active)
        report.authority_unchanged = false;
    out_report = report;
    return report.status;
}

GpuPaintCanonicalStoreShadowStatus
GpuPaintCanonicalStoreOwner::prepare_history_transition(
    GpuPaintCanonicalStoreHistoryDirection direction,
    const SurfacePaintRevision& target_revision,
    const SurfacePaintSparseStructuralIdentity& target_identity,
    GpuPaintCanonicalStoreHistoryPreflight& out_preflight,
    GpuPaintCanonicalStoreShadowReport& out_report) noexcept
{
    std::lock_guard<std::mutex> lock(m_mutex);
    GpuPaintCanonicalStoreShadowReport report;
    GpuPaintCanonicalStoreHistoryPreflight prepared;
    report.source_commit_revision = m_current != nullptr ?
        m_current->logical_revision().commit_revision : 0u;
    try {
        (void)poll_projection_unlocked();
        size_t target_cursor = m_history_cursor;
        std::shared_ptr<const GpuPaintCanonicalStoreValue> target;
        if (m_current == nullptr) {
            report.status =
                GpuPaintCanonicalStoreShadowStatus::MissingHistory;
        } else if (direction ==
                   GpuPaintCanonicalStoreHistoryDirection::Current) {
            target = m_current;
        } else if (direction ==
                   GpuPaintCanonicalStoreHistoryDirection::Undo) {
            if (m_history_cursor != 0u) {
                target = m_history[m_history_cursor - 1u].before;
                target_cursor = m_history_cursor - 1u;
            }
        } else if (m_history_cursor != m_history.size()) {
            target = m_history[m_history_cursor].after;
            target_cursor = m_history_cursor + 1u;
        }

        if (report.status ==
                GpuPaintCanonicalStoreShadowStatus::MissingHistory) {
        } else if (target == nullptr) {
            report.status =
                GpuPaintCanonicalStoreShadowStatus::MissingHistory;
        } else if (!target->compatibility_identity_available() ||
                   target->identity() != target_identity ||
                   !revision_domain_matches(target->logical_revision(),
                                            target_revision)) {
            report.status =
                GpuPaintCanonicalStoreShadowStatus::IdentityMismatch;
        } else {
            auto relabelled = relabel_value(target, target_revision);
            if (relabelled == nullptr) {
                report.status =
                    GpuPaintCanonicalStoreShadowStatus::InvalidInput;
            } else {
                prepared.m_armed = true;
                prepared.m_owner_epoch = m_epoch;
                prepared.m_source_cursor = m_history_cursor;
                prepared.m_target_cursor = target_cursor;
                prepared.m_direction = direction;
                prepared.m_source = m_current;
                prepared.m_target = std::move(relabelled);
                // A private history preflight is not a retained current value.
                // Start CPU projection only when a consumer requests the
                // successfully published target, never on repeated preflights.
                report.status =
                    GpuPaintCanonicalStoreShadowStatus::HistoryPrepared;
                report.owner_first_prepared = true;
            }
        }
    } catch (...) {
        report.status = GpuPaintCanonicalStoreShadowStatus::AllocationFailed;
    }
    fill_report_unlocked(report);
    out_preflight = std::move(prepared);
    out_report = report;
    return report.status;
}

GpuPaintCanonicalStoreShadowStatus
GpuPaintCanonicalStoreOwner::prepare_history_transition(
    GpuPaintCanonicalStoreHistoryDirection direction,
    const SurfacePaintRevision& target_revision,
    const GpuPaintPageSemanticIdentityV2& target_identity,
    GpuPaintCanonicalStoreHistoryPreflight& out_preflight,
    GpuPaintCanonicalStoreShadowReport& out_report) noexcept
{
    std::lock_guard<std::mutex> lock(m_mutex);
    GpuPaintCanonicalStoreShadowReport report;
    GpuPaintCanonicalStoreHistoryPreflight prepared;
    report.source_commit_revision = m_current != nullptr ?
        m_current->logical_revision().commit_revision : 0u;
    try {
        (void)poll_projection_unlocked();
        size_t target_cursor = m_history_cursor;
        std::shared_ptr<const GpuPaintCanonicalStoreValue> target;
        if (m_current == nullptr) {
            report.status =
                GpuPaintCanonicalStoreShadowStatus::MissingHistory;
        } else if (direction ==
                   GpuPaintCanonicalStoreHistoryDirection::Current) {
            target = m_current;
        } else if (direction ==
                   GpuPaintCanonicalStoreHistoryDirection::Undo) {
            if (m_history_cursor != 0u) {
                target = m_history[m_history_cursor - 1u].before;
                target_cursor = m_history_cursor - 1u;
            }
        } else if (m_history_cursor != m_history.size()) {
            target = m_history[m_history_cursor].after;
            target_cursor = m_history_cursor + 1u;
        }

        if (report.status ==
                GpuPaintCanonicalStoreShadowStatus::MissingHistory) {
        } else if (target == nullptr) {
            report.status =
                GpuPaintCanonicalStoreShadowStatus::MissingHistory;
        } else if (!target_identity.valid() ||
                   target->page_semantic_identity() != target_identity ||
                   !revision_domain_matches(target->logical_revision(),
                                            target_revision)) {
            report.status =
                GpuPaintCanonicalStoreShadowStatus::IdentityMismatch;
        } else {
            auto relabelled = relabel_value(target, target_revision);
            if (relabelled == nullptr) {
                report.status =
                    GpuPaintCanonicalStoreShadowStatus::InvalidInput;
            } else {
                prepared.m_armed = true;
                prepared.m_owner_epoch = m_epoch;
                prepared.m_source_cursor = m_history_cursor;
                prepared.m_target_cursor = target_cursor;
                prepared.m_direction = direction;
                prepared.m_source = m_current;
                prepared.m_target = std::move(relabelled);
                // A private history preflight is not a retained current value.
                // Start CPU projection only when a consumer requests the
                // successfully published target, never on repeated preflights.
                report.status =
                    GpuPaintCanonicalStoreShadowStatus::HistoryPrepared;
                report.owner_first_prepared = true;
            }
        }
    } catch (...) {
        report.status = GpuPaintCanonicalStoreShadowStatus::AllocationFailed;
    }
    fill_report_unlocked(report);
    out_preflight = std::move(prepared);
    out_report = report;
    return report.status;
}

GpuPaintCanonicalStoreShadowStatus
GpuPaintCanonicalStoreOwner::prepare_page_history_transition(
    GpuPaintCanonicalStoreHistoryDirection direction,
    GpuPaintCanonicalStoreHistoryPreflight& out_preflight,
    GpuPaintCanonicalPageBaseline& out_target_baseline,
    GpuPaintCanonicalStoreShadowReport& out_report) noexcept
{
    std::lock_guard<std::mutex> lock(m_mutex);
    GpuPaintCanonicalStoreShadowReport report;
    GpuPaintCanonicalStoreHistoryPreflight prepared;
    GpuPaintCanonicalPageBaseline target_baseline;
    report.source_commit_revision = m_current != nullptr ?
        m_current->logical_revision().commit_revision : 0u;
    try {
        (void)poll_projection_unlocked();
        size_t target_cursor = m_history_cursor;
        std::shared_ptr<const GpuPaintCanonicalStoreValue> target;
        if (m_page_authority_circuit_broken) {
            report.status =
                GpuPaintCanonicalStoreShadowStatus::AuthorityCircuitBroken;
        } else if (m_current == nullptr) {
            report.status =
                GpuPaintCanonicalStoreShadowStatus::MissingHistory;
        } else if (direction ==
                   GpuPaintCanonicalStoreHistoryDirection::Current) {
            target = m_current;
        } else if (direction ==
                   GpuPaintCanonicalStoreHistoryDirection::Undo) {
            if (m_history_cursor != 0u) {
                target = m_history[m_history_cursor - 1u].before;
                target_cursor = m_history_cursor - 1u;
            }
        } else if (m_history_cursor != m_history.size()) {
            target = m_history[m_history_cursor].after;
            target_cursor = m_history_cursor + 1u;
        }

        if (report.status ==
                GpuPaintCanonicalStoreShadowStatus::AuthorityCircuitBroken ||
            report.status ==
                GpuPaintCanonicalStoreShadowStatus::MissingHistory) {
        } else if (target == nullptr) {
            report.status =
                GpuPaintCanonicalStoreShadowStatus::MissingHistory;
        } else if (!target->valid() || !target->page_backed()) {
            report.status =
                GpuPaintCanonicalStoreShadowStatus::InvalidInput;
        } else {
            target_baseline = target->page_baseline();
            // Both initial Page representations are legal retained history:
            // an all-default STL origin and an exact Store projection created
            // on import/reentry. Crossing back to that origin must retain the
            // Page redo branch, without promoting its authority eligibility.
            // valid() above proves the kind/provenance; the circuit gate still
            // applies before selecting any target.
            const bool implicit_default =
                target->kind() ==
                    GpuPaintCanonicalStoreValueKind::ImplicitDefaultPage &&
                target_baseline.receipt == nullptr;
            const bool store_projection =
                target->kind() == GpuPaintCanonicalStoreValueKind::StoreProjection &&
                target_baseline.cpu_store_fallback_available &&
                target_baseline.compatibility_identity_available;
            if (!target_baseline.valid() ||
                (!target_baseline.page_authority && !implicit_default &&
                 !store_projection)) {
                report.status =
                    GpuPaintCanonicalStoreShadowStatus::InvalidInput;
                target_baseline = {};
            } else {
                prepared.m_armed = true;
                prepared.m_owner_epoch = m_epoch;
                prepared.m_source_cursor = m_history_cursor;
                prepared.m_target_cursor = target_cursor;
                prepared.m_direction = direction;
                prepared.m_source = m_current;
                prepared.m_target = target;
                report.status =
                    GpuPaintCanonicalStoreShadowStatus::HistoryPrepared;
                report.owner_first_prepared = true;
            }
        }
    } catch (...) {
        report.status = GpuPaintCanonicalStoreShadowStatus::AllocationFailed;
        prepared = {};
        target_baseline = {};
    }
    fill_report_unlocked(report);
    if (prepared.m_armed)
        report.target_commit_revision =
            target_baseline.revision.commit_revision;
    out_preflight = std::move(prepared);
    out_target_baseline = std::move(target_baseline);
    out_report = report;
    return report.status;
}

GpuPaintCanonicalStoreShadowStatus
GpuPaintCanonicalStoreOwner::capture_page_history_snapshot(
    const std::shared_ptr<const GpuPaintCanonicalStoreValue>& expected_current,
    GpuPaintCanonicalPageHistorySnapshot& out) const noexcept
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_page_publication_in_flight || m_current != expected_current)
        return GpuPaintCanonicalStoreShadowStatus::Stale;
    if (m_page_authority_circuit_broken)
        return GpuPaintCanonicalStoreShadowStatus::AuthorityCircuitBroken;
    if (!m_current || !m_current->valid() || !m_current->page_backed() ||
        m_history_cursor > m_history.size())
        return GpuPaintCanonicalStoreShadowStatus::InvalidInput;
    try {
        GpuPaintCanonicalPageHistorySnapshot prepared;
        prepared.m_owner = this;
        prepared.m_epoch = m_epoch;
        prepared.m_cursor = m_history_cursor;
        prepared.m_current = m_current;
        prepared.m_values.reserve(m_history.size() + 1u);
        prepared.m_values.push_back(m_history.empty() ? m_current : m_history.front().before);
        for (const auto& entry : m_history) {
            if (!entry.before || prepared.m_values.back() != entry.before || !entry.after)
                return GpuPaintCanonicalStoreShadowStatus::InvalidInput;
            prepared.m_values.push_back(entry.after);
        }
        if (prepared.m_values[prepared.m_cursor] != m_current)
            return GpuPaintCanonicalStoreShadowStatus::Stale;
        out = std::move(prepared);
        return GpuPaintCanonicalStoreShadowStatus::HistoryPrepared;
    } catch (const std::bad_alloc&) {
        return GpuPaintCanonicalStoreShadowStatus::AllocationFailed;
    } catch (...) {
        return GpuPaintCanonicalStoreShadowStatus::InvalidInput;
    }
}

bool GpuPaintCanonicalStoreOwner::page_history_snapshot_is_current(
    const GpuPaintCanonicalPageHistorySnapshot& snapshot) const noexcept
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return !m_page_publication_in_flight && !m_page_authority_circuit_broken &&
        snapshot.m_owner == this && snapshot.m_epoch == m_epoch &&
        snapshot.m_current == m_current && snapshot.m_cursor == m_history_cursor &&
        snapshot.m_values.size() == m_history.size() + 1u;
}
GpuPaintCanonicalStoreShadowStatus
GpuPaintCanonicalStoreOwner::prepare_page_history_transition_to_value(
    const std::shared_ptr<const GpuPaintCanonicalStoreValue>& requested,
    GpuPaintCanonicalStoreHistoryPreflight& out_preflight,
    GpuPaintCanonicalPageBaseline& out_target_baseline,
    GpuPaintCanonicalStoreShadowReport& out_report) noexcept
{
    std::lock_guard<std::mutex> lock(m_mutex);
    GpuPaintCanonicalStoreShadowReport report;
    GpuPaintCanonicalStoreHistoryPreflight prepared;
    GpuPaintCanonicalPageBaseline baseline;
    report.source_commit_revision = m_current ? m_current->logical_revision().commit_revision : 0u;
    try {
        if (m_page_publication_in_flight) {
            report.status = GpuPaintCanonicalStoreShadowStatus::Stale;
        } else if (m_page_authority_circuit_broken) {
            report.status = GpuPaintCanonicalStoreShadowStatus::AuthorityCircuitBroken;
        } else if (!requested || !requested->valid() || !requested->page_backed()) {
            report.status = GpuPaintCanonicalStoreShadowStatus::InvalidInput;
        } else if (!m_current) {
            report.status = GpuPaintCanonicalStoreShadowStatus::MissingHistory;
        } else {
            const auto original = requested->page_baseline();
            const auto exact = [&](const std::shared_ptr<const GpuPaintCanonicalStoreValue>& value) {
                if (value == requested) return true;
                if (!value || !value->valid() || !original.valid() || !original.receipt ||
                    value->version() != requested->version() || value->kind() != requested->kind() ||
                    value->evidence_revision() != requested->evidence_revision() ||
                    value->cpu_hierarchy_owner() != requested->cpu_hierarchy_owner() ||
                    value->raw_exact() != requested->raw_exact() ||
                    value->folded_semantic_exact() != requested->folded_semantic_exact()) return false;
                const auto candidate = value->page_baseline();
                // rebind_cold_archive is the only producer of this verified
                // physical origin. Require its exact original owner and the
                // shared immutable semantic proof, in addition to all scope
                // and revision fields; a same-hash independent value cannot hit.
                return candidate.valid() && candidate.receipt &&
                    candidate.archive != original.archive &&
                    candidate.archive->cold_origin.lock() == original.archive &&
                    candidate.revision == original.revision &&
                    candidate.semantic_identity == original.semantic_identity &&
                    candidate.compatibility_identity_available == original.compatibility_identity_available &&
                    (!candidate.compatibility_identity_available ||
                     candidate.compatibility_identity == original.compatibility_identity) &&
                    candidate.root_count == original.root_count &&
                    candidate.default_state == original.default_state &&
                    candidate.page_authority == original.page_authority &&
                    candidate.canonical_source == original.canonical_source &&
                    candidate.receipt->page_semantic_tree() == original.receipt->page_semantic_tree();
            };
            size_t target_cursor = m_history_cursor;
            std::shared_ptr<const GpuPaintCanonicalStoreValue> target;
            bool ambiguous = false;
            if (exact(m_current)) {
                target = m_current;
            } else {
                const auto consider = [&](const std::shared_ptr<const GpuPaintCanonicalStoreValue>& value, size_t cursor) {
                    if (!exact(value)) return;
                    if (target && target_cursor != cursor) ambiguous = true;
                    else { target = value; target_cursor = cursor; }
                };
                for (size_t i = 0u; i < m_history.size(); ++i) {
                    consider(m_history[i].before, i);
                    consider(m_history[i].after, i + 1u);
                }
            }
            if (!target || ambiguous) {
                report.status = GpuPaintCanonicalStoreShadowStatus::MissingHistory;
            } else {
                baseline = target->page_baseline();
                const bool implicit = target->kind() == GpuPaintCanonicalStoreValueKind::ImplicitDefaultPage &&
                    !baseline.receipt;
                const bool projection = target->kind() == GpuPaintCanonicalStoreValueKind::StoreProjection &&
                    baseline.cpu_store_fallback_available && baseline.compatibility_identity_available;
                if (!baseline.valid() || (!baseline.page_authority && !implicit && !projection)) {
                    baseline = {};
                    report.status = GpuPaintCanonicalStoreShadowStatus::InvalidInput;
                } else {
                    prepared.m_armed = true;
                    prepared.m_owner_epoch = m_epoch;
                    prepared.m_source_cursor = m_history_cursor;
                    prepared.m_target_cursor = target_cursor;
                    prepared.m_direction = target_cursor == m_history_cursor ? GpuPaintCanonicalStoreHistoryDirection::Current :
                        target_cursor < m_history_cursor ? GpuPaintCanonicalStoreHistoryDirection::Undo :
                            GpuPaintCanonicalStoreHistoryDirection::Redo;
                    prepared.m_source = m_current;
                    prepared.m_target = std::move(target);
                    report.status = GpuPaintCanonicalStoreShadowStatus::HistoryPrepared;
                    report.owner_first_prepared = true;
                }
            }
        }
    } catch (...) {
        report.status = GpuPaintCanonicalStoreShadowStatus::AllocationFailed;
        prepared = {}; baseline = {};
    }
    fill_report_unlocked(report);
    if (prepared.m_armed) report.target_commit_revision = baseline.revision.commit_revision;
    out_preflight = std::move(prepared);
    out_target_baseline = std::move(baseline);
    out_report = report;
    return report.status;
}

GpuPaintCanonicalStoreShadowStatus
GpuPaintCanonicalStoreOwner::commit_history_transition(
    GpuPaintCanonicalStoreHistoryPreflight& preflight,
    GpuPaintCanonicalStoreShadowReport& out_report) noexcept
{
    std::lock_guard<std::mutex> lock(m_mutex);
    GpuPaintCanonicalStoreShadowReport report;
    const bool authority_was_active =
        !m_page_authority_circuit_broken && m_current != nullptr &&
        m_current->authority_eligible();
    report.source_commit_revision = m_current != nullptr ?
        m_current->logical_revision().commit_revision : 0u;
    if (m_page_publication_in_flight || !preflight.m_armed || preflight.m_owner_epoch != m_epoch ||
        preflight.m_source_cursor != m_history_cursor ||
        preflight.m_source != m_current || preflight.m_target == nullptr ||
        preflight.m_target_cursor > m_history.size()) {
        report.status = GpuPaintCanonicalStoreShadowStatus::Stale;
    } else {
        if (m_projection == nullptr ||
            m_projection->source != preflight.m_target)
            cancel_projection_unlocked();
        m_current = preflight.m_target;
        m_history_cursor = preflight.m_target_cursor;
        advance_epoch_unlocked();
        report.status = preflight.m_direction ==
                GpuPaintCanonicalStoreHistoryDirection::Current ?
            GpuPaintCanonicalStoreShadowStatus::NoChange :
            GpuPaintCanonicalStoreShadowStatus::HistorySwitched;
        report.owner_first_prepared = true;
        report.owner_first_switched = true;
        report.history_page_owner_reused = m_current->page_backed();
    }
    preflight = {};
    fill_report_unlocked(report);
    report.authority_published =
        !authority_was_active && report.page_authority_active;
    if (authority_was_active != report.page_authority_active ||
        (report.owner_first_switched && report.page_authority_active))
        report.authority_unchanged = false;
    out_report = report;
    return report.status;
}

GpuPaintCanonicalStoreShadowStatus
GpuPaintCanonicalStoreOwner::observe_history_transition(
    GpuPaintCanonicalStoreHistoryDirection direction,
    const SurfacePaintRevision& current_revision,
    const SurfacePaintSparseStructuralIdentity& current_identity,
    GpuPaintCanonicalStoreShadowReport& out_report) noexcept
{
    GpuPaintCanonicalStoreHistoryPreflight preflight;
    GpuPaintCanonicalStoreShadowReport prepare_report;
    const auto prepared = prepare_history_transition(
        direction, current_revision, current_identity,
        preflight, prepare_report);
    if (prepared != GpuPaintCanonicalStoreShadowStatus::HistoryPrepared) {
        out_report = prepare_report;
        return prepared;
    }
    return commit_history_transition(preflight, out_report);
}

GpuPaintCanonicalStoreShadowStatus
GpuPaintCanonicalStoreOwner::observe_history_transition(
    GpuPaintCanonicalStoreHistoryDirection direction,
    const SurfacePaintRevision& current_revision,
    const GpuPaintPageSemanticIdentityV2& current_identity,
    GpuPaintCanonicalStoreShadowReport& out_report) noexcept
{
    GpuPaintCanonicalStoreHistoryPreflight preflight;
    GpuPaintCanonicalStoreShadowReport prepare_report;
    const auto prepared = prepare_history_transition(
        direction, current_revision, current_identity,
        preflight, prepare_report);
    if (prepared != GpuPaintCanonicalStoreShadowStatus::HistoryPrepared) {
        out_report = prepare_report;
        return prepared;
    }
    return commit_history_transition(preflight, out_report);
}

GpuPaintCanonicalStoreProjectionStatus
GpuPaintCanonicalStoreOwner::poll_cpu_projection(
    GpuPaintCanonicalStoreShadowReport& out_report) noexcept
{
    std::lock_guard<std::mutex> lock(m_mutex);
    GpuPaintCanonicalStoreShadowReport report;
    const auto status = poll_projection_unlocked();
    report.status = status == GpuPaintCanonicalStoreProjectionStatus::Adopted ?
        GpuPaintCanonicalStoreShadowStatus::RepresentationUpgraded :
        GpuPaintCanonicalStoreShadowStatus::NoChange;
    fill_report_unlocked(report);
    out_report = report;
    return status;
}

std::shared_ptr<const SurfacePaintSparseHierarchy>
GpuPaintCanonicalStoreOwner::require_cpu_projection(
    uint64_t timeout_ms,
    GpuPaintCanonicalStoreShadowReport& out_report) noexcept
{
    std::shared_ptr<ProjectionTask> task;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        (void)poll_projection_unlocked();
        if (m_current != nullptr && m_current->cpu_backed()) {
            GpuPaintCanonicalStoreShadowReport report;
            report.status = GpuPaintCanonicalStoreShadowStatus::NoChange;
            fill_report_unlocked(report);
            out_report = report;
            return m_current->cpu_hierarchy_owner();
        }
        bool terminal_projection = false;
        if (m_current != nullptr && m_projection != nullptr &&
            m_projection->source == m_current) {
            std::lock_guard<std::mutex> projection_lock(m_projection->mutex);
            terminal_projection =
                m_projection->status ==
                    GpuPaintCanonicalStoreProjectionStatus::Rejected ||
                m_projection->status ==
                    GpuPaintCanonicalStoreProjectionStatus::Cancelled ||
                m_projection->status ==
                    GpuPaintCanonicalStoreProjectionStatus::Stale;
        }
        if (m_current != nullptr && !terminal_projection)
            (void)start_projection_unlocked(m_current);
        task = m_projection;
    }
    if (task != nullptr && timeout_ms != 0u) {
        std::unique_lock<std::mutex> task_lock(task->mutex);
        (void)task->ready.wait_for(
            task_lock, std::chrono::milliseconds(timeout_ms), [&]() {
                return task->status !=
                    GpuPaintCanonicalStoreProjectionStatus::Pending;
            });
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    (void)poll_projection_unlocked();
    GpuPaintCanonicalStoreShadowReport report;
    report.status = m_current != nullptr && m_current->cpu_backed() ?
        GpuPaintCanonicalStoreShadowStatus::RepresentationUpgraded :
        GpuPaintCanonicalStoreShadowStatus::NoChange;
    fill_report_unlocked(report);
    out_report = report;
    return m_current != nullptr ? m_current->cpu_hierarchy_owner() : nullptr;
}

std::shared_ptr<const SurfacePaintSparseStructuralStore>
GpuPaintCanonicalStoreOwner::require_cpu_store_projection(
    uint64_t timeout_ms,
    GpuPaintCanonicalStoreShadowReport& out_report) noexcept
{
    (void)require_cpu_projection(timeout_ms, out_report);
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_current != nullptr ? m_current->m_cpu_store : nullptr;
}

void GpuPaintCanonicalStoreOwner::set_retained_budget(
    uint64_t budget_bytes) noexcept
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_page_publication_in_flight)
        return;
    if (budget_bytes != 0u && budget_bytes != m_retained_budget_bytes) {
        m_retained_budget_bytes = budget_bytes;
        // Retention preflights bind the budget through the owner epoch.
        advance_epoch_unlocked();
    }
    GpuPaintCanonicalStoreShadowReport report;
    trim_budget_unlocked(report);
}

void GpuPaintCanonicalStoreOwner::reset() noexcept
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (const auto task = m_cold_history_task.lock()) {
        std::lock_guard<std::mutex> task_lock(task->report_mutex);
        task->cancelled->store(true, std::memory_order_relaxed);
    }
    m_cold_history_task.reset();
    cancel_projection_unlocked();
    m_projection.reset();
    m_current.reset();
    m_history.clear();
    m_history_cursor = 0u;
    m_history_horizon = kGpuPaintCanonicalStoreShadowHistoryHorizon;
    m_retained_budget_bytes =
        kGpuPaintCanonicalStoreShadowRetainedBudgetBytes;
    m_page_authority_circuit_broken = false;
    m_page_authority_failure_mask = 0u;
    m_page_authority_failure_commit_revision = 0u;
    m_page_publication_in_flight = false;
    advance_epoch_unlocked();
}

bool GpuPaintCanonicalStoreOwner::initialized() const noexcept
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_current != nullptr;
}

bool GpuPaintCanonicalStoreOwner::page_authority_active() const noexcept
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return !m_page_authority_circuit_broken && m_current != nullptr &&
        m_current->authority_eligible();
}

bool GpuPaintCanonicalStoreOwner::page_authority_circuit_broken() const noexcept
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_page_authority_circuit_broken;
}

std::shared_ptr<const GpuPaintCanonicalStoreValue>
GpuPaintCanonicalStoreOwner::current() const noexcept
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_current;
}

std::shared_ptr<const GpuPaintCanonicalStoreValue>
GpuPaintCanonicalStoreOwner::retained_page_value_with_compatibility_identity(
    const SurfacePaintSparseStructuralIdentity& identity) const noexcept
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_page_publication_in_flight || m_page_authority_circuit_broken ||
        identity.identity_version != kSurfacePaintSparseStructuralHashVersion ||
        !identity.visible_hash || !identity.structure_hash) return {};
    std::shared_ptr<const GpuPaintCanonicalStoreValue> result;
    bool ambiguous = false;
    const auto consider = [&](const std::shared_ptr<const GpuPaintCanonicalStoreValue>& value) {
        if (!value || !value->valid() || !value->page_backed() || value == result) return;
        bool matches = value->compatibility_identity_available() && value->identity() == identity;
        if (!value->compatibility_identity_available() &&
            value->kind() == GpuPaintCanonicalStoreValueKind::ImplicitDefaultPage) {
            SurfacePaintSparseStructuralIdentity empty;
            SurfacePaintSparseStructuralIdentityBuilder builder;
            matches = builder.begin(value->default_state(), 0u) && builder.finish(empty) && empty == identity;
        }
        if (!matches) return;
        if (result) ambiguous = true;
        else result = value;
    };
    consider(m_current);
    for (const auto& entry : m_history) {
        consider(entry.before); consider(entry.after);
    }
    return ambiguous ? nullptr : std::move(result);
}

GpuPaintCanonicalPageBaseline
GpuPaintCanonicalStoreOwner::current_page_baseline() const noexcept
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_current != nullptr ? m_current->page_baseline() :
        GpuPaintCanonicalPageBaseline {};
}

GpuPaintCanonicalPageBaseline
GpuPaintCanonicalStoreOwner::rebound_cold_page_baseline(
    const GpuPaintCanonicalPageBaseline& original) const noexcept
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!original.valid() || !original.receipt ||
        m_page_publication_in_flight || m_page_authority_circuit_broken)
        return {};
    const auto find = [&](const std::shared_ptr<const GpuPaintCanonicalStoreValue>& value) {
        const auto candidate = value ? value->page_baseline() : GpuPaintCanonicalPageBaseline {};
        if (!candidate.valid() || !candidate.receipt || candidate.archive == original.archive ||
            candidate.archive->cold_origin.lock() != original.archive ||
            candidate.revision != original.revision ||
            candidate.semantic_identity != original.semantic_identity ||
            candidate.root_count != original.root_count ||
            candidate.default_state != original.default_state ||
            candidate.page_authority != original.page_authority ||
            candidate.canonical_source != original.canonical_source ||
            candidate.receipt->page_semantic_tree() != original.receipt->page_semantic_tree())
            return GpuPaintCanonicalPageBaseline {};
        return candidate;
    };
    if (auto candidate = find(m_current); candidate.valid()) return candidate;
    for (const auto& entry : m_history) {
        if (auto candidate = find(entry.before); candidate.valid()) return candidate;
        if (auto candidate = find(entry.after); candidate.valid()) return candidate;
    }
    return {};
}

size_t GpuPaintCanonicalStoreOwner::history_horizon() const noexcept
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_history_horizon;
}

size_t GpuPaintCanonicalStoreOwner::history_size() const noexcept
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_history.size();
}

size_t GpuPaintCanonicalStoreOwner::history_cursor() const noexcept
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_history_cursor;
}

} // namespace Slic3r::GUI
