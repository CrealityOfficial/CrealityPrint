#include "PersistentHierarchyImage.hpp"
#include "../Archive/CanonicalPageTraversal.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <utility>

namespace Slic3r::GUI {
namespace {

constexpr uint64_t kFnvOffsetBasis = 14695981039346656037ULL;
constexpr uint64_t kFnvPrime = 1099511628211ULL;
constexpr uint32_t kKnownNodeTagMask =
    kGpuPaintSparseResidencyMask | kGpuPaintSparseSubdivisionMask | kGpuPaintSparseNodeFlagDirty |
    kGpuPaintSparseNodeFlagOverride;

template <class T>
void append_little_endian(uint64_t& hash, T value)
{
    using Unsigned = std::make_unsigned_t<T>;
    const Unsigned encoded = static_cast<Unsigned>(value);
    for (size_t byte = 0u; byte < sizeof(T); ++byte) {
        hash ^= static_cast<uint8_t>((encoded >> (byte * 8u)) & 0xffu);
        hash *= kFnvPrime;
    }
}

bool is_exact_invalid_handle(const GpuPaintSparseChildHandle& handle)
{
    return handle.slot == kGpuPaintSparseInvalidSlot &&
           handle.generation == kGpuPaintSparseInvalidGeneration;
}

uint32_t generation_for(uint64_t allocator_epoch, uint32_t slot)
{
    uint64_t mixed = allocator_epoch + 0x9e3779b97f4a7c15ULL;
    mixed ^= static_cast<uint64_t>(slot) + 0x9e3779b97f4a7c15ULL +
             (mixed << 6u) + (mixed >> 2u);
    uint32_t generation = static_cast<uint32_t>(mixed ^ (mixed >> 32u));
    return generation == kGpuPaintSparseInvalidGeneration ? 1u : generation;
}

GpuPaintPersistentHierarchyImageStatus fail(
    GpuPaintPersistentHierarchyImageStatus status,
    GpuPaintPersistentHierarchyImageReport& report,
    const SurfacePaintCellKey* key = nullptr,
    uint32_t root = kGpuPaintSparseInvalidSlot,
    uint32_t slot = kGpuPaintSparseInvalidSlot)
{
    report.status = status;
    report.first_root = root;
    report.first_slot = slot;
    if (key != nullptr)
        report.first_key = *key;
    return status;
}

struct DecodeContext {
    const GpuPaintPersistentHierarchyImage& image;
    GpuPaintPersistentHierarchyImageReport& report;
    SurfacePaintHierarchySnapshot snapshot;
    std::vector<uint8_t> page_visit;
    std::vector<uint8_t> free_visit;

    GpuPaintPersistentHierarchyImageStatus visit_record(
        const SurfacePaintCellKey& key,
        uint32_t state,
        uint32_t tag,
        const GpuPaintSparseChildHandle& handle,
        uint32_t root_index)
    {
        const auto split = gpu_paint_sparse_subdivision(tag);
        if ((tag & ~kKnownNodeTagMask) != 0u || !surface_paint_subdivision_is_valid(split) ||
            (gpu_paint_sparse_residency(tag) != GpuPaintSparseResidency::Ready && split != SurfacePaintSubdivision::Red))
            return fail(GpuPaintPersistentHierarchyImageStatus::InvalidNodeRecord,
                        report, &key, root_index);

        const GpuPaintSparseResidency residency = gpu_paint_sparse_residency(tag);
        if (residency == GpuPaintSparseResidency::Uniform) {
            const SurfacePaintState logical_state = static_cast<SurfacePaintState>(state);
            if (!surface_paint_hierarchy_state_is_valid(logical_state) ||
                !is_exact_invalid_handle(handle))
                return fail(GpuPaintPersistentHierarchyImageStatus::InvalidNodeRecord,
                            report, &key, root_index, handle.slot);
            if (key.level != 0u || logical_state != snapshot.default_state)
                snapshot.nodes.push_back(
                    {key, SurfacePaintHierarchyNodeKind::Uniform, logical_state});
            ++report.uniform_leaf_count;
            return GpuPaintPersistentHierarchyImageStatus::Success;
        }

        if (residency == GpuPaintSparseResidency::Allocating ||
            residency == GpuPaintSparseResidency::Empty ||
            residency == GpuPaintSparseResidency::Shadowed)
            return fail(GpuPaintPersistentHierarchyImageStatus::NonReadyResidency,
                        report, &key, root_index, handle.slot);
        if (residency != GpuPaintSparseResidency::Ready ||
            state != static_cast<uint32_t>(SurfacePaintState::Invalid) ||
            key.level >= kSurfacePaintMaxLevel)
            return fail(GpuPaintPersistentHierarchyImageStatus::InvalidNodeRecord,
                        report, &key, root_index, handle.slot);
        if (!gpu_paint_sparse_child_handle_is_valid(handle) ||
            handle.slot >= image.page_capacity)
            return fail(GpuPaintPersistentHierarchyImageStatus::InvalidHandle,
                        report, &key, root_index, handle.slot);

        const uint32_t slot_index = handle.slot;
        if (page_visit[slot_index] == 1u)
            return fail(GpuPaintPersistentHierarchyImageStatus::CyclicPage,
                        report, &key, root_index, slot_index);
        if (page_visit[slot_index] == 2u)
            return fail(GpuPaintPersistentHierarchyImageStatus::AliasedPage,
                        report, &key, root_index, slot_index);
        const GpuPaintSparsePoolSlot& slot = image.pool_slots[slot_index];
        if (slot.state != static_cast<uint32_t>(GpuPaintSparseResidency::Ready))
            return fail(GpuPaintPersistentHierarchyImageStatus::NonReadyResidency,
                        report, &key, root_index, slot_index);
        if (slot.generation != handle.generation)
            return fail(GpuPaintPersistentHierarchyImageStatus::StaleGeneration,
                        report, &key, root_index, slot_index);
        if (slot.next_free != kGpuPaintSparseInvalidSlot || slot.reserved != 0u ||
            slot.generation == kGpuPaintSparseInvalidGeneration)
            return fail(GpuPaintPersistentHierarchyImageStatus::InvalidNodeRecord,
                        report, &key, root_index, slot_index);

        page_visit[slot_index] = 1u;
        snapshot.nodes.push_back(
            {key, SurfacePaintHierarchyNodeKind::Mixed, SurfacePaintState::Invalid, split});
        ++report.mixed_page_count;
        const GpuPaintSparseChildBlock& block = image.child_blocks[slot_index];
        const auto arity = surface_paint_subdivision_child_count(split);
        for (uint8_t c = arity; c < 4u; ++c) {
            const auto& pad = block.children[c];
            if (pad.tag != 1u || pad.state != 0u || !is_exact_invalid_handle(pad.child))
                return fail(GpuPaintPersistentHierarchyImageStatus::InvalidNodeRecord, report, &key, root_index, slot_index);
        }
        for (uint8_t child_index = 0u;
             child_index < arity;
             ++child_index) {
            SurfacePaintCellKey child_key;
            if (!surface_paint_child_cell_key(
                    key, static_cast<SurfacePaintChild>(child_index), child_key))
                return fail(GpuPaintPersistentHierarchyImageStatus::InvalidNodeRecord,
                            report, &key, root_index, slot_index);
            const GpuPaintSparseNode& child = block.children[child_index];
            const GpuPaintPersistentHierarchyImageStatus child_status =
                visit_record(child_key, child.state, child.tag, child.child,
                             root_index);
            if (child_status != GpuPaintPersistentHierarchyImageStatus::Success)
                return child_status;
        }
        page_visit[slot_index] = 2u;
        return GpuPaintPersistentHierarchyImageStatus::Success;
    }
};

GpuPaintPersistentHierarchyImageStatus decode_validated_shape(
    const GpuPaintPersistentHierarchyImage& image,
    SurfacePaintHierarchySnapshot& out_snapshot,
    GpuPaintPersistentHierarchyImageReport& report)
{
    report = GpuPaintPersistentHierarchyImageReport {};
    if (image.image_version != kGpuPaintPersistentHierarchyImageVersion)
        return fail(GpuPaintPersistentHierarchyImageStatus::UnsupportedImageVersion,
                    report);
    if (image.sparse_abi_version != kGpuPaintSparseAbiVersion)
        return fail(GpuPaintPersistentHierarchyImageStatus::UnsupportedSparseAbi,
                    report);
    const bool implicit_default_roots =
        gpu_paint_persistent_hierarchy_has_implicit_default_roots(image);
    if ((image.reserved &
         ~kGpuPaintPersistentHierarchyImageImplicitDefaultRoots) != 0u)
        return fail(GpuPaintPersistentHierarchyImageStatus::InvalidArgument,
                    report);
    const SurfacePaintState default_state =
        static_cast<SurfacePaintState>(image.default_state);
    if (!surface_paint_hierarchy_state_is_valid(default_state))
        return fail(GpuPaintPersistentHierarchyImageStatus::InvalidDefaultState,
                    report);
    const bool root_shape_matches = implicit_default_roots ?
        image.roots.empty() : image.roots.size() == image.root_count;
    if (!root_shape_matches ||
        image.child_blocks.size() != image.page_capacity ||
        image.pool_slots.size() != image.page_capacity)
        return fail(GpuPaintPersistentHierarchyImageStatus::SizeMismatch, report);
    if (image.pool_header.capacity != image.page_capacity ||
        image.pool_header.pending_request_count != 0u ||
        image.pool_header.exhausted != 0u ||
        image.pool_header.allocation_failure_count != 0u ||
        image.pool_header.reserved0 != 0u ||
        image.pool_header.reserved1 != 0u)
        return fail(GpuPaintPersistentHierarchyImageStatus::InvalidPoolHeader,
                    report);

    DecodeContext context {image, report};
    context.snapshot.default_state = default_state;
    context.page_visit.resize(image.page_capacity, 0u);
    context.free_visit.resize(image.page_capacity, 0u);
    const uint32_t stored_root_count = implicit_default_roots ? 0u :
        image.root_count;
    if (implicit_default_roots)
        report.uniform_leaf_count = image.root_count;
    for (uint32_t root_index = 0u; root_index < stored_root_count; ++root_index) {
        const SurfacePaintCellKey key = surface_paint_root_cell_key(root_index);
        const GpuPaintPersistentHierarchyRoot& root = image.roots[root_index];
        const GpuPaintPersistentHierarchyImageStatus status =
            context.visit_record(key, root.state, root.tag, root.child,
                                 root_index);
        if (status != GpuPaintPersistentHierarchyImageStatus::Success)
            return status;
    }

    // Free slots are one contiguous cyclic range described by
    // (free_base, free_count); allocation_cursor must be zero in a committed
    // CPU image because the GPU working allocator is the only cursor owner.
    if (image.free_count > image.page_capacity ||
        image.allocation_cursor != 0u ||
        (image.free_count != 0u && image.free_base >= image.page_capacity))
        return fail(GpuPaintPersistentHierarchyImageStatus::InvalidPoolHeader,
                    report);
    const size_t free_count = image.free_count;
    for (uint32_t free_offset = 0u; free_offset < image.free_count;
         ++free_offset) {
        const uint32_t free_slot = static_cast<uint32_t>(
            (static_cast<uint64_t>(image.free_base) + free_offset) %
            image.page_capacity);
        if (context.free_visit[free_slot] != 0u)
            return fail(GpuPaintPersistentHierarchyImageStatus::InvalidFreeList,
                        report, nullptr, kGpuPaintSparseInvalidSlot, free_slot);
        const GpuPaintSparsePoolSlot& slot = image.pool_slots[free_slot];
        if (slot.state != static_cast<uint32_t>(GpuPaintSparseResidency::Empty) ||
            slot.reserved != 0u ||
            slot.next_free != kGpuPaintSparseInvalidSlot)
            return fail(GpuPaintPersistentHierarchyImageStatus::InvalidFreeList,
                        report, nullptr, kGpuPaintSparseInvalidSlot, free_slot);
        context.free_visit[free_slot] = 1u;
    }
    size_t ready_count = 0u;
    for (uint32_t slot_index = 0u; slot_index < image.page_capacity;
         ++slot_index) {
        const GpuPaintSparsePoolSlot& slot = image.pool_slots[slot_index];
        if (slot.state == static_cast<uint32_t>(GpuPaintSparseResidency::Ready)) {
            ++ready_count;
            if (context.page_visit[slot_index] != 2u)
                return fail(
                    GpuPaintPersistentHierarchyImageStatus::UnreachableReadyPage,
                    report, nullptr, kGpuPaintSparseInvalidSlot, slot_index);
        } else if (slot.state == static_cast<uint32_t>(GpuPaintSparseResidency::Empty)) {
            if (context.free_visit[slot_index] == 0u)
                return fail(GpuPaintPersistentHierarchyImageStatus::InvalidFreeList,
                            report, nullptr, kGpuPaintSparseInvalidSlot,
                            slot_index);
        } else {
            return fail(GpuPaintPersistentHierarchyImageStatus::NonReadyResidency,
                        report, nullptr, kGpuPaintSparseInvalidSlot, slot_index);
        }
    }
    if (ready_count != report.mixed_page_count ||
        ready_count + free_count != image.page_capacity ||
        image.pool_header.allocation_count != ready_count)
        return fail(GpuPaintPersistentHierarchyImageStatus::InvalidPoolHeader,
                    report);

    context.snapshot.nodes.sort(
              [](const SurfacePaintHierarchyNodeSnapshot& lhs,
                 const SurfacePaintHierarchyNodeSnapshot& rhs) {
                  return lhs.key < rhs.key;
              });
    if (!surface_paint_hierarchy_snapshot_is_valid(context.snapshot))
        return fail(GpuPaintPersistentHierarchyImageStatus::NonCanonicalTopology,
                    report);
    report.calculated_logical_hash =
        surface_paint_hierarchy_snapshot_logical_hash(context.snapshot);
    if (report.calculated_logical_hash != image.logical_hash)
        return fail(GpuPaintPersistentHierarchyImageStatus::LogicalHashMismatch,
                    report);
    report.calculated_wire_hash =
        gpu_paint_persistent_hierarchy_image_wire_hash(image);
    if (report.calculated_wire_hash != image.wire_hash)
        return fail(GpuPaintPersistentHierarchyImageStatus::WireHashMismatch,
                    report);

    report.status = GpuPaintPersistentHierarchyImageStatus::Success;
    out_snapshot = std::move(context.snapshot);
    return report.status;
}

} // namespace

uint64_t gpu_paint_persistent_hierarchy_image_wire_hash(
    const GpuPaintPersistentHierarchyImage& image)
{
    uint64_t hash = kFnvOffsetBasis;
    append_little_endian(hash, kGpuPaintPersistentHierarchyImageHashVersion);
    append_little_endian(hash, image.image_version);
    append_little_endian(hash, image.sparse_abi_version);
    append_little_endian(hash, image.default_state);
    append_little_endian(hash, image.root_count);
    append_little_endian(hash, image.page_capacity);
    append_little_endian(hash, image.reserved);
    append_little_endian(hash, image.allocator_epoch);
    append_little_endian(hash, image.working_revision);
    append_little_endian(hash, image.logical_hash);

    const GpuPaintSparsePoolHeader& header = image.pool_header;
    append_little_endian(hash, header.capacity);
    append_little_endian(hash, header.free_head);
    append_little_endian(hash, header.pending_request_count);
    append_little_endian(hash, header.exhausted);
    append_little_endian(hash, header.allocation_count);
    append_little_endian(hash, header.allocation_failure_count);
    append_little_endian(hash, header.reserved0);
    append_little_endian(hash, header.reserved1);
    append_little_endian(hash, image.free_base);
    append_little_endian(hash, image.free_count);
    append_little_endian(hash, image.allocation_cursor);
    append_little_endian(hash, static_cast<uint64_t>(image.roots.size()));
    for (const GpuPaintPersistentHierarchyRoot& root : image.roots) {
        append_little_endian(hash, root.state);
        append_little_endian(hash, root.tag);
        append_little_endian(hash, root.child.slot);
        append_little_endian(hash, root.child.generation);
    }
    append_little_endian(hash,
                         static_cast<uint64_t>(image.child_blocks.size()));
    for (const GpuPaintSparseChildBlock& block : image.child_blocks) {
        for (const GpuPaintSparseNode& child : block.children) {
            append_little_endian(hash, child.state);
            append_little_endian(hash, child.tag);
            append_little_endian(hash, child.child.slot);
            append_little_endian(hash, child.child.generation);
        }
    }
    append_little_endian(hash, static_cast<uint64_t>(image.pool_slots.size()));
    for (const GpuPaintSparsePoolSlot& slot : image.pool_slots) {
        append_little_endian(hash, slot.next_free);
        append_little_endian(hash, slot.generation);
        append_little_endian(hash, slot.state);
        append_little_endian(hash, slot.reserved);
    }
    return hash;
}

GpuPaintPersistentHierarchyImageStatus gpu_paint_encode_persistent_hierarchy_image(
    const SurfacePaintHierarchySnapshot& snapshot,
    const GpuPaintPersistentHierarchyEncodeOptions& options,
    GpuPaintPersistentHierarchyImage& out_image,
    GpuPaintPersistentHierarchyImageReport& out_report)
{
    GpuPaintPersistentHierarchyImageReport report;
    if (!surface_paint_hierarchy_snapshot_is_valid(snapshot)) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyImageStatus::InvalidCanonicalSnapshot,
                    out_report);
    }
    if (options.facet_count > std::numeric_limits<uint32_t>::max() ||
        options.page_capacity > std::numeric_limits<uint32_t>::max()) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyImageStatus::InvalidArgument,
                    out_report);
    }
    for (const SurfacePaintHierarchyNodeSnapshot& node : snapshot.nodes) {
        if (node.key.facet_id >= options.facet_count) {
            out_report = report;
            return fail(GpuPaintPersistentHierarchyImageStatus::FacetOutOfRange,
                        out_report, &node.key, node.key.facet_id);
        }
    }

    size_t mixed_page_count = 0;
    for (const auto& node : snapshot.nodes)
        if (node.kind == SurfacePaintHierarchyNodeKind::Mixed) ++mixed_page_count;
    if (mixed_page_count > options.page_capacity) {
        out_report = report;
        out_report.mixed_page_count = mixed_page_count;
        return fail(GpuPaintPersistentHierarchyImageStatus::PageBudgetExceeded, out_report);
    }

    GpuPaintPersistentHierarchyImage image;
    image.default_state = static_cast<uint32_t>(snapshot.default_state);
    image.root_count = static_cast<uint32_t>(options.facet_count);
    image.page_capacity = static_cast<uint32_t>(options.page_capacity);
    image.allocator_epoch = options.allocator_epoch;
    image.working_revision = options.working_revision;
    image.logical_hash = surface_paint_hierarchy_snapshot_logical_hash(snapshot);
    const bool implicit_default_roots =
        options.allow_implicit_default_roots && snapshot.nodes.empty();
    if (implicit_default_roots)
        image.reserved =
            kGpuPaintPersistentHierarchyImageImplicitDefaultRoots;
    else
        image.roots.resize(options.facet_count);
    image.child_blocks.resize(options.page_capacity);
    image.pool_slots.resize(options.page_capacity);
    for (GpuPaintPersistentHierarchyRoot& root : image.roots)
        root.state = image.default_state;

    // Preserve the existing cyclic physical layout without a page-sized index
    // vector or a map allocation for each Mixed logical node.
    const uint32_t rotation = image.page_capacity ? options.physical_slot_rotation % image.page_capacity : 0u;
    const auto physical_slot = [&](uint32_t ordinal) {
        return static_cast<uint32_t>((uint64_t(rotation) + ordinal) % image.page_capacity);
    };
    for (uint32_t ordinal = 0; ordinal < image.page_capacity; ++ordinal) {
        const uint32_t index = physical_slot(ordinal);
        auto& slot = image.pool_slots[index];
        slot.next_free = kGpuPaintSparseInvalidSlot;
        if (ordinal < mixed_page_count) {
            slot.generation = generation_for(options.allocator_epoch, index);
            slot.state = static_cast<uint32_t>(GpuPaintSparseResidency::Ready);
        } else {
            slot.state = static_cast<uint32_t>(GpuPaintSparseResidency::Empty);
        }
    }
    image.pool_header.capacity = image.page_capacity;
    image.pool_header.allocation_count = static_cast<uint32_t>(mixed_page_count);
    image.free_base = mixed_page_count < image.page_capacity ?
        physical_slot(static_cast<uint32_t>(mixed_page_count)) : kGpuPaintSparseInvalidSlot;
    image.free_count = image.page_capacity - static_cast<uint32_t>(mixed_page_count);
    image.allocation_cursor = 0u;
    image.pool_header.free_head = image.free_base;

    uint32_t next_page = 0;
    auto first = snapshot.nodes.begin();
    while (first != snapshot.nodes.end()) {
        auto last = first;
        const uint32_t facet = first->key.facet_id;
        while (last != snapshot.nodes.end() && last->key.facet_id == facet) ++last;
        const bool encoded = gpu_paint_visit_canonical_facet_pages(first, last, next_page, next_page,
            [&](const SurfacePaintHierarchyNodeSnapshot& node, uint32_t page, uint32_t parent, uint8_t child) {
                GpuPaintSparseChildHandle handle;
                const bool is_mixed = page != kGpuPaintSparseInvalidSlot;
                if (is_mixed) {
                    if (page >= mixed_page_count) return false;
                    handle.slot = physical_slot(page);
                    handle.generation = image.pool_slots[handle.slot].generation;
                }
                const uint32_t state = static_cast<uint32_t>(node.state);
                const uint32_t tag = is_mixed ? gpu_paint_sparse_mixed_tag(node.subdivision) :
                    static_cast<uint32_t>(GpuPaintSparseResidency::Uniform);
                if (parent == kGpuPaintSparseInvalidSlot) {
                    auto& record = image.roots[facet];
                    record.state = state; record.tag = tag; record.child = handle;
                } else {
                    if (parent >= mixed_page_count) return false;
                    auto& record = image.child_blocks[physical_slot(parent)].children[child];
                    record.state = state; record.tag = tag; record.child = handle;
                }
                return true;
            });
        if (!encoded) {
            out_report = report;
            return fail(GpuPaintPersistentHierarchyImageStatus::InvalidCanonicalSnapshot, out_report);
        }
        first = last;
    }
    if (next_page != mixed_page_count) {
        out_report = report;
        return fail(GpuPaintPersistentHierarchyImageStatus::InvalidCanonicalSnapshot, out_report);
    }

    image.wire_hash = gpu_paint_persistent_hierarchy_image_wire_hash(image);
    if (gpu_paint_persistent_hierarchy_full_image_verify_enabled()) {
        SurfacePaintHierarchySnapshot decoded;
        const GpuPaintPersistentHierarchyImageStatus status =
            decode_validated_shape(image, decoded, report);
        if (status != GpuPaintPersistentHierarchyImageStatus::Success) {
            out_report = report;
            return status;
        }
        if (decoded != snapshot) {
            out_report = report;
            return fail(GpuPaintPersistentHierarchyImageStatus::NonCanonicalTopology,
                        out_report);
        }
    }
    out_image = std::move(image);
    out_report = report;
    return GpuPaintPersistentHierarchyImageStatus::Success;
}

GpuPaintPersistentHierarchyImageStatus gpu_paint_encode_persistent_hierarchy_image(
    const SurfacePaintSparseHierarchy& hierarchy,
    const GpuPaintPersistentHierarchyEncodeOptions& options,
    GpuPaintPersistentHierarchyImage& out_image,
    GpuPaintPersistentHierarchyImageReport& out_report)
{
    return gpu_paint_encode_persistent_hierarchy_image(
        hierarchy.snapshot(), options, out_image, out_report);
}

GpuPaintPersistentHierarchyImageStatus gpu_paint_validate_persistent_hierarchy_image(
    const GpuPaintPersistentHierarchyImage& image,
    GpuPaintPersistentHierarchyImageReport& out_report)
{
    SurfacePaintHierarchySnapshot ignored;
    return decode_validated_shape(image, ignored, out_report);
}

GpuPaintPersistentHierarchyImageStatus gpu_paint_decode_persistent_hierarchy_image(
    const GpuPaintPersistentHierarchyImage& image,
    SurfacePaintHierarchySnapshot& out_snapshot,
    GpuPaintPersistentHierarchyImageReport& out_report)
{
    SurfacePaintHierarchySnapshot candidate;
    const GpuPaintPersistentHierarchyImageStatus status =
        decode_validated_shape(image, candidate, out_report);
    if (status == GpuPaintPersistentHierarchyImageStatus::Success)
        out_snapshot = std::move(candidate);
    return status;
}

GpuPaintPersistentHierarchyImageStatus gpu_paint_decode_persistent_hierarchy_image(
    const GpuPaintPersistentHierarchyImage& image,
    SurfacePaintSparseHierarchy& out_hierarchy,
    GpuPaintPersistentHierarchyImageReport& out_report)
{
    SurfacePaintHierarchySnapshot snapshot;
    const GpuPaintPersistentHierarchyImageStatus status =
        decode_validated_shape(image, snapshot, out_report);
    if (status != GpuPaintPersistentHierarchyImageStatus::Success)
        return status;
    SurfacePaintSparseHierarchy candidate(snapshot.default_state);
    if (!surface_paint_hierarchy_from_snapshot(snapshot, candidate))
        return fail(GpuPaintPersistentHierarchyImageStatus::NonCanonicalTopology,
                    out_report);
    out_hierarchy = std::move(candidate);
    return GpuPaintPersistentHierarchyImageStatus::Success;
}

bool gpu_paint_persistent_hierarchy_lookup_reference(
    const GpuPaintPersistentHierarchyImage& image,
    const GpuPaintSparseLookupProbe& probe,
    GpuPaintSparseLookupResult& out_result,
    GpuPaintPersistentHierarchyImageReport& out_report)
{
    SurfacePaintHierarchySnapshot ignored;
    if (decode_validated_shape(image, ignored, out_report) !=
        GpuPaintPersistentHierarchyImageStatus::Success)
        return false;

    if (gpu_paint_persistent_hierarchy_has_implicit_default_roots(image)) {
        GpuPaintSparseLookupResult candidate;
        candidate.facet_id = probe.facet_id;
        const uint64_t sum = static_cast<uint64_t>(probe.barycentric0) +
            probe.barycentric1 + probe.barycentric2;
        const bool valid = probe.facet_id < image.root_count &&
            probe.denominator ==
                kGpuPaintSparseLookupBarycentricDenominator &&
            sum == probe.denominator && probe.max_depth <= 31u;
        if (valid) {
            candidate.status = static_cast<uint32_t>(
                GpuPaintSparseLookupStatus::Found);
            candidate.state = image.default_state;
        }
        candidate.logical_hash =
            gpu_paint_sparse_logical_probe_hash(candidate);
        out_result = candidate;
        return valid;
    }

    std::vector<uint32_t> root_states(image.roots.size(), image.default_state);
    std::vector<GpuPaintSparseRootLink> root_links(image.roots.size());
    for (size_t index = 0u; index < image.roots.size(); ++index) {
        const GpuPaintPersistentHierarchyRoot& root = image.roots[index];
        root_states[index] = root.state;
        root_links[index].tag = root.tag;
        root_links[index].reserved = 0u;
        root_links[index].child = root.child;
    }
    const GpuPaintSparseCpuLookupView view {
        root_states.data(), root_states.size(), root_links.data(),
        root_links.size(), 0u, image.child_blocks.data(),
        image.child_blocks.size(), image.pool_slots.data(),
        image.pool_slots.size()
    };
    GpuPaintSparseLookupResult candidate;
    bool found =
        gpu_paint_sparse_lookup_reference(view, probe, candidate);
    // A mixed node has no categorical value of its own. The frozen lower-level
    // oracle can report such a root when max_depth is zero; hierarchy rendering
    // must instead fall back/defer because Boundary may never be rendered as a
    // completed coarse parent.
    if (found && !surface_paint_hierarchy_state_is_valid(
                     static_cast<SurfacePaintState>(candidate.state))) {
        candidate.status =
            static_cast<uint32_t>(GpuPaintSparseLookupStatus::NotReady);
        candidate.logical_hash = gpu_paint_sparse_logical_probe_hash(candidate);
        found = false;
    }
    out_result = candidate;
    return found;
}

} // namespace Slic3r::GUI
