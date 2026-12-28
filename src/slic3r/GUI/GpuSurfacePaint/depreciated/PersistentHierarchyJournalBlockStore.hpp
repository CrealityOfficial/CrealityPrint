#ifndef slic3r_GUI_GpuPaintPersistentHierarchyJournalBlockStore_hpp_
#define slic3r_GUI_GpuPaintPersistentHierarchyJournalBlockStore_hpp_

#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace Slic3r::GUI {

// Versioned CPU owner for the streaming GPU authority journal. Version 1
// established transaction/snapshot lifetime while every block still named a
// legacy external GL buffer. Version 2 adds immutable host-owned payloads: a
// checkpoint can seal its already-validated active journal, publish an empty
// GPU tail, and retire the old GL allocation without losing commit evidence.
// Version 3 exposes chronological, read-only payload block visitation. Final
// authority preparation can now fold first-before/latest-after values directly
// from immutable blocks without allocating a second whole-stroke raw vector.
// Version 4 can retire raw payload after an ordered private-next worker has
// verified and retained its exact logical chain. Snapshot byte counts remain
// immutable evidence; stats report the payload still physically owned.
// The Store intentionally remains GL-free so its payload survives context-local
// working-set retirement and can be consumed incrementally at the final
// authority boundary.
inline constexpr uint32_t kGpuPaintPersistentHierarchyJournalBlockStoreVersion =
    4u;
inline constexpr uint32_t kGpuPaintPersistentHierarchyJournalInvalidSlot =
    std::numeric_limits<uint32_t>::max();

enum class GpuPaintPersistentHierarchyJournalStoreResult : uint8_t {
    Success = 0u,
    InvalidArgument,
    TransactionAlreadyOpen,
    TransactionNotOpen,
    TransactionMismatch,
    InvalidBlock,
    InvalidSnapshot,
    ReferenceOverflow,
    ArithmeticOverflow,
    AllocationFailed,
    PayloadUnavailable,
    ConsumerRejected
};

const char* gpu_paint_persistent_hierarchy_journal_store_result_name(
    GpuPaintPersistentHierarchyJournalStoreResult result);

enum class GpuPaintPersistentHierarchyJournalTransactionState : uint8_t {
    Empty = 0u,
    Open,
    Sealed,
    Committed,
    Aborted
};

const char* gpu_paint_persistent_hierarchy_journal_transaction_state_name(
    GpuPaintPersistentHierarchyJournalTransactionState state);

enum class GpuPaintPersistentHierarchyJournalBlockState : uint8_t {
    Free = 0u,
    Sealed,
    RetirementPending
};

enum class GpuPaintPersistentHierarchyJournalBlockStorage : uint8_t {
    // The existing flat SSBO remains owned by WorkingRuntime. The Store records
    // its immutable publication lifetime but must never delete the GL name.
    LegacyFlatExternal = 0u,
    // Immutable bytes owned by the transaction Store. The corresponding GL
    // journal was publication-verified before this payload was copied, so later
    // checkpoints need only retain the bounded active GPU tail.
    StreamingOwned
};

struct GpuPaintPersistentHierarchyJournalTransactionIdentity {
    uint64_t stroke_id = 0u;
    uint64_t mesh_revision = 0u;
    uint64_t domain_revision = 0u;
    // Zero is the valid genesis authority revision before the first commit.
    // Stroke/mesh/domain identity still prevents cross-session aliasing.
    uint64_t base_commit_revision = 0u;
};

struct GpuPaintPersistentHierarchyJournalTransactionHandle {
    uint64_t id = 0u;
    uint32_t generation = 0u;

    bool valid() const { return id != 0u && generation != 0u; }
};

inline bool operator==(
    const GpuPaintPersistentHierarchyJournalTransactionHandle& lhs,
    const GpuPaintPersistentHierarchyJournalTransactionHandle& rhs)
{
    return lhs.id == rhs.id && lhs.generation == rhs.generation;
}

inline bool operator!=(
    const GpuPaintPersistentHierarchyJournalTransactionHandle& lhs,
    const GpuPaintPersistentHierarchyJournalTransactionHandle& rhs)
{
    return !(lhs == rhs);
}

struct GpuPaintPersistentHierarchyJournalBlockHandle {
    uint32_t slot = kGpuPaintPersistentHierarchyJournalInvalidSlot;
    uint32_t generation = 0u;
    uint32_t transaction_generation = 0u;

    bool valid() const
    {
        return slot != kGpuPaintPersistentHierarchyJournalInvalidSlot &&
               generation != 0u && transaction_generation != 0u;
    }
};

inline bool operator==(
    const GpuPaintPersistentHierarchyJournalBlockHandle& lhs,
    const GpuPaintPersistentHierarchyJournalBlockHandle& rhs)
{
    return lhs.slot == rhs.slot && lhs.generation == rhs.generation &&
           lhs.transaction_generation == rhs.transaction_generation;
}

struct GpuPaintPersistentHierarchyJournalSealedBlockInfo {
    GpuPaintPersistentHierarchyJournalBlockStorage storage =
        GpuPaintPersistentHierarchyJournalBlockStorage::LegacyFlatExternal;
    // GLuint is intentionally represented as a plain word here. The Store is
    // CPU-only and can therefore be tested without a GL context or GL headers.
    uint32_t storage_handle = 0u;
    uint32_t record_count = 0u;
    uint32_t record_capacity = 0u;
    uint32_t record_stride = 0u;
    uint64_t first_update_serial = 0u;
    uint64_t last_update_serial = 0u;
    uint64_t content_hash = 0u;
    // Required for StreamingOwned records and ignored for external GL blocks.
    // A zero-record marker may use a null pointer and zero bytes to advance the
    // immutable transaction serial without allocating payload storage.
    const void* record_data = nullptr;
    uint64_t record_data_bytes = 0u;
};

struct GpuPaintPersistentHierarchyJournalBlockDescriptor {
    GpuPaintPersistentHierarchyJournalBlockHandle handle;
    // One retained parent edge makes the block chain persistent: a snapshot
    // owns only its tail, and every predecessor stays alive through child
    // references. Fork and append are therefore O(1) regardless of stroke
    // length; retirement releases the parent edge only after the child epoch.
    GpuPaintPersistentHierarchyJournalBlockHandle parent;
    GpuPaintPersistentHierarchyJournalTransactionHandle transaction;
    GpuPaintPersistentHierarchyJournalBlockState state =
        GpuPaintPersistentHierarchyJournalBlockState::Free;
    GpuPaintPersistentHierarchyJournalBlockStorage storage =
        GpuPaintPersistentHierarchyJournalBlockStorage::LegacyFlatExternal;
    uint32_t storage_handle = 0u;
    uint32_t ordinal = 0u;
    uint32_t record_count = 0u;
    uint32_t record_capacity = 0u;
    uint32_t record_stride = 0u;
    uint32_t reference_count = 0u;
    uint32_t chain_block_count = 0u;
    uint64_t first_update_serial = 0u;
    uint64_t last_update_serial = 0u;
    uint64_t resident_bytes = 0u;
    // Logical payload size, unchanged after verified consumption.
    uint64_t host_bytes = 0u;
    bool payload_consumed = false;
    uint64_t chain_record_count = 0u;
    uint64_t chain_resident_bytes = 0u;
    uint64_t chain_host_bytes = 0u;
    uint64_t content_hash = 0u;
    uint64_t retire_after_epoch = 0u;
};

// Issued only after the private-next worker has validated and incorporated a
// publication-verified block. Never use a queued/speculative block as a receipt.
struct GpuPaintPersistentHierarchyJournalConsumedBlock {
    GpuPaintPersistentHierarchyJournalTransactionHandle transaction;
    GpuPaintPersistentHierarchyJournalBlockHandle block;
    uint32_t record_count = 0u;
    uint64_t last_update_serial = 0u;
};

// Borrowed only for the duration of one visit callback. The Store retains
// ownership, and the payload remains immutable. Keeping the callback ABI in
// bytes makes this GL-free owner independent of the concrete GPU record type.
struct GpuPaintPersistentHierarchyJournalPayloadBlockView {
    const void* records = nullptr;
    uint32_t record_count = 0u;
    uint32_t record_stride = 0u;
    uint32_t block_ordinal = 0u;
    uint64_t first_update_serial = 0u;
    uint64_t last_update_serial = 0u;
};

using GpuPaintPersistentHierarchyJournalPayloadBlockVisitor = bool (*)(
    const GpuPaintPersistentHierarchyJournalPayloadBlockView& block,
    void* context);

// A snapshot owns one reference to its tail; immutable parent edges retain the
// rest of the ordered chain. Copying it implicitly would corrupt the tail
// reference count, so snapshots are movable only; fork_snapshot() is the sole
// operation that creates another owner. Destruction deliberately performs no
// Store call because the Store may already have gone away during GL-context
// teardown. Owners must release or transfer snapshots explicitly while their
// Store is alive.
class GpuPaintPersistentHierarchyJournalBlockSnapshot
{
public:
    GpuPaintPersistentHierarchyJournalBlockSnapshot() = default;
    GpuPaintPersistentHierarchyJournalBlockSnapshot(
        const GpuPaintPersistentHierarchyJournalBlockSnapshot&) = delete;
    GpuPaintPersistentHierarchyJournalBlockSnapshot& operator=(
        const GpuPaintPersistentHierarchyJournalBlockSnapshot&) = delete;
    GpuPaintPersistentHierarchyJournalBlockSnapshot(
        GpuPaintPersistentHierarchyJournalBlockSnapshot&& other) noexcept;
    GpuPaintPersistentHierarchyJournalBlockSnapshot& operator=(
        GpuPaintPersistentHierarchyJournalBlockSnapshot&& other) noexcept;

    bool valid() const { return m_transaction.valid(); }
    size_t block_count() const { return m_block_count; }
    uint64_t record_count() const { return m_record_count; }
    uint64_t resident_bytes() const { return m_resident_bytes; }
    uint64_t host_bytes() const { return m_host_bytes; }
    uint64_t last_update_serial() const { return m_last_update_serial; }
    const GpuPaintPersistentHierarchyJournalTransactionHandle& transaction()
        const
    {
        return m_transaction;
    }

private:
    friend class GpuPaintPersistentHierarchyJournalBlockStore;

    void clear();

    GpuPaintPersistentHierarchyJournalTransactionHandle m_transaction;
    GpuPaintPersistentHierarchyJournalBlockHandle m_tail;
    uint32_t m_block_count = 0u;
    uint64_t m_record_count = 0u;
    uint64_t m_resident_bytes = 0u;
    uint64_t m_host_bytes = 0u;
    uint64_t m_last_update_serial = 0u;
};

struct GpuPaintPersistentHierarchyJournalBlockStoreStats {
    uint32_t slot_count = 0u;
    uint32_t free_slot_count = 0u;
    uint32_t sealed_block_count = 0u;
    uint32_t retirement_pending_block_count = 0u;
    uint64_t referenced_record_count = 0u;
    uint64_t unique_referenced_resident_bytes = 0u;
    uint64_t unique_referenced_host_bytes = 0u;
    uint64_t consumed_payload_bytes = 0u;
};

// Thread-confined metadata store. WorkingRuntime already enforces render-thread
// affinity, so atomics and locks would add cost without adding safety. Block
// handles are generation-qualified to prevent ABA when a retired slot is reused.
// retire_after_epoch remains an abstract publication epoch. Host payloads need
// no GL synchronization themselves, but delaying parent-edge release until the
// publication boundary keeps READY/CANDIDATE ownership transfers atomic and
// makes later GPU-backed Store variants obey the same lifetime contract.
class GpuPaintPersistentHierarchyJournalBlockStore
{
public:
    GpuPaintPersistentHierarchyJournalStoreResult begin_transaction(
        const GpuPaintPersistentHierarchyJournalTransactionIdentity& identity,
        GpuPaintPersistentHierarchyJournalTransactionHandle& out_transaction);

    GpuPaintPersistentHierarchyJournalStoreResult fork_snapshot(
        const GpuPaintPersistentHierarchyJournalBlockSnapshot& source,
        GpuPaintPersistentHierarchyJournalBlockSnapshot& out_snapshot);

    GpuPaintPersistentHierarchyJournalStoreResult append_sealed_block(
        const GpuPaintPersistentHierarchyJournalTransactionHandle& transaction,
        const GpuPaintPersistentHierarchyJournalSealedBlockInfo& info,
        GpuPaintPersistentHierarchyJournalBlockSnapshot& snapshot,
        GpuPaintPersistentHierarchyJournalBlockHandle* out_block = nullptr);

    // Frees storage, never identity/chain metadata. Once consumed, the caller
    // must finish through the verified private-next receipt or fail closed;
    // a full raw-payload replay is deliberately unavailable. Idempotent.
    GpuPaintPersistentHierarchyJournalStoreResult acknowledge_consumed_block(
        const GpuPaintPersistentHierarchyJournalConsumedBlock& receipt);
    bool requires_private_next_receipt() const { return m_consumed_payload_bytes != 0u; }

    GpuPaintPersistentHierarchyJournalStoreResult release_snapshot(
        GpuPaintPersistentHierarchyJournalBlockSnapshot& snapshot,
        uint64_t retire_after_epoch);

    // Visits host-owned blocks in chronological order. The chain handle array
    // is O(checkpoint count), while record payload remains zero-copy. A false
    // visitor result is reported distinctly so validation/chain rejection is
    // never confused with corrupt Store metadata.
    GpuPaintPersistentHierarchyJournalStoreResult visit_snapshot_payload(
        const GpuPaintPersistentHierarchyJournalBlockSnapshot& snapshot,
        uint32_t expected_record_stride,
        GpuPaintPersistentHierarchyJournalPayloadBlockVisitor visitor,
        void* context) const;

    GpuPaintPersistentHierarchyJournalStoreResult seal_transaction(
        const GpuPaintPersistentHierarchyJournalBlockSnapshot& authority,
        uint64_t final_update_serial);
    GpuPaintPersistentHierarchyJournalStoreResult commit_transaction(
        const GpuPaintPersistentHierarchyJournalTransactionHandle& transaction);
    GpuPaintPersistentHierarchyJournalStoreResult abort_transaction(
        const GpuPaintPersistentHierarchyJournalTransactionHandle& transaction);

    void collect_retired(uint64_t completed_epoch);
    void reset();

    bool snapshot_is_valid(
        const GpuPaintPersistentHierarchyJournalBlockSnapshot& snapshot) const;
    const GpuPaintPersistentHierarchyJournalBlockDescriptor* descriptor(
        GpuPaintPersistentHierarchyJournalBlockHandle handle) const;
    GpuPaintPersistentHierarchyJournalTransactionState transaction_state() const
    {
        return m_transaction_state;
    }
    const GpuPaintPersistentHierarchyJournalTransactionHandle& transaction()
        const
    {
        return m_transaction;
    }
    const GpuPaintPersistentHierarchyJournalTransactionIdentity& identity() const
    {
        return m_identity;
    }
    GpuPaintPersistentHierarchyJournalBlockStoreStats stats() const;

private:
    struct BlockSlot {
        GpuPaintPersistentHierarchyJournalBlockDescriptor descriptor;
        uint32_t generation = 0u;
        SurfacePaintHostVector<std::byte, SurfacePaintHostMemoryKind::Journal> owned_payload;
    };

    bool transaction_matches(
        const GpuPaintPersistentHierarchyJournalTransactionHandle& transaction)
        const;
    GpuPaintPersistentHierarchyJournalBlockDescriptor* mutable_descriptor(
        GpuPaintPersistentHierarchyJournalBlockHandle handle);
    GpuPaintPersistentHierarchyJournalStoreResult release_block_reference(
        GpuPaintPersistentHierarchyJournalBlockHandle handle,
        uint64_t retire_after_epoch);
    void mark_retirement_pending(
        GpuPaintPersistentHierarchyJournalBlockDescriptor& block,
        uint64_t retire_after_epoch);

    uint64_t m_next_transaction_id = 1u;
    uint32_t m_next_transaction_generation = 1u;
    uint32_t m_next_block_ordinal = 0u;
    uint32_t m_sealed_block_count = 0u;
    uint32_t m_retirement_pending_block_count = 0u;
    uint64_t m_referenced_record_count = 0u;
    uint64_t m_unique_referenced_resident_bytes = 0u;
    uint64_t m_unique_referenced_host_bytes = 0u;
    uint64_t m_consumed_payload_bytes = 0u;
    uint64_t m_final_update_serial = 0u;
    GpuPaintPersistentHierarchyJournalTransactionHandle m_transaction;
    GpuPaintPersistentHierarchyJournalTransactionIdentity m_identity;
    GpuPaintPersistentHierarchyJournalTransactionState m_transaction_state =
        GpuPaintPersistentHierarchyJournalTransactionState::Empty;
    std::vector<BlockSlot> m_slots;
    std::vector<uint32_t> m_free_slots;
    // Only zero-reference tails enter this queue. Collection therefore scales
    // with actual retirements instead of rescanning every live block whenever
    // the working ping-pong candidate changes.
    std::vector<GpuPaintPersistentHierarchyJournalBlockHandle>
        m_retirement_queue;
    std::vector<GpuPaintPersistentHierarchyJournalBlockHandle>
        m_collection_stack;
};

} // namespace Slic3r::GUI

#endif // slic3r_GUI_GpuPaintPersistentHierarchyJournalBlockStore_hpp_
