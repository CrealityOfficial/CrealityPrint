#include "PersistentHierarchyJournalBlockStore.hpp"

#include <algorithm>
#include <cstring>
#include <new>

namespace Slic3r::GUI {
namespace {

bool checked_add(uint64_t lhs, uint64_t rhs, uint64_t& out)
{
    if (rhs > std::numeric_limits<uint64_t>::max() - lhs)
        return false;
    out = lhs + rhs;
    return true;
}

bool checked_multiply(uint64_t lhs, uint64_t rhs, uint64_t& out)
{
    if (lhs != 0u && rhs > std::numeric_limits<uint64_t>::max() / lhs)
        return false;
    out = lhs * rhs;
    return true;
}

} // namespace

const char* gpu_paint_persistent_hierarchy_journal_store_result_name(
    GpuPaintPersistentHierarchyJournalStoreResult result)
{
    switch (result) {
    case GpuPaintPersistentHierarchyJournalStoreResult::Success:
        return "success";
    case GpuPaintPersistentHierarchyJournalStoreResult::InvalidArgument:
        return "invalid_argument";
    case GpuPaintPersistentHierarchyJournalStoreResult::TransactionAlreadyOpen:
        return "transaction_already_open";
    case GpuPaintPersistentHierarchyJournalStoreResult::TransactionNotOpen:
        return "transaction_not_open";
    case GpuPaintPersistentHierarchyJournalStoreResult::TransactionMismatch:
        return "transaction_mismatch";
    case GpuPaintPersistentHierarchyJournalStoreResult::InvalidBlock:
        return "invalid_block";
    case GpuPaintPersistentHierarchyJournalStoreResult::InvalidSnapshot:
        return "invalid_snapshot";
    case GpuPaintPersistentHierarchyJournalStoreResult::ReferenceOverflow:
        return "reference_overflow";
    case GpuPaintPersistentHierarchyJournalStoreResult::ArithmeticOverflow:
        return "arithmetic_overflow";
    case GpuPaintPersistentHierarchyJournalStoreResult::AllocationFailed:
        return "allocation_failed";
    case GpuPaintPersistentHierarchyJournalStoreResult::PayloadUnavailable:
        return "payload_unavailable";
    case GpuPaintPersistentHierarchyJournalStoreResult::ConsumerRejected:
        return "consumer_rejected";
    }
    return "unknown";
}

const char* gpu_paint_persistent_hierarchy_journal_transaction_state_name(
    GpuPaintPersistentHierarchyJournalTransactionState state)
{
    switch (state) {
    case GpuPaintPersistentHierarchyJournalTransactionState::Empty:
        return "empty";
    case GpuPaintPersistentHierarchyJournalTransactionState::Open:
        return "open";
    case GpuPaintPersistentHierarchyJournalTransactionState::Sealed:
        return "sealed";
    case GpuPaintPersistentHierarchyJournalTransactionState::Committed:
        return "committed";
    case GpuPaintPersistentHierarchyJournalTransactionState::Aborted:
        return "aborted";
    }
    return "unknown";
}

GpuPaintPersistentHierarchyJournalBlockSnapshot::
    GpuPaintPersistentHierarchyJournalBlockSnapshot(
        GpuPaintPersistentHierarchyJournalBlockSnapshot&& other) noexcept
{
    *this = static_cast<
        GpuPaintPersistentHierarchyJournalBlockSnapshot&&>(other);
}

GpuPaintPersistentHierarchyJournalBlockSnapshot&
GpuPaintPersistentHierarchyJournalBlockSnapshot::operator=(
    GpuPaintPersistentHierarchyJournalBlockSnapshot&& other) noexcept
{
    if (this == &other)
        return *this;

    // The snapshot contains only scalar handles, so a compiler-generated move
    // would silently copy them and leave two apparent owners for one counted
    // tail reference. Explicitly clear the source to make READY/CANDIDATE/base
    // ownership transfers true steals. Callers must release a live destination
    // before replacing it, unless they immediately reset the containing Store;
    // the runtime does exactly that in its metadata-disable teardown path.
    m_transaction = other.m_transaction;
    m_tail = other.m_tail;
    m_block_count = other.m_block_count;
    m_record_count = other.m_record_count;
    m_resident_bytes = other.m_resident_bytes;
    m_host_bytes = other.m_host_bytes;
    m_last_update_serial = other.m_last_update_serial;
    other.clear();
    return *this;
}

void GpuPaintPersistentHierarchyJournalBlockSnapshot::clear()
{
    m_transaction = {};
    m_tail = {};
    m_block_count = 0u;
    m_record_count = 0u;
    m_resident_bytes = 0u;
    m_host_bytes = 0u;
    m_last_update_serial = 0u;
}

bool GpuPaintPersistentHierarchyJournalBlockStore::transaction_matches(
    const GpuPaintPersistentHierarchyJournalTransactionHandle& transaction)
    const
{
    return transaction.valid() && transaction == m_transaction;
}

GpuPaintPersistentHierarchyJournalBlockDescriptor*
GpuPaintPersistentHierarchyJournalBlockStore::mutable_descriptor(
    GpuPaintPersistentHierarchyJournalBlockHandle handle)
{
    if (!handle.valid() ||
        handle.transaction_generation != m_transaction.generation ||
        handle.slot >= m_slots.size())
        return nullptr;
    BlockSlot& slot = m_slots[handle.slot];
    if (slot.generation != handle.generation ||
        slot.descriptor.state ==
            GpuPaintPersistentHierarchyJournalBlockState::Free)
        return nullptr;
    return &slot.descriptor;
}

const GpuPaintPersistentHierarchyJournalBlockDescriptor*
GpuPaintPersistentHierarchyJournalBlockStore::descriptor(
    GpuPaintPersistentHierarchyJournalBlockHandle handle) const
{
    if (!handle.valid() ||
        handle.transaction_generation != m_transaction.generation ||
        handle.slot >= m_slots.size())
        return nullptr;
    const BlockSlot& slot = m_slots[handle.slot];
    if (slot.generation != handle.generation ||
        slot.descriptor.state ==
            GpuPaintPersistentHierarchyJournalBlockState::Free)
        return nullptr;
    return &slot.descriptor;
}

GpuPaintPersistentHierarchyJournalStoreResult
GpuPaintPersistentHierarchyJournalBlockStore::begin_transaction(
    const GpuPaintPersistentHierarchyJournalTransactionIdentity& identity,
    GpuPaintPersistentHierarchyJournalTransactionHandle& out_transaction)
{
    out_transaction = {};
    if (identity.stroke_id == 0u || identity.mesh_revision == 0u ||
        identity.domain_revision == 0u)
        return GpuPaintPersistentHierarchyJournalStoreResult::InvalidArgument;
    if (m_transaction_state ==
            GpuPaintPersistentHierarchyJournalTransactionState::Open ||
        m_transaction_state ==
            GpuPaintPersistentHierarchyJournalTransactionState::Sealed)
        return GpuPaintPersistentHierarchyJournalStoreResult::
            TransactionAlreadyOpen;

    // A new stroke cannot share blocks with a terminal transaction. Clearing
    // all slots here also makes an accidental cross-stroke handle fail by its
    // transaction generation even before a slot is reused.
    m_slots.clear();
    m_free_slots.clear();
    m_retirement_queue.clear();
    m_collection_stack.clear();
    m_next_block_ordinal = 0u;
    m_sealed_block_count = 0u;
    m_retirement_pending_block_count = 0u;
    m_referenced_record_count = 0u;
    m_unique_referenced_resident_bytes = 0u;
    m_unique_referenced_host_bytes = 0u;
    m_consumed_payload_bytes = 0u;
    m_final_update_serial = 0u;

    if (m_next_transaction_id == 0u)
        m_next_transaction_id = 1u;
    if (m_next_transaction_generation == 0u)
        m_next_transaction_generation = 1u;
    m_transaction.id = m_next_transaction_id++;
    m_transaction.generation = m_next_transaction_generation++;
    m_identity = identity;
    m_transaction_state =
        GpuPaintPersistentHierarchyJournalTransactionState::Open;
    out_transaction = m_transaction;
    return GpuPaintPersistentHierarchyJournalStoreResult::Success;
}

bool GpuPaintPersistentHierarchyJournalBlockStore::snapshot_is_valid(
    const GpuPaintPersistentHierarchyJournalBlockSnapshot& snapshot) const
{
    if (!snapshot.valid() || !transaction_matches(snapshot.m_transaction))
        return false;

    const auto* tail = descriptor(snapshot.m_tail);
    return snapshot.m_block_count != 0u && tail != nullptr &&
           tail->transaction == snapshot.m_transaction &&
           tail->state ==
               GpuPaintPersistentHierarchyJournalBlockState::Sealed &&
           tail->reference_count != 0u &&
           tail->chain_block_count == snapshot.m_block_count &&
           tail->chain_record_count == snapshot.m_record_count &&
           tail->chain_resident_bytes == snapshot.m_resident_bytes &&
           tail->chain_host_bytes == snapshot.m_host_bytes &&
           tail->last_update_serial == snapshot.m_last_update_serial;
}

GpuPaintPersistentHierarchyJournalStoreResult
GpuPaintPersistentHierarchyJournalBlockStore::fork_snapshot(
    const GpuPaintPersistentHierarchyJournalBlockSnapshot& source,
    GpuPaintPersistentHierarchyJournalBlockSnapshot& out_snapshot)
{
    if (out_snapshot.valid() || out_snapshot.block_count() != 0u)
        return GpuPaintPersistentHierarchyJournalStoreResult::InvalidArgument;
    if (!snapshot_is_valid(source))
        return GpuPaintPersistentHierarchyJournalStoreResult::InvalidSnapshot;

    auto* tail = mutable_descriptor(source.m_tail);
    if (tail == nullptr ||
        tail->reference_count == std::numeric_limits<uint32_t>::max())
        return GpuPaintPersistentHierarchyJournalStoreResult::
            ReferenceOverflow;
    ++tail->reference_count;

    out_snapshot.m_transaction = source.m_transaction;
    out_snapshot.m_tail = source.m_tail;
    out_snapshot.m_block_count = source.m_block_count;
    out_snapshot.m_record_count = source.m_record_count;
    out_snapshot.m_resident_bytes = source.m_resident_bytes;
    out_snapshot.m_host_bytes = source.m_host_bytes;
    out_snapshot.m_last_update_serial = source.m_last_update_serial;
    return GpuPaintPersistentHierarchyJournalStoreResult::Success;
}

GpuPaintPersistentHierarchyJournalStoreResult
GpuPaintPersistentHierarchyJournalBlockStore::append_sealed_block(
    const GpuPaintPersistentHierarchyJournalTransactionHandle& transaction,
    const GpuPaintPersistentHierarchyJournalSealedBlockInfo& info,
    GpuPaintPersistentHierarchyJournalBlockSnapshot& snapshot,
    GpuPaintPersistentHierarchyJournalBlockHandle* out_block)
{
    if (out_block != nullptr)
        *out_block = {};
    if (m_transaction_state !=
            GpuPaintPersistentHierarchyJournalTransactionState::Open)
        return GpuPaintPersistentHierarchyJournalStoreResult::
            TransactionNotOpen;
    if (!transaction_matches(transaction))
        return GpuPaintPersistentHierarchyJournalStoreResult::
            TransactionMismatch;
    if ((snapshot.valid() && !snapshot_is_valid(snapshot)) ||
        (snapshot.valid() && snapshot.transaction() != transaction) ||
        info.record_stride == 0u ||
        info.record_count > info.record_capacity ||
        info.first_update_serial == 0u ||
        info.last_update_serial < info.first_update_serial ||
        (snapshot.valid() &&
         (info.first_update_serial < snapshot.last_update_serial() ||
          info.last_update_serial < snapshot.last_update_serial())))
        return GpuPaintPersistentHierarchyJournalStoreResult::InvalidArgument;

    const bool legacy_external = info.storage ==
        GpuPaintPersistentHierarchyJournalBlockStorage::LegacyFlatExternal;
    const bool streaming_owned = info.storage ==
        GpuPaintPersistentHierarchyJournalBlockStorage::StreamingOwned;
    if (!legacy_external && !streaming_owned)
        return GpuPaintPersistentHierarchyJournalStoreResult::InvalidArgument;

    uint64_t record_bytes = 0u;
    if (!checked_multiply(info.record_count, info.record_stride,
                          record_bytes))
        return GpuPaintPersistentHierarchyJournalStoreResult::
            ArithmeticOverflow;
    const uint64_t host_payload_bytes = streaming_owned ? record_bytes : 0u;
    // vector::resize() and memcpy() consume size_t. Keep the narrowing check
    // next to the checked product so a 32-bit build can never accept metadata
    // that would wrap while allocating or copying the immutable payload.
    if (host_payload_bytes >
        static_cast<uint64_t>(std::numeric_limits<size_t>::max()))
        return GpuPaintPersistentHierarchyJournalStoreResult::
            ArithmeticOverflow;
    if ((legacy_external &&
         (info.storage_handle == 0u || info.record_data != nullptr ||
          info.record_data_bytes != 0u)) ||
        (streaming_owned &&
         (info.storage_handle != 0u ||
          info.record_data_bytes != host_payload_bytes ||
          (host_payload_bytes != 0u && info.record_data == nullptr))))
        return GpuPaintPersistentHierarchyJournalStoreResult::InvalidArgument;

    uint64_t resident_bytes = 0u;
    uint64_t snapshot_record_count = 0u;
    uint64_t snapshot_resident_bytes = 0u;
    uint64_t snapshot_host_bytes = 0u;
    uint64_t referenced_record_count = 0u;
    uint64_t unique_referenced_resident_bytes = 0u;
    uint64_t unique_referenced_host_bytes = 0u;
    if ((legacy_external &&
         !checked_multiply(info.record_capacity, info.record_stride,
                           resident_bytes)) ||
        !checked_add(snapshot.m_record_count, info.record_count,
                     snapshot_record_count) ||
        !checked_add(snapshot.m_resident_bytes, resident_bytes,
                     snapshot_resident_bytes) ||
        !checked_add(snapshot.m_host_bytes, host_payload_bytes,
                     snapshot_host_bytes) ||
        !checked_add(m_referenced_record_count, info.record_count,
                     referenced_record_count) ||
        !checked_add(m_unique_referenced_resident_bytes, resident_bytes,
                     unique_referenced_resident_bytes) ||
        !checked_add(m_unique_referenced_host_bytes, host_payload_bytes,
                     unique_referenced_host_bytes) ||
        snapshot.m_block_count == std::numeric_limits<uint32_t>::max() ||
        m_next_block_ordinal == std::numeric_limits<uint32_t>::max())
        return GpuPaintPersistentHierarchyJournalStoreResult::
            ArithmeticOverflow;

    uint32_t slot_index = 0u;
    bool new_slot = false;
    if (!m_free_slots.empty()) {
        slot_index = m_free_slots.back();
        m_free_slots.pop_back();
    } else {
        if (m_slots.size() >= kGpuPaintPersistentHierarchyJournalInvalidSlot)
            return GpuPaintPersistentHierarchyJournalStoreResult::
                ArithmeticOverflow;
        slot_index = static_cast<uint32_t>(m_slots.size());
        try {
            m_slots.emplace_back();
        } catch (const std::bad_alloc&) {
            return GpuPaintPersistentHierarchyJournalStoreResult::
                AllocationFailed;
        }
        new_slot = true;
    }

    BlockSlot& slot = m_slots[slot_index];
    try {
        slot.owned_payload.resize(
            static_cast<size_t>(host_payload_bytes));
    } catch (const std::bad_alloc&) {
        // A reused index came from pop_back(), so putting it back cannot grow
        // the free-list allocation. A freshly appended slot has no published
        // handle and can be removed outright, keeping failure atomic.
        if (new_slot)
            m_slots.pop_back();
        else
            m_free_slots.push_back(slot_index);
        return GpuPaintPersistentHierarchyJournalStoreResult::AllocationFailed;
    }
    if (host_payload_bytes != 0u)
        std::memcpy(slot.owned_payload.data(), info.record_data,
                    static_cast<size_t>(host_payload_bytes));
    ++slot.generation;
    if (slot.generation == 0u)
        ++slot.generation;
    GpuPaintPersistentHierarchyJournalBlockDescriptor block;
    block.handle = {slot_index, slot.generation, transaction.generation};
    block.parent = snapshot.m_tail;
    block.transaction = transaction;
    block.state = GpuPaintPersistentHierarchyJournalBlockState::Sealed;
    block.storage = info.storage;
    block.storage_handle = info.storage_handle;
    block.ordinal = m_next_block_ordinal++;
    block.record_count = info.record_count;
    block.record_capacity = info.record_capacity;
    block.record_stride = info.record_stride;
    block.reference_count = 1u;
    block.chain_block_count = snapshot.m_block_count + 1u;
    block.first_update_serial = info.first_update_serial;
    block.last_update_serial = info.last_update_serial;
    block.resident_bytes = resident_bytes;
    block.host_bytes = host_payload_bytes;
    block.chain_record_count = snapshot_record_count;
    block.chain_resident_bytes = snapshot_resident_bytes;
    block.chain_host_bytes = snapshot_host_bytes;
    block.content_hash = info.content_hash;
    slot.descriptor = block;
    ++m_sealed_block_count;
    m_referenced_record_count = referenced_record_count;
    m_unique_referenced_resident_bytes =
        unique_referenced_resident_bytes;
    m_unique_referenced_host_bytes = unique_referenced_host_bytes;

    if (!snapshot.valid())
        snapshot.m_transaction = transaction;
    // The snapshot's old tail reference becomes the new block's parent edge;
    // its count is unchanged. The new block starts with one reference owned by
    // the snapshot, so append performs no walk and no refcount fan-out.
    snapshot.m_tail = block.handle;
    snapshot.m_block_count = block.chain_block_count;
    snapshot.m_record_count = snapshot_record_count;
    snapshot.m_resident_bytes = snapshot_resident_bytes;
    snapshot.m_host_bytes = snapshot_host_bytes;
    snapshot.m_last_update_serial = std::max(
        snapshot.m_last_update_serial, info.last_update_serial);
    if (out_block != nullptr)
        *out_block = block.handle;
    return GpuPaintPersistentHierarchyJournalStoreResult::Success;
}

GpuPaintPersistentHierarchyJournalStoreResult
GpuPaintPersistentHierarchyJournalBlockStore::acknowledge_consumed_block(
    const GpuPaintPersistentHierarchyJournalConsumedBlock& receipt)
{
    if (!transaction_matches(receipt.transaction))
        return GpuPaintPersistentHierarchyJournalStoreResult::TransactionMismatch;
    // A receipt may be drained one frame after atomic publication. The sealed
    // identity is still valid in Committed; reclaiming storage cannot uncommit it.
    if (m_transaction_state != GpuPaintPersistentHierarchyJournalTransactionState::Open &&
        m_transaction_state != GpuPaintPersistentHierarchyJournalTransactionState::Sealed &&
        m_transaction_state != GpuPaintPersistentHierarchyJournalTransactionState::Committed)
        return GpuPaintPersistentHierarchyJournalStoreResult::TransactionNotOpen;
    auto* block = mutable_descriptor(receipt.block);
    if (!block || block->transaction != receipt.transaction ||
        block->state != GpuPaintPersistentHierarchyJournalBlockState::Sealed ||
        block->reference_count == 0u ||
        block->storage != GpuPaintPersistentHierarchyJournalBlockStorage::StreamingOwned ||
        block->record_count != receipt.record_count ||
        block->last_update_serial != receipt.last_update_serial)
        return GpuPaintPersistentHierarchyJournalStoreResult::InvalidBlock;
    if (block->payload_consumed)
        return GpuPaintPersistentHierarchyJournalStoreResult::Success;
    auto& payload = m_slots[receipt.block.slot].owned_payload;
    if (payload.size() != block->host_bytes)
        return GpuPaintPersistentHierarchyJournalStoreResult::PayloadUnavailable;
    uint64_t consumed_bytes = 0u;
    if (!checked_add(m_consumed_payload_bytes, block->host_bytes, consumed_bytes) ||
        block->host_bytes > m_unique_referenced_host_bytes)
        return GpuPaintPersistentHierarchyJournalStoreResult::ArithmeticOverflow;
    m_unique_referenced_host_bytes -= block->host_bytes;
    m_consumed_payload_bytes = consumed_bytes;
    block->payload_consumed = true;
    SurfacePaintHostVector<std::byte, SurfacePaintHostMemoryKind::Journal>().swap(payload);
    return GpuPaintPersistentHierarchyJournalStoreResult::Success;
}

GpuPaintPersistentHierarchyJournalStoreResult
GpuPaintPersistentHierarchyJournalBlockStore::release_snapshot(
    GpuPaintPersistentHierarchyJournalBlockSnapshot& snapshot,
    uint64_t retire_after_epoch)
{
    if (!snapshot.valid() && snapshot.block_count() == 0u) {
        snapshot.clear();
        return GpuPaintPersistentHierarchyJournalStoreResult::Success;
    }
    if (!snapshot_is_valid(snapshot))
        return GpuPaintPersistentHierarchyJournalStoreResult::InvalidSnapshot;

    const auto result = release_block_reference(snapshot.m_tail,
                                                retire_after_epoch);
    if (result != GpuPaintPersistentHierarchyJournalStoreResult::Success)
        return result;
    snapshot.clear();
    return GpuPaintPersistentHierarchyJournalStoreResult::Success;
}

GpuPaintPersistentHierarchyJournalStoreResult
GpuPaintPersistentHierarchyJournalBlockStore::visit_snapshot_payload(
    const GpuPaintPersistentHierarchyJournalBlockSnapshot& snapshot,
    uint32_t expected_record_stride,
    GpuPaintPersistentHierarchyJournalPayloadBlockVisitor visitor,
    void* context) const
{
    if (!snapshot_is_valid(snapshot) || expected_record_stride == 0u ||
        visitor == nullptr)
        return GpuPaintPersistentHierarchyJournalStoreResult::InvalidSnapshot;

    // Snapshot chains point newest-to-oldest. Only the small handle chain is
    // reversed; record payload is never copied or exposed beyond the callback.
    std::vector<GpuPaintPersistentHierarchyJournalBlockHandle> chain;
    try {
        chain.reserve(snapshot.block_count());
    } catch (const std::bad_alloc&) {
        return GpuPaintPersistentHierarchyJournalStoreResult::AllocationFailed;
    }
    auto handle = snapshot.m_tail;
    while (handle.valid()) {
        const auto* block = descriptor(handle);
        if (block == nullptr || block->storage !=
                GpuPaintPersistentHierarchyJournalBlockStorage::
                    StreamingOwned ||
            block->record_stride != expected_record_stride ||
            (block->payload_consumed && block->record_count != 0u))
            return GpuPaintPersistentHierarchyJournalStoreResult::
                PayloadUnavailable;
        chain.push_back(handle);
        handle = block->parent;
    }
    if (chain.size() != snapshot.block_count())
        return GpuPaintPersistentHierarchyJournalStoreResult::InvalidSnapshot;

    uint64_t visited_records = 0u;
    uint64_t previous_update_serial = 0u;
    // Rejected CANDIDATE branches consume Store ordinals before retirement, so
    // a valid authority chain may contain gaps. Strict monotonicity still proves
    // chronological traversal without rejecting those harmless gaps.
    uint32_t previous_block_ordinal = 0u;
    uint32_t visited_blocks = 0u;
    for (auto iterator = chain.rbegin(); iterator != chain.rend(); ++iterator) {
        const auto* block = descriptor(*iterator);
        if (block == nullptr || iterator->slot >= m_slots.size() ||
            (visited_blocks != 0u &&
             block->ordinal <= previous_block_ordinal) ||
            block->first_update_serial < previous_update_serial ||
            block->last_update_serial < block->first_update_serial)
            return GpuPaintPersistentHierarchyJournalStoreResult::
                InvalidSnapshot;
        const BlockSlot& slot = m_slots[iterator->slot];
        if (slot.owned_payload.size() != block->host_bytes ||
            (block->host_bytes != 0u && slot.owned_payload.empty()))
            return GpuPaintPersistentHierarchyJournalStoreResult::
                PayloadUnavailable;
        if (block->record_count != 0u) {
            GpuPaintPersistentHierarchyJournalPayloadBlockView view;
            view.records = slot.owned_payload.data();
            view.record_count = block->record_count;
            view.record_stride = block->record_stride;
            view.block_ordinal = block->ordinal;
            view.first_update_serial = block->first_update_serial;
            view.last_update_serial = block->last_update_serial;
            if (!visitor(view, context))
                return GpuPaintPersistentHierarchyJournalStoreResult::
                    ConsumerRejected;
        }
        if (!checked_add(visited_records, block->record_count,
                         visited_records))
            return GpuPaintPersistentHierarchyJournalStoreResult::
                ArithmeticOverflow;
        previous_update_serial = block->last_update_serial;
        previous_block_ordinal = block->ordinal;
        ++visited_blocks;
    }
    return visited_blocks == snapshot.block_count() &&
                   visited_records == snapshot.record_count() &&
                   previous_update_serial == snapshot.last_update_serial() ?
        GpuPaintPersistentHierarchyJournalStoreResult::Success :
        GpuPaintPersistentHierarchyJournalStoreResult::InvalidSnapshot;
}

GpuPaintPersistentHierarchyJournalStoreResult
GpuPaintPersistentHierarchyJournalBlockStore::release_block_reference(
    GpuPaintPersistentHierarchyJournalBlockHandle handle,
    uint64_t retire_after_epoch)
{
    auto* block = mutable_descriptor(handle);
    if (block == nullptr || block->reference_count == 0u)
        return GpuPaintPersistentHierarchyJournalStoreResult::InvalidBlock;
    --block->reference_count;
    if (block->reference_count == 0u)
        mark_retirement_pending(*block, retire_after_epoch);
    return GpuPaintPersistentHierarchyJournalStoreResult::Success;
}

void GpuPaintPersistentHierarchyJournalBlockStore::mark_retirement_pending(
    GpuPaintPersistentHierarchyJournalBlockDescriptor& block,
    uint64_t retire_after_epoch)
{
    block.state =
        GpuPaintPersistentHierarchyJournalBlockState::RetirementPending;
    block.retire_after_epoch = retire_after_epoch;
    --m_sealed_block_count;
    ++m_retirement_pending_block_count;
    m_referenced_record_count -= block.record_count;
    m_unique_referenced_resident_bytes -= block.resident_bytes;
    if (!block.payload_consumed)
        m_unique_referenced_host_bytes -= block.host_bytes;
    m_retirement_queue.push_back(block.handle);
}

GpuPaintPersistentHierarchyJournalStoreResult
GpuPaintPersistentHierarchyJournalBlockStore::seal_transaction(
    const GpuPaintPersistentHierarchyJournalBlockSnapshot& authority,
    uint64_t final_update_serial)
{
    // Final journal readback is allowed to be retried by higher-level commit
    // qualification. Treat an exact repeat as idempotent: changing a sealed
    // transaction's serial or authority remains an error, but merely observing
    // the same immutable tail twice must not disable the Store shadow path.
    if (m_transaction_state ==
            GpuPaintPersistentHierarchyJournalTransactionState::Sealed) {
        return snapshot_is_valid(authority) &&
                       final_update_serial == m_final_update_serial &&
                       authority.last_update_serial() == final_update_serial ?
            GpuPaintPersistentHierarchyJournalStoreResult::Success :
            GpuPaintPersistentHierarchyJournalStoreResult::InvalidSnapshot;
    }
    if (m_transaction_state !=
            GpuPaintPersistentHierarchyJournalTransactionState::Open)
        return GpuPaintPersistentHierarchyJournalStoreResult::
            TransactionNotOpen;
    if (!snapshot_is_valid(authority) || final_update_serial == 0u ||
        authority.last_update_serial() != final_update_serial)
        return GpuPaintPersistentHierarchyJournalStoreResult::InvalidSnapshot;
    m_final_update_serial = final_update_serial;
    m_transaction_state =
        GpuPaintPersistentHierarchyJournalTransactionState::Sealed;
    return GpuPaintPersistentHierarchyJournalStoreResult::Success;
}

GpuPaintPersistentHierarchyJournalStoreResult
GpuPaintPersistentHierarchyJournalBlockStore::commit_transaction(
    const GpuPaintPersistentHierarchyJournalTransactionHandle& transaction)
{
    if (!transaction_matches(transaction))
        return GpuPaintPersistentHierarchyJournalStoreResult::
            TransactionMismatch;
    // Store transactions are intentionally retry-safe. A duplicated host-side
    // acknowledgement cannot publish data twice because the blocks were sealed
    // before this terminal state transition.
    if (m_transaction_state ==
        GpuPaintPersistentHierarchyJournalTransactionState::Committed)
        return GpuPaintPersistentHierarchyJournalStoreResult::Success;
    if (m_transaction_state !=
        GpuPaintPersistentHierarchyJournalTransactionState::Sealed)
        return GpuPaintPersistentHierarchyJournalStoreResult::
            TransactionNotOpen;
    m_transaction_state =
        GpuPaintPersistentHierarchyJournalTransactionState::Committed;
    return GpuPaintPersistentHierarchyJournalStoreResult::Success;
}

GpuPaintPersistentHierarchyJournalStoreResult
GpuPaintPersistentHierarchyJournalBlockStore::abort_transaction(
    const GpuPaintPersistentHierarchyJournalTransactionHandle& transaction)
{
    if (!transaction_matches(transaction))
        return GpuPaintPersistentHierarchyJournalStoreResult::
            TransactionMismatch;
    if (m_transaction_state ==
        GpuPaintPersistentHierarchyJournalTransactionState::Aborted)
        return GpuPaintPersistentHierarchyJournalStoreResult::Success;
    if (m_transaction_state !=
            GpuPaintPersistentHierarchyJournalTransactionState::Open &&
        m_transaction_state !=
            GpuPaintPersistentHierarchyJournalTransactionState::Sealed)
        return GpuPaintPersistentHierarchyJournalStoreResult::
            TransactionNotOpen;
    m_transaction_state =
        GpuPaintPersistentHierarchyJournalTransactionState::Aborted;
    return GpuPaintPersistentHierarchyJournalStoreResult::Success;
}

void GpuPaintPersistentHierarchyJournalBlockStore::collect_retired(
    uint64_t completed_epoch)
{
    m_collection_stack.clear();
    m_collection_stack.reserve(m_retirement_queue.size());
    size_t deferred_count = 0u;
    for (const auto handle : m_retirement_queue) {
        const auto* block = descriptor(handle);
        if (block != nullptr && block->state ==
                GpuPaintPersistentHierarchyJournalBlockState::
                    RetirementPending &&
            block->reference_count == 0u &&
            block->retire_after_epoch <= completed_epoch) {
            m_collection_stack.push_back(handle);
        } else if (block != nullptr && block->state ==
                       GpuPaintPersistentHierarchyJournalBlockState::
                           RetirementPending) {
            m_retirement_queue[deferred_count++] = handle;
        }
    }
    m_retirement_queue.resize(deferred_count);

    while (!m_collection_stack.empty()) {
        const auto handle = m_collection_stack.back();
        m_collection_stack.pop_back();
        auto* block = mutable_descriptor(handle);
        if (block == nullptr || block->state !=
                GpuPaintPersistentHierarchyJournalBlockState::
                    RetirementPending ||
            block->reference_count != 0u ||
            block->retire_after_epoch > completed_epoch)
            continue;

        const auto parent = block->parent;
        const uint64_t parent_retire_epoch = block->retire_after_epoch;
        const uint32_t slot_index = handle.slot;
        SurfacePaintHostVector<std::byte, SurfacePaintHostMemoryKind::Journal>().swap(m_slots[slot_index].owned_payload);
        *block = {};
        block->state = GpuPaintPersistentHierarchyJournalBlockState::Free;
        --m_retirement_pending_block_count;
        m_free_slots.push_back(slot_index);

        if (!parent.valid())
            continue;
        auto* parent_block = mutable_descriptor(parent);
        if (parent_block == nullptr || parent_block->reference_count == 0u)
            continue;
        --parent_block->reference_count;
        if (parent_block->reference_count != 0u)
            continue;
        mark_retirement_pending(*parent_block, parent_retire_epoch);
        if (parent_block->retire_after_epoch <= completed_epoch) {
            // mark_retirement_pending() enqueues by default. This parent is
            // already collectible in the current pass, so move that just-added
            // tail entry to the local stack instead of leaving a stale handle.
            m_retirement_queue.pop_back();
            m_collection_stack.push_back(parent);
        }
    }
}

void GpuPaintPersistentHierarchyJournalBlockStore::reset()
{
    m_next_block_ordinal = 0u;
    m_sealed_block_count = 0u;
    m_retirement_pending_block_count = 0u;
    m_referenced_record_count = 0u;
    m_unique_referenced_resident_bytes = 0u;
    m_unique_referenced_host_bytes = 0u;
    m_consumed_payload_bytes = 0u;
    m_final_update_serial = 0u;
    m_transaction = {};
    m_identity = {};
    m_transaction_state =
        GpuPaintPersistentHierarchyJournalTransactionState::Empty;
    m_slots.clear();
    m_free_slots.clear();
    m_retirement_queue.clear();
    m_collection_stack.clear();
}

GpuPaintPersistentHierarchyJournalBlockStoreStats
GpuPaintPersistentHierarchyJournalBlockStore::stats() const
{
    GpuPaintPersistentHierarchyJournalBlockStoreStats result;
    result.slot_count = static_cast<uint32_t>(std::min<size_t>(
        m_slots.size(), std::numeric_limits<uint32_t>::max()));
    result.free_slot_count = static_cast<uint32_t>(std::min<size_t>(
        m_free_slots.size(), std::numeric_limits<uint32_t>::max()));
    result.sealed_block_count = m_sealed_block_count;
    result.retirement_pending_block_count =
        m_retirement_pending_block_count;
    result.referenced_record_count = m_referenced_record_count;
    result.unique_referenced_resident_bytes =
        m_unique_referenced_resident_bytes;
    result.unique_referenced_host_bytes =
        m_unique_referenced_host_bytes;
    result.consumed_payload_bytes = m_consumed_payload_bytes;
    return result;
}

} // namespace Slic3r::GUI
