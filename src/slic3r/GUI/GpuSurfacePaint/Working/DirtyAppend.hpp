#ifndef slic3r_GUI_GpuPaintDirtyAppend_hpp_
#define slic3r_GUI_GpuPaintDirtyAppend_hpp_

// Module contract:
// Defines the wire-level counter slots and ownership states used by the legacy
// GPU dirty append buffers. It also provides a context-free CPU reference for
// concurrency tests. The reference mirrors shader claim/reserve/publish ordering;
// it does not allocate OpenGL resources or participate in production dispatch.

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <vector>

namespace Slic3r::GUI {

// Index entries progress monotonically through INVALID -> CLAIMED -> final slot.
// CLAIMED is never a valid append offset and must not be consumed as payload.
inline constexpr uint32_t kGpuPaintDirtySlotInvalid = std::numeric_limits<uint32_t>::max();
inline constexpr uint32_t kGpuPaintDirtySlotClaimed = kGpuPaintDirtySlotInvalid - 1u;

// This order is the C++ authority for the shared counter SSBO. GLSL receives the
// P0-W1 slots as compile definitions when the state-write program is initialized.
// Existing coverage shaders retain their established indices 0 through 13.
// Slot 1 is the covered domain-cell queue length, not a unique source-facet
// count. The distinction matters whenever one facet owns multiple micro-cells.
enum class GpuPaintCounterSlot : size_t {
    CandidateChunkCount = 0,
    CoveredDomainCellCount,
    DirtyFacetCount,
    DirtyDomainCellCount,
    RegionVisitedFacetCount,
    RegionFrontierStepCount,
    RegionAcceptedFacetCount,
    CoverageBoundaryTestCellCount,
    CoverageBoundaryRejectedCellCount,
    RegionRejectedCellCount,
    RegionCrossFacetAcceptedCount,
    RegionCrossFacetRejectedCount,
    CoverageWeightedAcceptedCellCount,
    CoverageWeightedRejectedCellCount,
    DirtyFacetOverflowCount,
    DirtyDomainCellOverflowCount,
    DirtyFacetClaimConflictCount,
    DirtyDomainCellClaimConflictCount,
    Count
};

constexpr size_t gpu_paint_counter_slot(GpuPaintCounterSlot slot)
{
    return static_cast<size_t>(slot);
}

inline constexpr size_t kGpuPaintCounterSlotCount = gpu_paint_counter_slot(GpuPaintCounterSlot::Count);

// These assertions intentionally match the literals injected into the shader.
// A counter reorder therefore fails the C++ build until the wire contract and
// shader definitions are reviewed together.
static_assert(gpu_paint_counter_slot(GpuPaintCounterSlot::CoveredDomainCellCount) == 1);
static_assert(gpu_paint_counter_slot(GpuPaintCounterSlot::DirtyFacetCount) == 2);
static_assert(gpu_paint_counter_slot(GpuPaintCounterSlot::DirtyDomainCellCount) == 3);
static_assert(gpu_paint_counter_slot(GpuPaintCounterSlot::DirtyFacetOverflowCount) == 14);
static_assert(gpu_paint_counter_slot(GpuPaintCounterSlot::DirtyDomainCellOverflowCount) == 15);
static_assert(gpu_paint_counter_slot(GpuPaintCounterSlot::DirtyFacetClaimConflictCount) == 16);
static_assert(gpu_paint_counter_slot(GpuPaintCounterSlot::DirtyDomainCellClaimConflictCount) == 17);
static_assert(kGpuPaintCounterSlotCount == 18);

enum class GpuPaintDirtyClaimStatus : uint8_t {
    Owner,
    Published,
    ClaimConflict,
    Overflow,
    InvalidKey
};

// A claim is an ephemeral reference-model ticket. Only an Owner ticket may be
// published. Published tickets expose the stable slot; conflict/overflow tickets
// deliberately expose no consumable slot.
struct GpuPaintDirtyClaim {
    GpuPaintDirtyClaimStatus status = GpuPaintDirtyClaimStatus::InvalidKey;
    uint32_t                 key = kGpuPaintDirtySlotInvalid;
    uint32_t                 slot = kGpuPaintDirtySlotInvalid;
};

// Thread-safe CPU model of the shader protocol. Tests may split claim() and
// publish() to force contested interleavings, or use append() for concurrent
// stress. A successful owner increments the reservation counter exactly once;
// duplicate and conflicting callers never decrement it.
class GpuPaintDirtyAppendReference
{
public:
    GpuPaintDirtyAppendReference(size_t key_count, uint32_t capacity)
        : m_key_count(key_count)
        , m_capacity(capacity)
        , m_indices(key_count == 0 ? nullptr : std::make_unique<std::atomic<uint32_t>[]>(key_count))
        , m_payload(capacity, kGpuPaintDirtySlotInvalid)
    {
        for (size_t idx = 0; idx < m_key_count; ++idx)
            m_indices[idx].store(kGpuPaintDirtySlotInvalid, std::memory_order_relaxed);
    }

    GpuPaintDirtyAppendReference(const GpuPaintDirtyAppendReference&) = delete;
    GpuPaintDirtyAppendReference& operator=(const GpuPaintDirtyAppendReference&) = delete;

    // Atomically elects at most one owner for key. Seeing CLAIMED is observable
    // contention, while seeing a final slot is a completed duplicate append.
    GpuPaintDirtyClaim claim(uint32_t key)
    {
        if (static_cast<size_t>(key) >= m_key_count)
            return { GpuPaintDirtyClaimStatus::InvalidKey, key, kGpuPaintDirtySlotInvalid };

        uint32_t expected = kGpuPaintDirtySlotInvalid;
        if (m_indices[key].compare_exchange_strong(
                expected,
                kGpuPaintDirtySlotClaimed,
                std::memory_order_acq_rel,
                std::memory_order_acquire))
            return { GpuPaintDirtyClaimStatus::Owner, key, kGpuPaintDirtySlotInvalid };

        if (expected == kGpuPaintDirtySlotClaimed) {
            m_claim_conflict_count.fetch_add(1u, std::memory_order_relaxed);
            return { GpuPaintDirtyClaimStatus::ClaimConflict, key, kGpuPaintDirtySlotInvalid };
        }

        return { GpuPaintDirtyClaimStatus::Published, key, expected };
    }

    // Reserves a compact append slot, writes the payload, then release-publishes
    // the final slot. Overflow leaves the key CLAIMED so no caller can mistake a
    // capacity failure for a complete record; the nonzero overflow counter makes
    // the entire modeled result invalid.
    GpuPaintDirtyClaim publish(GpuPaintDirtyClaim owner)
    {
        if (owner.status != GpuPaintDirtyClaimStatus::Owner)
            return owner;

        const uint32_t slot = m_reserved_count.fetch_add(1u, std::memory_order_relaxed);
        if (slot >= m_capacity) {
            m_overflow_count.fetch_add(1u, std::memory_order_relaxed);
            owner.status = GpuPaintDirtyClaimStatus::Overflow;
            return owner;
        }

        m_payload[slot] = owner.key;
        std::atomic_thread_fence(std::memory_order_release);
        m_indices[owner.key].store(slot, std::memory_order_release);
        owner.status = GpuPaintDirtyClaimStatus::Published;
        owner.slot = slot;
        return owner;
    }

    GpuPaintDirtyClaim append(uint32_t key)
    {
        GpuPaintDirtyClaim result = claim(key);
        return result.status == GpuPaintDirtyClaimStatus::Owner ? publish(result) : result;
    }

    uint32_t reserved_count() const { return m_reserved_count.load(std::memory_order_acquire); }
    uint32_t overflow_count() const { return m_overflow_count.load(std::memory_order_acquire); }
    uint32_t claim_conflict_count() const { return m_claim_conflict_count.load(std::memory_order_acquire); }

    uint32_t index(uint32_t key) const
    {
        return static_cast<size_t>(key) < m_key_count ?
            m_indices[key].load(std::memory_order_acquire) : kGpuPaintDirtySlotInvalid;
    }

    // Call only after worker threads have joined. Slots below min(count, capacity)
    // are expected to be fully published when overflow is zero.
    std::vector<uint32_t> payload_snapshot() const
    {
        const size_t readable_count = std::min<size_t>(reserved_count(), m_payload.size());
        return std::vector<uint32_t>(m_payload.begin(), m_payload.begin() + readable_count);
    }

private:
    size_t                                   m_key_count = 0;
    uint32_t                                 m_capacity = 0;
    std::unique_ptr<std::atomic<uint32_t>[]> m_indices;
    std::vector<uint32_t>                    m_payload;
    std::atomic<uint32_t>                    m_reserved_count { 0u };
    std::atomic<uint32_t>                    m_overflow_count { 0u };
    std::atomic<uint32_t>                    m_claim_conflict_count { 0u };
};

} // namespace Slic3r::GUI

#endif // slic3r_GUI_GpuPaintDirtyAppend_hpp_
