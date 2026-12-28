#include "libslic3r/SurfacePaint/SurfacePaintSparseStructuralStore.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Working/HeightRootCompletion.hpp"

#include <algorithm>
#include <iostream>
#include <limits>
#include <stdexcept>

using namespace Slic3r;
namespace {
using Status = SurfacePaintSparseStructuralStoreStatus;
void require(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
uint64_t node_bytes() { return surface_paint_host_memory().stats().by_kind[size_t(SurfacePaintHostMemoryKind::Nodes)]; }
struct LimitScope {
    uint64_t previous = surface_paint_host_memory().stats().limit_bytes;
    explicit LimitScope(uint64_t limit) { surface_paint_host_memory().set_limit(limit); }
    ~LimitScope() { surface_paint_host_memory().set_limit(previous); }
};
SurfacePaintHierarchyNodeSnapshot uniform(uint32_t facet, SurfacePaintState state) {
    return {surface_paint_root_cell_key(facet), SurfacePaintHierarchyNodeKind::Uniform, state};
}

void blocks_share_and_release()
{
    const auto initial = surface_paint_host_memory().stats().used_bytes;
    {
        SurfacePaintHierarchyNodes full;
        for (uint32_t i = 0; i < 20000; ++i) full.push_back(uniform(i, SurfacePaintState::Material1));
        const uint64_t payload = node_bytes();
        const auto clone = full;
        require(node_bytes() == payload && &clone[12345] == &full[12345], "snapshot copy duplicated node payload");
        SurfacePaintHierarchyNodes slice(full.begin() + 8000, full.begin() + 13000);
        require(slice.size() == 5000 && &slice[0] == &full[8000], "subrange must share intersecting blocks");
        require(slice.shares_sequence_with(full.begin() + 8000, full.begin() + 13000),
                "exact span proof rejected a shared cross-block range");
        require(!slice.shares_sequence_with(full.begin() + 8001, full.begin() + 13001),
                "same-length shifted range forged a span proof");
        const std::vector<SurfacePaintHierarchyNodeSnapshot> copied_nodes(slice.begin(), slice.end());
        SurfacePaintHierarchyNodes copied_slice; copied_slice.assign(copied_nodes.begin(), copied_nodes.end());
        require(copied_slice == slice && !copied_slice.shares_sequence_with(slice.begin(), slice.end()),
                "equal values in different allocations forged immutable storage proof");
        copied_slice.clear();
        require(std::distance(slice.begin(), slice.end()) == 5000, "cross-block iterator distance");
        require(std::lower_bound(slice.begin(), slice.end(), uint32_t(12345),
            [](const auto& node, uint32_t facet) { return node.key.facet_id < facet; })->key.facet_id == 12345,
            "cross-block key lookup");
        auto appended = full;
        appended.push_back(uniform(20000, SurfacePaintState::Material2));
        require(full.size() == 20000 && clone == full, "append mutated a retained snapshot");
        require(&appended[12345] == &full[12345], "append copied an untouched block");
        auto self = slice;
        self.insert(self.end(), self.begin(), self.end());
        require(self.size() == 10000 && self[5000] == slice[0], "self append must retain its source");
        SurfacePaintHierarchyNodes unsorted;
        for (uint32_t i = 12000; i != 0; --i) unsorted.push_back(uniform(i, SurfacePaintState::Material1));
        const auto unsorted_owner = unsorted;
        unsorted.sort([](const auto& left, const auto& right) { return left.key < right.key; });
        require(unsorted.front().key.facet_id == 1 && unsorted.back().key.facet_id == 12000 &&
                std::is_sorted(unsorted.begin(), unsorted.end(), [](const auto& a, const auto& b) { return a.key < b.key; }),
                "block merge sort lost logical order");
        require(unsorted_owner.front().key.facet_id == 12000, "sort mutated a retained version");
    }
    require(surface_paint_host_memory().stats().used_bytes == initial, "snapshot block or directory leaked");

    SurfacePaintHierarchyNodes small;
    {
        SurfacePaintHierarchyNodes full;
        for (uint32_t i = 0; i < 20000; ++i) full.push_back(uniform(i, SurfacePaintState::Material1));
        small.assign(full.begin(), full.begin() + 1);
    }
    require(node_bytes() <= 4096 * sizeof(SurfacePaintHierarchyNodeSnapshot) + 32,
        "one history root retained the entire old directory");
    small.clear();
    require(surface_paint_host_memory().stats().used_bytes == initial, "last subrange did not release its block");
}

// One source facet can occupy multiple blocks without changing the dyadic
// grammar. Deepest path digit chooses material, so no mixed parent collapses.
SurfacePaintHierarchySnapshot large_facet()
{
    SurfacePaintHierarchySnapshot snapshot;
    constexpr uint16_t depth = 7;
    for (uint16_t level = 0; level <= depth; ++level) {
        for (uint64_t path = 0; path < (uint64_t(1) << (2 * level)); ++path) {
            SurfacePaintCellKey key{17, level, path};
            snapshot.nodes.push_back({key,
                level == depth ? SurfacePaintHierarchyNodeKind::Uniform : SurfacePaintHierarchyNodeKind::Mixed,
                level == depth ? ((path >> (2 * (depth - 1))) % 4 == 0 ? SurfacePaintState::Material1 : SurfacePaintState::Material2) :
                                 SurfacePaintState::Invalid});
        }
    }
    return snapshot;
}

void snapshot_validation_without_scratch()
{
    const auto valid = large_facet();
    {
        LimitScope no_headroom(surface_paint_host_memory().stats().used_bytes);
        require(surface_paint_hierarchy_snapshot_is_valid(valid), "validation allocated per-level parent scratch");
    }
    const std::vector<SurfacePaintHierarchyNodeSnapshot> original(valid.nodes.begin(), valid.nodes.end());
    const auto rejects = [](const auto& nodes) {
        SurfacePaintHierarchySnapshot snapshot;
        snapshot.nodes.assign(nodes.begin(), nodes.end());
        require(!surface_paint_hierarchy_snapshot_is_valid(snapshot), "invalid dyadic grammar accepted");
    };
    auto nodes = original;
    nodes.pop_back(); rejects(nodes); // missing child, crossing a block boundary
    nodes = original; nodes[1].kind = SurfacePaintHierarchyNodeKind::Uniform;
    nodes[1].state = SurfacePaintState::Material1; rejects(nodes); // orphan grandchildren
    nodes = original; nodes[4096].key = nodes[4095].key; rejects(nodes); // duplicate key
    nodes = original; nodes.back().key.child_path += 1; rejects(nodes); // wrong child ordinal
    nodes = original;
    for (auto& node : nodes) if (node.kind == SurfacePaintHierarchyNodeKind::Uniform) node.state = SurfacePaintState::Material1;
    rejects(nodes); // four equal children must have collapsed
    nodes = original; nodes.erase(nodes.begin()); rejects(nodes); // missing root
    SurfacePaintHierarchySnapshot multiple = valid;
    multiple.nodes.push_back(uniform(18, SurfacePaintState::Material2));
    require(surface_paint_hierarchy_snapshot_is_valid(multiple), "facet cursor crossed into next root");
}

void checkpoint_publication_history()
{
    const uint64_t initial = surface_paint_host_memory().stats().used_bytes;
    {
        SurfacePaintSparseHierarchy empty;
        SurfacePaintSparseStructuralStore store(2);
        require(SurfacePaintSparseStructuralStore::build({1, 1, 0, 0}, 100000, empty, store) == Status::Applied,
            "create Store");
        SurfacePaintHierarchySnapshot checkpoint = large_facet();
        require(checkpoint.nodes.block_spans() > 1 && surface_paint_hierarchy_snapshot_is_valid(checkpoint),
            "large facet must remain canonical across block boundaries");
        SurfacePaintSparseHierarchy hierarchy;
        require(surface_paint_hierarchy_from_snapshot(checkpoint, hierarchy), "adopt checkpoint blocks");
        auto frozen = std::make_shared<const SurfacePaintSparseHierarchy>(std::move(hierarchy));
        const uint64_t payload = node_bytes();
        require(&frozen->snapshot().nodes[4000] == &checkpoint.nodes[4000], "authority rebuilt node payload");
        SurfacePaintState state = SurfacePaintState::Invalid;
        require(frozen->resolve_visible_state({17, 7, 0}, state) && state == SurfacePaintState::Material1,
            "compact hierarchy lookup lost exact state");
        SurfacePaintSparseStructuralTransaction transaction;
        const auto before = store.hierarchy().snapshot();
        require(surface_paint_build_sparse_structural_transaction(before, checkpoint,
            store.revision(), {1, 1, 1, 1}, {surface_paint_root_cell_key(17)}, transaction) == Status::Applied,
            "prepare first stroke transaction");
        SurfacePaintSparseStructuralCandidate candidate;
        require(store.prepare_verified_shared(transaction, checkpoint, frozen, candidate) == Status::Applied,
            "checkpoint to prepared Store");
        require(node_bytes() == payload, "preparation/history duplicated checkpoint payload");
        const auto before_publish = store.identity();
        const auto live_bytes = surface_paint_host_memory().stats().used_bytes;
        bool rejected = false;
        {
            LimitScope limit(live_bytes);
            try { (void)store.publish(candidate); }
            catch (const SurfacePaintHostMemoryExceeded&) { rejected = true; }
        }
        require(rejected && candidate.ready() && store.identity() == before_publish && store.undo_depth() == 0,
            "publication allocation failure consumed candidate or changed authority");
        require(surface_paint_host_memory().stats().used_bytes == live_bytes,
            "failed publication retained a temporary reservation");
        require(store.publish(candidate) == Status::Applied && store.undo_depth() == 1, "one stroke must publish once");
        const auto first_identity = store.identity();
        require(store.undo() == Status::Applied && store.hierarchy().explicit_node_count() == 0, "undo checkpoint");
        require(store.redo() == Status::Applied && store.identity() == first_identity, "redo checkpoint exactly");
        require(node_bytes() == payload, "history replay duplicated node payload");
        frozen.reset(); checkpoint.nodes.clear(); transaction = {};

        // Consecutive erase and paint at the same root exercise replacement,
        // cancellation, redo-tail pruning and the bounded history horizon.
        for (uint32_t stroke = 0; stroke < 5; ++stroke) {
            auto after = SurfacePaintHierarchySnapshot{};
            if (stroke % 2 != 0) after.nodes.push_back(uniform(17, SurfacePaintState::Material3));
            auto revision = store.revision(); ++revision.commit_revision; ++revision.stroke_id;
            SurfacePaintSparseStructuralTransaction next;
            require(surface_paint_build_sparse_structural_transaction(store.hierarchy().snapshot(), after,
                store.revision(), revision, {surface_paint_root_cell_key(17)}, next) == Status::Applied,
                "consecutive root paint/erase");
            require(store.prepare_verified(next, after, candidate) == Status::Applied, "prepare replacement");
            const auto saved = store.identity();
            store.cancel(candidate);
            require(!candidate.ready() && store.identity() == saved, "cancel changed published state");
            require(store.prepare_verified(next, after, candidate) == Status::Applied &&
                    store.publish(candidate) == Status::Applied, "publish replacement");
        }
        require(store.history_size() == 2, "history horizon changed");
        require(node_bytes() < payload, "expired history retained the large facet blocks");
    }
    require(surface_paint_host_memory().stats().used_bytes == initial, "Store/candidate/history ownership leaked");
}

void immutable_validation_receipts()
{
    // The candidate getter initializes a process-static empty hierarchy. MSVC
    // retains its map sentinel until process exit; initialize that constant
    // owner before measuring receipt/transaction lifetime allocations.
    (void)SurfacePaintSparseStructuralCandidate{}.hierarchy();
    const uint64_t initial = surface_paint_host_memory().stats().used_bytes;
    {
        using Receipt = SurfacePaintSparseStructuralSnapshotReceipt;
        SurfacePaintSparseStructuralStore store(2);
        SurfacePaintSparseHierarchy empty;
        require(SurfacePaintSparseStructuralStore::build({3, 4, 0, 0}, 100000, empty, store) == Status::Applied,
                "create receipt Store");
        const Receipt before = store.snapshot_receipt();
        require(before.valid() && before.identity() == store.identity(), "Store receipt lost its authority identity");
        auto input = large_facet();
        Receipt after;
        require(Receipt::validate(input, after), "validate immutable checkpoint");
        const auto expected = input;
        require(after.hierarchy_shared()->shares_canonical_snapshot(expected),
                "validated immutable snapshot storage proof missed");
        SurfacePaintHierarchySnapshot independently_copied = expected;
        independently_copied.nodes.clear();
        for (const auto& node : expected.nodes) independently_copied.nodes.push_back(node);
        require(independently_copied == expected &&
                !after.hierarchy_shared()->shares_canonical_snapshot(independently_copied),
                "equal independently allocated nodes must use full validation");
        auto different_metadata = expected;
        ++different_metadata.snapshot_version;
        require(!after.hierarchy_shared()->shares_canonical_snapshot(different_metadata),
                "shared nodes bypassed snapshot version validation");
        different_metadata = expected;
        different_metadata.default_state = SurfacePaintState::Material2;
        require(!after.hierarchy_shared()->shares_canonical_snapshot(different_metadata),
                "shared nodes bypassed default state validation");
        SurfacePaintSparseHierarchy mutable_reference;
        require(!mutable_reference.shares_canonical_snapshot(expected),
                "mutable reference hierarchy claimed a compact storage proof");
        const auto after_identity = after.identity();
        require(after_identity.visible_hash == surface_paint_hierarchy_snapshot_logical_hash(expected),
                "receipt changed logical hash bytes");
        input.nodes.clear();
        input.nodes.push_back(uniform(19, SurfacePaintState::Material4));
        require(after.snapshot() == expected, "caller mutation changed validated payload");
        require(!after.hierarchy_shared()->shares_canonical_snapshot(input),
                "caller COW mutation reused stale validation");
        Receipt retained = after;
        SurfacePaintHierarchySnapshot invalid = expected;
        invalid.nodes.push_back(uniform(17, SurfacePaintState::Material3));
        require(!Receipt::validate(invalid, retained) && retained.snapshot() == expected,
                "invalid receipt input replaced a previously valid proof");

        SurfacePaintSparseStructuralTransaction exact;
        require(surface_paint_build_sparse_structural_transaction(before.snapshot(), expected,
            store.revision(), {3, 4, 1, 1}, {surface_paint_root_cell_key(17)}, exact) == Status::Applied,
            "build independent generic transaction");
        SurfacePaintSparseStructuralCompletedRoots completed_batch;
        require(SurfacePaintSparseStructuralCompletedRoots::prepare(before, expected,
            {surface_paint_root_cell_key(17)}, completed_batch) && completed_batch.size() == 1u,
            "prepare completed root before the final Store transaction");
        std::vector<SurfacePaintSparseStructuralCompletedRoots> completed {completed_batch};
        SurfacePaintSparseStructuralCandidate candidate;
        SurfacePaintSparseStructuralTransaction inspection;
        require(store.prepare_from_receipts(before, after, {3, 4, 1, 1},
            {surface_paint_root_cell_key(17)}, inspection, candidate, &completed) == Status::Applied && inspection == exact,
            "receipt transaction differs from fully checked generic transaction");
        require(&candidate.hierarchy().snapshot().nodes[12000] == &after.snapshot().nodes[12000],
            "receipt prepare duplicated checkpoint blocks");
        SurfacePaintSparseStructuralCandidate rejected_candidate;
        auto unchanged_output = inspection;
        require(store.prepare_from_receipts(before, after, {3, 4, 1, 1}, {},
            unchanged_output, rejected_candidate) == Status::RootSourceMismatch && unchanged_output == inspection &&
            !rejected_candidate.ready(), "omitted changed root passed receipt confinement");
        Receipt unrelated_before;
        require(Receipt::validate(before.snapshot(), unrelated_before), "validate unrelated equal baseline");
        require(store.prepare_from_receipts(unrelated_before, after, {3, 4, 1, 1},
            {surface_paint_root_cell_key(17)}, unchanged_output, rejected_candidate) == Status::RootSourceMismatch,
            "equal identity forged a Store source lease");

        SurfacePaintHierarchySnapshot changed_after;
        changed_after.nodes.push_back(uniform(17, SurfacePaintState::Material4));
        Receipt changed_receipt;
        require(Receipt::validate(changed_after, changed_receipt), "validate changed completed-root result");
        SurfacePaintSparseStructuralCandidate changed_candidate;
        SurfacePaintSparseStructuralTransaction changed_transaction;
        require(store.prepare_from_receipts(before, changed_receipt, {3, 4, 1, 1},
            {surface_paint_root_cell_key(17)}, changed_transaction, changed_candidate, &completed) == Status::Applied &&
            changed_candidate.identity() == changed_receipt.identity() &&
            changed_transaction.replacements.front().after_nodes == changed_after.nodes,
            "stale completed-root proof overrode the final snapshot");
        require(store.cancel(changed_candidate) == Status::Cancelled, "cancel completed-root fallback candidate");

        // Inspection data deliberately becomes invalid. Candidate proof and
        // history must retain their own immutable transaction, including COW
        // protection of a root block also held by the public inspection copy.
        inspection.replacements.front().after_nodes.clear();
        inspection.after_identity.visible_hash ^= 1u;
        const auto used = surface_paint_host_memory().stats().used_bytes;
        bool allocation_rejected = false;
        {
            LimitScope no_headroom(used);
            try { (void)store.publish(candidate); }
            catch (const SurfacePaintHostMemoryExceeded&) { allocation_rejected = true; }
        }
        require(allocation_rejected && candidate.ready() && store.identity() == before.identity(),
            "failed receipt publication consumed proof or changed Store");
        const auto stale_candidate = candidate;
        require(store.publish(candidate) == Status::Applied && store.identity() == after_identity,
            "inspection mutation corrupted immutable publication proof");
        auto stale = stale_candidate;
        require(store.publish(stale) == Status::RevisionMismatch, "stale receipt published twice");
        require(store.undo() == Status::Applied && store.identity() == before.identity(), "receipt undo differs");
        require(store.redo() == Status::Applied && store.identity() == after_identity &&
            store.hierarchy().snapshot() == expected, "receipt redo lost canonical subtree");
        const auto current = store.snapshot_receipt();
        auto revision = store.revision(); ++revision.commit_revision; ++revision.stroke_id;
        SurfacePaintSparseStructuralTransaction no_change;
        require(store.prepare_from_receipts(current, current, revision,
            {surface_paint_root_cell_key(17)}, no_change, rejected_candidate) == Status::NoChange &&
            no_change.replacements.empty() && !rejected_candidate.ready(), "receipt no-change created history work");
    }
    require(surface_paint_host_memory().stats().used_bytes == initial, "validation receipt or immutable transaction leaked");
}

void frozen_height_root_completion()
{
    using namespace Slic3r::GUI;
    HeightRootCompletion plan;
    SurfacePaintHostVector<HeightRootLastUse> uses {{101, 7}, {102, 9}, {104, 7}, {103, 2}};
    require(plan.initialize(std::move(uses), 100, 104, 20), "freeze compacted height root plan");
    require(plan.has_remaining_use(7) && !plan.has_remaining_use(5) && plan.base() == 100,
            "compacted prefix confused remaining root uses");
    std::vector<uint32_t> completed;
    require(plan.take_completed(101, completed) && completed.empty(), "root sealed before a later height sample");
    require(plan.take_completed(102, completed) && completed == std::vector<uint32_t>{9}, "root last-use boundary lost");
    completed.clear();
    require(plan.take_completed(104, completed) && completed == std::vector<uint32_t>({2, 7}),
            "absolute segment watermarks failed across completed batches");
    completed.clear();
    require(plan.take_completed(104, completed) && completed.empty(), "root sealed twice for repeated watermark");
    require(!plan.take_completed(103, completed) && !plan.take_completed(105, completed),
            "invalid completion watermark accepted");
    HeightRootCompletion invalid;
    SurfacePaintHostVector<HeightRootLastUse> bad {{100, 1}};
    require(!invalid.initialize(std::move(bad), 100, 104, 20), "relative index accepted as absolute last-use");
}

void reference_writer_stays_exact()
{
    SurfacePaintSparseHierarchy reference;
    const auto root = surface_paint_root_cell_key(5);
    SurfacePaintCellKey child;
    require(surface_paint_child_cell_key(root, SurfacePaintChild::Corner1, child), "child key");
    require(reference.write_leaf(child, SurfacePaintState::Material3), "reference write");
    const auto before = reference.snapshot();
    SurfacePaintSparseHierarchy compact;
    require(surface_paint_hierarchy_from_snapshot(before, compact), "freeze reference");
    const auto retained = compact.snapshot();
    require(reference.write_uniform(child, SurfacePaintState::Material4) &&
            compact.write_uniform(child, SurfacePaintState::Material4), "edit frozen reference");
    require(compact.snapshot() == reference.snapshot() && compact.logical_hash() == reference.logical_hash(),
            "compact/reference mutation semantics diverged");
    require(retained == before, "reference writer mutated a retained compact version");
    SurfacePaintCellKey hit;
    SurfacePaintState expected, actual;
    SurfacePaintRationalBarycentric point{{{1, 2, 1}}, 4};
    require(reference.query(5, point, hit, expected) && compact.query(5, point, hit, actual) && expected == actual,
            "reference barycentric lookup changed");
}

void admission_is_failure_atomic()
{
    const uint64_t initial = surface_paint_host_memory().stats().used_bytes;
    {
        auto checkpoint = large_facet();
        SurfacePaintSparseHierarchy base;
        require(surface_paint_hierarchy_from_snapshot(checkpoint, base), "prepare baseline");
        auto retained = base.snapshot();
        const auto identity = base.logical_hash();
        const uint64_t used = surface_paint_host_memory().stats().used_bytes;
        bool rejected = false;
        {
            LimitScope limit(used);
            try { retained.nodes.push_back(uniform(18, SurfacePaintState::Material3)); }
            catch (const SurfacePaintHostMemoryExceeded&) { rejected = true; }
        }
        require(rejected && retained == checkpoint && base.logical_hash() == identity,
            "rejected append mutated shared authority");
        require(surface_paint_host_memory().stats().used_bytes == used, "rejected allocation leaked its reservation");

        // An allocation with old/new capacities both alive must reserve the
        // temporary peak, not merely the final capacity difference.
        SurfacePaintHostVector<uint64_t> staging(128, 42);
        const auto live = surface_paint_host_memory().stats().used_bytes;
        rejected = false;
        {
            LimitScope limit(live + 128 * sizeof(uint64_t));
            try { staging.reserve(256); } catch (const SurfacePaintHostMemoryExceeded&) { rejected = true; }
        }
        require(rejected && staging.size() == 128 && staging[0] == 42, "reallocation peak was not admitted atomically");
    }
    require(surface_paint_host_memory().stats().used_bytes == initial, "failure cleanup leaked memory");
}
}

int main() try
{
    LimitScope unrestricted(std::numeric_limits<uint64_t>::max());
    blocks_share_and_release();
    snapshot_validation_without_scratch();
    checkpoint_publication_history();
    immutable_validation_receipts();
    frozen_height_root_completion();
    reference_writer_stays_exact();
    admission_is_failure_atomic();
    std::cout << "compact host Store ownership and publication checks passed\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
