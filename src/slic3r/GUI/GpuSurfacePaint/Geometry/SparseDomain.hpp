#ifndef slic3r_GUI_GpuPaintSparseDomain_hpp_
#define slic3r_GUI_GpuPaintSparseDomain_hpp_

// Module contract:
// Owns the version-1 std430 ABI, fixed child-block pool, and OpenGL ownership
// boundary for the sparse surface-paint domain. Logical identity remains
// (facet, level, child path) in libslic3r; slot/generation pairs are transient
// GPU residency handles and never enter persistence, undo identity, or logical
// equality. Phase 0 owns GL names, while stroke resources may only borrow a
// revision-bounded view. Every function that queries capabilities, allocates, or
// deletes GL names requires the GUI render thread with the application context
// current. The pool is allocated in P2B-W2, but legacy rendering and committing
// remain authoritative until a later rollout package explicitly opts in.

#include "SparseNodeTag.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHierarchy.hpp"
#include <glad/gl.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
#include <type_traits>
#include <vector>

namespace Slic3r::GUI {

struct GpuPaintMeshResources;

inline constexpr uint32_t kGpuPaintSparseAbiVersion = 1u;
inline constexpr uint32_t kGpuPaintSparseChildrenPerBlock = 4u;
inline constexpr uint32_t kGpuPaintSparseInvalidSlot = std::numeric_limits<uint32_t>::max();
inline constexpr uint32_t kGpuPaintSparseInvalidGeneration = 0u;
// Independent hard physical page cap. Adaptive splits still allocate one block per mixed parent.
inline constexpr size_t kGpuPaintSparseDefaultChildBlockCapacity = 1333333u;
inline constexpr uint32_t kGpuPaintSparseRequiredSsboBindings = 5u;
// P3-W3 uses a separate eight-binding facet-region Shadow ABI. The sparse page
// allocator remains a five-binding contract; this constant is shared here so
// context admission cannot accidentally approve a shader with fewer bindings.
inline constexpr uint32_t kGpuPaintSparseFacetRegionShadowRequiredBindings = 8u;
inline constexpr uint32_t kGpuPaintSparseAllocationWorkgroupSize = 64u;
// Hard whole-volume budget for sparse shadow metadata. The budget covers root
// links, physical child blocks, and allocator metadata only; it is deliberately
// independent of logical paint state and is evaluated before any GL allocation.
inline constexpr uint64_t kGpuPaintSparseDefaultBudgetBytes = 1024ull * 1024ull * 1024ull;

// This residency tag describes whether a node has a readable child block. The
// allocator owns the NONE/ALLOCATING/READY publication protocol; a consumer
// must treat ALLOCATING as unavailable and defer the logical request to a later
// dispatch rather than spin in a shader.
enum class GpuPaintSparseResidency : uint32_t {
    Empty = 0u,
    Uniform = 1u,
    Allocating = 2u,
    Ready = 3u,
    Shadowed = 4u
};

inline constexpr uint32_t kGpuPaintSparseResidencyMask = 0x7u;
inline constexpr uint32_t kGpuPaintSparseNodeFlagDirty = 1u << 8;
inline constexpr uint32_t kGpuPaintSparseNodeFlagOverride = 1u << 9;

// std430 uvec2. slot addresses one physical child-block pool entry and generation
// rejects stale references after future slot reuse. Neither word is a logical key.
struct alignas(8) GpuPaintSparseChildHandle {
    uint32_t slot = kGpuPaintSparseInvalidSlot;
    uint32_t generation = kGpuPaintSparseInvalidGeneration;
};

// Root state is intentionally not duplicated here: it is read from Phase 0's
// existing facet-state buffer. One root-link record adds only the tagged optional
// child handle. A Uniform root therefore consumes no physical child-block slot.
struct alignas(16) GpuPaintSparseRootLink {
    uint32_t tag = static_cast<uint32_t>(GpuPaintSparseResidency::Uniform);
    uint32_t reserved = 0u;
    GpuPaintSparseChildHandle child;
};

// One physical sparse node. state is the categorical paint label visible at this
// node; tag contains the residency value in its low bits and independent flags in
// higher bits. child is readable only when residency is Ready and its generation
// matches the pool metadata introduced by the allocator work package.
struct alignas(16) GpuPaintSparseNode {
    uint32_t state = 0u;
    uint32_t tag = static_cast<uint32_t>(GpuPaintSparseResidency::Uniform);
    GpuPaintSparseChildHandle child;
};

// The physical allocation unit is exactly four children in canonical logical
// child order. Allocation may move this block to another slot without changing
// any SurfacePaint logical key.
struct alignas(16) GpuPaintSparseChildBlock {
    GpuPaintSparseNode children[kGpuPaintSparseChildrenPerBlock];
};

// The first 32 bytes of pool metadata are a std430 header. free_head is a
// lock-free singly-linked free-list index; INVALID means exhausted. Counters
// are diagnostic and pending requests are replayed by a later frontier pass.
struct alignas(16) GpuPaintSparsePoolHeader {
    uint32_t capacity = 0u;
    uint32_t free_head = kGpuPaintSparseInvalidSlot;
    uint32_t pending_request_count = 0u;
    uint32_t exhausted = 0u;
    uint32_t allocation_count = 0u;
    uint32_t allocation_failure_count = 0u;
    uint32_t reserved0 = 0u;
    uint32_t reserved1 = 0u;
};

// One metadata record accompanies each physical child block. Generation starts
// at zero and advances on each reuse; a consumer validates both slot and
// generation before reading a block. state is changed to READY only after the
// payload has been initialized and a shader storage barrier has been issued.
struct alignas(16) GpuPaintSparsePoolSlot {
    uint32_t next_free = kGpuPaintSparseInvalidSlot;
    uint32_t generation = kGpuPaintSparseInvalidGeneration;
    uint32_t state = static_cast<uint32_t>(GpuPaintSparseResidency::Empty);
    uint32_t reserved = 0u;
};

enum class GpuPaintSparseAllocationStatus : uint32_t {
    Allocated = 0u,
    AlreadyReady = 1u,
    Deferred = 2u,
    PoolExhausted = 3u,
    InvalidParent = 4u
};

struct GpuPaintSparseAllocationResult {
    GpuPaintSparseAllocationStatus status = GpuPaintSparseAllocationStatus::InvalidParent;
    GpuPaintSparseChildHandle       handle;
};

enum class GpuPaintSparseParentKind : uint32_t {
    Root = 0u,
    ChildNode = 1u
};

// Request status is written by exactly one allocation invocation. Exhausted and
// Deferred requests remain logically pending and must not authorize a coarse
// parent commit. The values are mirrored verbatim in the allocation shader.
enum class GpuPaintSparseRequestStatus : uint32_t {
    Pending = 0u,
    Allocated = 1u,
    AlreadyReady = 2u,
    Deferred = 3u,
    PagePoolExhausted = 4u,
    InvalidParent = 5u
};

// Numeric values are part of the allocator shader ABI. Allocate performs the
// normal request protocol. ResetSlots and ResetHeader are P3-W4 Shadow-only
// maintenance modes executed with no concurrent sparse consumer; they rebuild
// transient residency between probes and never alter logical paint state.
enum class GpuPaintSparseAllocatorMode : uint32_t {
    Allocate = 0u,
    ResetSlots = 1u,
    ResetHeader = 2u
};

// One std430 allocation request. A root request uses parent_index as facet/root
// index and ignores parent_child/generation. A child request uses parent_index
// as the physical parent slot and validates parent_generation before addressing
// parent_child. request_id is diagnostic only and is not a logical key.
struct alignas(16) GpuPaintSparseAllocationRequest {
    uint32_t parent_kind = static_cast<uint32_t>(GpuPaintSparseParentKind::Root);
    uint32_t parent_index = 0u;
    uint32_t parent_child = 0u;
    uint32_t parent_generation = kGpuPaintSparseInvalidGeneration;
    uint32_t request_id = 0u;
    uint32_t status = static_cast<uint32_t>(GpuPaintSparseRequestStatus::Pending);
    uint32_t result_slot = kGpuPaintSparseInvalidSlot;
    uint32_t result_generation = kGpuPaintSparseInvalidGeneration;
};

static_assert(std::is_standard_layout_v<GpuPaintSparseChildHandle>);
static_assert(std::is_trivially_copyable_v<GpuPaintSparseChildHandle>);
static_assert(alignof(GpuPaintSparseChildHandle) == 8u);
static_assert(sizeof(GpuPaintSparseChildHandle) == 8u);
static_assert(offsetof(GpuPaintSparseChildHandle, slot) == 0u);
static_assert(offsetof(GpuPaintSparseChildHandle, generation) == 4u);

static_assert(std::is_standard_layout_v<GpuPaintSparseRootLink>);
static_assert(std::is_trivially_copyable_v<GpuPaintSparseRootLink>);
static_assert(alignof(GpuPaintSparseRootLink) == 16u);
static_assert(sizeof(GpuPaintSparseRootLink) == 16u);
static_assert(offsetof(GpuPaintSparseRootLink, tag) == 0u);
static_assert(offsetof(GpuPaintSparseRootLink, reserved) == 4u);
static_assert(offsetof(GpuPaintSparseRootLink, child) == 8u);

static_assert(std::is_standard_layout_v<GpuPaintSparseNode>);
static_assert(std::is_trivially_copyable_v<GpuPaintSparseNode>);
static_assert(alignof(GpuPaintSparseNode) == 16u);
static_assert(sizeof(GpuPaintSparseNode) == 16u);
static_assert(offsetof(GpuPaintSparseNode, state) == 0u);
static_assert(offsetof(GpuPaintSparseNode, tag) == 4u);
static_assert(offsetof(GpuPaintSparseNode, child) == 8u);

static_assert(std::is_standard_layout_v<GpuPaintSparseChildBlock>);
static_assert(std::is_trivially_copyable_v<GpuPaintSparseChildBlock>);
static_assert(alignof(GpuPaintSparseChildBlock) == 16u);
static_assert(sizeof(GpuPaintSparseChildBlock) == 64u);
static_assert(offsetof(GpuPaintSparseChildBlock, children) == 0u);

static_assert(std::is_standard_layout_v<GpuPaintSparsePoolHeader>);
static_assert(std::is_trivially_copyable_v<GpuPaintSparsePoolHeader>);
static_assert(alignof(GpuPaintSparsePoolHeader) == 16u);
static_assert(sizeof(GpuPaintSparsePoolHeader) == 32u);
static_assert(offsetof(GpuPaintSparsePoolHeader, free_head) == 4u);
static_assert(offsetof(GpuPaintSparsePoolHeader, allocation_failure_count) == 20u);

static_assert(std::is_standard_layout_v<GpuPaintSparsePoolSlot>);
static_assert(std::is_trivially_copyable_v<GpuPaintSparsePoolSlot>);
static_assert(alignof(GpuPaintSparsePoolSlot) == 16u);
static_assert(sizeof(GpuPaintSparsePoolSlot) == 16u);
static_assert(offsetof(GpuPaintSparsePoolSlot, next_free) == 0u);
static_assert(offsetof(GpuPaintSparsePoolSlot, generation) == 4u);
static_assert(offsetof(GpuPaintSparsePoolSlot, state) == 8u);

static_assert(std::is_standard_layout_v<GpuPaintSparseAllocationRequest>);
static_assert(std::is_trivially_copyable_v<GpuPaintSparseAllocationRequest>);
static_assert(alignof(GpuPaintSparseAllocationRequest) == 16u);
static_assert(sizeof(GpuPaintSparseAllocationRequest) == 32u);
static_assert(offsetof(GpuPaintSparseAllocationRequest, status) == 20u);
static_assert(offsetof(GpuPaintSparseAllocationRequest, result_slot) == 24u);

inline GpuPaintSparseResidency gpu_paint_sparse_residency(uint32_t tag)
{
    return static_cast<GpuPaintSparseResidency>(tag & kGpuPaintSparseResidencyMask);
}

inline bool gpu_paint_sparse_child_handle_is_valid(const GpuPaintSparseChildHandle& handle)
{
    return handle.slot != kGpuPaintSparseInvalidSlot &&
           handle.generation != kGpuPaintSparseInvalidGeneration;
}

inline GpuPaintSparseRootLink gpu_paint_sparse_make_uniform_root_link()
{
    return GpuPaintSparseRootLink {};
}

// CPU reference for the Shadow allocator reset shader. Resetting a probe epoch
// rebuilds free-list links and clears residency while deliberately preserving
// each slot generation. The next allocation increments that generation, so a
// handle retained from an earlier probe cannot become valid again through an
// epoch reset. Child payload is not cleared because roots/slots make it
// unreachable and allocation overwrites all four children before READY.
inline GpuPaintSparsePoolHeader gpu_paint_sparse_make_reset_pool_header(uint32_t capacity)
{
    GpuPaintSparsePoolHeader header;
    header.capacity = capacity;
    header.free_head = capacity == 0u ? kGpuPaintSparseInvalidSlot : 0u;
    return header;
}

inline bool gpu_paint_sparse_reset_pool_slot(
    uint32_t index,
    uint32_t capacity,
    GpuPaintSparsePoolSlot& slot)
{
    if (index >= capacity)
        return false;
    slot.next_free = index + 1u < capacity ? index + 1u : kGpuPaintSparseInvalidSlot;
    slot.state = static_cast<uint32_t>(GpuPaintSparseResidency::Empty);
    slot.reserved = 0u;
    return true;
}

// CPU reference for the initial root-link table. It proves that an untouched
// facet is Uniform and has no physical slot before any GPU allocator is involved.
inline std::vector<GpuPaintSparseRootLink> gpu_paint_sparse_make_uniform_root_links(size_t facet_count)
{
    return std::vector<GpuPaintSparseRootLink>(facet_count, gpu_paint_sparse_make_uniform_root_link());
}

// A lookup probe is generated on the CPU from one source-facet hit. Barycentric
// numerators are nonnegative, sum exactly to denominator, and use source-facet
// vertex order. max_depth is copied from the stroke's frozen precision contract;
// both CPU and GPU reject values above the hierarchy contract instead of running
// an unbounded traversal. This std430 record owns no GL resource or state.
inline constexpr uint32_t kGpuPaintSparseLookupBarycentricDenominator = 1u << 24;
inline constexpr uint32_t kGpuPaintSparseLookupWorkgroupSize = 64u;

// Reconstructs a normalized barycentric hit for the sparse lookup probe only.
// The input triangle and hit are mesh-local CPU data owned by the caller; no GL
// state is touched. Double precision and scale-relative degeneracy detection are
// intentional: very small facets can underflow the legacy float helper even when
// their geometry is valid. The result is clamped to the closed triangle and leaves
// out_barycentric unchanged when the triangle is truly degenerate or non-finite.
inline bool gpu_paint_sparse_reconstruct_barycentric(
    const std::array<std::array<float, 3>, 3>& vertices,
    const std::array<float, 3>&               hit,
    std::array<float, 3>&                     out_barycentric)
{
    const double e0[3] = {
        static_cast<double>(vertices[1][0] - vertices[0][0]),
        static_cast<double>(vertices[1][1] - vertices[0][1]),
        static_cast<double>(vertices[1][2] - vertices[0][2])
    };
    const double e1[3] = {
        static_cast<double>(vertices[2][0] - vertices[0][0]),
        static_cast<double>(vertices[2][1] - vertices[0][1]),
        static_cast<double>(vertices[2][2] - vertices[0][2])
    };
    const double delta[3] = {
        static_cast<double>(hit[0] - vertices[0][0]),
        static_cast<double>(hit[1] - vertices[0][1]),
        static_cast<double>(hit[2] - vertices[0][2])
    };
    const double d00 = e0[0] * e0[0] + e0[1] * e0[1] + e0[2] * e0[2];
    const double d01 = e0[0] * e1[0] + e0[1] * e1[1] + e0[2] * e1[2];
    const double d11 = e1[0] * e1[0] + e1[1] * e1[1] + e1[2] * e1[2];
    const double d20 = delta[0] * e0[0] + delta[1] * e0[1] + delta[2] * e0[2];
    const double d21 = delta[0] * e1[0] + delta[1] * e1[1] + delta[2] * e1[2];
    const double denominator = d00 * d11 - d01 * d01;
    const double scale = std::max({ std::abs(d00 * d11), std::abs(d01 * d01), 1.0e-300 });
    if (!std::isfinite(denominator) || std::abs(denominator) <= 64.0 * std::numeric_limits<double>::epsilon() * scale)
        return false;

    const double bary1 = (d11 * d20 - d01 * d21) / denominator;
    const double bary2 = (d00 * d21 - d01 * d20) / denominator;
    const double bary0 = 1.0 - bary1 - bary2;
    if (!std::isfinite(bary0) || !std::isfinite(bary1) || !std::isfinite(bary2))
        return false;

    const double clamped[3] = { std::max(0.0, bary0), std::max(0.0, bary1), std::max(0.0, bary2) };
    const double sum = clamped[0] + clamped[1] + clamped[2];
    if (!(sum > 0.0) || !std::isfinite(sum))
        return false;
    out_barycentric = {{
        static_cast<float>(clamped[0] / sum),
        static_cast<float>(clamped[1] / sum),
        static_cast<float>(clamped[2] / sum)
    }};
    return std::isfinite(out_barycentric[0]) && std::isfinite(out_barycentric[1]) &&
           std::isfinite(out_barycentric[2]);
}

struct alignas(16) GpuPaintSparseLookupProbe {
    uint32_t facet_id = 0u;
    uint32_t barycentric0 = kGpuPaintSparseLookupBarycentricDenominator;
    uint32_t barycentric1 = 0u;
    uint32_t barycentric2 = 0u;
    uint32_t denominator = kGpuPaintSparseLookupBarycentricDenominator;
    uint32_t max_depth = 0u;
    uint32_t reserved0 = 0u;
    uint32_t reserved1 = 0u;
};

// Lookup status is diagnostic and never authorizes a sparse write or commit.
// ALLOCATING and non-READY pages stop immediately; neither reference path spins.
enum class GpuPaintSparseLookupStatus : uint32_t {
    Found = 0u,
    InvalidProbe = 1u,
    Allocating = 2u,
    NotReady = 3u,
    StaleGeneration = 4u
};

// One std430 read-only lookup result. facet/level/path/state/logical_hash are the
// logical probe payload used for comparison. physical_slot/generation identify
// the last page read solely for mismatch diagnostics and are deliberately
// excluded from equality and hashing so relocation cannot change the result.
struct alignas(16) GpuPaintSparseLookupResult {
    uint32_t status = static_cast<uint32_t>(GpuPaintSparseLookupStatus::InvalidProbe);
    uint32_t facet_id = 0u;
    uint32_t level = 0u;
    uint32_t path_lo = 0u;
    uint32_t path_hi = 0u;
    uint32_t state = 0u;
    uint32_t logical_hash = 0u;
    uint32_t physical_slot = kGpuPaintSparseInvalidSlot;
    uint32_t physical_generation = kGpuPaintSparseInvalidGeneration;
    uint32_t reserved0 = 0u;
    uint32_t reserved1 = 0u;
    uint32_t reserved2 = 0u;
};

static_assert(std::is_standard_layout_v<GpuPaintSparseLookupProbe>);
static_assert(std::is_trivially_copyable_v<GpuPaintSparseLookupProbe>);
static_assert(alignof(GpuPaintSparseLookupProbe) == 16u);
static_assert(sizeof(GpuPaintSparseLookupProbe) == 32u);
static_assert(offsetof(GpuPaintSparseLookupProbe, denominator) == 16u);
static_assert(offsetof(GpuPaintSparseLookupProbe, max_depth) == 20u);
static_assert(std::is_standard_layout_v<GpuPaintSparseLookupResult>);
static_assert(std::is_trivially_copyable_v<GpuPaintSparseLookupResult>);
static_assert(alignof(GpuPaintSparseLookupResult) == 16u);
static_assert(sizeof(GpuPaintSparseLookupResult) == 48u);
static_assert(offsetof(GpuPaintSparseLookupResult, path_hi) == 16u);
static_assert(offsetof(GpuPaintSparseLookupResult, physical_slot) == 28u);

// Non-owning CPU lookup snapshot. root_links may cover a contiguous facet range
// beginning at root_link_first_facet, which lets runtime diagnostics read one
// root without allocating a table proportional to the source mesh. Child blocks
// and slot metadata use physical slot indexing but never enter logical identity.
// Callers keep all pointed-to arrays alive and immutable for the call.
struct GpuPaintSparseCpuLookupView {
    const uint32_t*                     root_states = nullptr;
    size_t                              root_state_count = 0u;
    const GpuPaintSparseRootLink*       root_links = nullptr;
    size_t                              root_link_count = 0u;
    uint32_t                            root_link_first_facet = 0u;
    const GpuPaintSparseChildBlock*     child_blocks = nullptr;
    size_t                              child_block_count = 0u;
    const GpuPaintSparsePoolSlot*       pool_slots = nullptr;
    size_t                              pool_slot_count = 0u;
};

// Quantizes the binary32 barycentric value received by both the CPU lookup
// oracle and the fragment renderer into their shared integer traversal input.
// Coordinates 1 and 2 are independently floored at D=2^24, coordinate 1 owns
// simplex-clamp priority, coordinate 2 is clamped to D-q1, and q0 is derived as
// D-q1-q2. This deliberately does not renormalize three floats or distribute a
// largest remainder: either operation can round differently in CPU double and
// GLSL binary32 before a dyadic boundary decision. The input is source-facet
// vertex order. Non-finite/all-nonpositive input fails transactionally.
bool gpu_paint_sparse_quantize_lookup_barycentric(
    const std::array<float, 3>& barycentric,
    std::array<uint32_t, 3>&    out_numerators);

// Builds the unchanged std430 probe wire from the exact quantizer above.
// Failure, including an excessive depth, leaves out_probe unchanged.
bool gpu_paint_sparse_make_lookup_probe(
    uint32_t                     facet_id,
    const std::array<float, 3>&  barycentric,
    uint16_t                     max_depth,
    GpuPaintSparseLookupProbe&   out_probe);

// Pure CPU reference for the shader traversal. It follows at most probe.max_depth
// links, validates READY plus slot generation before every payload read, and
// returns true only for Found. On every failure out_result still records the
// deepest visible logical node and the physical handle that caused the stop.
bool gpu_paint_sparse_lookup_reference(
    const GpuPaintSparseCpuLookupView& view,
    const GpuPaintSparseLookupProbe&   probe,
    GpuPaintSparseLookupResult&        out_result);

// FNV-1a over explicit little-endian logical fields only. Status, physical slot,
// generation, padding, allocation order, and host addresses are excluded.
uint32_t gpu_paint_sparse_logical_probe_hash(const GpuPaintSparseLookupResult& result);
bool gpu_paint_sparse_lookup_logically_equal(
    const GpuPaintSparseLookupResult& lhs,
    const GpuPaintSparseLookupResult& rhs);

namespace GpuPaintSparseLookupDetail {

// Returns floor(clamp(value, 0, 1) * 2^24) without executing a floating-point
// multiply. IEEE-754 binary32 stores value as significand*2^(exponent-150), so
// scaling by 2^24 is an exact exponent adjustment and floor is an integer right
// shift. The matching GLSL multiply is also exact because its multiplier is a
// power of two. Keeping the CPU expression integer-only prevents promotion or
// excess-precision settings from changing a one-unit boundary result.
inline uint32_t quantize_binary32_coordinate(float value)
{
    static_assert(std::numeric_limits<float>::is_iec559 &&
                      std::numeric_limits<float>::digits == 24 &&
                      std::numeric_limits<float>::max_exponent == 128,
                  "persistent hierarchy lookup requires IEEE-754 binary32");

    if (!(value > 0.0f))
        return 0u;
    if (value >= 1.0f)
        return kGpuPaintSparseLookupBarycentricDenominator;

    uint32_t bits = 0u;
    static_assert(sizeof(bits) == sizeof(value));
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t encoded_exponent = (bits >> 23u) & 0xffu;
    if (encoded_exponent == 0u)
        return 0u; // Every positive binary32 subnormal is below 2^-24.

    const uint32_t significand = (bits & 0x007fffffu) | 0x00800000u;
    const uint32_t right_shift = 126u - encoded_exponent;
    return right_shift >= 32u ? 0u : significand >> right_shift;
}

inline uint32_t append_hash_word(uint32_t hash, uint32_t value)
{
    for (unsigned int shift = 0u; shift < 32u; shift += 8u) {
        hash ^= static_cast<uint8_t>((value >> shift) & 0xffu);
        hash *= 16777619u;
    }
    return hash;
}

inline void finish(GpuPaintSparseLookupResult& result)
{
    result.logical_hash = gpu_paint_sparse_logical_probe_hash(result);
}

} // namespace GpuPaintSparseLookupDetail

inline bool gpu_paint_sparse_quantize_lookup_barycentric(
    const std::array<float, 3>& barycentric,
    std::array<uint32_t, 3>& out_numerators)
{
    bool any_positive = false;
    for (float coordinate : barycentric) {
        if (!std::isfinite(coordinate))
            return false;
        any_positive |= coordinate > 0.0f;
    }
    if (!any_positive)
        return false;

    constexpr uint32_t denominator =
        kGpuPaintSparseLookupBarycentricDenominator;
    const uint32_t q1 =
        GpuPaintSparseLookupDetail::quantize_binary32_coordinate(
            barycentric[1]);
    const uint32_t q2_unclamped =
        GpuPaintSparseLookupDetail::quantize_binary32_coordinate(
            barycentric[2]);
    const uint32_t q2 = std::min(q2_unclamped, denominator - q1);
    const std::array<uint32_t, 3> candidate {{
        denominator - q1 - q2, q1, q2
    }};
    out_numerators = candidate;
    return true;
}

inline bool gpu_paint_sparse_make_lookup_probe(
    uint32_t                    facet_id,
    const std::array<float, 3>& barycentric,
    uint16_t                    max_depth,
    GpuPaintSparseLookupProbe&  out_probe)
{
    if (max_depth > 31u)
        return false;

    std::array<uint32_t, 3> numerators;
    if (!gpu_paint_sparse_quantize_lookup_barycentric(
            barycentric, numerators))
        return false;

    constexpr uint32_t denominator = kGpuPaintSparseLookupBarycentricDenominator;
    GpuPaintSparseLookupProbe probe;
    probe.facet_id = facet_id;
    probe.barycentric0 = numerators[0];
    probe.barycentric1 = numerators[1];
    probe.barycentric2 = numerators[2];
    probe.denominator = denominator;
    probe.max_depth = max_depth;
    out_probe = probe;
    return true;
}

inline uint32_t gpu_paint_sparse_logical_probe_hash(const GpuPaintSparseLookupResult& result)
{
    uint32_t hash = 2166136261u;
    hash = GpuPaintSparseLookupDetail::append_hash_word(hash, result.facet_id);
    hash = GpuPaintSparseLookupDetail::append_hash_word(hash, result.level);
    hash = GpuPaintSparseLookupDetail::append_hash_word(hash, result.path_lo);
    hash = GpuPaintSparseLookupDetail::append_hash_word(hash, result.path_hi);
    hash = GpuPaintSparseLookupDetail::append_hash_word(hash, result.state);
    return hash;
}

inline bool gpu_paint_sparse_lookup_logically_equal(
    const GpuPaintSparseLookupResult& lhs,
    const GpuPaintSparseLookupResult& rhs)
{
    return lhs.facet_id == rhs.facet_id && lhs.level == rhs.level &&
           lhs.path_lo == rhs.path_lo && lhs.path_hi == rhs.path_hi &&
           lhs.state == rhs.state && lhs.logical_hash == rhs.logical_hash;
}

inline bool gpu_paint_sparse_lookup_reference(
    const GpuPaintSparseCpuLookupView& view,
    const GpuPaintSparseLookupProbe& probe,
    GpuPaintSparseLookupResult& out_result)
{
    using namespace GpuPaintSparseLookupDetail;
    GpuPaintSparseLookupResult result;
    result.facet_id = probe.facet_id;
    const uint64_t sum = static_cast<uint64_t>(probe.barycentric0) + probe.barycentric1 + probe.barycentric2;
    const bool root_in_range = probe.facet_id >= view.root_link_first_facet &&
        static_cast<size_t>(probe.facet_id - view.root_link_first_facet) < view.root_link_count;
    if (probe.denominator != kGpuPaintSparseLookupBarycentricDenominator ||
        sum != probe.denominator || probe.max_depth > 31u ||
        view.root_states == nullptr || static_cast<size_t>(probe.facet_id) >= view.root_state_count ||
        view.root_links == nullptr || !root_in_range) {
        finish(result);
        out_result = result;
        return false;
    }

    const GpuPaintSparseRootLink& root =
        view.root_links[static_cast<size_t>(probe.facet_id - view.root_link_first_facet)];
    result.status = static_cast<uint32_t>(GpuPaintSparseLookupStatus::Found);
    result.state = view.root_states[probe.facet_id];
    GpuPaintSparseResidency residency = gpu_paint_sparse_residency(root.tag);
    GpuPaintSparseChildHandle handle = root.child;
    if (residency == GpuPaintSparseResidency::Uniform || probe.max_depth == 0u) {
        finish(result);
        out_result = result;
        return true;
    }
    if (residency == GpuPaintSparseResidency::Allocating) {
        result.status = static_cast<uint32_t>(GpuPaintSparseLookupStatus::Allocating);
        finish(result);
        out_result = result;
        return false;
    }
    if (residency != GpuPaintSparseResidency::Ready) {
        result.status = static_cast<uint32_t>(GpuPaintSparseLookupStatus::NotReady);
        finish(result);
        out_result = result;
        return false;
    }

    SurfacePaintRationalBarycentric local{{probe.barycentric0, probe.barycentric1, probe.barycentric2}, probe.denominator};
    auto split = gpu_paint_sparse_subdivision(root.tag);
    for (uint32_t depth = 0u; depth < probe.max_depth; ++depth) {
        result.physical_slot = handle.slot;
        result.physical_generation = handle.generation;
        if (!gpu_paint_sparse_child_handle_is_valid(handle) || view.child_blocks == nullptr ||
            view.pool_slots == nullptr || static_cast<size_t>(handle.slot) >= view.child_block_count ||
            static_cast<size_t>(handle.slot) >= view.pool_slot_count) {
            result.status = static_cast<uint32_t>(GpuPaintSparseLookupStatus::StaleGeneration);
            finish(result);
            out_result = result;
            return false;
        }
        const GpuPaintSparsePoolSlot& slot = view.pool_slots[handle.slot];
        const GpuPaintSparseResidency slot_residency = gpu_paint_sparse_residency(slot.state);
        if (slot_residency == GpuPaintSparseResidency::Allocating) {
            result.status = static_cast<uint32_t>(GpuPaintSparseLookupStatus::Allocating);
            finish(result);
            out_result = result;
            return false;
        }
        if (slot_residency != GpuPaintSparseResidency::Ready) {
            result.status = static_cast<uint32_t>(GpuPaintSparseLookupStatus::NotReady);
            finish(result);
            out_result = result;
            return false;
        }
        if (slot.generation != handle.generation) {
            result.status = static_cast<uint32_t>(GpuPaintSparseLookupStatus::StaleGeneration);
            finish(result);
            out_result = result;
            return false;
        }

        SurfacePaintChild ordinal;
        if (!surface_paint_subdivision_select_child(split, local, ordinal, local)) {
            result.status = static_cast<uint32_t>(GpuPaintSparseLookupStatus::NotReady);
            finish(result);
            out_result = result;
            return false;
        }
        const uint32_t child = static_cast<uint32_t>(ordinal);
        if (depth < 16u)
            result.path_lo |= child << (depth * 2u);
        else
            result.path_hi |= child << ((depth - 16u) * 2u);
        result.level = depth + 1u;
        const GpuPaintSparseNode& node = view.child_blocks[handle.slot].children[child];
        result.state = node.state;
        split = gpu_paint_sparse_subdivision(node.tag);
        residency = gpu_paint_sparse_residency(node.tag);
        if (residency == GpuPaintSparseResidency::Uniform || result.level == probe.max_depth) {
            result.status = static_cast<uint32_t>(GpuPaintSparseLookupStatus::Found);
            finish(result);
            out_result = result;
            return true;
        }
        if (residency == GpuPaintSparseResidency::Allocating) {
            result.status = static_cast<uint32_t>(GpuPaintSparseLookupStatus::Allocating);
            finish(result);
            out_result = result;
            return false;
        }
        if (residency != GpuPaintSparseResidency::Ready) {
            result.status = static_cast<uint32_t>(GpuPaintSparseLookupStatus::NotReady);
            finish(result);
            out_result = result;
            return false;
        }
        handle = node.child;
    }

    finish(result);
    out_result = result;
    return true;
}

// Immutable capability snapshot captured from one current GL context. Limits are
// recorded in bytes/binding counts so later work packages can make a whole-volume
// admission decision before allocating or dispatching any sparse resource.
struct GpuPaintSparseGlCapabilities {
    int32_t  gl_major = 0;
    int32_t  gl_minor = 0;
    bool     metal_compute = false;
    bool     shader_storage_buffer = false;
    bool     compute_shader = false;
    uint64_t max_shader_storage_block_bytes = 0u;
    uint32_t max_shader_storage_buffer_bindings = 0u;
    uint32_t max_compute_shader_storage_blocks = 0u;
    uint32_t shader_storage_buffer_offset_alignment = 0u;
};

enum class GpuPaintSparseFallbackReason : uint8_t {
    None = 0,
    EmptyVolume,
    MissingOpenGl43,
    MissingShaderStorageBuffer,
    MissingComputeShader,
    InsufficientStorageBindings,
    InsufficientComputeStorageBlocks,
    RootTableSizeOverflow,
    RootTableExceedsBlockLimit,
    ChildPoolSizeOverflow,
    ChildPoolExceedsBlockLimit,
    TotalBudgetExceeded,
    PoolAllocationFailed
};

inline const char* gpu_paint_sparse_fallback_reason_name(GpuPaintSparseFallbackReason reason)
{
    switch (reason) {
    case GpuPaintSparseFallbackReason::None: return "none";
    case GpuPaintSparseFallbackReason::EmptyVolume: return "empty_volume";
    case GpuPaintSparseFallbackReason::MissingOpenGl43: return "missing_opengl_4_3";
    case GpuPaintSparseFallbackReason::MissingShaderStorageBuffer: return "missing_ssbo";
    case GpuPaintSparseFallbackReason::MissingComputeShader: return "missing_compute_shader";
    case GpuPaintSparseFallbackReason::InsufficientStorageBindings: return "insufficient_ssbo_bindings";
    case GpuPaintSparseFallbackReason::InsufficientComputeStorageBlocks: return "insufficient_compute_ssbo_blocks";
    case GpuPaintSparseFallbackReason::RootTableSizeOverflow: return "root_table_size_overflow";
    case GpuPaintSparseFallbackReason::RootTableExceedsBlockLimit: return "root_table_exceeds_block_limit";
    case GpuPaintSparseFallbackReason::ChildPoolSizeOverflow: return "child_pool_size_overflow";
    case GpuPaintSparseFallbackReason::ChildPoolExceedsBlockLimit: return "child_pool_exceeds_block_limit";
    case GpuPaintSparseFallbackReason::TotalBudgetExceeded: return "total_budget_exceeded";
    case GpuPaintSparseFallbackReason::PoolAllocationFailed: return "pool_allocation_failed";
    default: return "unknown";
    }
}

struct GpuPaintSparseAdmission {
    bool                         supported = false;
    GpuPaintSparseFallbackReason fallback_reason = GpuPaintSparseFallbackReason::None;
    uint64_t                     root_table_bytes = 0u;
    uint64_t                     child_pool_bytes = 0u;
    uint64_t                     pool_metadata_bytes = 0u;
    uint64_t                     total_bytes = 0u;
    uint64_t                     budget_bytes = kGpuPaintSparseDefaultBudgetBytes;
};

// Resource-local memory telemetry. Byte fields describe the admitted layout
// request (resident tells whether it was committed); page/counter fields describe
// the physical allocator frontier observed by the owner. They are diagnostics
// only and never participate in logical paint state.
struct GpuPaintSparseMemoryTelemetry {
    uint64_t root_bytes = 0u;
    uint64_t child_pool_bytes = 0u;
    uint64_t metadata_bytes = 0u;
    uint64_t total_bytes = 0u;
    uint32_t capacity_pages = 0u;
    uint32_t free_pages = 0u;
    uint32_t pending_request_count = 0u;
    uint32_t allocation_failure_count = 0u;
    uint16_t max_lod = 0u;
};

inline bool gpu_paint_sparse_checked_bytes(size_t count, size_t stride, uint64_t& bytes)
{
    if (stride != 0u && count > std::numeric_limits<uint64_t>::max() / stride) {
        bytes = 0u;
        return false;
    }
    bytes = static_cast<uint64_t>(count) * static_cast<uint64_t>(stride);
    return true;
}

// Pure admission reference used before resource creation. A failure rejects the
// complete volume; callers must not build a partial sparse domain. This helper
// performs no GL mutation and is also used by CPU-only admission tests.
inline GpuPaintSparseAdmission gpu_paint_sparse_evaluate_admission(
    const GpuPaintSparseGlCapabilities& capabilities,
    size_t                              facet_count,
    size_t                              child_block_capacity,
    uint64_t                            budget_bytes = kGpuPaintSparseDefaultBudgetBytes)
{
    constexpr uint32_t kRequiredBindings = kGpuPaintSparseRequiredSsboBindings;
    GpuPaintSparseAdmission result;
    result.budget_bytes = budget_bytes;
    if (facet_count == 0u) {
        result.fallback_reason = GpuPaintSparseFallbackReason::EmptyVolume;
        return result;
    }
    if (!capabilities.metal_compute &&
        (capabilities.gl_major < 4 || (capabilities.gl_major == 4 && capabilities.gl_minor < 3))) {
        result.fallback_reason = GpuPaintSparseFallbackReason::MissingOpenGl43;
        return result;
    }
    if (!capabilities.shader_storage_buffer) {
        result.fallback_reason = GpuPaintSparseFallbackReason::MissingShaderStorageBuffer;
        return result;
    }
    if (!capabilities.compute_shader) {
        result.fallback_reason = GpuPaintSparseFallbackReason::MissingComputeShader;
        return result;
    }
    if (capabilities.max_shader_storage_buffer_bindings < kRequiredBindings) {
        result.fallback_reason = GpuPaintSparseFallbackReason::InsufficientStorageBindings;
        return result;
    }
    if (capabilities.max_compute_shader_storage_blocks < kRequiredBindings) {
        result.fallback_reason = GpuPaintSparseFallbackReason::InsufficientComputeStorageBlocks;
        return result;
    }
    if (!gpu_paint_sparse_checked_bytes(facet_count, sizeof(GpuPaintSparseRootLink), result.root_table_bytes)) {
        result.fallback_reason = GpuPaintSparseFallbackReason::RootTableSizeOverflow;
        return result;
    }
    if (result.root_table_bytes > capabilities.max_shader_storage_block_bytes) {
        result.fallback_reason = GpuPaintSparseFallbackReason::RootTableExceedsBlockLimit;
        return result;
    }
    if (!gpu_paint_sparse_checked_bytes(child_block_capacity, sizeof(GpuPaintSparseChildBlock), result.child_pool_bytes)) {
        result.fallback_reason = GpuPaintSparseFallbackReason::ChildPoolSizeOverflow;
        return result;
    }
    if (result.child_pool_bytes > capabilities.max_shader_storage_block_bytes) {
        result.fallback_reason = GpuPaintSparseFallbackReason::ChildPoolExceedsBlockLimit;
        return result;
    }
    uint64_t slot_bytes = 0u;
    if (!gpu_paint_sparse_checked_bytes(child_block_capacity, sizeof(GpuPaintSparsePoolSlot), slot_bytes) ||
        slot_bytes > std::numeric_limits<uint64_t>::max() - sizeof(GpuPaintSparsePoolHeader)) {
        result.fallback_reason = GpuPaintSparseFallbackReason::ChildPoolSizeOverflow;
        return result;
    }
    result.pool_metadata_bytes = sizeof(GpuPaintSparsePoolHeader) + slot_bytes;
    if (result.root_table_bytes > std::numeric_limits<uint64_t>::max() - result.child_pool_bytes ||
        result.root_table_bytes + result.child_pool_bytes > std::numeric_limits<uint64_t>::max() - result.pool_metadata_bytes) {
        result.fallback_reason = GpuPaintSparseFallbackReason::ChildPoolSizeOverflow;
        return result;
    }
    result.total_bytes = result.root_table_bytes + result.child_pool_bytes + result.pool_metadata_bytes;
    if (result.total_bytes > result.budget_bytes) {
        result.fallback_reason = GpuPaintSparseFallbackReason::TotalBudgetExceeded;
        return result;
    }
    result.supported = true;
    return result;
}

struct GpuPaintSparseCpuPoolSnapshot {
    size_t   capacity = 0u;
    size_t   free_count = 0u;
    uint32_t pending_request_count = 0u;
    uint32_t allocation_count = 0u;
    uint32_t allocation_failure_count = 0u;
};

// CPU reference for the GPU allocator protocol. It is deliberately separate
// from committed SurfacePaintStore state and exists to prove CAS uniqueness,
// parent-state inheritance, exhaustion, and generation checks without requiring
// an OpenGL context. allocate_for_parent() atomically changes one parent tag
// from Uniform to Allocating; only that winner consumes a free slot. A caller
// seeing Allocating receives Deferred and must retry in a later dispatch.
class GpuPaintSparseCpuPool {
public:
    bool initialize(size_t capacity);

    GpuPaintSparseAllocationResult allocate_for_parent(
        std::atomic<uint32_t>& parent_tag,
        uint32_t               parent_state);

    // Release is used by cancel/fault-injection tests. Normal P2B-W2 strokes
    // only grow; checkpoint/reclaim policy belongs to a later package.
    bool release(const GpuPaintSparseChildHandle& handle);

    bool read_block(
        const GpuPaintSparseChildHandle& handle,
        GpuPaintSparseChildBlock&        block) const;

    GpuPaintSparseCpuPoolSnapshot snapshot() const;

private:
    struct Slot {
        GpuPaintSparseChildBlock block;
        uint32_t                 next_free = kGpuPaintSparseInvalidSlot;
        uint32_t                 generation = kGpuPaintSparseInvalidGeneration;
        bool                     in_use = false;
    };

    mutable std::mutex m_mutex;
    std::vector<Slot>  m_slots;
    uint32_t           m_free_head = kGpuPaintSparseInvalidSlot;
    uint32_t           m_pending_request_count = 0u;
    uint32_t           m_allocation_count = 0u;
    uint32_t           m_allocation_failure_count = 0u;
};

inline bool GpuPaintSparseCpuPool::initialize(size_t capacity)
{
    if (capacity > static_cast<size_t>(std::numeric_limits<uint32_t>::max()))
        return false;

    std::lock_guard<std::mutex> lock(m_mutex);
    m_slots.clear();
    m_slots.resize(capacity);
    m_free_head = capacity == 0u ? kGpuPaintSparseInvalidSlot : 0u;
    m_pending_request_count = 0u;
    m_allocation_count = 0u;
    m_allocation_failure_count = 0u;
    for (size_t idx = 0; idx < capacity; ++idx) {
        Slot& slot = m_slots[idx];
        slot.block = GpuPaintSparseChildBlock {};
        slot.next_free = idx + 1u < capacity ? static_cast<uint32_t>(idx + 1u) : kGpuPaintSparseInvalidSlot;
        slot.generation = kGpuPaintSparseInvalidGeneration;
        slot.in_use = false;
    }
    return true;
}

inline GpuPaintSparseAllocationResult GpuPaintSparseCpuPool::allocate_for_parent(
    std::atomic<uint32_t>& parent_tag,
    uint32_t               parent_state)
{
    uint32_t expected = static_cast<uint32_t>(GpuPaintSparseResidency::Uniform);
    if (!parent_tag.compare_exchange_strong(
            expected,
            static_cast<uint32_t>(GpuPaintSparseResidency::Allocating),
            std::memory_order_acq_rel,
            std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (expected == static_cast<uint32_t>(GpuPaintSparseResidency::Allocating))
            ++m_pending_request_count;
        return {
            expected == static_cast<uint32_t>(GpuPaintSparseResidency::Ready) ?
                GpuPaintSparseAllocationStatus::AlreadyReady :
                GpuPaintSparseAllocationStatus::Deferred,
            GpuPaintSparseChildHandle {}
        };
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_free_head == kGpuPaintSparseInvalidSlot) {
        ++m_pending_request_count;
        ++m_allocation_failure_count;
        parent_tag.store(
            static_cast<uint32_t>(GpuPaintSparseResidency::Uniform),
            std::memory_order_release);
        return { GpuPaintSparseAllocationStatus::PoolExhausted, GpuPaintSparseChildHandle {} };
    }

    const uint32_t slot_index = m_free_head;
    Slot& slot = m_slots[slot_index];
    m_free_head = slot.next_free;
    slot.next_free = kGpuPaintSparseInvalidSlot;
    slot.in_use = true;
    slot.generation = slot.generation + 1u;
    if (slot.generation == kGpuPaintSparseInvalidGeneration)
        slot.generation = 1u;
    for (GpuPaintSparseNode& child : slot.block.children) {
        child = GpuPaintSparseNode {};
        child.state = parent_state;
    }
    ++m_allocation_count;

    // Release publication mirrors memoryBarrierBuffer() followed by READY in
    // the shader: payload and generation become visible before the parent tag.
    parent_tag.store(
        static_cast<uint32_t>(GpuPaintSparseResidency::Ready),
        std::memory_order_release);
    return {
        GpuPaintSparseAllocationStatus::Allocated,
        GpuPaintSparseChildHandle { slot_index, slot.generation }
    };
}

inline bool GpuPaintSparseCpuPool::release(const GpuPaintSparseChildHandle& handle)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!gpu_paint_sparse_child_handle_is_valid(handle) || handle.slot >= m_slots.size())
        return false;
    Slot& slot = m_slots[handle.slot];
    if (!slot.in_use || slot.generation != handle.generation)
        return false;
    slot.in_use = false;
    slot.block = GpuPaintSparseChildBlock {};
    slot.next_free = m_free_head;
    m_free_head = handle.slot;
    return true;
}

inline bool GpuPaintSparseCpuPool::read_block(
    const GpuPaintSparseChildHandle& handle,
    GpuPaintSparseChildBlock&        block) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!gpu_paint_sparse_child_handle_is_valid(handle) || handle.slot >= m_slots.size())
        return false;
    const Slot& slot = m_slots[handle.slot];
    if (!slot.in_use || slot.generation != handle.generation)
        return false;
    block = slot.block;
    return true;
}

inline GpuPaintSparseCpuPoolSnapshot GpuPaintSparseCpuPool::snapshot() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    size_t free_count = 0u;
    for (const Slot& slot : m_slots)
        free_count += slot.in_use ? 0u : 1u;
    return {
        m_slots.size(),
        free_count,
        m_pending_request_count,
        m_allocation_count,
        m_allocation_failure_count
    };
}

// Reset-stable, non-owning Phase-0 link. Sparse resource release assigns a
// default resource record; ignoring a null source here preserves the enclosing
// owner across that reset. Standalone resources start and remain null.
struct GpuPaintSparsePhase0OwnerLink {
    const GpuPaintMeshResources* value = nullptr;

    GpuPaintSparsePhase0OwnerLink() = default;
    GpuPaintSparsePhase0OwnerLink(const GpuPaintMeshResources* owner) : value(owner) {}
    GpuPaintSparsePhase0OwnerLink& operator=(
        const GpuPaintSparsePhase0OwnerLink& other) noexcept
    {
        if (other.value != nullptr)
            value = other.value;
        return *this;
    }
    operator const GpuPaintMeshResources*() const noexcept { return value; }
};

// Phase 0 is the sole owner of root_link_ssbo and child_block_pool_ssbo. The
// remaining GL names are borrowed from the colocated legacy-compatible resource
// record and are zeroed, never deleted, by sparse release. P2B-W2 creates the
// fixed root-link, child-block, and allocator-metadata SSBOs under this owner.
struct GpuPaintSparseDomainResources {
    // Non-owning link to the enclosing Phase-0 resource. Embedded resources set
    // it explicitly at construction; standalone test/resources leave it null.
    // Borrowers may read immutable qualification evidence only and must never
    // mutate or release the pointed-to record.
    GpuPaintSparsePhase0OwnerLink phase0_owner;
    uint32_t                     abi_version = kGpuPaintSparseAbiVersion;
    uint64_t                     mesh_revision = 0u;
    uint64_t                     domain_revision = 0u;
    size_t                       root_count = 0u;
    // Capacity is fixed for this resource lifetime. It is a physical page limit,
    // not a logical key and not a persistence/undo identity.
    size_t                       admission_child_block_capacity = 0u;
    size_t                       child_block_capacity = 0u;
    size_t                       pool_metadata_bytes = 0u;
    bool                         contract_initialized = false;
    bool                         resident = false;
    GpuPaintSparseGlCapabilities capabilities;
    GpuPaintSparseAdmission      admission;
    GpuPaintSparseMemoryTelemetry telemetry;
    GLuint                       root_link_ssbo = 0u;
    GLuint                       child_block_pool_ssbo = 0u;
    GLuint                       pool_metadata_ssbo = 0u;
    GLuint                       borrowed_root_state_buffer = 0u;
    GLuint                       borrowed_source_position_buffer = 0u;
    GLuint                       borrowed_source_facet_index_buffer = 0u;
    GLuint                       borrowed_source_facet_normal_ssbo = 0u;
    GLuint                       borrowed_facet_neighbor_ssbo = 0u;
};

// Non-owning stroke/render view. Clearing or destroying a view never deletes GL
// names; its validity is bounded by the owning Phase 0 resource revisions. The
// owner back-reference exists only so a failed Shadow reset can persistently
// quarantine the exact Phase-0 allocation that may now be partially reset. It is
// valid because Phase 1 views are released before their Phase 0 owners, may be
// dereferenced only on the GUI/GL thread, and never transfers deletion authority.
struct GpuPaintSparseDomainView {
    GpuPaintSparseDomainResources* owner = nullptr;
    const GpuPaintMeshResources* phase0_owner = nullptr;
    uint32_t abi_version = 0u;
    uint64_t mesh_revision = 0u;
    uint64_t domain_revision = 0u;
    size_t   root_count = 0u;
    size_t   child_block_capacity = 0u;
    uint64_t admission_budget_bytes = kGpuPaintSparseDefaultBudgetBytes;
    bool     admission_supported = false;
    GpuPaintSparseFallbackReason fallback_reason = GpuPaintSparseFallbackReason::None;
    GpuPaintSparseMemoryTelemetry telemetry;
    bool     resident = false;
    GLuint   root_link_ssbo = 0u;
    GLuint   child_block_pool_ssbo = 0u;
    GLuint   pool_metadata_ssbo = 0u;
    GLuint   root_state_buffer = 0u;
};

inline GpuPaintSparseDomainView gpu_paint_sparse_borrow_view(GpuPaintSparseDomainResources& resources)
{
    GpuPaintSparseDomainView view;
    view.owner = &resources;
    view.phase0_owner = resources.phase0_owner;
    view.abi_version = resources.abi_version;
    view.mesh_revision = resources.mesh_revision;
    view.domain_revision = resources.domain_revision;
    view.root_count = resources.root_count;
    view.child_block_capacity = resources.child_block_capacity;
    view.admission_budget_bytes = resources.admission.budget_bytes;
    view.admission_supported = resources.admission.supported;
    view.fallback_reason = resources.admission.fallback_reason;
    view.telemetry = resources.telemetry;
    view.resident = resources.resident;
    view.root_link_ssbo = resources.root_link_ssbo;
    view.child_block_pool_ssbo = resources.child_block_pool_ssbo;
    view.pool_metadata_ssbo = resources.pool_metadata_ssbo;
    view.root_state_buffer = resources.borrowed_root_state_buffer;
    return view;
}

// Disables a Shadow allocation after a reset or GL synchronization failure.
// The GUI thread first disables the local view, then marks the Phase-0 owner
// non-resident only when revisions, dimensions, and all sparse-owned GL names
// still match. A stale view therefore cannot quarantine a replacement resource.
// This metadata-only operation never deletes GL objects and never changes the
// authoritative Legacy paint route. True means the matching owner was disabled.
inline bool gpu_paint_sparse_quarantine_shadow_allocation(GpuPaintSparseDomainView& view)
{
    GpuPaintSparseDomainResources* owner = view.owner;
    view.resident = false;
    if (owner == nullptr)
        return false;
    const bool same_allocation =
        owner->abi_version == view.abi_version &&
        owner->mesh_revision == view.mesh_revision &&
        owner->domain_revision == view.domain_revision &&
        owner->root_count == view.root_count &&
        owner->child_block_capacity == view.child_block_capacity &&
        owner->root_link_ssbo == view.root_link_ssbo &&
        owner->child_block_pool_ssbo == view.child_block_pool_ssbo &&
        owner->pool_metadata_ssbo == view.pool_metadata_ssbo;
    if (!same_allocation)
        return false;
    // Metadata publication is confined to the GUI thread. GL names remain owned
    // and are deleted or transactionally replaced by Phase 0; only future
    // sparse borrowers are denied access to this possibly partial allocation.
    owner->resident = false;
    return true;
}

// Captures limits from the current GL context without creating resources.
GpuPaintSparseGlCapabilities gpu_paint_sparse_capture_gl_capabilities();

// Initializes the fixed W2 pool on the current GL context. Existing sparse-owned
// names are released first, then root links, child payloads, and allocator
// metadata are created as one transaction. Any failure releases every new name,
// leaves resident=false, and preserves the legacy route. The pool capacity is a
// physical limit only; it never enters logical persistence or undo identity.
void gpu_paint_sparse_initialize_contract(
    GpuPaintSparseDomainResources& resources,
    uint64_t                       mesh_revision,
    uint64_t                       domain_revision,
    size_t                         root_count,
    size_t                         child_block_capacity,
    GLuint                         borrowed_root_state_buffer,
    GLuint                         borrowed_source_position_buffer,
    GLuint                         borrowed_source_facet_index_buffer,
    GLuint                         borrowed_source_facet_normal_ssbo,
    GLuint                         borrowed_facet_neighbor_ssbo);

// Deletes sparse-owned GL names in dependency order (child pool, then root links)
// and clears borrowed names. Repeated calls are idempotent. The owning legacy
// buffers must be released only after this function returns.
void gpu_paint_sparse_release_resources(GpuPaintSparseDomainResources& resources);

// Dispatches the bounded allocator shader for one root frontier. The caller
// owns program compilation and must bind the application GL context. This helper
// binds root links, child blocks, metadata, and the borrowed root-state buffer,
// launches one non-recursive pass, issues a shader-storage barrier, and unbinds.
// It does not activate sparse rendering or commit; later packages decide when
// to call it. Returns false without mutation when admission or pool readiness is
// unavailable.
bool gpu_paint_sparse_dispatch_allocation(
    const GpuPaintSparseDomainResources& resources,
    GLuint                              compute_program,
    GLuint                              root_state_buffer,
    GLuint                              request_buffer,
    uint32_t                            request_count);

// Starts or ends one non-authoritative P3-W4 Shadow allocation epoch. The view
// borrows Phase-0-owned GL names; this function neither deletes nor replaces
// them. It requires the GUI render thread, a current GL context, and exclusive
// access from sparse lookup/classify/render consumers. Roots are first cleared
// to Uniform/invalid handles, then slot free-list metadata and the header are
// rebuilt by two bounded allocator-shader dispatches with explicit buffer
// barriers; the slot pass is rejected when its X group count exceeds the
// current context limit. Slot generations survive the reset, while stale child
// payload is unreachable and will be fully initialized before any later READY publish.
// False means the caller must call gpu_paint_sparse_quarantine_shadow_allocation()
// and keep Legacy authoritative because allocator residency may be only partially
// reset. The reset checks each GL publication stage and never publishes a rebuilt
// header after the slot-reset dispatch reports an error.
bool gpu_paint_sparse_reset_shadow_allocation(
    const GpuPaintSparseDomainView& view,
    GLuint compute_program);

} // namespace Slic3r::GUI

#endif // slic3r_GUI_GpuPaintSparseDomain_hpp_
