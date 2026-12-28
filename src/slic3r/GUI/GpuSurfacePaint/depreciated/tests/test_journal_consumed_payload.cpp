#include "slic3r/GUI/GpuSurfacePaint/Archive/PersistentHierarchyJournalBlockStore.hpp"
#include <array>
#include <iostream>
#include <stdexcept>

using namespace Slic3r;
using namespace Slic3r::GUI;
using Result = GpuPaintPersistentHierarchyJournalStoreResult;
static void require(bool ok, const char* why) { if (!ok) throw std::runtime_error(why); }

int main() try
{
    auto& memory = surface_paint_host_memory();
    const auto original = memory.stats();
    memory.set_limit(original.used_bytes + 65536);
    GpuPaintPersistentHierarchyJournalBlockStore store;
    GpuPaintPersistentHierarchyJournalTransactionHandle transaction;
    require(store.begin_transaction({7, 1, 1, 1}, transaction) == Result::Success, "begin");
    GpuPaintPersistentHierarchyJournalBlockSnapshot ready, retained;
    std::array<uint32_t, 4096> data{};
    GpuPaintPersistentHierarchyJournalConsumedBlock old_receipt;
    uint64_t logical_bytes = 0;
    for (uint32_t i = 0; i < 300; ++i) {
        data[0] = i;
        GpuPaintPersistentHierarchyJournalSealedBlockInfo info;
        info.storage = GpuPaintPersistentHierarchyJournalBlockStorage::StreamingOwned;
        info.record_count = info.record_capacity = uint32_t(data.size());
        info.record_stride = sizeof(uint32_t);
        info.first_update_serial = info.last_update_serial = i + 1;
        info.record_data = data.data(); info.record_data_bytes = sizeof(data);
        GpuPaintPersistentHierarchyJournalBlockHandle block;
        require(store.append_sealed_block(transaction, info, ready, &block) == Result::Success,
            "consumed checkpoints must not accumulate toward byte budget");
        logical_bytes += sizeof(data);
        GpuPaintPersistentHierarchyJournalConsumedBlock receipt{transaction, block, info.record_count, i + 1};
        if (i == 0) {
            require(store.fork_snapshot(ready, retained) == Result::Success, "retain prefix");
            auto wrong = receipt;
            ++wrong.record_count;
            require(store.acknowledge_consumed_block(wrong) == Result::InvalidBlock, "wrong record count accepted");
            wrong = receipt; ++wrong.last_update_serial;
            require(store.acknowledge_consumed_block(wrong) == Result::InvalidBlock, "wrong serial accepted");
            wrong = receipt; ++wrong.block.generation;
            require(store.acknowledge_consumed_block(wrong) == Result::InvalidBlock, "stale block accepted");
            wrong = receipt; ++wrong.transaction.id;
            require(store.acknowledge_consumed_block(wrong) == Result::TransactionMismatch, "wrong transaction accepted");
            require(store.stats().unique_referenced_host_bytes == sizeof(data), "unacknowledged payload lost");
            const auto visit = [](const GpuPaintPersistentHierarchyJournalPayloadBlockView& view, void*) {
                return view.record_count == 4096 && static_cast<const uint32_t*>(view.records)[0] == 0;
            };
            require(store.visit_snapshot_payload(ready, sizeof(uint32_t), visit, nullptr) == Result::Success,
                "raw fallback unavailable before acknowledgement");
            old_receipt = receipt;
        }
        require(store.acknowledge_consumed_block(receipt) == Result::Success, "consume");
        require(store.acknowledge_consumed_block(receipt) == Result::Success, "duplicate consume");
        require(store.snapshot_is_valid(ready) && store.snapshot_is_valid(retained), "consumption changed snapshot identity");
        require(ready.host_bytes() == logical_bytes, "logical evidence changed");
        require(store.stats().unique_referenced_host_bytes == 0, "raw capacity retained");
        require(store.stats().consumed_payload_bytes == logical_bytes, "double accounting");
        require(memory.stats().used_bytes == original.used_bytes, "consumed payload allocation leaked");
    }
    unsigned visits = 0;
    const auto count_visit = [](const GpuPaintPersistentHierarchyJournalPayloadBlockView&, void* p) {
        ++*static_cast<unsigned*>(p); return true;
    };
    require(store.requires_private_next_receipt(), "receipt gate missing");
    require(store.visit_snapshot_payload(ready, sizeof(uint32_t), count_visit, &visits) == Result::PayloadUnavailable && visits == 0,
        "consumed chain exposed incomplete raw replay");
    require(store.seal_transaction(ready, 300) == Result::Success, "seal consumed chain");
    require(store.commit_transaction(transaction) == Result::Success, "commit receipt-backed chain");
    require(store.acknowledge_consumed_block(old_receipt) == Result::Success, "receipt arriving after publication");
    require(store.release_snapshot(ready, 1) == Result::Success, "release tail");
    store.collect_retired(1);
    require(store.snapshot_is_valid(retained) && store.stats().unique_referenced_host_bytes == 0, "retired chain underflow");
    require(store.release_snapshot(retained, 2) == Result::Success, "release prefix");
    store.collect_retired(2);
    require(store.stats().referenced_record_count == 0 && store.stats().sealed_block_count == 0, "reference leak");
    require(store.begin_transaction({8, 1, 1, 2}, transaction) == Result::Success, "next stroke");
    require(!store.requires_private_next_receipt(), "receipt gate leaked across strokes");
    require(store.acknowledge_consumed_block(old_receipt) == Result::TransactionMismatch, "old stroke receipt accepted");
    store.reset();
    memory.set_limit(original.limit_bytes);
    require(memory.stats().used_bytes == original.used_bytes, "reset leaked memory");
    std::cout << "300 consumed checkpoints: bounded payload, identity, fallback gates and release passed\n";
    return 0;
}
catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
