#ifndef slic3r_GUI_GpuPaintRootOverlay_hpp_
#define slic3r_GUI_GpuPaintRootOverlay_hpp_

// CPU-only persistent projection of hierarchy paint onto source-facet roots.
//
// The projection deliberately stores only non-Unpainted L0 values. Root pages
// and complete Contents are immutable after construction, so a stroke copies
// only its touched 4096-root pages and history may retain before/after Content
// pointers directly. Revision and mesh-domain metadata live in Version rather
// than Content: Undo/Redo can therefore reuse an old Content with a fresh,
// monotonically advancing publication revision.
//
// This module owns no GL resource, selector, Model state, undo stack, locking,
// or publication primitive. Prepare functions build an independent Version;
// the serialized caller publishes its VersionPtr with a pointer CAS/swap.

#include "libslic3r/SurfacePaint/SurfacePaintStore.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace Slic3r::GUI {

inline constexpr uint32_t kGpuPaintRootOverlayVersion = 1u;
inline constexpr uint32_t kGpuPaintRootOverlayRootsPerPage = 4096u;
inline constexpr uint32_t kGpuPaintRootOverlayOccupancyWordBits = 64u;
inline constexpr uint32_t kGpuPaintRootOverlayOccupancyWordsPerPage =
    kGpuPaintRootOverlayRootsPerPage /
    kGpuPaintRootOverlayOccupancyWordBits;

enum class GpuPaintRootOverlayStatus : uint8_t {
    Prepared = 0,
    NoChange,
    Exported,
    InvalidInput,
    RevisionMismatch,
    DomainMismatch,
    JournalOrderRejected,
    JournalOldStateMismatch,
    AllocationFailed
};

const char* gpu_paint_root_overlay_status_name(
    GpuPaintRootOverlayStatus status);

namespace detail {
struct GpuPaintRootOverlayAccess;
}

class GpuPaintRootOverlayPage final
{
public:
    uint32_t active_root_count() const noexcept { return m_active_root_count; }

private:
    GpuPaintRootOverlayPage();

    // SurfacePaintState is a byte-sized enum. Keeping the typed value here
    // avoids a second wire encoding while retaining an exact categorical API.
    SurfacePaintState m_states[kGpuPaintRootOverlayRootsPerPage];
    // The fixed occupancy bitmap makes canonical hash/export proportional to
    // allocated-page metadata plus actual non-default roots. It prevents a
    // sparse overlay with roots scattered across the mesh from degenerating
    // into a full facet-slot scan.
    uint64_t           m_occupancy[kGpuPaintRootOverlayOccupancyWordsPerPage];
    uint32_t          m_active_root_count = 0u;

    friend struct detail::GpuPaintRootOverlayAccess;
};

using GpuPaintRootOverlayPagePtr =
    std::shared_ptr<const GpuPaintRootOverlayPage>;

class GpuPaintRootOverlayContent final
{
public:
    uint64_t active_root_count() const noexcept { return m_active_root_count; }
    size_t allocated_page_count() const noexcept
    {
        return m_allocated_page_count;
    }
    size_t page_slot_count() const noexcept { return m_pages.size(); }

private:
    GpuPaintRootOverlayContent() = default;

    std::vector<GpuPaintRootOverlayPagePtr> m_pages;
    uint64_t m_active_root_count = 0u;
    size_t   m_allocated_page_count = 0u;

    friend struct detail::GpuPaintRootOverlayAccess;
};

using GpuPaintRootOverlayContentPtr =
    std::shared_ptr<const GpuPaintRootOverlayContent>;

// Immutable publication unit. logical_hash excludes revision by the legacy
// SurfacePaintStore contract, but includes volume_id and facet_count.
class GpuPaintRootOverlayVersion final
{
public:
    uint32_t format_version() const noexcept { return m_format_version; }
    const SurfacePaintStoreRevision& revision() const noexcept
    {
        return m_revision;
    }
    SurfacePaintVolumeId volume_id() const noexcept { return m_volume_id; }
    uint32_t facet_count() const noexcept { return m_facet_count; }
    const GpuPaintRootOverlayContentPtr& content() const noexcept
    {
        return m_content;
    }
    uint64_t logical_hash() const noexcept { return m_logical_hash; }
    uint64_t active_root_count() const noexcept
    {
        return m_content != nullptr ? m_content->active_root_count() : 0u;
    }

private:
    GpuPaintRootOverlayVersion() = default;

    uint32_t m_format_version = kGpuPaintRootOverlayVersion;
    SurfacePaintStoreRevision m_revision;
    SurfacePaintVolumeId m_volume_id = kSurfacePaintInvalidVolumeId;
    uint32_t m_facet_count = 0u;
    GpuPaintRootOverlayContentPtr m_content;
    uint64_t m_logical_hash = 0u;

    friend struct detail::GpuPaintRootOverlayAccess;
};

using GpuPaintRootOverlayVersionPtr =
    std::shared_ptr<const GpuPaintRootOverlayVersion>;

// Per-prepare counters have stable, log-friendly names. shared_page_count is
// the number of allocated page pointers retained from the source Content;
// cloned_page_count includes a newly materialized implicit-default page and a
// copied existing page. canonical_hash_scan_root_count counts only explicit
// non-default roots, never the full facet domain.
struct GpuPaintRootOverlayPrepareStatistics
{
    uint64_t active_root_count = 0u;
    size_t touched_page_count = 0u;
    size_t shared_page_count = 0u;
    size_t cloned_page_count = 0u;
    uint64_t canonical_hash_scan_root_count = 0u;
};

// A successfully prepared candidate retains both immutable endpoints. History
// can store before_content()/after_content() without copying a Store or page.
// source_version() is also the exact pointer expected by the caller's publish
// CAS. A seed candidate has no source version/content.
class GpuPaintRootOverlayCandidate final
{
public:
    bool ready() const noexcept { return m_ready; }
    bool content_changed() const noexcept { return m_content_changed; }
    bool revision_advanced() const noexcept { return m_revision_advanced; }
    uint64_t stroke_seq() const noexcept { return m_stroke_seq; }

    const GpuPaintRootOverlayVersionPtr& source_version() const noexcept
    {
        return m_source_version;
    }
    const GpuPaintRootOverlayVersionPtr& prepared_version() const noexcept
    {
        return m_prepared_version;
    }
    const GpuPaintRootOverlayContentPtr& before_content() const noexcept
    {
        return m_before_content;
    }
    const GpuPaintRootOverlayContentPtr& after_content() const noexcept
    {
        return m_after_content;
    }

    const GpuPaintRootOverlayPrepareStatistics& statistics() const noexcept
    {
        return m_statistics;
    }
    uint64_t active_root_count() const noexcept
    {
        return m_statistics.active_root_count;
    }
    size_t touched_page_count() const noexcept
    {
        return m_statistics.touched_page_count;
    }
    size_t shared_page_count() const noexcept
    {
        return m_statistics.shared_page_count;
    }
    size_t cloned_page_count() const noexcept
    {
        return m_statistics.cloned_page_count;
    }
    uint64_t canonical_hash_scan_root_count() const noexcept
    {
        return m_statistics.canonical_hash_scan_root_count;
    }

private:
    bool m_ready = false;
    bool m_content_changed = false;
    bool m_revision_advanced = false;
    uint64_t m_stroke_seq = 0u;
    GpuPaintRootOverlayVersionPtr m_source_version;
    GpuPaintRootOverlayVersionPtr m_prepared_version;
    GpuPaintRootOverlayContentPtr m_before_content;
    GpuPaintRootOverlayContentPtr m_after_content;
    GpuPaintRootOverlayPrepareStatistics m_statistics;

    friend struct detail::GpuPaintRootOverlayAccess;
};

// Builds a new domain seed. keys must be strictly ordered, unique valid L0
// roots and pair with valid business states. Both an implicit sparse seed and
// a complete facet_count-sized L0 partition are accepted; Unpainted entries
// are omitted from the resulting Content. Failure leaves out_candidate intact.
GpuPaintRootOverlayStatus gpu_paint_prepare_root_overlay_seed(
    const SurfacePaintStoreRevision& revision,
    SurfacePaintVolumeId volume_id,
    uint32_t facet_count,
    const std::vector<SurfacePaintCellKey>& keys,
    const std::vector<SurfacePaintState>& states,
    GpuPaintRootOverlayCandidate& out_candidate);

// Applies one canonical root-only journal to private copy-on-write pages.
// expected_revision must exactly match source_version->revision(). Every delta
// must be a strictly ordered L0 Label for stroke_seq/domain_revision and its
// old_state must match the source Content. A logical edit advances revision;
// force_revision_advance also advances an otherwise unchanged journal.
// Failure leaves out_candidate intact.
GpuPaintRootOverlayStatus gpu_paint_prepare_root_overlay_journal_candidate(
    const GpuPaintRootOverlayVersionPtr& source_version,
    const SurfacePaintStoreRevision& expected_revision,
    uint64_t stroke_seq,
    const std::vector<SurfacePaintJournalDelta>& journal,
    bool force_revision_advance,
    GpuPaintRootOverlayCandidate& out_candidate);

// Creates a Version over an existing immutable Content. This is the general
// seed/rebuild/history primitive; it validates the facet-page domain and
// computes the exact legacy logical hash before publishing the output pointer.
// Failure leaves out_version intact.
GpuPaintRootOverlayStatus gpu_paint_make_root_overlay_version(
    const SurfacePaintStoreRevision& revision,
    SurfacePaintVolumeId volume_id,
    uint32_t facet_count,
    const GpuPaintRootOverlayContentPtr& content,
    GpuPaintRootOverlayVersionPtr& out_version);

// Undo/Redo helper: reuses target_content under source_version's mesh domain
// while requiring new_revision.commit_revision == old + 1. Revisions never
// move backwards even when the selected immutable Content is older.
GpuPaintRootOverlayStatus gpu_paint_rebind_root_overlay_revision(
    const GpuPaintRootOverlayVersionPtr& source_version,
    const GpuPaintRootOverlayContentPtr& target_content,
    const SurfacePaintStoreRevision& new_revision,
    GpuPaintRootOverlayVersionPtr& out_version);

// O(1) Undo/Redo publication helper. trusted_logical_hash must be the hash
// captured together with target_content from a candidate/version produced by
// this module. Unlike the general rebind overload this function never scans
// active roots. It still validates the source domain, target page shape, and
// requires new_revision.commit_revision == source + 1. Passing a hash from a
// different Content violates the trust contract; the same-Content case is
// checked directly and rejected when the hashes differ.
GpuPaintRootOverlayStatus gpu_paint_rebind_root_overlay_revision_with_hash(
    const GpuPaintRootOverlayVersionPtr& source_version,
    const GpuPaintRootOverlayContentPtr& target_content,
    uint64_t trusted_logical_hash,
    const SurfacePaintStoreRevision& new_revision,
    GpuPaintRootOverlayVersionPtr& out_version);

// Exact immutable-Content equality. Pointer identity is the fast path;
// otherwise page layout, aggregate counters, page occupancy, and every root
// state are compared. Two null pointers compare equal.
bool gpu_paint_root_overlay_content_equal(
    const GpuPaintRootOverlayContentPtr& lhs,
    const GpuPaintRootOverlayContentPtr& rhs) noexcept;

// Domain identity intentionally excludes commit_revision. A differing commit
// in the same domain is a stale-request conflict, not a reason to discard and
// rebuild the overlay. requires_rebuild is the exact negation of same_domain.
bool gpu_paint_root_overlay_same_domain(
    const GpuPaintRootOverlayVersionPtr& version,
    const SurfacePaintStoreRevision& revision,
    SurfacePaintVolumeId volume_id,
    uint32_t facet_count) noexcept;

bool gpu_paint_root_overlay_requires_rebuild(
    const GpuPaintRootOverlayVersionPtr& version,
    const SurfacePaintStoreRevision& revision,
    SurfacePaintVolumeId volume_id,
    uint32_t facet_count) noexcept;

// Resolves one source facet. Failure (invalid Version/facet) leaves out_state
// unchanged. An absent page/root is exactly SurfacePaintState::Unpainted.
bool gpu_paint_root_overlay_state(
    const GpuPaintRootOverlayVersionPtr& version,
    uint32_t facet_id,
    SurfacePaintState& out_state) noexcept;

// Exports the exact canonical one-volume SurfacePaintStoreSnapshot used by the
// legacy projection Store. Its logical_hash is bit-identical to
// surface_paint_store_logical_hash(output). Failure leaves out_snapshot intact.
GpuPaintRootOverlayStatus gpu_paint_root_overlay_export_snapshot(
    const GpuPaintRootOverlayVersionPtr& version,
    SurfacePaintStoreSnapshot& out_snapshot);

} // namespace Slic3r::GUI

#endif // slic3r_GUI_GpuPaintRootOverlay_hpp_
