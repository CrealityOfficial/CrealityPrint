#ifndef slic3r_GUI_GpuPaintPersistentHierarchyImage_hpp_
#define slic3r_GUI_GpuPaintPersistentHierarchyImage_hpp_

// Module contract:
// Converts the canonical CPU SurfacePaint hierarchy into a complete, immutable
// CPU image of the persistent GPU page ABI and validates/decodes such an image
// without requiring an OpenGL context. The image owns root categorical state;
// unlike GpuPaintSparseRootLink it never borrows a Legacy facet-state buffer.
// SurfacePaintCellKey plus categorical state are the only logical identity.
// Physical slot, generation, allocator epoch, and byte-image hash describe GPU
// residency only and are deliberately excluded from canonical logical equality,
// Store history, and persistence. A caller may upload the three vectors only
// after encode/validate returns Success, and must publish them to render lookup
// only after the same READY/barrier protocol as the compute allocator.

#include "../Geometry/SparseDomain.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHierarchy.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <type_traits>
#include <vector>

namespace Slic3r::GUI {

inline constexpr uint32_t kGpuPaintPersistentHierarchyImageVersion = 3u;
inline constexpr uint32_t kGpuPaintPersistentHierarchyImageHashVersion = 3u;
inline constexpr uint32_t kGpuPaintPersistentHierarchyImageImplicitDefaultRoots =
    1u << 0u;

// Hot-path verification gate. The CPU encode is deterministic and the GPU
// runtime validates slot generations at use time, so the full image
// decode/compare passes are skipped by default and restored with
// CREALITY_PAINT_FULL_IMAGE_VERIFY=1 for fault injection and debugging.
inline bool gpu_paint_persistent_hierarchy_full_image_verify_enabled()
{
    if (const char* value =
            std::getenv("CREALITY_PAINT_FULL_IMAGE_VERIFY"))
        return std::strtol(value, nullptr, 10) != 0;
    return false;
}

// std430 root record for hierarchy rendering. It intentionally matches one sparse
// child node byte-for-byte, but has distinct ownership semantics: state is part
// of this hierarchy image, not a borrowed Legacy buffer. A Ready root is mixed
// and therefore stores SurfacePaintState::Invalid; its four visible child states
// live in the referenced page. A Uniform root has an invalid child handle.
struct alignas(16) GpuPaintPersistentHierarchyRoot {
    uint32_t state = static_cast<uint32_t>(SurfacePaintState::Unpainted);
    uint32_t tag = static_cast<uint32_t>(GpuPaintSparseResidency::Uniform);
    GpuPaintSparseChildHandle child;
};

static_assert(std::is_standard_layout_v<GpuPaintPersistentHierarchyRoot>);
static_assert(std::is_trivially_copyable_v<GpuPaintPersistentHierarchyRoot>);
static_assert(alignof(GpuPaintPersistentHierarchyRoot) == 16u);
static_assert(sizeof(GpuPaintPersistentHierarchyRoot) == sizeof(GpuPaintSparseNode));
static_assert(offsetof(GpuPaintPersistentHierarchyRoot, state) == offsetof(GpuPaintSparseNode, state));
static_assert(offsetof(GpuPaintPersistentHierarchyRoot, tag) == offsetof(GpuPaintSparseNode, tag));
static_assert(offsetof(GpuPaintPersistentHierarchyRoot, child) == offsetof(GpuPaintSparseNode, child));

// Complete CPU-owned upload/readback image. child_blocks and pool_slots always
// have page_capacity entries so physical slot addressing is direct. wire_hash
// covers explicit fields rather than C++ padding and detects byte-image damage;
// logical_hash is the canonical SurfacePaint snapshot hash and remains stable
// across slot rotation, allocator epoch, and generation changes.
//
// Free slots form one contiguous cyclic range in slot space:
//   free_count = page_capacity - occupied_slot_count
//   the k-th free slot is (free_base + k) % page_capacity
// The GPU working allocator hands these out in order with a single monotonic
// atomicAdd cursor (allocation_cursor), so allocation is O(1) per invocation
// and cannot spuriously fail under wavefront contention. A freshly encoded
// committed image always has allocation_cursor == 0.
struct GpuPaintPersistentHierarchyImage {
    uint32_t image_version = kGpuPaintPersistentHierarchyImageVersion;
    uint32_t sparse_abi_version = kGpuPaintSparseAbiVersion;
    uint32_t default_state = static_cast<uint32_t>(SurfacePaintState::Unpainted);
    uint32_t root_count = 0u;
    uint32_t page_capacity = 0u;
    uint32_t reserved = 0u;
    uint64_t allocator_epoch = 0u;
    uint64_t working_revision = 0u;
    uint64_t logical_hash = 0u;
    uint64_t wire_hash = 0u;
    GpuPaintSparsePoolHeader pool_header;
    uint32_t free_base = kGpuPaintSparseInvalidSlot;
    uint32_t free_count = 0u;
    uint32_t allocation_cursor = 0u;
    std::vector<GpuPaintPersistentHierarchyRoot> roots;
    std::vector<GpuPaintSparseChildBlock> child_blocks;
    std::vector<GpuPaintSparsePoolSlot> pool_slots;
};

// physical_slot_rotation exists only to prove that logical decode and hashes do
// not depend on allocation order. Runtime normally uses zero or the allocator's
// existing free-list order. Every encode is transactional: failure leaves the
// caller's output image unchanged.
struct GpuPaintPersistentHierarchyEncodeOptions {
    size_t facet_count = 0u;
    size_t page_capacity = 0u;
    uint64_t allocator_epoch = 0u;
    uint64_t working_revision = 0u;
    uint32_t physical_slot_rotation = 0u;
    // An empty snapshot of any valid default state may omit its dense root array.
    // root_count remains the complete facet count; consumers synthesize the
    // uniform default root until a sparse COW override is present.
    bool allow_implicit_default_roots = false;
};

inline bool gpu_paint_persistent_hierarchy_has_implicit_default_roots(
    const GpuPaintPersistentHierarchyImage& image)
{
    return (image.reserved &
            kGpuPaintPersistentHierarchyImageImplicitDefaultRoots) != 0u;
}

enum class GpuPaintPersistentHierarchyImageStatus : uint8_t {
    Success = 0,
    InvalidArgument,
    UnsupportedImageVersion,
    UnsupportedSparseAbi,
    InvalidCanonicalSnapshot,
    FacetOutOfRange,
    PageBudgetExceeded,
    SizeMismatch,
    InvalidDefaultState,
    InvalidPoolHeader,
    InvalidFreeList,
    InvalidNodeRecord,
    NonReadyResidency,
    InvalidHandle,
    StaleGeneration,
    AliasedPage,
    CyclicPage,
    UnreachableReadyPage,
    NonCanonicalTopology,
    LogicalHashMismatch,
    WireHashMismatch
};

// Diagnostic fields never participate in image acceptance. first_key is the
// logical node whose record failed when one is known; first_slot/root use UINT32
// MAX as "not available" so root zero and slot zero remain unambiguous.
struct GpuPaintPersistentHierarchyImageReport {
    GpuPaintPersistentHierarchyImageStatus status =
        GpuPaintPersistentHierarchyImageStatus::InvalidArgument;
    size_t mixed_page_count = 0u;
    size_t uniform_leaf_count = 0u;
    uint64_t calculated_logical_hash = 0u;
    uint64_t calculated_wire_hash = 0u;
    uint32_t first_root = kGpuPaintSparseInvalidSlot;
    uint32_t first_slot = kGpuPaintSparseInvalidSlot;
    SurfacePaintCellKey first_key;
};

// FNV-1a v1 over the explicit little-endian upload/readback fields, including
// physical handles and generations but excluding image.wire_hash itself. This
// is an integrity hash for one residency image, not business identity.
uint64_t gpu_paint_persistent_hierarchy_image_wire_hash(
    const GpuPaintPersistentHierarchyImage& image);

GpuPaintPersistentHierarchyImageStatus gpu_paint_encode_persistent_hierarchy_image(
    const SurfacePaintHierarchySnapshot& snapshot,
    const GpuPaintPersistentHierarchyEncodeOptions& options,
    GpuPaintPersistentHierarchyImage& out_image,
    GpuPaintPersistentHierarchyImageReport& out_report);

GpuPaintPersistentHierarchyImageStatus gpu_paint_encode_persistent_hierarchy_image(
    const SurfacePaintSparseHierarchy& hierarchy,
    const GpuPaintPersistentHierarchyEncodeOptions& options,
    GpuPaintPersistentHierarchyImage& out_image,
    GpuPaintPersistentHierarchyImageReport& out_report);

// Validates versions, sizes, owned roots, the complete free list, READY state,
// generation matching, one-parent reachability, canonical topology, and both
// hashes. No consumer should render or commit a page image that fails this call.
GpuPaintPersistentHierarchyImageStatus gpu_paint_validate_persistent_hierarchy_image(
    const GpuPaintPersistentHierarchyImage& image,
    GpuPaintPersistentHierarchyImageReport& out_report);

// Decode is transactional and allocation-layout independent. It reconstructs a
// canonical logical snapshot/hierarchy only after the complete image validates;
// physical slot, generation, epoch, revision, flags, and free-list state are not
// copied into the logical result.
GpuPaintPersistentHierarchyImageStatus gpu_paint_decode_persistent_hierarchy_image(
    const GpuPaintPersistentHierarchyImage& image,
    SurfacePaintHierarchySnapshot& out_snapshot,
    GpuPaintPersistentHierarchyImageReport& out_report);

GpuPaintPersistentHierarchyImageStatus gpu_paint_decode_persistent_hierarchy_image(
    const GpuPaintPersistentHierarchyImage& image,
    SurfacePaintSparseHierarchy& out_hierarchy,
    GpuPaintPersistentHierarchyImageReport& out_report);

// Pure CPU hierarchy lookup oracle. The wrapper validates the complete
// persistent image, adapts its owned root records to the frozen sparse lookup
// ABI, and delegates exact four-way barycentric traversal to
// gpu_paint_sparse_lookup_reference(). Float hits must first pass through
// gpu_paint_sparse_make_lookup_probe(); its binary32 q1/q2 floor, ordered
// simplex clamp, and derived q0 are also implemented by mm_gouraud.fs. Bypassing
// that entry contract can select a different leaf exactly on a deep dyadic
// boundary. Physical stop handles remain diagnostic; logical equality uses only
// facet/level/path/state. Failure leaves out_result untouched when the image is
// invalid, and otherwise preserves the underlying lookup oracle's deepest-node
// failure result.
bool gpu_paint_persistent_hierarchy_lookup_reference(
    const GpuPaintPersistentHierarchyImage& image,
    const GpuPaintSparseLookupProbe& probe,
    GpuPaintSparseLookupResult& out_result,
    GpuPaintPersistentHierarchyImageReport& out_report);

} // namespace Slic3r::GUI

#endif // slic3r_GUI_GpuPaintPersistentHierarchyImage_hpp_
