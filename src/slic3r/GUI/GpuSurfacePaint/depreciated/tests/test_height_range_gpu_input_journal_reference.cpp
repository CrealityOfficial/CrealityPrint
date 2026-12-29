#include "slic3r/GUI/GpuSurfacePaint/Operations/HeightRange.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Working/StrokePipeline.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Working/PersistentHierarchyWorkingRuntime.hpp"
#include "libslic3r/SurfacePaint/PaintBVH.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/PendingPreviewCandidates.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Archive/WorkingPageArchive.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <iostream>
#include <set>
#include <stdexcept>
#include <utility>

using namespace Slic3r;
using namespace Slic3r::GUI;
static void require(bool ok, const char* message)
{
    if (!ok) throw std::runtime_error(message);
}

static GpuPaintPersistentHierarchyWorkingSegment check_transform(const Transform3d& transform)
{
    // Independent source triangles, including a distant disconnected surface.
    // The two outside triangles must not enter the height wire. Crossing facets
    // must remain whole roots for the GPU to refine, never be CPU-clipped.
    indexed_triangle_set its;
    const float heights[5][3] = {{1,1,1}, {3,3,3}, {1,3,5}, {6,6,6}, {3,3,3}};
    for (int facet = 0; facet < 5; ++facet) {
        const double x = facet == 4 ? 100. : double(facet * 3);
        for (int vertex = 0; vertex < 3; ++vertex) {
            Vec3d world(x + (vertex == 1 ? 1. : 0.), vertex == 2 ? 1. : 0., heights[facet][vertex]);
            its.vertices.push_back((transform.inverse() * world).cast<float>());
        }
        its.indices.emplace_back(facet * 3, facet * 3 + 1, facet * 3 + 2);
    }
    TriangleMesh mesh(its);
    MeshChunkTree tree;
    PaintChunkBuildParams params;
    params.target_facets_per_chunk = 1;
    tree.build_from_mesh(mesh, params);
    const auto metric = make_surface_paint_transform_metric(transform);
    GpuPaintStrokeBrushSample sample;
    sample.cursor_type = TriangleSelector::HEIGHT_RANGE;
    sample.p0 = (transform.inverse() * Vec3d(0,0,2)).cast<float>();
    sample.radius = 2.f;
    sample.state_value = 2;
    GpuPaintPersistentHierarchyWorkingSegment segment;
    GpuPaintPersistentHierarchySegmentBuildReport report;
    const auto precision = surface_paint_default_precision_contract();
    require(gpu_paint_build_height_range_segment(mesh, tree, metric, sample, precision, segment, report) ==
        GpuPaintPersistentHierarchySegmentBuildStatus::Success, "height input must build");
    require(segment.operation == GpuPaintWorkingOperation::HeightRange, "height discriminator missing");
    std::set<uint32_t> facets;
    for (const auto& root : segment.roots) facets.insert(root.facet_id);
    require(facets == std::set<uint32_t>({1,2,4}), "slab must include disconnected and boundary facets only");
    require(report.target_cell_size_world <= .1f, "height precision must retain legacy boundary resolution");
    const auto& fp = segment.fixed_point;
    for (const auto& root : segment.roots) {
        require(gpu_paint_sparse_fixed_point_root_is_valid(root), "fixed root outside safe integer range");
        const int32_t z[] = {root.az, root.bz, root.cz};
        const double centre = metric.local_to_world_linear.row(2).dot(sample.p0.cast<double>()) + 1.;
        for (int corner = 0; corner < 3; ++corner) {
            const auto& local = mesh.its.vertices[size_t(mesh.its.indices[root.facet_id][corner])];
            const double expected = metric.local_to_world_linear.row(2).dot(local.cast<double>()) - centre;
            require(std::abs(z[corner] * fp.quantum_world - expected) <= fp.quantum_world,
                "height quantization must respect rotation, scale, mirror and translation");
        }
        if (root.facet_id != 2) {
            require(std::abs(root.az) <= int(fp.inside_radius_q) &&
                std::abs(root.bz) <= int(fp.inside_radius_q) &&
                std::abs(root.cz) <= int(fp.inside_radius_q), "interior root must have a uniform proof");
        } else {
            require(root.az < -int(fp.outside_radius_q) && root.cz > int(fp.outside_radius_q),
                "boundary root must preserve both outside endpoints for GPU refinement");
        }
    }
    GpuPaintPersistentHierarchyWorkingWire wire, brush_wire;
    GpuPaintPersistentHierarchyWorkingReport wire_report;
    require(gpu_paint_build_persistent_hierarchy_working_wire({segment}, 2, wire, wire_report) ==
        GpuPaintPersistentHierarchyWorkingStatus::Success, "height wire must be admitted");
    require(wire.segments.front().operation == uint32_t(GpuPaintWorkingOperation::HeightRange),
        "height operation must reach the std430 descriptor");
    auto brush = segment;
    brush.operation = GpuPaintWorkingOperation::Brush;
    require(gpu_paint_build_persistent_hierarchy_working_wire({brush}, 2, brush_wire, wire_report) ==
        GpuPaintPersistentHierarchyWorkingStatus::Success, "brush wire compatibility");
    require(wire.prefix_payload_hashes != brush_wire.prefix_payload_hashes,
        "operation must participate in append-prefix identity");
    GpuPaintPersistentHierarchyWorkingWire erase_wire;
    require(gpu_paint_build_persistent_hierarchy_working_wire({segment}, 0u, erase_wire, wire_report) ==
        GpuPaintPersistentHierarchyWorkingStatus::Success && erase_wire.target_state == 0u &&
        erase_wire.segments.front().target_state == 0u,
        "height erase must retain Unpainted in the GPU wire");
    require(gpu_paint_build_persistent_hierarchy_working_wire({brush}, 0u, erase_wire, wire_report) ==
        GpuPaintPersistentHierarchyWorkingStatus::Success && erase_wire.segments.front().target_state == 0u,
        "brush erase must retain Unpainted in the GPU wire");
    GpuPaintHeightRangePreview erase_preview;
    require(gpu_paint_append_height_range_preview(erase_preview, 2., 1., 0u) &&
        erase_preview.target_state == 0u && !erase_preview.bands.empty(),
        "immediate erase is an explicit Unpainted band, not removal of the overlay");
    // Both operation descriptors retain the full material ID; zero remains erase.
    for (const auto* operation : {&segment, &brush}) {
        for (uint32_t target : {0u, 5u, 6u, 9u, 16u, 17u, 18u, 31u, 32u, 63u, 64u}) {
            GpuPaintPersistentHierarchyWorkingWire colored;
            require(gpu_paint_build_persistent_hierarchy_working_wire({*operation}, target, colored, wire_report) ==
                GpuPaintPersistentHierarchyWorkingStatus::Success && colored.target_state == target &&
                colored.segments.front().target_state == target, "material ID survives brush/height wire");
            const auto retained_hash = colored.prefix_payload_hashes;
            for (uint32_t bad : {65u, 254u, 255u, 256u, UINT32_MAX})
                require(gpu_paint_build_persistent_hierarchy_working_wire({*operation}, bad, colored, wire_report) ==
                    GpuPaintPersistentHierarchyWorkingStatus::InvalidTargetState && colored.target_state == target &&
                    colored.prefix_payload_hashes == retained_hash, "invalid material fails without narrowing or mutation");
        }
    }
    GpuPaintHeightRangePreview high_preview;
    require(gpu_paint_append_height_range_preview(high_preview, 2., 1., 64u) && high_preview.target_state == 64u,
        "high material immediate height preview");
    require(!gpu_paint_append_height_range_preview(high_preview, 2., 1., 254u) && high_preview.target_state == 64u,
        "structural sentinel cannot become a preview material");
    auto invalid = segment;
    invalid.operation = static_cast<GpuPaintWorkingOperation>(99);
    require(gpu_paint_build_persistent_hierarchy_working_wire({invalid}, 2, brush_wire, wire_report) ==
        GpuPaintPersistentHierarchyWorkingStatus::InvalidFixedPointContract, "unknown operation must fail closed");
    auto invalid_metric = metric;
    invalid_metric.valid = false;
    require(gpu_paint_build_height_range_segment(mesh, tree, invalid_metric, sample, precision, segment, report) ==
        GpuPaintPersistentHierarchySegmentBuildStatus::InvalidTransform, "invalid metric must be rejected");
    require(segment.roots.size() == 3, "failed input must preserve the previous output value");
    return segment;
}


static void check_paged_brush_root_batches(const GpuPaintPersistentHierarchyWorkingSegment& prototype)
{
    auto brush = prototype;
    brush.operation = GpuPaintWorkingOperation::Brush;
    brush.roots.resize(197u);
    for (uint32_t i = 0; i < brush.roots.size(); ++i) {
        brush.roots[i] = prototype.roots[i % prototype.roots.size()];
        brush.roots[i].facet_id = 999u - i;
    }
    std::vector<GpuPaintPersistentHierarchyWorkingSegment> batches;
    require(gpu_paint_partition_working_segment_roots(brush, 1u, batches) && batches.size() == 197u,
        "wide paged brush must remain schedulable at one source root per descriptor");
    GpuPaintPersistentHierarchyWorkingWire wire;
    GpuPaintPersistentHierarchyWorkingWireAppendState append;
    GpuPaintPersistentHierarchyWorkingReport report;
    for (size_t i = 0; i < batches.size(); ++i) {
        const auto& batch = batches[i];
        require(batch.roots.size() == 1u && batch.operation == brush.operation &&
            batch.fixed_point.quantum_world == brush.fixed_point.quantum_world &&
            batch.fixed_point.max_lod == brush.fixed_point.max_lod &&
            batch.fixed_point.coordinate_error_q == brush.fixed_point.coordinate_error_q &&
            batch.coverage.pattern_version == brush.coverage.pattern_version &&
            batch.coverage.coverage_radius_q == brush.coverage.coverage_radius_q &&
            std::memcmp(&batch.roots.front(), &brush.roots[brush.roots.size() - 1u - i], sizeof(brush.roots[i])) == 0,
            "root scheduling must preserve every fixed predicate, source ID and precision");
        require(gpu_paint_append_persistent_hierarchy_working_wire(batch, 0u, 1000u, wire, append, report) ==
            GpuPaintPersistentHierarchyWorkingStatus::Success, "all erase roots must append into the same private wire");
    }
    require(wire.target_state == 0u && wire.roots.size() == brush.roots.size() &&
        wire.initial_frontier.size() == brush.roots.size(), "erase batches lost roots or changed Unpainted state");
    require(!gpu_paint_partition_working_segment_roots(brush, 0u, batches) && batches.size() == 197u,
        "rejected partition must preserve the existing batch output");
    auto duplicate = brush;
    duplicate.roots.back() = duplicate.roots.front();
    require(!gpu_paint_partition_working_segment_roots(std::move(duplicate), 1u, batches) && batches.size() == 197u,
        "partition must not hide duplicate roots in separate segments");
    require(gpu_paint_partition_working_segment_roots(brush, 16u, batches) &&
        batches.size() == 13u && batches.back().roots.size() == 5u, "root batch remainder lost");
}

static void check_paged_brush_bounded_batches(const GpuPaintPersistentHierarchyWorkingSegment& prototype)
{
    constexpr uint32_t count = 101u;
    auto brush = prototype;
    brush.operation = GpuPaintWorkingOperation::Brush;
    brush.roots.assign(count, prototype.roots.front());
    GpuPaintWorkingPageArchive archive;
    archive.source_root_count = count;
    auto directory = std::make_shared<GpuPaintArchiveRootDirectoryPage>();
    directory->fill(UINT32_MAX);
    archive.root_directory.push_back(directory);
    for (uint32_t facet = 0u; facet < count; ++facet) {
        brush.roots[facet].facet_id = count - 1u - facet;
        auto blocks = std::make_shared<GpuPaintArchiveBlockReferences>();
        if (facet == 55u) {
            for (uint32_t block = 0u; block < 26u; ++block)
                blocks->push_back(100u + block);
        } else {
            blocks->push_back(facet / 3u);
        }
        (*directory)[facet] = facet;
        archive.roots.push_back({facet, {}, std::move(blocks), {}});
    }
    std::vector<GpuPaintPersistentHierarchyWorkingSegment> batches;
    GpuPaintPagedBrushBatchReport report;
    require(gpu_paint_partition_paged_brush_segment(brush, &archive, batches, &report) &&
        batches.size() < count && report.batch_count == batches.size() &&
        report.oversized_singletons == 1u,
        "bounded brush partition must group ordinary roots and isolate an oversized dependency");
    size_t cursor = 0u;
    for (const auto& batch : batches) {
        std::set<uint32_t> dependencies;
        require(!batch.roots.empty() &&
            batch.roots.size() <= kGpuPaintPagedBrushRootsPerBatch &&
            batch.operation == brush.operation &&
            batch.fixed_point.quantum_world == brush.fixed_point.quantum_world &&
            batch.coverage.coverage_radius_q == brush.coverage.coverage_radius_q,
            "bounded brush batch changed its frozen paint contract");
        for (const auto& root : batch.roots) {
            require(root.facet_id == cursor++,
                "bounded brush batch changed canonical root order");
            const auto* archived = archive.root(root.facet_id);
            dependencies.insert(archived->blocks->begin(), archived->blocks->end());
        }
        require(dependencies.size() <= kGpuPaintPagedBrushBaselineBlocksPerBatch ||
            batch.roots.size() == 1u,
            "bounded brush batch exceeded its baseline block contract");
    }
    require(cursor == count, "bounded brush partition lost a source root");
    auto duplicate = brush;
    duplicate.roots.back() = duplicate.roots.front();
    require(!gpu_paint_partition_paged_brush_segment(
        duplicate, &archive, batches, &report) && report.batch_count != 0u,
        "invalid brush must preserve the previous output");
}

static void check_height_page_contract(const GpuPaintPersistentHierarchyWorkingSegment& prototype)
{
    // Exercise many dependency layouts/revisions, not a particular stroke id.
    // Only directory metadata is needed: partition must never load page payloads.
    constexpr uint32_t count = 257u;
    auto input = prototype;
    input.roots.assign(count, prototype.roots.front());
    for (uint32_t i = 0u; i < count; ++i) {
        auto& root = input.roots[i];
        root.facet_id = count - 1u - i;
        root.az = root.bz = root.cz = 0;
    }
    for (uint32_t revision = 1u; revision <= 24u; ++revision) {
        GpuPaintWorkingPageArchive archive;
        archive.source_root_count = count;
        archive.revision = revision;
        auto directory = std::make_shared<GpuPaintArchiveRootDirectoryPage>();
        directory->fill(UINT32_MAX);
        archive.root_directory.push_back(directory);
        for (uint32_t facet = 0u; facet < count; ++facet) {
            auto blocks = std::make_shared<GpuPaintArchiveBlockReferences>();
            // Shared as well as disjoint block sets, in changing physical order.
            if (facet % 7u != 0u) {
                blocks->push_back((facet / 3u + revision * 11u) % 193u);
                blocks->push_back((facet * 5u + revision) % 193u);
                std::sort(blocks->begin(), blocks->end());
                blocks->erase(std::unique(blocks->begin(), blocks->end()), blocks->end());
            }
            (*directory)[facet] = facet;
            archive.roots.push_back({facet, {}, std::move(blocks), {}});
        }
        for (uint32_t limit : {4u, 16u, kGpuPaintArchiveWorkingPinGuarantee}) {
            GpuPaintHeightRangePageBudget budget{&archive, limit, false};
            GpuPaintHeightRangeBatchReport report;
            std::vector<GpuPaintPersistentHierarchyWorkingSegment> batches;
            require(gpu_paint_partition_height_range_segment(input, batches, 31u, 131072u, &report, &budget),
                "dependency-aware height partition failed");
            size_t cursor = 0u;
            uint32_t observed_max = 0u;
            for (const auto& batch : batches) {
                std::set<uint32_t> dependencies;
                require(!batch.roots.empty() && batch.roots.size() <= 31u &&
                    batch.operation == input.operation &&
                    batch.fixed_point.quantum_world == input.fixed_point.quantum_world &&
                    batch.fixed_point.max_lod == input.fixed_point.max_lod &&
                    batch.coverage.pattern_version == input.coverage.pattern_version &&
                    batch.coverage.categorical_threshold_u16 == input.coverage.categorical_threshold_u16,
                    "page partition changed paint contract");
                for (const auto& root : batch.roots) {
                    require(cursor < input.roots.size() &&
                        std::memcmp(&root, &input.roots[cursor++], sizeof(root)) == 0,
                        "page partition lost, duplicated or changed a source root");
                    const auto* archived = archive.root(root.facet_id);
                    dependencies.insert(archived->blocks->begin(), archived->blocks->end());
                }
                require(dependencies.size() <= limit, "minimum input unit exceeds an empty working cache");
                observed_max = std::max(observed_max, static_cast<uint32_t>(dependencies.size()));
            }
            require(cursor == count && report.max_batch_blocks == observed_max &&
                (limit != 4u || report.page_budget_splits != 0u), "page budget report or complete coverage mismatch");
            budget.repeated_input = true;
            require(gpu_paint_partition_height_range_segment(input, batches, 31u, 131072u, &report, &budget) &&
                batches.size() == count && std::all_of(batches.begin(), batches.end(),
                    [](const auto& batch) { return batch.roots.size() == 1u; }),
                "pending earlier input needs independently schedulable roots");
        }
    }
    // Exact capacity is legal; an oversized ROOT is different from a splittable
    // group. A rejected partition must not replace any previously accepted input.
    GpuPaintWorkingPageArchive archive;
    archive.source_root_count = count;
    auto directory = std::make_shared<GpuPaintArchiveRootDirectoryPage>();
    directory->fill(UINT32_MAX);
    archive.root_directory.push_back(directory);
    auto blocks = std::make_shared<GpuPaintArchiveBlockReferences>();
    for (uint32_t b = 0u; b < kGpuPaintArchiveWorkingPinGuarantee; ++b) blocks->push_back(b);
    const uint32_t facet = input.roots.front().facet_id;
    (*directory)[facet] = 0u;
    archive.roots.push_back({facet, {}, blocks, {}});
    GpuPaintHeightRangePageBudget budget{&archive, kGpuPaintArchiveWorkingPinGuarantee, false};
    GpuPaintHeightRangeBatchReport report;
    std::vector<GpuPaintPersistentHierarchyWorkingSegment> batches;
    require(gpu_paint_partition_height_range_segment(input, batches, count, 131072u, &report, &budget) &&
        batches.size() == 1u && report.max_batch_blocks == budget.block_limit,
        "exact block capacity or uniform roots were rejected");
    blocks->push_back(budget.block_limit);
    require(!gpu_paint_partition_height_range_segment(input, batches, count, 131072u, &report, &budget) &&
        report.oversized_page_facet == facet && batches.size() == 1u && batches.front().roots.size() == count,
        "oversized root must reject atomically with an identifiable facet");
    budget.block_limit = 0u;
    require(!gpu_paint_partition_height_range_segment(input, batches, count, 131072u, &report, &budget),
        "zero page budget was accepted");
}

static void check_height_batches(const GpuPaintPersistentHierarchyWorkingSegment& prototype)
{
    std::vector<GpuPaintPersistentHierarchyWorkingSegment> batches;
    require(gpu_paint_partition_height_range_segment(prototype, batches) && batches.size() == 1 &&
        batches.front().roots.size() == prototype.roots.size(), "small height input must remain one batch");
    require(!gpu_paint_partition_height_range_segment(prototype, batches, 0), "zero batch limit must fail");
    auto invalid = prototype;
    invalid.operation = GpuPaintWorkingOperation::Brush;
    require(!gpu_paint_partition_height_range_segment(invalid, batches), "brush must not use height partitioning");
    invalid = prototype;
    invalid.roots.clear();
    require(!gpu_paint_partition_height_range_segment(invalid, batches), "empty height input must fail");
    require(batches.size() == 1 && batches.front().roots.size() == prototype.roots.size(),
        "rejected partition must preserve previous output");

    // Actual root demand from the 8,461,756-facet failure, including a short
    // final batch. Uniform roots isolate the source-count limit; the sliver
    // regression below independently exercises the refinement-work limit.
    auto uniform = prototype;
    for (auto& root : uniform.roots)
        root.az = root.bz = root.cz = 0;
    constexpr uint32_t root_count = 448809u;
    auto large = uniform;
    large.roots.resize(root_count);
    for (uint32_t i = 0; i < root_count; ++i) {
        const uint32_t facet = root_count - i - 1u;
        large.roots[i] = uniform.roots[facet % uniform.roots.size()];
        large.roots[i].facet_id = facet;
    }
    require(gpu_paint_partition_height_range_segment(std::move(large), batches), "large height input must partition");
    require(batches.size() == 55, "448809 roots must become 55 bounded work segments");
    require(batches.back().roots.size() == 6441, "last batch must retain every remainder root");
    GpuPaintPersistentHierarchyWorkingWire wire;
    GpuPaintPersistentHierarchyWorkingWireAppendState append_state;
    GpuPaintPersistentHierarchyWorkingReport report;
    uint32_t next_facet = root_count;
    for (const auto& batch : batches) {
        require(!batch.roots.empty() && batch.roots.size() <= kGpuPaintHeightRangeRootsPerBatch,
            "no dispatch batch may contain the whole large height input");
        require(batch.operation == GpuPaintWorkingOperation::HeightRange &&
            batch.fixed_point.quantum_world == prototype.fixed_point.quantum_world &&
            batch.fixed_point.coordinate_error_q == prototype.fixed_point.coordinate_error_q &&
            batch.coverage.pattern_version == prototype.coverage.pattern_version,
            "partition must retain the frozen height lattice and coverage pattern");
        for (const auto& root : batch.roots)
            require(root.facet_id == --next_facet, "partition must preserve source traversal without loss or duplication");
        require(gpu_paint_append_persistent_hierarchy_working_wire(batch, 2, root_count, wire, append_state, report) ==
            GpuPaintPersistentHierarchyWorkingStatus::Success, "all height batches must append into one stroke wire");
    }
    require(next_facet == 0 && wire.roots.size() == root_count && wire.initial_frontier.size() == root_count,
        "one wire must retain every reached root and frontier member");
    std::vector<bool> seen(root_count, false);
    uint32_t root_offset = 0;
    for (const auto& descriptor : wire.segments) {
        require(descriptor.root_offset == root_offset && descriptor.root_count <= kGpuPaintHeightRangeRootsPerBatch,
            "descriptor ranges must be contiguous and bounded");
        require(descriptor.operation == uint32_t(GpuPaintWorkingOperation::HeightRange) && descriptor.target_state == 2 &&
            descriptor.relation_dimensions == prototype.fixed_point.relation_dimensions &&
            descriptor.brush_end_q == prototype.fixed_point.brush_end_q &&
            descriptor.inside_radius_q == prototype.fixed_point.inside_radius_q &&
            descriptor.outside_radius_q == prototype.fixed_point.outside_radius_q &&
            descriptor.precision_edge_limit_q == prototype.fixed_point.precision_edge_limit_q &&
            descriptor.max_lod == prototype.fixed_point.max_lod &&
            descriptor.inside_proof_enabled == prototype.fixed_point.inside_proof_enabled &&
            descriptor.coverage_radius_q == prototype.coverage.coverage_radius_q &&
            descriptor.sample_count == prototype.coverage.sample_count &&
            descriptor.categorical_threshold_u16 == prototype.coverage.categorical_threshold_u16,
            "all batches must preserve the original operation, target, precision and coverage");
        for (uint32_t i = 0; i < descriptor.root_count; ++i) {
            const auto& root = wire.roots[root_offset + i];
            require(root.facet_id < root_count && !seen[root.facet_id], "wire root identity must be unique and complete");
            seen[root.facet_id] = true;
            const auto& expected = uniform.roots[root.facet_id % uniform.roots.size()];
            require(root.ax == expected.ax && root.ay == expected.ay && root.az == expected.az &&
                root.bx == expected.bx && root.by == expected.by && root.bz == expected.bz &&
                root.cx == expected.cx && root.cy == expected.cy && root.cz == expected.cz &&
                root.reserved0 == expected.reserved0 && root.reserved1 == expected.reserved1,
                "batch append must not change source geometry, including crossing endpoints");
            if (i != 0)
                require(wire.roots[root_offset + i - 1].facet_id < root.facet_id, "each descriptor must have canonical roots");
        }
        root_offset += descriptor.root_count;
    }
    require(root_offset == root_count, "descriptor ranges must cover the entire input");
}


static void check_tall_height_slivers()
{
    // Cylinder wall: 360 narrow quads, each split into two triangles. The
    // immutable scalar input is the same for any XY width, including slivers.
    // Z spans 100 mm and the band spans 8 mm, at 0.1 mm boundary precision.
    GpuPaintPersistentHierarchyWorkingSegment cylinder;
    cylinder.operation = GpuPaintWorkingOperation::HeightRange;
    auto& fp = cylinder.fixed_point;
    fp.quantum_world = 1. / 32768.;
    fp.relation_dimensions = 3;
    fp.max_lod = 16;
    fp.coordinate_error_q = 18;
    fp.inside_proof_enabled = 1;
    cylinder.coverage.coverage_radius_q = 131727u; // (4 + 0.02) mm
    fp.inside_radius_q = cylinder.coverage.coverage_radius_q - fp.coordinate_error_q;
    fp.outside_radius_q = cylinder.coverage.coverage_radius_q + fp.coordinate_error_q;
    fp.precision_edge_limit_q = 3240u;
    for (uint32_t facet = 0; facet < 720; ++facet) {
        GpuPaintSparseFixedPointRootGpuRecord root;
        root.facet_id = facet;
        root.az = -50 * 32768;
        root.bz = 50 * 32768;
        root.cz = (facet % 2 == 0 ? -50 : 50) * 32768;
        cylinder.roots.emplace_back(root);
    }
    const auto tall_work = gpu_paint_height_range_root_work_estimate(cylinder.roots.front(), fp);
    require(tall_work > 1000u, "tiny XY area must not hide a tall root's refinement cost");
    auto inside = cylinder.roots.front();
    inside.az = inside.bz = inside.cz = 0;
    require(gpu_paint_height_range_root_work_estimate(inside, fp) == 1u, "uniform interior roots need no boundary refinement");
    inside.az = inside.bz = inside.cz = 100 * 32768;
    require(gpu_paint_height_range_root_work_estimate(inside, fp) == 1u, "disjoint roots need no boundary refinement");
    auto finer = fp;
    finer.precision_edge_limit_q /= 2;
    require(gpu_paint_height_range_root_work_estimate(cylinder.roots.front(), finer) > tall_work,
        "batch work must scale with frozen precision");
    std::vector<GpuPaintPersistentHierarchyWorkingSegment> batches;
    GpuPaintHeightRangeBatchReport report;
    require(gpu_paint_partition_height_range_segment(cylinder, batches,
        kGpuPaintHeightRangeRootsPerBatch, kGpuPaintHeightRangeWorkPerBatch, &report), "cylinder input must partition");
    require(batches.size() > 1 && report.refined_root_count == 720 && report.oversized_singleton_count == 0 &&
        report.max_batch_work <= kGpuPaintHeightRangeWorkPerBatch,
        "a cylinder below the root limit must still split into bounded work batches");
    uint32_t facet = 0;
    for (const auto& batch : batches) {
        uint64_t work = 0;
        require(batch.fixed_point.precision_edge_limit_q == fp.precision_edge_limit_q &&
            batch.coverage.coverage_radius_q == cylinder.coverage.coverage_radius_q,
            "partitioning must not trade height precision or band width for speed");
        for (const auto& root : batch.roots) {
            require(root.facet_id == facet && root.az == cylinder.roots[facet].az &&
                root.bz == cylinder.roots[facet].bz && root.cz == cylinder.roots[facet].cz,
                "every sliver must preserve both outside endpoints and its stable identity");
            ++facet;
            work += gpu_paint_height_range_root_work_estimate(root, batch.fixed_point);
        }
        require(work <= kGpuPaintHeightRangeWorkPerBatch, "no cylinder batch may hide excessive refinement work");
    }
    require(facet == 720, "cylinder batching must preserve the complete wall");
    const auto previous_batch_count = batches.size();
    require(!gpu_paint_partition_height_range_segment(cylinder, batches, 8192u, 0u) &&
        batches.size() == previous_batch_count, "zero work budget must reject transactionally");
    // An indivisible root keeps its exact geometry and is explicitly reported;
    // do not clamp its cost or silently drop it to satisfy a scheduling target.
    cylinder.roots.resize(1);
    require(gpu_paint_partition_height_range_segment(cylinder, batches, 8192u, tall_work - 1u, &report) &&
        batches.size() == 1 && report.oversized_singleton_count == 1 && report.max_batch_work == tall_work,
        "oversized singleton must retain its full demand for runtime admission");
    auto invalid = fp;
    invalid.inside_proof_enabled = 0;
    require(gpu_paint_height_range_root_work_estimate(cylinder.roots.front(), invalid) == 0,
        "linear boundary estimate requires the height uniform-interior proof");
}

static void check_capacity_recovery()
{
    constexpr uint32_t frontier = kGpuPaintPersistentHierarchyWorkingOverflowFrontier;
    constexpr uint32_t cow = kGpuPaintPersistentHierarchyWorkingOverflowCowOverride;
    constexpr uint32_t work = kGpuPaintPersistentHierarchyWorkingOverflowWork;
    constexpr uint32_t capacity = 1048576u;
    require(gpu_paint_persistent_hierarchy_frontier_growth_allowed(0, 0, frontier | cow, capacity, true),
        "simultaneous frontier/COW overflow from the large height input must be recoverable");
    require(gpu_paint_persistent_hierarchy_frontier_growth_allowed(0, 0, frontier | cow | work, capacity, true),
        "work-quantum exhaustion must not hide a recoverable capacity failure");
    require(gpu_paint_persistent_hierarchy_frontier_growth_allowed(0, 0, frontier, capacity, false),
        "frontier-only overflow must retain its existing recovery");
    require(!gpu_paint_persistent_hierarchy_frontier_growth_allowed(0, 0, frontier | cow, capacity, false),
        "mixed overflow must not promise growth when COW cannot grow");
    require(!gpu_paint_persistent_hierarchy_frontier_growth_allowed(1, 0, frontier | cow, capacity, true) &&
        !gpu_paint_persistent_hierarchy_frontier_growth_allowed(0, 1, frontier | cow, capacity, true) &&
        !gpu_paint_persistent_hierarchy_frontier_growth_allowed(0, 0, frontier | (1u << 31), capacity, true),
        "shader, journal and unknown faults must keep their own failure gates");
    require(!gpu_paint_persistent_hierarchy_frontier_growth_allowed(0, 0, cow, capacity, true) &&
        !gpu_paint_persistent_hierarchy_frontier_growth_allowed(0, 0, frontier, 0, true) &&
        !gpu_paint_persistent_hierarchy_frontier_growth_allowed(0, 0, frontier,
            kGpuPaintPersistentHierarchyWorkingMaxFrontier, true), "frontier recovery must respect demand and hard limits");

    const uint32_t floor = gpu_paint_persistent_hierarchy_cow_retry_floor(393216u, 393217u, 0u, capacity);
    require(floor == 491520u, "one failed reservation must not produce a one-page retry");
    require(gpu_paint_persistent_hierarchy_cow_retry_floor(393216u, 393217u, 600000u, capacity) == 600000u &&
        gpu_paint_persistent_hierarchy_cow_retry_floor(393216u, 700000u, 0u, capacity) == 700000u,
        "retry floor must retain prior demand and the observed allocation cursor");
    require(gpu_paint_persistent_hierarchy_cow_retry_floor(capacity - 1, capacity, 0, capacity) == capacity &&
        gpu_paint_persistent_hierarchy_cow_retry_floor(capacity, capacity, 0, capacity) == capacity &&
        gpu_paint_persistent_hierarchy_cow_retry_floor(UINT32_MAX - 1u, UINT32_MAX, 0, UINT32_MAX) == UINT32_MAX,
        "retry growth must clamp to the maximum without integer overflow");

    // Reproduce the 1 GiB startup rebalance with a journal floor that cannot
    // shrink: a budget fitting only the failed capacity+1 must now reject;
    // a budget fitting real progress may rebalance, but must retain that floor.
    constexpr uint64_t budget = 1024ull * 1024ull * 1024ull;
    constexpr uint32_t journal = 1408479u;
    constexpr uint32_t requested_pages = 786432u;
    const auto plan = [&](uint32_t fits_pages) {
        return gpu_paint_plan_persistent_hierarchy_initial_capacities(journal, journal, requested_pages, floor,
            budget + uint64_t(requested_pages - fits_pages) * kGpuPaintPersistentHierarchyCowPeakBytesPerPage, budget);
    };
    require(!plan(393217u).valid, "budget rebalance must not undo the retry floor and re-enter the one-page loop");
    const auto fits = plan(floor);
    require(fits.valid && fits.selected_cow_page_capacity >= floor, "admitted rebalance must leave material retry headroom");
}

static void check_immediate_height_preview()
{
    GpuPaintStrokeSession session;
    auto& preview = session.height_range_preview;
    // Two separate samples must never color the gap between them. Contained
    // samples must not force another TBO upload on every mouse event.
    require(gpu_paint_append_height_range_preview(preview, 30., 8., 2u) &&
        gpu_paint_append_height_range_preview(preview, 10., 8., 2u), "accepted bands must accumulate");
    const auto contains = [&](float z) {
        return std::any_of(preview.bands.begin(), preview.bands.end(),
            [z](const auto& band) { return z >= band[0] && z <= band[1]; });
    };
    require(preview.bands.size() == 2u && contains(14.f) && contains(34.f) && !contains(24.f),
        "height drag must preserve unpainted gaps");
    const uint64_t revision = preview.revision;
    require(gpu_paint_append_height_range_preview(preview, 12., 2., 2u) && preview.revision == revision,
        "contained interval must keep the upload revision stable");
    require(gpu_paint_append_height_range_preview(preview, 17., 14., 2u) && preview.bands.size() == 1u &&
        contains(24.f) && !contains(9.f) && !contains(39.f), "a bridging sample must merge both overlaps");
    const auto retained_bands = preview.bands;
    const uint64_t retained_revision = preview.revision;
    require(!gpu_paint_append_height_range_preview(preview, 40., 8., 3u) &&
        !gpu_paint_append_height_range_preview(preview, 40., 0., 2u) &&
        !gpu_paint_append_height_range_preview(preview, std::numeric_limits<double>::infinity(), 8., 2u) &&
        !gpu_paint_append_height_range_preview(preview, 40., std::numeric_limits<double>::quiet_NaN(), 2u) &&
        preview.bands == retained_bands && preview.revision == retained_revision && preview.target_state == 2u,
        "invalid or different-material input must leave accepted preview intact");

    session.active = true;
    session.working_operation = GpuPaintWorkingOperation::HeightRange;
    preview.stroke_id = 17u;
    preview.z_row = Vec3f::UnitZ();
    session.reset();
    require(!session.active && session.height_range_preview.bands.empty() &&
        session.height_range_preview.stroke_id == 0u && session.height_range_preview.revision == 0u,
        "cancel/end/reset must remove every provisional interval");

    // Check the fragment-space contract against world coordinates on the whole
    // circumference, including rotated, mirrored, scaled and translated meshes.
    Transform3d transform = Transform3d::Identity();
    transform.translate(Vec3d(17., -9., 53.));
    transform.rotate(Eigen::AngleAxisd(0.7, Vec3d::UnitX()));
    transform.scale(Vec3d(-2., 3., .5));
    preview.z_row = transform.linear().row(2).transpose().cast<float>();
    const Vec3d local_lower = transform.inverse() * Vec3d(0., 0., 20.);
    const double affine_lower = transform.linear().row(2).dot(local_lower);
    require(gpu_paint_append_height_range_preview(preview, affine_lower, 8., 4u), "affine band must build");
    for (int angle = 0; angle < 360; angle += 5) {
        const double theta = double(angle) * 3.14159265358979323846 / 180.;
        for (double z : {19., 20.5, 24., 27.5, 29.}) {
            const Vec3f local = (transform.inverse() * Vec3d(10. * std::cos(theta), 10. * std::sin(theta), z)).cast<float>();
            require(contains(preview.z_row.dot(local)) == (z > 20. && z < 28.),
                "full cylinder preview must follow world Z on every side, independently of exact batches");
        }
    }
}

static void check_paged_brush_scheduling()
{
    constexpr uint64_t budget = 5ull << 30;
    const auto ordinary = gpu_paint_persistent_hierarchy_working_options_for_source(225154u, false, budget);
    const auto paged = gpu_paint_persistent_hierarchy_working_options_for_source(225154u, false, budget, true);
    const auto height = gpu_paint_persistent_hierarchy_working_options_for_source(225154u, true, budget, true);
    require(paged.max_cell_visits == ordinary.max_cell_visits &&
        paged.max_segment_cell_tests == ordinary.max_segment_cell_tests &&
        paged.frontier_capacity == ordinary.frontier_capacity &&
        paged.total_residency_budget_bytes == ordinary.total_residency_budget_bytes &&
        paged.journal_capacity == ordinary.journal_capacity &&
        paged.cow_override_page_max_capacity == ordinary.cow_override_page_max_capacity,
        "root scheduling must not raise shader watchdog, memory or allocation limits");
    require(height.max_segments_per_continuation_slice == 8u &&
        height.max_segments_per_catch_up_slice == 16u && height.max_single_root_segments_per_slice == 0u,
        "height work batches must retain their own quantum");
    GpuPaintPersistentHierarchyWorkingWire wire;
    wire.segments.resize(20000u);
    for (auto& segment : wire.segments) {
        segment.operation = uint32_t(GpuPaintWorkingOperation::Brush);
        segment.root_count = 1u;
    }
    const auto caps = gpu_paint_working_slice_limits(wire, 0u, paged, true);
    require(caps.single_root_brush && caps.normal == 4096u && caps.catch_up == 8192u,
        "paged single-root units must not inherit the 32 whole-sample limit");
    require(gpu_paint_working_slice_limits(wire, 0u, ordinary, true).normal == 32u &&
        gpu_paint_working_slice_limits(wire, 0u, paged, false).normal == 32u,
        "legacy brush and nonpaged runtime must retain their scheduling");
    wire.segments[17].root_count = 2000u;
    const auto mixed = gpu_paint_working_slice_limits(wire, 0u, paged, true);
    require(mixed.normal == 17u && mixed.catch_up == 17u &&
        !gpu_paint_working_slice_limits(wire, 17u, paged, true).single_root_brush,
        "larger root quantum must stop before an unsplit descriptor");
    wire.segments[17].root_count = 1u;
    wire.segments[17].operation = uint32_t(GpuPaintWorkingOperation::HeightRange);
    require(gpu_paint_working_slice_limits(wire, 0u, paged, true).catch_up == 17u,
        "root batches must never absorb a work-partitioned height descriptor");
    wire.segments[17].operation = uint32_t(GpuPaintWorkingOperation::Brush);
    require(gpu_paint_working_slice_limits(wire, 19999u, paged, true).normal == 1u,
        "final root must remain an exact bounded tail");

    const auto retention = gpu_paint_working_wire_retention(paged);
    require(retention.retained == 8193u && retention.threshold == 32768u &&
        gpu_paint_working_wire_retention(ordinary).retained == 64u,
        "wire overlap must retain the inactive root prefix without changing ordinary tools");
    require(!gpu_paint_should_compact_persistent_hierarchy_working_wire(100000u, 8192u, false,
        retention.retained, retention.threshold) &&
        gpu_paint_should_compact_persistent_hierarchy_working_wire(100000u, 32768u, false,
        retention.retained, retention.threshold) &&
        gpu_paint_should_compact_persistent_hierarchy_working_wire(100000u, 32u, true,
        retention.retained, retention.threshold),
        "ordinary compaction must be amortized while pressure checkpoints still reclaim promptly");

    // Recorded sealed input size, with two alternating immutable buffers and
    // real production compaction policy. Prefixes must advance without dropping
    // the inactive buffer or skipping an input when the wire origin changes.
    constexpr uint32_t requested = 1272902u;
    uint32_t ready = 0u, inactive = 0u, base = 0u, dispatches = 0u;
    while (base + ready < requested && dispatches < 1000u) {
        const uint32_t remaining = requested - base;
        const uint32_t cap = gpu_paint_persistent_hierarchy_catch_up_slice_limit(
            remaining, inactive, ready, caps.normal, caps.catch_up, caps.catch_up);
        const uint32_t next = inactive + std::min(cap, remaining - inactive);
        require(next > ready, "paged catch-up must advance rather than republish the same prefix");
        inactive = ready; ready = next; ++dispatches;
        if (gpu_paint_should_compact_persistent_hierarchy_working_wire(remaining, ready, false,
                retention.retained, retention.threshold)) {
            const uint32_t remove = ready - retention.retained;
            require(inactive > remove, "wire compaction must retain the older exact ping-pong prefix");
            base += remove; ready -= remove; inactive -= remove;
        }
    }
    require(base + ready == requested && dispatches == (requested + 4095u) / 4096u,
        "sealed root scheduling must consume every segment across rebases");
    require(gpu_paint_persistent_hierarchy_catch_up_slice_limit(requested, 0u, 4096u,
        caps.normal, caps.catch_up, 16u) == 16u,
        "cache and GPU backpressure must override the larger quantum");
}

static void check_height_continuation_scheduling()
{
    const auto limit = gpu_paint_persistent_hierarchy_catch_up_slice_limit;
    // Reproduce the old 180-batch cylinder staircase: an older buffer at N-1
    // needs two batches to advance past READY=N, instead of publishing N again.
    require(limit(180u, 17u, 18u, 1u, 2u, 2u) == 2u,
        "height ping-pong catch-up must be able to advance past READY");
    require(limit(180u, 17u, 17u, 1u, 2u, 2u) == 1u,
        "a buffer already at READY should retain the ordinary one-batch quantum");
    require(limit(180u, 10u, 18u, 1u, 2u, 2u) == 2u,
        "an arbitrarily stale buffer must still obey the bounded catch-up cap");
    require(limit(180u, 17u, 18u, 1u, 2u, 1u) == 1u,
        "overflow backpressure must also throttle the catch-up path");
    require(limit(180u, 179u, 180u, 1u, 2u, 2u) == 1u &&
        limit(UINT32_MAX, UINT32_MAX - 2u, UINT32_MAX - 1u, 1u, 2u, 2u) == 2u &&
        limit(UINT32_MAX, UINT32_MAX - 1u, UINT32_MAX, 1u, 2u, 2u) == 1u,
        "the final prefix must not request nonexistent segments or overflow");
    require(limit(180u, 17u, 18u, 32u, 0u, 32u) == 32u &&
        limit(180u, 17u, 80u, 32u, 0u, 16u) == 16u,
        "brush defaults and its adaptive pressure limit must remain effective");

    // Complete a large height click with two alternating physical buffers.
    // Every publication should advance a full normal quantum, including the
    // stale-buffer catch-up; no missing/repeated tail and no READY+1 staircase.
    const auto height = gpu_paint_persistent_hierarchy_working_options_for_source(8461756u, true);
    uint32_t ready = 0u, inactive = 0u, dispatches = 0u;
    constexpr uint32_t requested = 4022u;
    while (ready < requested && dispatches < requested) {
        const uint32_t cap = limit(requested, inactive, ready,
            height.max_segments_per_continuation_slice,
            height.max_segments_per_catch_up_slice, height.max_segments_per_catch_up_slice);
        const uint32_t next = inactive + std::min(cap, requested - inactive);
        require(next > ready && next <= requested, "height groups must monotonically advance READY");
        inactive = ready;
        ready = next;
        ++dispatches;
    }
    require(ready == requested && dispatches == (requested + 7u) / 8u,
        "stale-buffer catch-up must preserve eight-batch throughput until the exact tail");
    require(limit(requested, 16u, 24u, 8u, 16u, 4u) == 4u,
        "pressure reduction must still bound an enlarged catch-up quantum");

    using Reason = GpuPaintPersistentHierarchyWorkingAdmissionReason;
    const auto resume = gpu_paint_persistent_hierarchy_journal_resume_capacity;
    constexpr uint32_t reserve = kGpuPaintPersistentHierarchyJournalCapacityReserve;
    constexpr uint32_t preferred = 2u * reserve;
    constexpr uint32_t maximum = 8u * reserve;
    require(resume(preferred, preferred, maximum, Reason::JournalCapacity) == preferred &&
        resume(maximum, preferred, maximum, Reason::JournalCapacity) == preferred,
        "journal pressure should retain learned demand only up to the bounded resume preference");
    require(resume(reserve, preferred, maximum, Reason::JournalCapacity) == reserve &&
        resume(preferred, 0u, maximum, Reason::JournalCapacity) == reserve,
        "no demand or no height-specific preference must retain the original reserve");
    require(resume(preferred, preferred, reserve / 2u, Reason::JournalCapacity) == reserve / 2u &&
        resume(preferred, preferred, maximum, Reason::ResidencyBudget) == reserve &&
        resume(preferred, preferred, maximum, Reason::ScratchBudget) == reserve,
        "hard ceilings and memory-pressure checkpoints must take precedence over larger windows");
}

static void check_brush_after_height_residency()
{
    // Preserve the historical fixture's budget explicitly; production no
    // longer chooses 2 GiB merely because this source mesh is small.
    const auto brush = gpu_paint_persistent_hierarchy_working_options_for_source(1440u, false, 2ull << 30);
    // pid=24368, strokes 7/13: the committed source was already resident.
    // The old eager 8,390,048-record / 1,048,576-page shape exceeded 2 GiB
    // before the first 20-root brush sample could dispatch.
    constexpr uint32_t old_journal = 8'390'048u;
    constexpr uint32_t old_pages = 1'048'576u;
    constexpr uint64_t old_peak = 2'349'175'280ull;
    const uint64_t bounded_peak = old_peak -
        uint64_t(old_journal - brush.journal_initial_capacity) * 160u -
        uint64_t(old_pages - brush.cow_override_page_initial_capacity) *
            kGpuPaintPersistentHierarchyCowPeakBytesPerPage;
    require(bounded_peak < brush.total_residency_budget_bytes,
        "first brush sample after four height bands must fit existing residency budget");
    require(brush.journal_capacity == old_journal &&
        brush.cow_override_page_max_capacity == 2'097'152u,
        "bounded startup must preserve the small-mesh growth ceilings");
    const auto pressure = gpu_paint_plan_persistent_hierarchy_initial_capacities(
        brush.journal_initial_capacity, brush.journal_minimum_capacity,
        brush.cow_override_page_initial_capacity, brush.cow_override_page_minimum_capacity,
        brush.total_residency_budget_bytes + 16u * 1024u * 1024u,
        brush.total_residency_budget_bytes);
    require(pressure.valid && pressure.rebalanced &&
        pressure.selected_peak_residency_bytes <= brush.total_residency_budget_bytes,
        "empty small-mesh reserves must remain shrinkable under startup pressure");
    require(brush.journal_streaming_resume_capacity < brush.journal_capacity,
        "a sealed deep-sliver journal must resume in a bounded window");
    const auto height = gpu_paint_persistent_hierarchy_working_options_for_source(1440u, true);
    const auto large = gpu_paint_persistent_hierarchy_working_options_for_source(100001u, false);
    require(height.max_segments_per_continuation_slice == 8u &&
        height.max_segments_per_catch_up_slice == 16u &&
        height.journal_capacity == 2'097'152u &&
        large.total_residency_budget_bytes == kGpuPaintMemoryFallbackBudgetBytes &&
        height.total_residency_budget_bytes == large.total_residency_budget_bytes,
        "reference fallback must be independent of source mesh size and tool");
}

static void check_height_append_growth(GpuPaintPersistentHierarchyWorkingSegment prototype)
{
    prototype.roots.resize(1u);
    GpuPaintPersistentHierarchyWorkingWire wire;
    GpuPaintPersistentHierarchyWorkingWireAppendState state;
    GpuPaintPersistentHierarchyWorkingReport report;
    size_t allocations = 0u, previous_capacity = 0u;
    for (uint32_t facet = 0u; facet < 4096u; ++facet) {
        prototype.roots.front().facet_id = facet;
        require(gpu_paint_append_persistent_hierarchy_working_wire(
            prototype, 2u, 4096u, wire, state, report) ==
            GpuPaintPersistentHierarchyWorkingStatus::Success, "small height batch append failed");
        allocations += wire.initial_frontier.capacity() != previous_capacity;
        previous_capacity = wire.initial_frontier.capacity();
        require(wire.initial_frontier.back().facet_id == facet &&
            wire.initial_frontier.size() == facet + 1u,
            "amortized growth must preserve all accepted roots and their order");
    }
    require(allocations < 32u, "height batches must not reallocate the accumulated frontier on every append");
    require(wire.initial_frontier.capacity() <= kGpuPaintPersistentHierarchyWorkingMaxFrontier,
        "amortized growth must retain the existing frontier capacity ceiling");
}

static void check_large_store_startup_frontier()
{
    constexpr uint64_t budget = 1ull << 30;
    constexpr uint64_t image_bytes = 806476832u;
    // Logged peak charged the image twice. Correcting that alone still leaves
    // too little space for the preferred 1M frontier and 262K journals/pages.
    constexpr uint64_t requested_peak = 2050670448u - image_bytes -
        2ull * (8461756u - 1048576u) * sizeof(uint32_t);
    const auto options = gpu_paint_persistent_hierarchy_working_options_for_source(8461756u, false);
    auto plan = gpu_paint_plan_persistent_hierarchy_initial_capacities(
        options.journal_initial_capacity, options.journal_minimum_capacity,
        options.cow_override_page_initial_capacity, options.cow_override_page_minimum_capacity,
        requested_peak, budget);
    require(!plan.valid, "recorded pressure requires more than journal/page shrink");
    uint32_t frontier = options.frontier_capacity;
    uint64_t peak = requested_peak;
    while (!plan.valid) {
        const auto next = gpu_paint_persistent_hierarchy_smaller_startup_frontier(frontier, 573u, 0u);
        require(next != 0u && next < frontier, "empty startup must make bounded progress");
        // Two queues, COW root lists, and compact journal root indices shrink;
        // dense COW directories and the immutable source stay fully charged.
        peak -= uint64_t(frontier - next) *
            (2u * sizeof(GpuPaintPersistentHierarchyWorkingFrontierGpuRecord) + 2u * 6u * sizeof(uint32_t));
        frontier = next;
        plan = gpu_paint_plan_persistent_hierarchy_initial_capacities(
            options.journal_initial_capacity, options.journal_minimum_capacity,
            options.cow_override_page_initial_capacity, options.cow_override_page_minimum_capacity,
            peak, budget);
    }
    require(plan.selected_peak_residency_bytes <= budget,
        "recorded startup must fit without raising the real budget");
    require(gpu_paint_persistent_hierarchy_smaller_startup_frontier(frontier, 573u, 1u) == 0u,
        "a GPU overflow growth requirement must never be shrunk back");
    require(gpu_paint_persistent_hierarchy_smaller_startup_frontier(65536u, 1u, 0u) == 0u,
        "minimum frontier must terminate recovery");
    require(gpu_paint_persistent_hierarchy_smaller_startup_frontier(1048576u, 900000u, 0u) == 900000u,
        "startup frontier must preserve the accepted root prefix");
}

static void check_compact_journal_startup_residency()
{
    constexpr uint32_t source_roots = 8461756u, frontier = 65536u, pages = 262144u;
    constexpr uint64_t old_peak = 1173746096u; // pid=37560, stroke=2, minimum frontier
    constexpr uint64_t budget = 1ull << 30;
    const auto options = gpu_paint_persistent_hierarchy_working_options_for_source(source_roots, false);
    const auto old_indices = uint64_t(source_roots) + uint64_t(pages) * 4u;
    const auto compact_indices = gpu_paint_persistent_hierarchy_journal_node_index_capacity(frontier, pages);
    const auto saved = 2u * (old_indices - compact_indices) * sizeof(uint32_t);
    const auto old_plan = gpu_paint_plan_persistent_hierarchy_initial_capacities(
        options.journal_initial_capacity, options.journal_minimum_capacity,
        pages, options.cow_override_page_minimum_capacity, old_peak, budget);
    require(!old_plan.valid, "latest dense-root journal cannot fit even at minimum startup capacities");
    const auto compact_plan = gpu_paint_plan_persistent_hierarchy_initial_capacities(
        options.journal_initial_capacity, options.journal_minimum_capacity,
        pages, options.cow_override_page_minimum_capacity, old_peak - saved, budget);
    require(saved == 67169760u && compact_plan.valid && compact_plan.selected_peak_residency_bytes <= budget,
        "local journal roots must make the recorded cold startup admissible");
    require(gpu_paint_persistent_hierarchy_journal_node_index_capacity(UINT32_MAX, UINT32_MAX) > UINT32_MAX,
        "journal index capacity must preserve overflow for admission rejection");
}

static void check_pending_candidate_prefix(const MeshChunkTree& tree)
{
    const auto group = [](double x, double angle, double radius) {
        GpuPaintPendingGroup g{};
        g.frame = Eigen::AngleAxisd(angle, Vec3d::UnitY()).toRotationMatrix();
        g.frame = g.frame.cast<float>().cast<double>().eval();
        const Vec3d center = g.frame * Vec3d(x, 5., 7.);
        g.low = (center - Vec3d(radius,radius,30.)).cast<float>().cast<double>();
        g.high = (center + Vec3d(radius,radius,30.)).cast<float>().cast<double>();
        g.key[0] = {float(g.low.x()),float(g.low.y()),float(g.low.z()),8.f};
        g.key[1] = {float(g.high.x()),float(g.high.y()),float(g.high.z()),0.f};
        g.key[2][3] = 3.f;
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c) g.key[4+r][c] = float(g.frame(r,c));
        return g;
    };
    // Independent all-chunk oracle checks traversal and cache membership,
    // including removed/replaced groups. Geometry conservatism is tested above.
    const auto oracle = [&](const std::vector<GpuPaintPendingGroup>& groups) {
        std::vector<uint8_t> selected(tree.chunks().size(), 0u);
        for (const auto& g : groups)
            for (size_t i = 0; i < tree.chunks().size(); ++i)
                if (gpu_pending_group_intersects_chunk(tree.chunks()[i].bbox_local,
                        g.frame, g.low, g.high)) selected[i] = 1u;
        return selected;
    };
    GpuPaintPendingCandidateCache cache;
    GpuPaintPendingCandidateStats stats;
    std::vector<GpuPaintPendingGroup> groups;
    std::vector<uint8_t> selected;
    for (int i = 0; i < 80; ++i) {
        groups.push_back(group(2. + (i%3), .7, .2));
        cache.update(tree, 1u, 1u, groups, selected, stats);
        require(selected == oracle(groups), "appended groups must match a complete fresh chunk query");
        require(stats.queried_groups <= 2u && stats.reused_groups + stats.queried_groups == groups.size(),
            "long input must query at most the old tail and new group, not rescan all history");
        groups.back() = group(2. + (i%3), .7, .6);
        cache.update(tree, 1u, 1u, groups, selected, stats);
        require(selected == oracle(groups) && stats.queried_groups == 1u,
            "a changing partial group must requery only its tail and retain complete earlier coverage");
    }
    cache.update(tree, 1u, 1u, groups, selected, stats);
    require(!stats.cache_reset && stats.reused_groups == groups.size()-1u,
        "adopting identical input into the queue must retain the immutable group prefix");
    groups.erase(groups.begin());
    cache.update(tree, 1u, 1u, groups, selected, stats);
    require(stats.cache_reset && selected == oracle(groups), "retiring a queue prefix must discard stale candidate membership");
    groups.resize(3u);
    cache.update(tree, 1u, 1u, groups, selected, stats);
    require(stats.cache_reset && selected == oracle(groups), "undo must reconstruct the surviving candidate union");
    groups[0] = group(13., -.4, .3);
    cache.update(tree, 1u, 1u, groups, selected, stats);
    require(stats.cache_reset && selected == oracle(groups), "changed group transforms must invalidate their cached prefix");
    cache.update(tree, 2u, 1u, groups, selected, stats);
    require(stats.cache_reset && selected == oracle(groups), "mesh revision must invalidate cached chunk identities");
    cache.update(tree, 2u, 2u, groups, selected, stats);
    require(stats.cache_reset && selected == oracle(groups), "source reupload must invalidate candidate membership");

    // Under pressure the result may widen, but no relevant chunk may disappear.
    const auto expected = oracle(groups);
    for (size_t budget : {0u, 1u, 8u, 32u}) {
        cache.clear();
        cache.update(tree, 1u, 1u, groups, selected, stats, budget);
        require(stats.bounds_tests <= budget,
            "query budget must bound tests while retaining unvisited subtrees");
        if (budget <= 1u)
            require(stats.coarsened_nodes != 0u, "an exhausted root budget must conservatively retain its subtree");
        for (size_t i = 0; i < expected.size(); ++i)
            require(!expected[i] || selected[i], "budget coarsening lost a possible painted/erased chunk");
    }
    cache.clear();
    cache.update(tree, 1u, 1u, groups, selected, stats, 0u);
    groups.push_back(group(5., .7, .2));
    cache.update(tree, 1u, 1u, groups, selected, stats);
    require(stats.reused_coarse_prefix, "reused conservative results must retain their diagnostic provenance");
    groups.clear();
    cache.update(tree, 1u, 1u, groups, selected, stats);
    require(std::none_of(selected.begin(), selected.end(), [](uint8_t x) { return x != 0; }),
        "cleared input must leave no cached candidates");
}

static void check_spatial_chunk_compactness()
{
    // A grid ordered by Z then Y defeats the previous global-X slab grouping.
    indexed_triangle_set its;
    for (int z = 0; z < 16; ++z)
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                const int first = int(its.vertices.size());
                its.vertices.emplace_back(float(x), float(y), float(z));
                its.vertices.emplace_back(x + .25f, float(y), float(z));
                its.vertices.emplace_back(float(x), y + .25f, z + .25f);
                its.indices.emplace_back(first, first + 1, first + 2);
            }
    const TriangleMesh mesh(its);
    for (uint32_t target : {64u, 63u}) {
        PaintChunkBuildParams params;
        params.target_facets_per_chunk = target;
        params.build_neighbor_chunks = false;
        MeshChunkTree tree, repeated;
        tree.build_from_mesh(mesh, params);
        repeated.build_from_mesh(mesh, params);
        check_pending_candidate_prefix(tree);
        if (target == 64u) {
            auto shallow_params = params;
            shallow_params.max_tree_depth = 0u;
            MeshChunkTree shallow;
            shallow.build_from_mesh(mesh, shallow_params);
            check_pending_candidate_prefix(shallow);
        }
        require(tree.facet_to_chunk() == repeated.facet_to_chunk(),
            "spatial ties must produce deterministic chunk membership");
        require(tree.chunks().size() == (its.indices.size() + target - 1) / target,
            "spatial partition must retain the requested chunk capacity");
        std::vector<unsigned> visits(its.indices.size());
        for (const auto& chunk : tree.chunks()) {
            require(!chunk.facet_indices.empty() && chunk.facet_indices.size() <= target,
                "every spatial chunk must be nonempty and bounded");
            if (target == 64u)
                require((chunk.bbox_local.max - chunk.bbox_local.min).maxCoeff() < 3.3,
                    "grid chunks must be compact along all three axes, not model-wide slabs");
            for (int facet : chunk.facet_indices) {
                ++visits[size_t(facet)];
                require(tree.chunk_for_facet(facet) == int(chunk.chunk_id),
                    "chunk remapping must preserve immutable source facet identity");
                for (int corner = 0; corner < 3; ++corner) {
                    const Vec3d vertex = its.vertices[size_t(its.indices[size_t(facet)][corner])].cast<double>();
                    require((vertex.array() >= chunk.bbox_local.min.array()).all() &&
                        (vertex.array() <= chunk.bbox_local.max.array()).all(),
                        "chunk bounds must conservatively contain whole triangles");
                }
            }
        }
        require(std::all_of(visits.begin(), visits.end(), [](unsigned n) { return n == 1u; }),
            "spatial partition must neither duplicate nor omit facets, including a partial last chunk");
        for (size_t facet = 0; facet < its.indices.size(); facet += 97u) {
            BoundingBoxf3 query;
            query.merge(its.vertices[size_t(its.indices[facet][0])].cast<double>());
            std::vector<int> candidates;
            tree.query_bbox(query, candidates);
            require(std::find(candidates.begin(), candidates.end(), tree.chunk_for_facet(int(facet))) != candidates.end(),
                "BVH queries must retain every intersecting source chunk after spatial repartition");
            if (target == 64u)
                require(candidates.size() <= 2u, "local grid query must not select distant slabs");
        }
    }
}

int main() try
{
    check_spatial_chunk_compactness();
    const auto prototype = check_transform(Transform3d::Identity());
    check_height_batches(prototype);
    check_height_page_contract(prototype);
    check_paged_brush_root_batches(prototype);
    check_paged_brush_bounded_batches(prototype);
    check_height_append_growth(prototype);
    check_tall_height_slivers();
    check_capacity_recovery();
    check_immediate_height_preview();
    check_height_continuation_scheduling();
    check_paged_brush_scheduling();
    check_brush_after_height_residency();
    check_large_store_startup_frontier();
    check_compact_journal_startup_residency();
    constexpr uint64_t device_budget = 5ull << 30;
    for (size_t facets : {size_t(1440), size_t(8461756)})
        for (bool height : {false, true})
            require(gpu_paint_persistent_hierarchy_working_options_for_source(facets, height, device_budget).
                total_residency_budget_bytes == device_budget, "device budget must survive every mesh/tool option path");
    Transform3d transform = Transform3d::Identity();
    transform.translate(Vec3d(17, -9, 53));
    transform.rotate(Eigen::AngleAxisd(0.7, Vec3d::UnitX()));
    transform.scale(Vec3d(-2, 3, .5));
    check_transform(transform);
    std::cout << "PASS height roots, affine transform, batched wire, tall cylinder slivers, operation ABI, capacity recovery, immediate preview and continuation scheduling\n";
}
catch (const std::exception& error)
{
    std::cerr << "FAIL: " << error.what() << '\n';
    return 1;
}
