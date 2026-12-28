#include "RootOverlay.hpp"

#include <algorithm>
#include <iterator>
#include <limits>
#include <new>
#include <utility>

namespace Slic3r::GUI {

namespace {

static_assert(static_cast<uint8_t>(SurfacePaintState::Unpainted) == 0u,
              "default-initialized root pages must be Unpainted");
static_assert(kGpuPaintRootOverlayRootsPerPage %
                      kGpuPaintRootOverlayOccupancyWordBits ==
                  0u,
              "root page occupancy must cover complete words");

constexpr uint64_t kFnvOffsetBasis = 14695981039346656037ULL;
constexpr uint64_t kFnvPrime = 1099511628211ULL;

void fnv1a_append_byte(uint64_t& hash, uint8_t value) noexcept
{
    hash ^= value;
    hash *= kFnvPrime;
}

template<typename Integer>
void fnv1a_append_little_endian(uint64_t& hash, Integer value) noexcept
{
    for (size_t byte_idx = 0u; byte_idx < sizeof(Integer); ++byte_idx) {
        fnv1a_append_byte(
            hash,
            static_cast<uint8_t>(
                (value >> (8u * byte_idx)) & static_cast<Integer>(0xffu)));
    }
}

size_t required_page_count(uint32_t facet_count) noexcept
{
    return facet_count == 0u ? 0u :
        size_t((facet_count - 1u) / kGpuPaintRootOverlayRootsPerPage) + 1u;
}

bool root_key_is_in_domain(const SurfacePaintCellKey& key,
                           uint32_t facet_count) noexcept
{
    return surface_paint_cell_key_is_valid(key) && key.level == 0u &&
           key.child_path == 0u && key.facet_id < facet_count;
}

uint32_t least_set_bit_index(uint64_t bits) noexcept
{
    uint32_t index = 0u;
    while ((bits & uint64_t(1u)) == 0u) {
        bits >>= 1u;
        ++index;
    }
    return index;
}

} // namespace

namespace detail {

struct GpuPaintRootOverlayAccess
{
    using Page = GpuPaintRootOverlayPage;
    using Content = GpuPaintRootOverlayContent;
    using Version = GpuPaintRootOverlayVersion;
    using Candidate = GpuPaintRootOverlayCandidate;

    static const std::vector<GpuPaintRootOverlayPagePtr>& pages(
        const Content& content) noexcept
    {
        return content.m_pages;
    }

    static SurfacePaintState page_state(const Page& page,
                                        uint32_t page_offset) noexcept
    {
        return page.m_states[page_offset];
    }

    static uint64_t page_occupancy_word(
        const Page& page, uint32_t word_index) noexcept
    {
        return page.m_occupancy[word_index];
    }

    static SurfacePaintState content_state(const Content& content,
                                           uint32_t facet_id) noexcept
    {
        const size_t page_index =
            facet_id / kGpuPaintRootOverlayRootsPerPage;
        if (page_index >= content.m_pages.size() ||
            content.m_pages[page_index] == nullptr)
            return SurfacePaintState::Unpainted;
        return page_state(*content.m_pages[page_index],
                          facet_id % kGpuPaintRootOverlayRootsPerPage);
    }

    static bool content_fits_facet_count(const Content& content,
                                         uint32_t facet_count) noexcept
    {
        if (facet_count == 0u ||
            content.m_pages.size() != required_page_count(facet_count))
            return false;

        if (content.m_pages.empty() || content.m_pages.back() == nullptr)
            return true;
        const uint32_t valid_in_last_page =
            ((facet_count - 1u) % kGpuPaintRootOverlayRootsPerPage) + 1u;
        for (uint32_t offset = valid_in_last_page;
             offset < kGpuPaintRootOverlayRootsPerPage; ++offset) {
            if (page_state(*content.m_pages.back(), offset) !=
                SurfacePaintState::Unpainted)
                return false;
        }
        return true;
    }

    static std::shared_ptr<Page> make_default_page()
    {
        return std::shared_ptr<Page>(new Page());
    }

    static std::shared_ptr<Page> clone_page(const Page& source)
    {
        return std::shared_ptr<Page>(new Page(source));
    }

    static void set_page_state(Page& page,
                               uint32_t page_offset,
                               SurfacePaintState state) noexcept
    {
        const SurfacePaintState old = page.m_states[page_offset];
        if (old == state)
            return;
        if (old == SurfacePaintState::Unpainted)
            ++page.m_active_root_count;
        if (state == SurfacePaintState::Unpainted)
            --page.m_active_root_count;
        const uint32_t word_index =
            page_offset / kGpuPaintRootOverlayOccupancyWordBits;
        const uint32_t bit_index =
            page_offset % kGpuPaintRootOverlayOccupancyWordBits;
        const uint64_t mask = uint64_t(1u) << bit_index;
        if (state == SurfacePaintState::Unpainted)
            page.m_occupancy[word_index] &= ~mask;
        else
            page.m_occupancy[word_index] |= mask;
        page.m_states[page_offset] = state;
    }

    static GpuPaintRootOverlayContentPtr make_content(
        std::vector<GpuPaintRootOverlayPagePtr>&& pages,
        uint64_t active_root_count,
        size_t allocated_page_count)
    {
        std::shared_ptr<Content> content(new Content());
        content->m_pages = std::move(pages);
        content->m_active_root_count = active_root_count;
        content->m_allocated_page_count = allocated_page_count;
        return content;
    }

    static GpuPaintRootOverlayVersionPtr make_version(
        const SurfacePaintStoreRevision& revision,
        SurfacePaintVolumeId volume_id,
        uint32_t facet_count,
        const GpuPaintRootOverlayContentPtr& content,
        uint64_t logical_hash)
    {
        std::shared_ptr<Version> version(new Version());
        version->m_revision = revision;
        version->m_volume_id = volume_id;
        version->m_facet_count = facet_count;
        version->m_content = content;
        version->m_logical_hash = logical_hash;
        return version;
    }

    static void set_candidate(
        Candidate& candidate,
        bool content_changed,
        bool revision_advanced,
        uint64_t stroke_seq,
        GpuPaintRootOverlayVersionPtr source_version,
        GpuPaintRootOverlayVersionPtr prepared_version,
        GpuPaintRootOverlayContentPtr before_content,
        GpuPaintRootOverlayContentPtr after_content,
        const GpuPaintRootOverlayPrepareStatistics& statistics) noexcept
    {
        candidate.m_ready = true;
        candidate.m_content_changed = content_changed;
        candidate.m_revision_advanced = revision_advanced;
        candidate.m_stroke_seq = stroke_seq;
        candidate.m_source_version = std::move(source_version);
        candidate.m_prepared_version = std::move(prepared_version);
        candidate.m_before_content = std::move(before_content);
        candidate.m_after_content = std::move(after_content);
        candidate.m_statistics = statistics;
    }
};

} // namespace detail

namespace {

using Access = detail::GpuPaintRootOverlayAccess;

bool version_is_valid(const GpuPaintRootOverlayVersionPtr& version) noexcept
{
    return version != nullptr &&
           version->format_version() == kGpuPaintRootOverlayVersion &&
           version->volume_id() != kSurfacePaintInvalidVolumeId &&
           version->facet_count() != 0u && version->content() != nullptr &&
           Access::content_fits_facet_count(*version->content(),
                                            version->facet_count());
}

uint64_t streaming_logical_hash(
    SurfacePaintVolumeId volume_id,
    uint32_t facet_count,
    const GpuPaintRootOverlayContent& content,
    uint64_t& out_scanned_roots) noexcept
{
    uint64_t hash = kFnvOffsetBasis;
    fnv1a_append_little_endian(hash, kSurfacePaintStoreHashVersion);
    fnv1a_append_little_endian(hash, kSurfacePaintStoreSnapshotVersion);
    fnv1a_append_little_endian(hash, uint64_t(1u));
    fnv1a_append_little_endian(hash, volume_id);
    fnv1a_append_little_endian(hash, facet_count);
    fnv1a_append_little_endian(hash, kSurfacePaintHierarchySnapshotVersion);
    fnv1a_append_byte(hash,
                      static_cast<uint8_t>(SurfacePaintState::Unpainted));
    fnv1a_append_little_endian(hash, content.active_root_count());

    out_scanned_roots = 0u;
    const auto& pages = Access::pages(content);
    for (size_t page_index = 0u; page_index < pages.size(); ++page_index) {
        if (pages[page_index] == nullptr)
            continue;
        const uint64_t page_first =
            uint64_t(page_index) * kGpuPaintRootOverlayRootsPerPage;
        const uint32_t page_limit = static_cast<uint32_t>(std::min<uint64_t>(
            kGpuPaintRootOverlayRootsPerPage,
            uint64_t(facet_count) - page_first));
        for (uint32_t word_index = 0u;
             word_index < kGpuPaintRootOverlayOccupancyWordsPerPage;
             ++word_index) {
            uint64_t occupied = Access::page_occupancy_word(
                *pages[page_index], word_index);
            while (occupied != 0u) {
                const uint32_t bit_index =
                    least_set_bit_index(occupied);
                occupied &= occupied - 1u;
                const uint32_t offset =
                    word_index * kGpuPaintRootOverlayOccupancyWordBits +
                    bit_index;
                if (offset >= page_limit)
                    continue;
                const SurfacePaintState state =
                    Access::page_state(*pages[page_index], offset);
                const uint32_t facet_id =
                    static_cast<uint32_t>(page_first + offset);
                fnv1a_append_little_endian(hash, facet_id);
                fnv1a_append_little_endian(hash, uint16_t(0u));
                fnv1a_append_little_endian(hash, uint64_t(0u));
                fnv1a_append_byte(
                    hash, static_cast<uint8_t>(
                        SurfacePaintHierarchyNodeKind::Uniform));
                fnv1a_append_byte(hash, static_cast<uint8_t>(state));
                ++out_scanned_roots;
            }
        }
    }
    return hash;
}

GpuPaintRootOverlayStatus make_version_impl(
    const SurfacePaintStoreRevision& revision,
    SurfacePaintVolumeId volume_id,
    uint32_t facet_count,
    const GpuPaintRootOverlayContentPtr& content,
    GpuPaintRootOverlayVersionPtr& out_version,
    uint64_t* out_scanned_roots)
{
    if (volume_id == kSurfacePaintInvalidVolumeId || content == nullptr ||
        !Access::content_fits_facet_count(*content, facet_count))
        return GpuPaintRootOverlayStatus::InvalidInput;

    try {
        uint64_t scanned_roots = 0u;
        const uint64_t logical_hash = streaming_logical_hash(
            volume_id, facet_count, *content, scanned_roots);
        GpuPaintRootOverlayVersionPtr prepared = Access::make_version(
            revision, volume_id, facet_count, content, logical_hash);
        out_version = std::move(prepared);
        if (out_scanned_roots != nullptr)
            *out_scanned_roots = scanned_roots;
        return GpuPaintRootOverlayStatus::Prepared;
    } catch (const std::bad_alloc&) {
        return GpuPaintRootOverlayStatus::AllocationFailed;
    }
}

} // namespace

GpuPaintRootOverlayPage::GpuPaintRootOverlayPage()
{
    std::fill(std::begin(m_states), std::end(m_states),
              SurfacePaintState::Unpainted);
    std::fill(std::begin(m_occupancy), std::end(m_occupancy), uint64_t(0u));
}

const char* gpu_paint_root_overlay_status_name(
    GpuPaintRootOverlayStatus status)
{
    switch (status) {
    case GpuPaintRootOverlayStatus::Prepared: return "prepared";
    case GpuPaintRootOverlayStatus::NoChange: return "no_change";
    case GpuPaintRootOverlayStatus::Exported: return "exported";
    case GpuPaintRootOverlayStatus::InvalidInput: return "invalid_input";
    case GpuPaintRootOverlayStatus::RevisionMismatch:
        return "revision_mismatch";
    case GpuPaintRootOverlayStatus::DomainMismatch: return "domain_mismatch";
    case GpuPaintRootOverlayStatus::JournalOrderRejected:
        return "journal_order_rejected";
    case GpuPaintRootOverlayStatus::JournalOldStateMismatch:
        return "journal_old_state_mismatch";
    case GpuPaintRootOverlayStatus::AllocationFailed:
        return "allocation_failed";
    }
    return "unknown";
}

GpuPaintRootOverlayStatus gpu_paint_prepare_root_overlay_seed(
    const SurfacePaintStoreRevision& revision,
    SurfacePaintVolumeId volume_id,
    uint32_t facet_count,
    const std::vector<SurfacePaintCellKey>& keys,
    const std::vector<SurfacePaintState>& states,
    GpuPaintRootOverlayCandidate& out_candidate)
{
    if (volume_id == kSurfacePaintInvalidVolumeId || facet_count == 0u ||
        keys.size() != states.size())
        return GpuPaintRootOverlayStatus::InvalidInput;

    SurfacePaintCellKey previous_key;
    bool has_previous = false;
    for (size_t index = 0u; index < keys.size(); ++index) {
        if (!root_key_is_in_domain(keys[index], facet_count) ||
            !surface_paint_state_is_valid(states[index]) ||
            (has_previous && !(previous_key < keys[index])))
            return GpuPaintRootOverlayStatus::InvalidInput;
        previous_key = keys[index];
        has_previous = true;
    }

    try {
        std::vector<GpuPaintRootOverlayPagePtr> pages(
            required_page_count(facet_count));
        uint64_t active_root_count = 0u;
        size_t touched_page_count = 0u;
        size_t allocated_page_count = 0u;
        size_t index = 0u;
        while (index < keys.size()) {
            const size_t page_index =
                keys[index].facet_id / kGpuPaintRootOverlayRootsPerPage;
            ++touched_page_count;
            const size_t group_begin = index;
            bool needs_page = false;
            while (index < keys.size() &&
                   keys[index].facet_id / kGpuPaintRootOverlayRootsPerPage ==
                       page_index) {
                needs_page = needs_page ||
                    states[index] != SurfacePaintState::Unpainted;
                ++index;
            }
            if (!needs_page)
                continue;

            std::shared_ptr<GpuPaintRootOverlayPage> page =
                Access::make_default_page();
            for (size_t item = group_begin; item < index; ++item) {
                if (states[item] == SurfacePaintState::Unpainted)
                    continue;
                Access::set_page_state(
                    *page,
                    keys[item].facet_id % kGpuPaintRootOverlayRootsPerPage,
                    states[item]);
                ++active_root_count;
            }
            pages[page_index] = std::move(page);
            ++allocated_page_count;
        }

        GpuPaintRootOverlayContentPtr content = Access::make_content(
            std::move(pages), active_root_count, allocated_page_count);
        uint64_t scanned_roots = 0u;
        GpuPaintRootOverlayVersionPtr version;
        const GpuPaintRootOverlayStatus version_status = make_version_impl(
            revision, volume_id, facet_count, content, version,
            &scanned_roots);
        if (version_status != GpuPaintRootOverlayStatus::Prepared)
            return version_status;

        GpuPaintRootOverlayPrepareStatistics statistics;
        statistics.active_root_count = active_root_count;
        statistics.touched_page_count = touched_page_count;
        statistics.cloned_page_count = allocated_page_count;
        statistics.canonical_hash_scan_root_count = scanned_roots;

        GpuPaintRootOverlayCandidate prepared;
        Access::set_candidate(
            prepared, active_root_count != 0u, false, 0u, nullptr, version,
            nullptr, content, statistics);
        out_candidate = std::move(prepared);
        return GpuPaintRootOverlayStatus::Prepared;
    } catch (const std::bad_alloc&) {
        return GpuPaintRootOverlayStatus::AllocationFailed;
    }
}

GpuPaintRootOverlayStatus gpu_paint_prepare_root_overlay_journal_candidate(
    const GpuPaintRootOverlayVersionPtr& source_version,
    const SurfacePaintStoreRevision& expected_revision,
    uint64_t stroke_seq,
    const std::vector<SurfacePaintJournalDelta>& journal,
    bool force_revision_advance,
    GpuPaintRootOverlayCandidate& out_candidate)
{
    if (!version_is_valid(source_version) || stroke_seq == 0u)
        return GpuPaintRootOverlayStatus::InvalidInput;
    if (source_version->revision() != expected_revision)
        return GpuPaintRootOverlayStatus::RevisionMismatch;

    SurfacePaintCellKey previous_key;
    bool has_previous = false;
    bool content_changed = false;
    size_t touched_page_count = 0u;
    size_t previous_page_index = std::numeric_limits<size_t>::max();
    for (const SurfacePaintJournalDelta& delta : journal) {
        if (delta.kind != SurfacePaintJournalDeltaKind::Label ||
            !root_key_is_in_domain(delta.key, source_version->facet_count()) ||
            !surface_paint_state_is_valid(delta.old_state) ||
            !surface_paint_state_is_valid(delta.new_state) ||
            delta.stroke_seq != stroke_seq ||
            delta.domain_revision != expected_revision.domain_revision ||
            delta.old_header != delta.new_header ||
            delta.old_child_version != delta.new_child_version)
            return GpuPaintRootOverlayStatus::InvalidInput;
        if (has_previous && !(previous_key < delta.key))
            return GpuPaintRootOverlayStatus::JournalOrderRejected;
        if (Access::content_state(*source_version->content(),
                                  delta.key.facet_id) != delta.old_state)
            return GpuPaintRootOverlayStatus::JournalOldStateMismatch;

        const size_t page_index =
            delta.key.facet_id / kGpuPaintRootOverlayRootsPerPage;
        if (page_index != previous_page_index) {
            ++touched_page_count;
            previous_page_index = page_index;
        }
        content_changed = content_changed || delta.old_state != delta.new_state;
        previous_key = delta.key;
        has_previous = true;
    }

    const bool revision_advanced = content_changed || force_revision_advance;
    if (revision_advanced &&
        expected_revision.commit_revision ==
            std::numeric_limits<uint64_t>::max())
        return GpuPaintRootOverlayStatus::InvalidInput;

    try {
        GpuPaintRootOverlayPrepareStatistics statistics;
        statistics.active_root_count = source_version->active_root_count();
        statistics.touched_page_count = touched_page_count;

        if (!content_changed) {
            statistics.shared_page_count =
                source_version->content()->allocated_page_count();
            GpuPaintRootOverlayVersionPtr prepared_version = source_version;
            if (revision_advanced) {
                SurfacePaintStoreRevision next_revision = expected_revision;
                ++next_revision.commit_revision;
                prepared_version = Access::make_version(
                    next_revision, source_version->volume_id(),
                    source_version->facet_count(), source_version->content(),
                    source_version->logical_hash());
            }

            GpuPaintRootOverlayCandidate prepared;
            Access::set_candidate(
                prepared, false, revision_advanced, stroke_seq,
                source_version, prepared_version, source_version->content(),
                source_version->content(), statistics);
            out_candidate = std::move(prepared);
            return revision_advanced ? GpuPaintRootOverlayStatus::Prepared :
                                       GpuPaintRootOverlayStatus::NoChange;
        }

        std::vector<GpuPaintRootOverlayPagePtr> pages =
            Access::pages(*source_version->content());
        uint64_t active_root_count = source_version->active_root_count();
        size_t cloned_page_count = 0u;
        size_t index = 0u;
        while (index < journal.size()) {
            const size_t page_index =
                journal[index].key.facet_id /
                kGpuPaintRootOverlayRootsPerPage;
            const size_t group_begin = index;
            bool page_changed = false;
            while (index < journal.size() &&
                   journal[index].key.facet_id /
                           kGpuPaintRootOverlayRootsPerPage == page_index) {
                page_changed = page_changed ||
                    journal[index].old_state != journal[index].new_state;
                ++index;
            }
            if (!page_changed)
                continue;

            std::shared_ptr<GpuPaintRootOverlayPage> page =
                pages[page_index] != nullptr ?
                    Access::clone_page(*pages[page_index]) :
                    Access::make_default_page();
            for (size_t item = group_begin; item < index; ++item) {
                const SurfacePaintJournalDelta& delta = journal[item];
                if (delta.old_state == delta.new_state)
                    continue;
                if (delta.old_state == SurfacePaintState::Unpainted)
                    ++active_root_count;
                if (delta.new_state == SurfacePaintState::Unpainted)
                    --active_root_count;
                Access::set_page_state(
                    *page,
                    delta.key.facet_id % kGpuPaintRootOverlayRootsPerPage,
                    delta.new_state);
            }
            pages[page_index] = page->active_root_count() == 0u ?
                GpuPaintRootOverlayPagePtr {} :
                GpuPaintRootOverlayPagePtr(std::move(page));
            ++cloned_page_count;
        }

        size_t allocated_page_count = 0u;
        size_t shared_page_count = 0u;
        const auto& source_pages = Access::pages(*source_version->content());
        for (size_t page_index = 0u; page_index < pages.size(); ++page_index) {
            if (pages[page_index] != nullptr)
                ++allocated_page_count;
            if (pages[page_index] != nullptr &&
                pages[page_index] == source_pages[page_index])
                ++shared_page_count;
        }

        GpuPaintRootOverlayContentPtr content = Access::make_content(
            std::move(pages), active_root_count, allocated_page_count);
        SurfacePaintStoreRevision next_revision = expected_revision;
        ++next_revision.commit_revision;
        uint64_t scanned_roots = 0u;
        GpuPaintRootOverlayVersionPtr prepared_version;
        const GpuPaintRootOverlayStatus version_status = make_version_impl(
            next_revision, source_version->volume_id(),
            source_version->facet_count(), content, prepared_version,
            &scanned_roots);
        if (version_status != GpuPaintRootOverlayStatus::Prepared)
            return version_status;

        statistics.active_root_count = active_root_count;
        statistics.shared_page_count = shared_page_count;
        statistics.cloned_page_count = cloned_page_count;
        statistics.canonical_hash_scan_root_count = scanned_roots;

        GpuPaintRootOverlayCandidate prepared;
        Access::set_candidate(
            prepared, true, true, stroke_seq, source_version,
            prepared_version, source_version->content(), content, statistics);
        out_candidate = std::move(prepared);
        return GpuPaintRootOverlayStatus::Prepared;
    } catch (const std::bad_alloc&) {
        return GpuPaintRootOverlayStatus::AllocationFailed;
    }
}

GpuPaintRootOverlayStatus gpu_paint_make_root_overlay_version(
    const SurfacePaintStoreRevision& revision,
    SurfacePaintVolumeId volume_id,
    uint32_t facet_count,
    const GpuPaintRootOverlayContentPtr& content,
    GpuPaintRootOverlayVersionPtr& out_version)
{
    return make_version_impl(revision, volume_id, facet_count, content,
                             out_version, nullptr);
}

GpuPaintRootOverlayStatus gpu_paint_rebind_root_overlay_revision(
    const GpuPaintRootOverlayVersionPtr& source_version,
    const GpuPaintRootOverlayContentPtr& target_content,
    const SurfacePaintStoreRevision& new_revision,
    GpuPaintRootOverlayVersionPtr& out_version)
{
    if (!version_is_valid(source_version) || target_content == nullptr ||
        !Access::content_fits_facet_count(*target_content,
                                          source_version->facet_count()))
        return GpuPaintRootOverlayStatus::InvalidInput;
    const SurfacePaintStoreRevision& old_revision = source_version->revision();
    if (old_revision.commit_revision == std::numeric_limits<uint64_t>::max() ||
        new_revision.mesh_revision != old_revision.mesh_revision ||
        new_revision.domain_revision != old_revision.domain_revision ||
        new_revision.commit_revision != old_revision.commit_revision + 1u)
        return GpuPaintRootOverlayStatus::RevisionMismatch;

    if (target_content == source_version->content()) {
        try {
            GpuPaintRootOverlayVersionPtr prepared = Access::make_version(
                new_revision, source_version->volume_id(),
                source_version->facet_count(), target_content,
                source_version->logical_hash());
            out_version = std::move(prepared);
            return GpuPaintRootOverlayStatus::Prepared;
        } catch (const std::bad_alloc&) {
            return GpuPaintRootOverlayStatus::AllocationFailed;
        }
    }

    return make_version_impl(new_revision, source_version->volume_id(),
                             source_version->facet_count(), target_content,
                             out_version, nullptr);
}

GpuPaintRootOverlayStatus gpu_paint_rebind_root_overlay_revision_with_hash(
    const GpuPaintRootOverlayVersionPtr& source_version,
    const GpuPaintRootOverlayContentPtr& target_content,
    uint64_t trusted_logical_hash,
    const SurfacePaintStoreRevision& new_revision,
    GpuPaintRootOverlayVersionPtr& out_version)
{
    if (!version_is_valid(source_version) || target_content == nullptr ||
        !Access::content_fits_facet_count(*target_content,
                                          source_version->facet_count()))
        return GpuPaintRootOverlayStatus::InvalidInput;

    const SurfacePaintStoreRevision& old_revision = source_version->revision();
    if (new_revision.mesh_revision != old_revision.mesh_revision ||
        new_revision.domain_revision != old_revision.domain_revision)
        return GpuPaintRootOverlayStatus::DomainMismatch;
    if (old_revision.commit_revision == std::numeric_limits<uint64_t>::max() ||
        new_revision.commit_revision != old_revision.commit_revision + 1u)
        return GpuPaintRootOverlayStatus::RevisionMismatch;

    // This is the one trusted-hash pairing that can be verified in O(1).
    // Different immutable Contents are intentionally not rescanned here: the
    // caller must retain the hash beside the exact history Content pointer.
    if (target_content == source_version->content() &&
        trusted_logical_hash != source_version->logical_hash())
        return GpuPaintRootOverlayStatus::InvalidInput;

    try {
        GpuPaintRootOverlayVersionPtr prepared = Access::make_version(
            new_revision, source_version->volume_id(),
            source_version->facet_count(), target_content,
            trusted_logical_hash);
        out_version = std::move(prepared);
        return GpuPaintRootOverlayStatus::Prepared;
    } catch (const std::bad_alloc&) {
        return GpuPaintRootOverlayStatus::AllocationFailed;
    }
}

bool gpu_paint_root_overlay_content_equal(
    const GpuPaintRootOverlayContentPtr& lhs,
    const GpuPaintRootOverlayContentPtr& rhs) noexcept
{
    if (lhs == rhs)
        return true;
    if (lhs == nullptr || rhs == nullptr ||
        lhs->active_root_count() != rhs->active_root_count() ||
        lhs->allocated_page_count() != rhs->allocated_page_count() ||
        lhs->page_slot_count() != rhs->page_slot_count())
        return false;

    const auto& lhs_pages = Access::pages(*lhs);
    const auto& rhs_pages = Access::pages(*rhs);
    for (size_t page_index = 0u; page_index < lhs_pages.size(); ++page_index) {
        const GpuPaintRootOverlayPagePtr& lhs_page = lhs_pages[page_index];
        const GpuPaintRootOverlayPagePtr& rhs_page = rhs_pages[page_index];
        if (lhs_page == rhs_page)
            continue;
        if (lhs_page == nullptr || rhs_page == nullptr ||
            lhs_page->active_root_count() != rhs_page->active_root_count())
            return false;
        for (uint32_t word_index = 0u;
             word_index < kGpuPaintRootOverlayOccupancyWordsPerPage;
             ++word_index) {
            uint64_t occupied = Access::page_occupancy_word(
                *lhs_page, word_index);
            if (occupied != Access::page_occupancy_word(
                                *rhs_page, word_index))
                return false;
            while (occupied != 0u) {
                const uint32_t bit_index =
                    least_set_bit_index(occupied);
                occupied &= occupied - 1u;
                const uint32_t offset =
                    word_index * kGpuPaintRootOverlayOccupancyWordBits +
                    bit_index;
                if (Access::page_state(*lhs_page, offset) !=
                    Access::page_state(*rhs_page, offset))
                    return false;
            }
        }
    }
    return true;
}

bool gpu_paint_root_overlay_same_domain(
    const GpuPaintRootOverlayVersionPtr& version,
    const SurfacePaintStoreRevision& revision,
    SurfacePaintVolumeId volume_id,
    uint32_t facet_count) noexcept
{
    return version_is_valid(version) &&
           volume_id != kSurfacePaintInvalidVolumeId && facet_count != 0u &&
           version->revision().mesh_revision == revision.mesh_revision &&
           version->revision().domain_revision == revision.domain_revision &&
           version->volume_id() == volume_id &&
           version->facet_count() == facet_count;
}

bool gpu_paint_root_overlay_requires_rebuild(
    const GpuPaintRootOverlayVersionPtr& version,
    const SurfacePaintStoreRevision& revision,
    SurfacePaintVolumeId volume_id,
    uint32_t facet_count) noexcept
{
    return !gpu_paint_root_overlay_same_domain(
        version, revision, volume_id, facet_count);
}

bool gpu_paint_root_overlay_state(
    const GpuPaintRootOverlayVersionPtr& version,
    uint32_t facet_id,
    SurfacePaintState& out_state) noexcept
{
    if (!version_is_valid(version) || facet_id >= version->facet_count())
        return false;
    out_state = Access::content_state(*version->content(), facet_id);
    return true;
}

GpuPaintRootOverlayStatus gpu_paint_root_overlay_export_snapshot(
    const GpuPaintRootOverlayVersionPtr& version,
    SurfacePaintStoreSnapshot& out_snapshot)
{
    if (!version_is_valid(version))
        return GpuPaintRootOverlayStatus::InvalidInput;

    try {
        SurfacePaintStoreSnapshot snapshot;
        snapshot.revision = version->revision();
        SurfacePaintStoreVolumeSnapshot volume;
        volume.volume_id = version->volume_id();
        volume.facet_count = version->facet_count();
        volume.hierarchy.default_state = SurfacePaintState::Unpainted;
        volume.hierarchy.nodes.reserve(static_cast<size_t>(
            version->active_root_count()));

        const auto& pages = Access::pages(*version->content());
        for (size_t page_index = 0u; page_index < pages.size(); ++page_index) {
            if (pages[page_index] == nullptr)
                continue;
            const uint64_t page_first =
                uint64_t(page_index) * kGpuPaintRootOverlayRootsPerPage;
            const uint32_t page_limit =
                static_cast<uint32_t>(std::min<uint64_t>(
                    kGpuPaintRootOverlayRootsPerPage,
                    uint64_t(version->facet_count()) - page_first));
            for (uint32_t word_index = 0u;
                 word_index < kGpuPaintRootOverlayOccupancyWordsPerPage;
                 ++word_index) {
                uint64_t occupied = Access::page_occupancy_word(
                    *pages[page_index], word_index);
                while (occupied != 0u) {
                    const uint32_t bit_index =
                        least_set_bit_index(occupied);
                    occupied &= occupied - 1u;
                    const uint32_t offset =
                        word_index *
                            kGpuPaintRootOverlayOccupancyWordBits +
                        bit_index;
                    if (offset >= page_limit)
                        continue;
                    SurfacePaintHierarchyNodeSnapshot node;
                    node.key = surface_paint_root_cell_key(
                        static_cast<uint32_t>(page_first + offset));
                    node.kind = SurfacePaintHierarchyNodeKind::Uniform;
                    node.state = Access::page_state(
                        *pages[page_index], offset);
                    volume.hierarchy.nodes.emplace_back(std::move(node));
                }
            }
        }
        snapshot.volumes.emplace_back(std::move(volume));
        snapshot.logical_hash = version->logical_hash();

        // The streaming encoder intentionally mirrors the old Store hash.
        // Keep this boundary assertion as a hard validation before exposing a
        // canonical compatibility value to a caller.
        if (surface_paint_store_logical_hash(snapshot) !=
            snapshot.logical_hash)
            return GpuPaintRootOverlayStatus::InvalidInput;

        out_snapshot = std::move(snapshot);
        return GpuPaintRootOverlayStatus::Exported;
    } catch (const std::bad_alloc&) {
        return GpuPaintRootOverlayStatus::AllocationFailed;
    }
}

} // namespace Slic3r::GUI
