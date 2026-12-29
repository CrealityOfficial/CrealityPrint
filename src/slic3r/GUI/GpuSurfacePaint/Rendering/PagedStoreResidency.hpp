#ifndef slic3r_GUI_PagedStoreResidency_hpp_
#define slic3r_GUI_PagedStoreResidency_hpp_

#include "../Authority/CanonicalPageReceipt.hpp"
#include "../Authority/CanonicalStoreValue.hpp"
#include "PersistentHierarchyRuntime.hpp"
#include "../Archive/WorkingPageCache.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintSparseStructuralStore.hpp"

#include <atomic>
#include <future>
#include <memory>
#include <thread>
#include <utility>

namespace Slic3r::GUI {
class GpuPaintMemoryInventory;

struct GpuPaintPagedStoreResidencyRequest {
    // Supply a real Store receipt for asynchronous canonical root indexing.
    // archive may instead name an already prepared canonical provider result.
    SurfacePaintSparseStructuralSnapshotReceipt receipt;
    std::shared_ptr<const GpuPaintWorkingPageArchive> archive;
    // Preferred Stage-1 path. A terminal Page authority can be rearmed as the
    // next stroke's baseline without waiting for its compatibility Store.
    // receipt remains the legacy fallback when this tuple is invalid.
    GpuPaintCanonicalPageBaseline page_baseline;
    SurfacePaintRevision revision;
    SurfacePaintSparseStructuralIdentity identity;
    uint32_t root_count = 0u;
    SurfacePaintState default_state = SurfacePaintState::Unpainted;
    GLuint publish_program = 0u;
    GLuint working_program = 0u;
    uint64_t budget_bytes = 0u;
    // All OTHER still-live hierarchy owners, counted once. This new object is
    // empty on stage(); its complete predicted allocation is added internally.
    uint64_t external_resident_bytes = 0u;
    // Optional exact terminal working cache. The candidate shares this owner
    // while its private headers/fences are prepared, so rejection leaves the
    // still-renderable working value untouched. The last GL-thread owner
    // releases the cache; no model-sized root directory is rebuilt.
    std::shared_ptr<GpuPaintWorkingPageCache> reusable_page_cache;
};

enum class GpuPaintPagedStoreResidencyStatus : uint8_t {
    Empty,
    Pending,
    Ready,
    Rejected
};

// Disposable GUI/GL-owned derivative of an immutable Page baseline or, for
// compatibility, an exact CPU Store receipt.
// stage()/poll()/release(), cache use through view(), and the last shared_ptr
// destruction MUST occur on the same owner thread with its GL context current.
// Explicit release() before context teardown is supported. The CPU archive and
// Store receipt own no GL objects and may outlive this residency independently.
// A new revision stages a different object. Optional idle display growth may
// replace cache GL names, but never changes a ready value's headers/identity.
class GpuPaintPagedStoreResidency {
public:
    GpuPaintPagedStoreResidency() = default;
    ~GpuPaintPagedStoreResidency();
    GpuPaintPagedStoreResidency(const GpuPaintPagedStoreResidency&) = delete;
    GpuPaintPagedStoreResidency& operator=(const GpuPaintPagedStoreResidency&) = delete;

    // Builds canonical root metadata off-thread when only receipt is supplied.
    // Uploads only a one-page implicit-default source, root directories and a
    // budgeted display cache. Canonical page payload is requested by cache
    // misses; small/medium archives may keep all blocks resident.
    // Failure releases this private attempt; an older owner remains untouched.
    bool stage(const GpuPaintPagedStoreResidencyRequest& request) noexcept;
    // Zero-timeout completion poll; fixed headers are read only after fences.
    GpuPaintPagedStoreResidencyStatus poll() noexcept;
    // Keep the modal entry barrier until the rejected producer has released
    // its receipt and private archive, even though normal teardown is detached.
    bool cancel_preparation_and_poll() noexcept;
    bool preparation_pending() const noexcept
    { return m_prepare_done && !m_prepare_done->load(std::memory_order_acquire); }
    GpuPaintPagedStoreResidencyStatus status() const noexcept
    {
        observe_canonical_store_shadow();
        return m_status;
    }
    GpuPaintPersistentHierarchyGlView view() const noexcept;
    // Only the idle renderer calls this after a framebuffer-cache miss. Never
    // during publication, a working override, or baseline snapshot capture.
    // On success the caller must reacquire view() before binding GL names.
    // An eligible exact compact derivative may already be preparing off-thread.
    // Its caller can postpone cold raw-page growth without consuming the
    // one-time attempt; unsupported display paths retain the normal fallback.
    bool prepare_display_residency(bool allow_cold_growth = true) noexcept;
    // GL owner only, after the complete compact and label uploads match this
    // exact view. Retires optional predecessor seeds, preserving Page fallback.
    bool retire_display_seed_predecessor(
        const GpuPaintPersistentHierarchyGlView& completed_view) noexcept;
    // No upload or new complete-frame proof. All borrowed GL addresses retain
    // the same exact physical bytes after the immutable cold-origin check.
    bool rebind_cold_page_baseline(
        const GpuPaintCanonicalPageBaseline& baseline) noexcept;
    // The immutable physical source is intentionally uniform. Working callers
    // must also install the canonical archive parent, never use it alone as the
    // logical Store baseline, and retain this owner while borrowing its names.
    GpuPaintPersistentHierarchyGlView base_view() const noexcept;
    bool matches(const SurfacePaintRevision& revision,
                 const SurfacePaintSparseStructuralIdentity& identity) const noexcept;
    bool matches(const SurfacePaintRevision& revision,
                 const GpuPaintPageSemanticIdentityV2& identity) const noexcept;
    const SurfacePaintRevision& revision() const noexcept { return m_revision; }
    const SurfacePaintSparseStructuralIdentity& identity() const noexcept { return m_identity; }
    const GpuPaintPageSemanticIdentityV2& semantic_identity() const noexcept
    {
        return m_semantic_identity;
    }
    GpuPaintCanonicalPageBaseline page_baseline() const noexcept
    {
        if (m_status != GpuPaintPagedStoreResidencyStatus::Ready)
            return {};
        if (m_request.page_baseline.valid())
            return m_request.page_baseline;
        // The initial Store-projection residency predates Page-native requests
        // but owns the exact same immutable archive. Publish/observe its Page
        // value lazily so the very first HeightRange stroke can use it as a
        // trusted baseline without manufacturing an implicit full Store copy.
        observe_canonical_store_shadow();
        return GpuPaintCanonicalPageBaseline::from_receipt(
            m_page_receipt_owner, m_revision);
    }
    // Exact immutable tuple staged by a Page transition. Unlike
    // page_baseline(), this remains inspectable while the private residency is
    // Pending/Prepared so an owner transition can reject stale semantic-equal
    // candidates before its no-allocation pointer swap.
    GpuPaintCanonicalPageBaseline staged_page_baseline() const noexcept
    {
        return (m_status == GpuPaintPagedStoreResidencyStatus::Pending ||
                m_status == GpuPaintPagedStoreResidencyStatus::Ready) &&
                m_request.page_baseline.valid() ?
            m_request.page_baseline : GpuPaintCanonicalPageBaseline {};
    }
    uint64_t resident_bytes() const noexcept;
    // Frozen at the matching Store residency boundary. Display derivatives
    // must share this limit instead of re-admitting against transient free RAM
    // after the Store and scene have already consumed their own allocations.
    uint64_t staged_budget_bytes() const noexcept
    {
        return m_status == GpuPaintPagedStoreResidencyStatus::Ready ?
            m_budget_bytes : 0u;
    }
    // Diagnostics includes pending/unqualified owners without polling or
    // publishing them. Same-context buffer IDs are deduplicated by inventory.
    void collect_memory(GpuPaintMemoryInventory&) const noexcept;
    std::shared_ptr<GpuPaintWorkingPageCache> page_cache_owner() const noexcept
    {
        return m_status == GpuPaintPagedStoreResidencyStatus::Ready &&
                m_renderer_qualified ? m_cache : nullptr;
    }
    // Qualification changes from history/CPU tools can occur without a current
    // GL context. Keep borrowed physical owners alive until normal GL release.
    void invalidate_renderer() noexcept { m_renderer_qualified = false; }
    const SurfacePaintSparseStructuralSnapshotReceipt* receipt() const noexcept;
    const GpuPaintCanonicalPageReceipt* page_receipt() const noexcept
    {
        observe_canonical_store_shadow();
        return m_page_receipt_owner != nullptr &&
                (m_page_receipt_owner->renderer_eligible() ||
                 m_page_receipt_owner->authority_eligible()) ?
            m_page_receipt_owner.get() : nullptr;
    }
    void inherit_canonical_store_shadow_owner(
        std::shared_ptr<GpuPaintCanonicalStoreOwner> owner) noexcept
    {
        if (owner != nullptr)
            m_canonical_store_shadow_owner = std::move(owner);
    }
    const std::shared_ptr<GpuPaintCanonicalStoreOwner>&
    canonical_store_owner() const noexcept
    {
        observe_canonical_store_shadow();
        return m_canonical_store_shadow_owner;
    }
    // Compatibility spelling retained for Stage-2 call sites. The owner may
    // now hold the gated HeightRange page authority; it is no longer assumed
    // to be shadow-only.
    const std::shared_ptr<GpuPaintCanonicalStoreOwner>&
    canonical_store_shadow_owner() const noexcept
    {
        return canonical_store_owner();
    }
    bool release() noexcept;
    // The owning GL context has already been destroyed. Cancel CPU work and
    // forget every GL name without issuing GL calls; buffers are accounted by
    // the deferred retirement tracker and nested cache/runtime owners are
    // abandoned recursively.
    void abandon_context() noexcept;

private:
    bool m_display_growth_attempted = false;
    bool m_cold_display_growth_deferred_logged = false;
    bool owner_thread_matches() const noexcept;
    bool stage_gpu_private() noexcept;
    void reject(const char* reason) noexcept;
    void observe_canonical_store_shadow() const noexcept
    {
        // Explicit Page requests already borrow an owner-selected value. In
        // particular a private history target may be a StoreProjection; merely
        // polling/inspecting its residency must not republish it or change the
        // owner's epoch before commit_history_transition(). Only the initial
        // legacy Store request needs the lazy bootstrap below.
        if (m_request.page_baseline.version != 0u ||
            m_status != GpuPaintPagedStoreResidencyStatus::Ready ||
            (m_canonical_store_shadow_observed_commit_revision ==
                 m_revision.commit_revision &&
             m_canonical_store_shadow_observed_logical_hash ==
                 m_identity.visible_hash) ||
            m_canonical_store_shadow_owner == nullptr ||
            m_page_receipt_owner == nullptr ||
            !m_page_receipt_owner->renderer_eligible())
            return;

        GpuPaintCanonicalStoreShadowReport report;
        report.status = m_canonical_store_shadow_owner->
            publish_store_projection_shadow(
                m_page_receipt_owner, m_revision, m_identity,
                m_page_receipt_owner->store_receipt().hierarchy_shared(),
                kSurfacePaintDefaultHistoryHorizon, report);
        m_canonical_store_shadow_observed_commit_revision =
            m_revision.commit_revision;
        m_canonical_store_shadow_observed_logical_hash =
            m_identity.visible_hash;
        gpu_paint_log_canonical_store_shadow(
            "canonical_store_projection", m_revision, report);
    }

    GpuPaintPagedStoreResidencyStatus m_status = GpuPaintPagedStoreResidencyStatus::Empty;
    std::thread::id m_owner_thread;
    bool m_owner_thread_bound = false;
    bool m_renderer_qualified = false;
    GpuPaintPagedStoreResidencyRequest m_request;
    std::future<std::shared_ptr<const GpuPaintWorkingPageArchive>> m_prepare;
    std::shared_ptr<std::atomic<bool>> m_prepare_cancel;
    std::shared_ptr<std::atomic<bool>> m_prepare_done;
    SurfacePaintRevision m_revision;
    SurfacePaintSparseStructuralIdentity m_identity;
    GpuPaintPageSemanticIdentityV2 m_semantic_identity;
    std::shared_ptr<const GpuPaintCanonicalPageReceipt>
        m_page_receipt_owner;
    mutable std::shared_ptr<GpuPaintCanonicalStoreOwner>
        m_canonical_store_shadow_owner =
            std::make_shared<GpuPaintCanonicalStoreOwner>();
    mutable uint64_t
        m_canonical_store_shadow_observed_commit_revision = 0u;
    mutable uint64_t
        m_canonical_store_shadow_observed_logical_hash = 0u;
    GpuPaintPersistentHierarchyRuntime m_base;
    std::shared_ptr<GpuPaintWorkingPageCache> m_cache;
    // Previous checkpoint cache kept alive only while the successor display
    // segments copy unchanged resident payloads. It is released after the
    // one-time display admission attempt or on residency teardown.
    mutable std::shared_ptr<GpuPaintWorkingPageCache> m_incremental_source_cache;
    GLuint m_header_ssbo = 0u;
    GLuint m_local_ssbo = 0u;
    GLuint m_local_tbo = 0u;
    GLsync m_metadata_fence = nullptr;
    GpuPaintPersistentHierarchyGpuHeader m_expected_header;
    uint64_t m_local_bytes = 0u;
    uint64_t m_peak_bytes = 0u;
    uint64_t m_budget_bytes = 0u;
    uint64_t m_started_us = 0u;
    uint32_t m_parent_pages = 0u;
    uint64_t m_base_logical_hash = 0u;
    uint64_t m_base_wire_hash = 0u;
    bool m_abandoned = false;
};

} // namespace Slic3r::GUI
#endif
