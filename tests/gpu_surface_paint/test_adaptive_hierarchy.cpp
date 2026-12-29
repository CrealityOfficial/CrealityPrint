#include "libslic3r/SurfacePaint/SurfacePaintSparseStructuralStore.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintStore.hpp"

#include <iostream>
#include <stdexcept>

using namespace Slic3r;

static void require(bool condition, const char* message)
{
    if (!condition)
        throw std::runtime_error(message);
}

static void test_native_bisection_snapshot()
{
    const auto                        root = surface_paint_root_cell_key(12);
    SurfacePaintHierarchySnapshot     snapshot;
    SurfacePaintHierarchyNodeSnapshot parent{root, SurfacePaintHierarchyNodeKind::Mixed, SurfacePaintState::Invalid};
    parent.subdivision = SurfacePaintSubdivision::Bisect0;
    snapshot.nodes.push_back(parent);
    for (uint8_t ordinal = 0; ordinal < 2; ++ordinal) {
        SurfacePaintCellKey child;
        require(surface_paint_child_cell_key(root, static_cast<SurfacePaintChild>(ordinal), child), "invalid key");
        snapshot.nodes.push_back({child, SurfacePaintHierarchyNodeKind::Uniform, static_cast<SurfacePaintState>(ordinal + 1)});
    }
    SurfacePaintSparseHierarchy hierarchy;
    require(surface_paint_hierarchy_from_snapshot(snapshot, hierarchy), "two-child selector hierarchy rejected at canonical import");
}

using Split                 = SurfacePaintSubdivision;
using BarycentricNumerators = std::array<uint64_t, 3>;

static SurfacePaintCellKey child_key(SurfacePaintCellKey parent, uint8_t ordinal)
{
    SurfacePaintCellKey child;
    require(surface_paint_child_cell_key(parent, static_cast<SurfacePaintChild>(ordinal), child), "address overflow");
    return child;
}

static bool stream_snapshot(const SurfacePaintHierarchySnapshot& snapshot, SurfacePaintSparseStructuralSnapshotReceipt& receipt)
{
    SurfacePaintSparseStructuralSnapshotBuilder builder;
    if (!builder.begin(snapshot.default_state, snapshot.nodes.size()))
        return false;
    for (const auto& node : snapshot.nodes)
        if (!builder.append(node))
            return false;
    return builder.finish(receipt);
}

static void test_ordered_templates()
{
    SurfacePaintDyadicTriangle root;
    require(surface_paint_cell_dyadic_triangle(surface_paint_root_cell_key(0), root), "root geometry");
    // Native selector vertex indices: A,B,C,AB,BC,CA (rotated by special).
    constexpr int children[3][4][3] = {{{0, 1, 4}, {4, 2, 0}},
                                       {{0, 3, 5}, {3, 1, 5}, {1, 2, 5}},
                                       {{0, 3, 5}, {3, 1, 4}, {4, 2, 5}, {3, 4, 5}}};
    for (unsigned code = 0; code < 7; ++code) {
        const auto     split   = static_cast<Split>(code);
        const unsigned sides   = code == 0 ? 3 : code <= 3 ? 1 : 2;
        const unsigned special = code == 0 ? 0 : (code - 1) % 3;
        Split          decoded = Split::Invalid;
        require(surface_paint_subdivision_from_selector(sides, special, decoded) && decoded == split &&
                    surface_paint_subdivision_split_sides(split) == sides && surface_paint_subdivision_special_side(split) == special &&
                    surface_paint_subdivision_child_count(split) == sides + 1,
                "split grammar");
        constexpr uint64_t scale = UINT64_MAX / 15;
        for (uint64_t x = 0; x <= 15; ++x)
            for (uint64_t y = 0; y <= 15 - x; ++y) {
                SurfacePaintRationalBarycentric small{{x, y, 15 - x - y}, 15};
                SurfacePaintRationalBarycentric large{{x * scale, y * scale, (15 - x - y) * scale}, UINT64_MAX};
                SurfacePaintChild               expected, actual;
                require(surface_paint_subdivision_select_child(split, small, expected, small) &&
                            surface_paint_subdivision_select_child(split, large, actual, large) && expected == actual,
                        "full-width rational selection");
                for (unsigned i = 0; i < 3; ++i)
                    require(large.numerator[i] == small.numerator[i] * scale, "full-width local transform overflow");
            }
        std::array<BarycentricNumerators, 6> vertices{};
        for (unsigned i = 0; i < 3; ++i) {
            vertices[i][(special + i) % 3]     = 2;
            vertices[3 + i][(special + i) % 3] = vertices[3 + i][(special + i + 1) % 3] = 1;
        }
        for (unsigned c = 0; c <= sides; ++c) {
            SurfacePaintDyadicTriangle triangle;
            require(surface_paint_subdivision_child_triangle(root, split, static_cast<SurfacePaintChild>(c), triangle), "child geometry");
            require(triangle.level == 1, "child level");
            for (unsigned v = 0; v < 3; ++v)
                require(triangle.vertices[v].numerator == vertices[children[sides - 1][c][v]], "ordered selector child vertices");
            // Map a triangular grid into each child. Duplicate edge/vertex points must choose the
            // first triangle that contains them. Recover the original point from returned local weights.
            for (uint64_t x = 0; x <= 6; ++x)
                for (uint64_t y = 0; y <= 6 - x; ++y) {
                    const BarycentricNumerators     weights{x, y, 6 - x - y};
                    SurfacePaintRationalBarycentric source{{}, 12}, local;
                    for (unsigned a = 0; a < 3; ++a)
                        for (unsigned v = 0; v < 3; ++v)
                            source.numerator[a] += weights[v] * triangle.vertices[v].numerator[a];
                    SurfacePaintChild selected = SurfacePaintChild::Invalid;
                    require(surface_paint_subdivision_select_child(split, source, selected, local), "child selection failed");
                    const unsigned ord = static_cast<unsigned>(selected);
                    require(ord <= c && local.denominator == 12 && surface_paint_rational_barycentric_is_valid(local),
                            "boundary ownership");
                    for (unsigned a = 0; a < 3; ++a) {
                        uint64_t reconstructed = 0;
                        for (unsigned v = 0; v < 3; ++v)
                            reconstructed += local.numerator[v] * vertices[children[sides - 1][ord][v]][a];
                        require(reconstructed == 2 * source.numerator[a], "incorrect child-local coordinate");
                    }
                }
        }
    }
    Split unchanged = Split::Red;
    require(!surface_paint_subdivision_from_selector(3, 1, unchanged) && !surface_paint_subdivision_from_selector(2, 3, unchanged) &&
                !surface_paint_subdivision_from_selector(0, 0, unchanged) && unchanged == Split::Red &&
                !surface_paint_subdivision_is_valid(Split::Invalid) && surface_paint_subdivision_child_count(Split::Invalid) == 0,
            "invalid descriptor accepted");
}

static void test_nested_edits()
{
    SurfacePaintSparseHierarchy h;
    const auto                  root = surface_paint_root_cell_key(7);
    const auto                  left = child_key(root, 0), right = child_key(root, 1);
    require(h.refine(root, Split::Bisect1) && h.refine(left, Split::Trisect2) && h.refine(right, Split::Red), "nested refine");
    require(h.refine(root, Split::Red) && h.explicit_node_count() == 10, "existing subdivision changed");
    for (unsigned branch = 0; branch < 2; ++branch)
        for (uint8_t c = 0; c < (branch ? 4 : 3); ++c)
            require(h.write_leaf(child_key(branch ? right : left, c), static_cast<SurfacePaintState>(c + 1)), "write nested leaf");
    const auto                                  canonical = h.snapshot();
    SurfacePaintSparseStructuralSnapshotReceipt receipt;
    require(canonical.nodes.size() == 10 && surface_paint_hierarchy_snapshot_is_valid(canonical) && stream_snapshot(canonical, receipt) &&
                receipt.identity().visible_hash == h.logical_hash(),
            "mixed arity canonical receipt");
    SurfacePaintSparseHierarchy compact;
    require(surface_paint_hierarchy_from_snapshot(canonical, compact), "nested snapshot import");
    for (const auto& node : canonical.nodes) {
        if (node.kind != SurfacePaintHierarchyNodeKind::Uniform)
            continue;
        SurfacePaintDyadicTriangle triangle;
        require(compact.cell_dyadic_triangle(node.key, triangle), "revision-bound geometry");
        SurfacePaintRationalBarycentric center{{}, 3ull << triangle.level};
        for (const auto& vertex : triangle.vertices)
            for (unsigned a = 0; a < 3; ++a)
                center.numerator[a] += vertex.numerator[a];
        SurfacePaintState   state;
        SurfacePaintCellKey found;
        require(compact.query(root.facet_id, center, found, state) && found == node.key && state == node.state, "nested query");
    }
    const auto                 inactive = child_key(root, 2);
    SurfacePaintDyadicTriangle triangle;
    require(!compact.cell_dyadic_triangle(inactive, triangle) && !compact.refine(inactive, Split::Bisect0) &&
                !compact.write_leaf(inactive, SurfacePaintState::Material1) && compact.snapshot() == canonical,
            "inactive child changed hierarchy");
    require(!compact.refine(root, Split::Invalid), "invalid edit accepted");
    for (uint8_t c = 0; c < 3; ++c)
        require(compact.write_leaf(child_key(left, c), SurfacePaintState::Material2), "write equal leaves");
    require(compact.collapse_uniform_subtree(left) && compact.explicit_node_count() == 7, "three equal children failed to collapse");
    require(compact.write_uniform(right, SurfacePaintState::Material2) && compact.collapse_uniform_subtree(root) &&
                compact.explicit_node_count() == 1 && compact.snapshot().nodes[0].subdivision == Split::Red,
            "two equal children failed to collapse");
}

static void test_compact_edits_under_quota()
{
    const auto root = surface_paint_root_cell_key(8);
    const auto leaf = child_key(root, 0), inactive = child_key(root, 2);
    SurfacePaintSparseHierarchy source;
    require(source.refine(root, Split::Bisect0) && source.write_leaf(leaf, SurfacePaintState::Material1), "compact quota fixture");
    const auto snapshot = source.snapshot();
    SurfacePaintSparseHierarchy compact;
    require(surface_paint_hierarchy_from_snapshot(snapshot, compact), "compact quota import");
    {
        SurfacePaintHostMemoryScope no_allocation(0);
        require(!compact.refine(inactive) && !compact.write_leaf(inactive, SurfacePaintState::Material3) &&
                !compact.write_uniform(inactive, SurfacePaintState::Material1) && compact.refine(root, Split::Red) &&
                !compact.write_leaf(root, SurfacePaintState::Material1) && no_allocation.rejected_bytes == 0 &&
                compact.shares_canonical_snapshot(snapshot), "compact rejected or idempotent edit expanded the hierarchy");
    }
    // Measure materialization alone, then allow exactly that peak. The quota can
    // admit the map but cannot accommodate a deeper path's complete child groups.
    SurfacePaintSparseHierarchy measured;
    require(surface_paint_hierarchy_from_snapshot(snapshot, measured), "compact quota calibration");
    uint64_t expand_bytes = 0;
    {
        SurfacePaintHostMemoryScope scope(UINT64_MAX);
        require(measured.write_leaf(leaf, SurfacePaintState::Material2), "compact materialization");
        expand_bytes = scope.peak_bytes;
    }
    bool rejected = false;
    try {
        SurfacePaintHostMemoryScope scope(expand_bytes);
        compact.refine(child_key(leaf, 0), Split::Trisect0);
    } catch (const std::bad_alloc&) { rejected = true; }
    require(rejected && compact.shares_canonical_snapshot(snapshot), "failed split lost immutable compact backing");
}

static void test_failed_allocation()
{
    SurfacePaintSparseHierarchy hierarchy;
    const auto                  root = surface_paint_root_cell_key(77);
    require(hierarchy.write_uniform(root, SurfacePaintState::Material3), "low-memory fixture");
    const auto before = hierarchy.snapshot();
    const auto deep   = child_key(child_key(root, 2), 1);
    // Sweep quotas across several allocations, including a partial adaptive
    // split after its previously uniform ancestors have already been opened.
    size_t failures = 0;
    for (uint64_t quota = 1; quota < 8192; quota += 31) {
        try {
            SurfacePaintHostMemoryScope scope(quota);
            require(hierarchy.refine(deep, Split::Trisect2), "valid deep refine failed");
            break;
        } catch (const std::bad_alloc&) {
            ++failures;
            require(hierarchy.explicit_node_count() == 1 && hierarchy.snapshot() == before, "partial edit after allocation failure");
        }
    }
    require(failures > 1 && hierarchy.explicit_node_count() == 12, "quota sweep did not reach a complete edit");
}

static void test_grammar_and_identity()
{
    const auto                  root = surface_paint_root_cell_key(12);
    SurfacePaintSparseHierarchy h;
    require(h.refine(root, Split::Bisect0) && h.write_leaf(child_key(root, 0), SurfacePaintState::Material1), "build bisection");
    auto source           = h.snapshot();
    auto rotated          = source;
    auto values           = std::vector<SurfacePaintHierarchyNodeSnapshot>(source.nodes.begin(), source.nodes.end());
    values[0].subdivision = Split::Bisect1;
    rotated.nodes.assign(values.begin(), values.end());
    SurfacePaintSparseStructuralIdentity a, b;
    require(surface_paint_sparse_structural_identity(source, a) && surface_paint_sparse_structural_identity(rotated, b) &&
                a.structure_hash != b.structure_hash && a.visible_hash != b.visible_hash && source != rotated &&
                a.visible_hash == surface_paint_hierarchy_snapshot_logical_hash(source),
            "orientation absent from identity");
    SurfacePaintSparseStructuralSnapshotReceipt receipt;
    require(stream_snapshot(rotated, receipt) && receipt.identity() == b, "streamed identity differs");
    SurfacePaintStoreSnapshot volume_snapshot;
    volume_snapshot.volumes.push_back({3, 13, source});
    const auto first_hash                = surface_paint_store_logical_hash(volume_snapshot);
    volume_snapshot.volumes[0].hierarchy = rotated;
    require(surface_paint_store_logical_hash(volume_snapshot) != first_hash, "orientation absent from volume identity");

    using Status = SurfacePaintSparseStructuralStoreStatus;
    SurfacePaintSparseStructuralStore       store;
    const SurfacePaintRevision              initial{1, 1, 1, 1}, next{1, 1, 2, 2};
    SurfacePaintSparseStructuralTransaction transaction;
    SurfacePaintSparseStructuralCandidate   candidate;
    require(SurfacePaintSparseStructuralStore::build(initial, 3, h, store) == Status::Applied &&
                store.prepare_from_receipts(store.snapshot_receipt(), receipt, next, {root}, transaction, candidate) == Status::Applied &&
                store.publish(candidate) == Status::Applied && store.identity() == b && store.undo() == Status::Applied &&
                store.hierarchy().snapshot() == source && store.identity() == a && store.redo() == Status::Applied &&
                store.hierarchy().snapshot() == rotated && store.identity() == b,
            "orientation-only edit lost during structural history");

    auto reject = [&](const SurfacePaintHierarchySnapshot& invalid) {
        require(!surface_paint_hierarchy_snapshot_is_valid(invalid) && !stream_snapshot(invalid, receipt) &&
                    !surface_paint_hierarchy_from_snapshot(invalid, h) && h.snapshot() == source && receipt.snapshot() == rotated,
                "malformed canonical tree published");
    };
    auto mutate = [&](auto edit) {
        std::vector<SurfacePaintHierarchyNodeSnapshot> nodes(source.nodes.begin(), source.nodes.end());
        edit(nodes);
        auto malformed = source;
        malformed.nodes.assign(nodes.begin(), nodes.end());
        reject(malformed);
    };
    mutate([](auto& n) { n[0].subdivision = Split::Red; });      // missing children
    mutate([&](auto& n) { n.push_back({child_key(root, 2)}); }); // extra child
    mutate([&](auto& n) { n[2].key = child_key(root, 2); });     // wrong ordinal, right count
    mutate([](auto& n) { n[1].state = n[2].state; });
    mutate([](auto& n) { n[1].subdivision = Split::Trisect0; });
    mutate([](auto& n) { n[0].subdivision = Split::Invalid; });
}

int main()
{
    try {
        test_native_bisection_snapshot();
        test_ordered_templates();
        test_nested_edits();
        test_grammar_and_identity();
        test_compact_edits_under_quota();
        test_failed_allocation();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
