#include "AdaptivePageFixture.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/PersistentHierarchyImage.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Working/PersistentHierarchyWorking.hpp"
#include <algorithm>
#include <iostream>
#include <stdexcept>
using namespace Slic3r;
using namespace Slic3r::GUI;
void check(bool ok) { if (!ok) throw std::runtime_error("uniform hierarchy regression failed"); }
// Independent expected layout: every facet has root + two Mixed children.
// Multiple parent cursors and the least-significant-first path order must work
// across the compact Store's 4096-node block boundaries and cyclic slot wrap.
static void check_mixed_image_layout()
{
    constexpr uint32_t count = 1024, pages = count * 3u;
    std::vector<SurfacePaintHierarchyNodeSnapshot> nodes;
    for (uint32_t i = 0; i < count; ++i) {
        const auto root = surface_paint_root_cell_key(i * 2u);
        nodes.push_back({root, SurfacePaintHierarchyNodeKind::Mixed, SurfacePaintState::Invalid});
        for (uint8_t c = 0; c < 4; ++c) {
            SurfacePaintCellKey child;
            check(surface_paint_child_cell_key(root, static_cast<SurfacePaintChild>(c), child));
            const bool mixed = c == 0 || c == 3;
            nodes.push_back({child, mixed ? SurfacePaintHierarchyNodeKind::Mixed : SurfacePaintHierarchyNodeKind::Uniform,
                mixed ? SurfacePaintState::Invalid : static_cast<SurfacePaintState>(c)});
            if (mixed) for (uint8_t g = 0; g < 4; ++g) {
                SurfacePaintCellKey grandchild;
                check(surface_paint_child_cell_key(child, static_cast<SurfacePaintChild>(g), grandchild));
                nodes.push_back({grandchild, SurfacePaintHierarchyNodeKind::Uniform,
                    static_cast<SurfacePaintState>(1u + g % 2u)});
            }
        }
    }
    std::sort(nodes.begin(), nodes.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
    SurfacePaintHierarchySnapshot snapshot;
    snapshot.nodes.assign(nodes.begin(), nodes.end());
    check(snapshot.nodes.block_spans() > 1 && surface_paint_hierarchy_snapshot_is_valid(snapshot));
    uint64_t logical_hash = 0;
    for (uint32_t rotation : {0u, 7u, pages + 4u}) {
        GpuPaintPersistentHierarchyEncodeOptions options;
        options.facet_count = count * 2u; options.page_capacity = pages + 5u;
        options.physical_slot_rotation = rotation; options.allocator_epoch = 7; options.working_revision = 9;
        GpuPaintPersistentHierarchyImage image;
        GpuPaintPersistentHierarchyImageReport report;
        check(gpu_paint_encode_persistent_hierarchy_image(snapshot, options, image, report) ==
            GpuPaintPersistentHierarchyImageStatus::Success);
        const auto slot = [&](uint32_t n) { return (rotation + n) % (pages + 5u); };
        check(image.free_count == 5 && image.free_base == slot(pages) && image.pool_header.allocation_count == pages);
        for (uint32_t i = 0; i < count; ++i) {
            check(image.roots[i * 2u].child.slot == slot(i * 3u));
            check(image.roots[i * 2u + 1u].state == uint32_t(SurfacePaintState::Unpainted));
            const auto& children = image.child_blocks[slot(i * 3u)].children;
            check(children[0].child.slot == slot(i * 3u + 1u) && children[3].child.slot == slot(i * 3u + 2u));
            check(children[1].state == 1 && children[2].state == 2);
            for (uint32_t ordinal : {1u, 2u}) for (uint32_t g = 0; g < 4; ++g)
                check(image.child_blocks[slot(i * 3u + ordinal)].children[g].state == 1u + g % 2u);
        }
        SurfacePaintHierarchySnapshot decoded;
        check(gpu_paint_decode_persistent_hierarchy_image(image, decoded, report) ==
            GpuPaintPersistentHierarchyImageStatus::Success && decoded == snapshot);
        if (logical_hash) check(logical_hash == image.logical_hash);
        logical_hash = image.logical_hash;
    }
    // Missing children must fail before a partially encoded image escapes.
    nodes.pop_back(); snapshot.nodes.assign(nodes.begin(), nodes.end());
    GpuPaintPersistentHierarchyEncodeOptions options;
    options.facet_count = count * 2u; options.page_capacity = pages;
    GpuPaintPersistentHierarchyImage untouched; untouched.working_revision = 123;
    GpuPaintPersistentHierarchyImageReport report;
    check(gpu_paint_encode_persistent_hierarchy_image(snapshot, options, untouched, report) ==
        GpuPaintPersistentHierarchyImageStatus::InvalidCanonicalSnapshot && untouched.working_revision == 123);
}

int main()
{
    check_mixed_image_layout();
    {
        const auto snapshot = adaptive_page_fixture();
        GpuPaintPersistentHierarchyEncodeOptions options;
        options.facet_count = 1u; options.page_capacity = 2u; options.allocator_epoch = 7; options.working_revision = 1;
        GpuPaintPersistentHierarchyImage image;
        GpuPaintPersistentHierarchyImageReport report;
        check(gpu_paint_encode_persistent_hierarchy_image(snapshot, options, image, report) ==
            GpuPaintPersistentHierarchyImageStatus::Success);
        check(image.roots[0].tag == 27u && image.pool_header.allocation_count == 2u);
        SurfacePaintHierarchySnapshot decoded;
        check(gpu_paint_decode_persistent_hierarchy_image(image, decoded, report) ==
            GpuPaintPersistentHierarchyImageStatus::Success && decoded == snapshot);
        const auto reference = adaptive_sibling_fixture();
        options.page_capacity = 5u;
        GpuPaintPersistentHierarchyImage sibling_image;
        check(gpu_paint_encode_persistent_hierarchy_image(reference, options, sibling_image, report) ==
            GpuPaintPersistentHierarchyImageStatus::Success);
        SurfacePaintHierarchySnapshot sibling_decoded;
        check(gpu_paint_decode_persistent_hierarchy_image(sibling_image, sibling_decoded, report) ==
            GpuPaintPersistentHierarchyImageStatus::Success && sibling_decoded == reference);
        // At source vertex 1 the rotated Bisect2 root chooses child 1.
        GpuPaintSparseLookupProbe probe;
        probe.barycentric0 = 0u; probe.barycentric1 = probe.denominator; probe.max_depth = 31u;
        GpuPaintSparseLookupResult hit;
        check(gpu_paint_persistent_hierarchy_lookup_reference(image, probe, hit, report) &&
            hit.state == 4u && hit.level == 1u && hit.path_lo == 1u);
        const auto slot = image.roots[0].child.slot;
        image.child_blocks[slot].children[2].state = 1u;
        image.wire_hash = gpu_paint_persistent_hierarchy_image_wire_hash(image);
        check(gpu_paint_decode_persistent_hierarchy_image(image, decoded, report) ==
            GpuPaintPersistentHierarchyImageStatus::InvalidNodeRecord && decoded == snapshot);
    }
    std::vector<SurfacePaintState> states;
    for (uint32_t value = 0; value <= kSurfacePaintMaterialCount; ++value)
        states.push_back(static_cast<SurfacePaintState>(value));
    states.push_back(SurfacePaintState::Inherited);
    for (auto state : states) {
        SurfacePaintHierarchySnapshot snapshot;
        snapshot.default_state = state;
        GpuPaintPersistentHierarchyEncodeOptions options;
        options.facet_count = 19071213;
        options.page_capacity = 1;
        options.allocator_epoch = 1;
        options.working_revision = 1;
        options.allow_implicit_default_roots = true;
        GpuPaintPersistentHierarchyImage image;
        GpuPaintPersistentHierarchyImageReport report;
        check(gpu_paint_encode_persistent_hierarchy_image(snapshot, options, image, report) ==
              GpuPaintPersistentHierarchyImageStatus::Success);
        check(image.roots.empty() && image.root_count == 19071213 &&
              gpu_paint_persistent_hierarchy_has_implicit_default_roots(image));
        check(gpu_paint_validate_persistent_hierarchy_image(image, report) ==
              GpuPaintPersistentHierarchyImageStatus::Success);
        SurfacePaintHierarchySnapshot decoded;
        check(gpu_paint_decode_persistent_hierarchy_image(image, decoded, report) ==
              GpuPaintPersistentHierarchyImageStatus::Success);
        check(decoded.default_state == state && decoded.nodes.empty());
        options.facet_count = 3;
        options.allow_implicit_default_roots = false;
        GpuPaintPersistentHierarchyImage dense;
        check(gpu_paint_encode_persistent_hierarchy_image(snapshot, options, dense, report) ==
              GpuPaintPersistentHierarchyImageStatus::Success);
        check(dense.roots.size() == 3 && dense.roots[2].state == uint32_t(state));
        // Invalid sentinel still fails closed.
        image.default_state = uint32_t(SurfacePaintState::Invalid);
        check(gpu_paint_validate_persistent_hierarchy_image(image, report) ==
              GpuPaintPersistentHierarchyImageStatus::InvalidDefaultState);
    }
    // Historical union can exceed the active queue without exceeding the
    // structural wire limit. Runtime dispatch uses this structural admission;
    // actual queue allocation/overflow recovery remains separately budgeted.
    GpuPaintPersistentHierarchyWorkingWire wire;
    wire.segments.resize(1);
    wire.roots.resize(1);
    wire.initial_frontier.resize(4'000'001u);
    GpuPaintPersistentHierarchyWorkingReport report;
    check(gpu_paint_admit_persistent_hierarchy_working_wire(wire,1048576,UINT64_MAX,report) ==
          GpuPaintPersistentHierarchyWorkingStatus::Success);
    check(report.scratch_bytes == sizeof(GpuPaintPersistentHierarchyWorkingSegmentGpuRecord) +
          sizeof(GpuPaintSparseFixedPointRootGpuRecord) +
          2ull * 1'048'576u * sizeof(GpuPaintPersistentHierarchyWorkingFrontierGpuRecord) +
          sizeof(GpuPaintPersistentHierarchyWorkingControlGpuRecord));
    check(gpu_paint_admit_persistent_hierarchy_working_wire(wire,
          kGpuPaintPersistentHierarchyWorkingMaxFrontier,UINT64_MAX,report) ==
          GpuPaintPersistentHierarchyWorkingStatus::Success);
    check(gpu_paint_admit_persistent_hierarchy_working_wire(wire,4'000'001u,UINT64_MAX,report) ==
          GpuPaintPersistentHierarchyWorkingStatus::InvalidArgument);
    check(gpu_paint_admit_persistent_hierarchy_working_wire(wire,0u,UINT64_MAX,report) ==
          GpuPaintPersistentHierarchyWorkingStatus::InvalidArgument);
    wire.segments.front().operation = uint32_t(GpuPaintWorkingOperation::RegionCells);
    check(gpu_paint_admit_persistent_hierarchy_working_wire(wire,4'000'000u,UINT64_MAX,report) ==
          GpuPaintPersistentHierarchyWorkingStatus::InvalidArgument);
    wire.initial_frontier.pop_back();
    check(gpu_paint_admit_persistent_hierarchy_working_wire(wire,4'000'000u,UINT64_MAX,report) ==
          GpuPaintPersistentHierarchyWorkingStatus::Success);
    wire.initial_frontier.clear();
    // A retained height union may span multiple physical frontier windows.
    wire.initial_height_facets.resize(4'000'001u);
    wire.segments.front().operation = uint32_t(GpuPaintWorkingOperation::HeightRange);
    check(gpu_paint_admit_persistent_hierarchy_working_wire(wire,4'000'000u,UINT64_MAX,report) ==
          GpuPaintPersistentHierarchyWorkingStatus::Success);
    check(gpu_paint_admit_persistent_hierarchy_working_wire(wire,4'000'001u,UINT64_MAX,report) ==
          GpuPaintPersistentHierarchyWorkingStatus::InvalidArgument);
    wire.initial_height_facets.resize(kGpuPaintPersistentHierarchyWorkingMaxHeightRoots + 1u);
    check(gpu_paint_admit_persistent_hierarchy_working_wire(wire,4'000'000u,UINT64_MAX,report) ==
          GpuPaintPersistentHierarchyWorkingStatus::InvalidArgument);
    wire.initial_height_facets.pop_back();
    check(gpu_paint_admit_persistent_hierarchy_working_wire(wire,4'000'000u,UINT64_MAX,report) ==
          GpuPaintPersistentHierarchyWorkingStatus::Success);
    std::cout << "PASS 19M uniform image roundtrip for all materials and Inherited; invalid state; history union admission\n";
}
