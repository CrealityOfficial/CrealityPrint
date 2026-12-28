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

static GpuPaintPersistentHierarchyWorkingSegment expanded_height_input(
    GpuPaintPersistentHierarchyWorkingSegment segment)
{
    for (const auto& compact : segment.height_roots) {
        segment.roots.emplace_back(compact.expanded());
    }
    segment.height_roots.clear();
    return segment;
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
    require(segment.roots.empty() && segment.height_roots.size() == 3u,
        "height input must retain only compact XYZ staging records");
    {
        auto& ledger = surface_paint_host_memory();
        const auto original_limit = ledger.stats().limit_bytes;
        struct RestoreLimit {
            uint64_t value;
            ~RestoreLimit() { surface_paint_host_memory().set_limit(value); }
        } restore{original_limit};
        auto previous = segment;
        previous.height_roots.front().facet_id = 987u;
        const auto previous_data = previous.height_roots.data();
        auto source = segment;
        std::vector<GpuPaintPersistentHierarchyWorkingSegment> previous_batches{previous};
        const auto batch_data = previous_batches.front().height_roots.data();
        const auto base = ledger.stats().used_bytes;
        ledger.set_limit(base);
        GpuPaintPersistentHierarchySegmentBuildReport refused;
        const auto build = gpu_paint_build_height_range_segment(mesh,tree,metric,sample,precision,previous,refused);
        const bool builder_atomic = build != GpuPaintPersistentHierarchySegmentBuildStatus::Success &&
            previous.height_roots.data() == previous_data && previous.height_roots.front().facet_id == 987u &&
            ledger.stats().used_bytes == base;
        using Root = GpuPaintPersistentHierarchyWorkingSegment::HeightRoot;
        const uint64_t source_charge = source.height_roots.capacity() * sizeof(Root) + 32u;
        const uint64_t one_batch = sizeof(Root) + 32u;
        ledger.set_limit(base + one_batch);
        const bool partitioned = gpu_paint_partition_height_range_segment(std::move(source), previous_batches, 1u);
        const bool partition_atomic = !partitioned && previous_batches.size() == 1u &&
            previous_batches.front().height_roots.data() == batch_data &&
            previous_batches.front().height_roots.front().facet_id == 987u &&
            ledger.stats().used_bytes + source_charge == base;
        std::cout << "HeightStagingAdmission builder_preserved=" << builder_atomic
                  << " partition_preserved=" << partition_atomic << " live_source_charge=" << source_charge
                  << " admitted_one_batch=" << one_batch << std::endl;
        require(builder_atomic && partition_atomic, "Height staging must admit each live capacity before allocating");
        ledger.set_limit(original_limit);
        const auto retained = ledger.stats().used_bytes;
        {
            auto input = segment;
            const auto input_charge = input.height_roots.capacity() * sizeof(Root) + 32u;
            const auto live = ledger.stats().used_bytes;
            require(live == retained + input_charge, "retained Height staging owns its exact allocation");
            ledger.set_limit(live);
            require(!gpu_paint_partition_height_range_segment(input, previous_batches, 1u) &&
                previous_batches.front().height_roots.data() == batch_data && ledger.stats().used_bytes == live,
                "denied lvalue input copy must preserve both owners without throwing");
            const auto root_count = input.height_roots.size();
            const auto batch_bytes = root_count * one_batch;
            ledger.set_limit(live + batch_bytes);
            std::vector<GpuPaintPersistentHierarchyWorkingSegment> accepted;
            require(gpu_paint_partition_height_range_segment(std::move(input), accepted, 1u) &&
                accepted.size() == root_count && ledger.stats().used_bytes == retained + batch_bytes,
                "simultaneous source and batch allocations must fit before input retirement");
        }
        require(ledger.stats().used_bytes == retained, "all successful batch allocations must be released");
    }
    const auto expanded = expanded_height_input(segment);
    std::set<uint32_t> facets;
    for (const auto& root : segment.height_roots) facets.insert(root.facet_id);
    require(facets == std::set<uint32_t>({1,2,4}), "slab must include disconnected and boundary facets only");
    // Hide the disconnected surface behind world X = 50. A visible hit still
    // paints or erases the entire Z band, including facet 4, like CPU HeightRange.
    auto section_sample = sample;
    const Vec3d normal = transform.linear().row(0).transpose();
    section_sample.clipping.normal = normal.normalized().cast<float>();
    section_sample.clipping.offset = float((50. - transform.translation().x()) / normal.norm());
    require(!section_sample.clipping.is_mesh_point_clipped(section_sample.p0) &&
            section_sample.clipping.is_mesh_point_clipped(its.vertices[12]), "invalid section fixture");
    for (uint32_t state : {sample.state_value, 0u}) {
        section_sample.state_value = state;
        GpuPaintPersistentHierarchyWorkingSegment section;
        GpuPaintPersistentHierarchySegmentBuildReport section_report;
        require(gpu_paint_build_height_range_segment(mesh, tree, metric, section_sample, precision,
                    section, section_report) == GpuPaintPersistentHierarchySegmentBuildStatus::Success,
                "section view must allow height painting and erasing");
        std::set<uint32_t> selected;
        for (const auto& root : section.height_roots) selected.insert(root.facet_id);
        require(selected == facets, "section view must preserve all height roots");
    }
    require(report.target_cell_size_world == .1f,
        "height input must use the 0.1 mm edge target independently of the brush precision cap");
    const auto& fp = segment.fixed_point;
    for (const auto& root : expanded.roots) {
        require(gpu_paint_sparse_fixed_point_root_is_valid(root), "fixed root outside safe integer range");
        require(std::abs((root.bx-root.ax)*fp.quantum_world - 1.) <= 2.*fp.quantum_world &&
            std::abs((root.cy-root.ay)*fp.quantum_world - 1.) <= 2.*fp.quantum_world,
            "transformed Height staging must retain both world in-plane edges");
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
    const double wire_edge_limit = wire.segments.front().precision_edge_limit_q * fp.quantum_world;
    require(wire_edge_limit > .09 && wire_edge_limit <= .1,
        "height GPU descriptor must carry the 0.1 mm edge limit with quantization protection");
    auto thin_sample = sample;
    thin_sample.radius = .08f;
    GpuPaintPersistentHierarchyWorkingSegment thin_segment;
    GpuPaintPersistentHierarchySegmentBuildReport thin_report;
    require(gpu_paint_build_height_range_segment(mesh, tree, metric, thin_sample, precision,
        thin_segment, thin_report) == GpuPaintPersistentHierarchySegmentBuildStatus::Success &&
        thin_report.target_cell_size_world == .02f,
        "thin height bands must retain their band-width precision protection");
    auto brush = expanded;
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
        for (uint32_t target : {0u, 5u, 6u, 9u, 16u, 17u, 18u, 31u, 32u, 63u, 64u, 65u, 96u, 127u}) {
            GpuPaintPersistentHierarchyWorkingWire colored;
            require(gpu_paint_build_persistent_hierarchy_working_wire({*operation}, target, colored, wire_report) ==
                GpuPaintPersistentHierarchyWorkingStatus::Success && colored.target_state == target &&
                colored.segments.front().target_state == target, "material ID survives brush/height wire");
            const auto retained_hash = colored.prefix_payload_hashes;
            for (uint32_t bad : {128u, 254u, 255u, 256u, UINT32_MAX})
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
    require(segment.height_roots.size() == 3 && segment.roots.empty(),
        "failed input must preserve the previous output value");
    return expanded;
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
            std::set<uint32_t> observed_facets;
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
                    require(root.facet_id < count && observed_facets.insert(root.facet_id).second &&
                        std::memcmp(&root, &input.roots[count - 1u - root.facet_id], sizeof(root)) == 0,
                        "page partition lost, duplicated or changed a source root");
                    ++cursor;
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

static void check_height_page_locality(const GpuPaintPersistentHierarchyWorkingSegment& prototype)
{
    constexpr uint32_t count = 2u * kGpuPaintHeightLocalityBatchWindow + 17u;
    auto input = prototype;
    input.roots.assign(count, prototype.roots.front());
    input.height_roots.clear();
    GpuPaintWorkingPageArchive archive;
    archive.source_root_count = count;
    archive.revision = 17u;
    auto directory = std::make_shared<GpuPaintArchiveRootDirectoryPage>();
    directory->fill(UINT32_MAX);
    archive.root_directory.push_back(directory);
    for (uint32_t facet = 0u; facet < count; ++facet) {
        auto& root = input.roots[facet];
        root.facet_id = facet;
        root.az = root.bz = root.cz = 0;
        auto blocks = std::make_shared<GpuPaintArchiveBlockReferences>();
        blocks->push_back(facet % 8u);
        (*directory)[facet] = facet;
        archive.roots.push_back({facet, {}, std::move(blocks), {}});
    }
    GpuPaintHeightRangePageBudget budget{&archive, 2u, false};
    GpuPaintHeightRangeBatchReport report;
    std::vector<GpuPaintPersistentHierarchyWorkingSegment> batches;
    require(gpu_paint_partition_height_range_segment(input, batches, 1u, 131072u, &report, &budget),
        "page-local height input must remain admissible");
    require(report.locality_reordered_batches != 0u && report.locality_windows >= 2u &&
        report.locality_pin_windows_after < report.locality_pin_windows_before,
        "interleaved independent roots should need fewer estimated pin windows");
    std::set<uint32_t> seen;
    for (size_t index = 0u; index < batches.size(); ++index) {
        const auto& batch = batches[index];
        require(batch.roots.size() == 1u && batch.height_roots.empty(), "locality changed batch shape");
        const auto& root = batch.roots.front();
        require(root.facet_id < count && seen.insert(root.facet_id).second &&
            std::memcmp(&root, &input.roots[root.facet_id], sizeof(root)) == 0 &&
            root.facet_id / kGpuPaintHeightLocalityBatchWindow == index / kGpuPaintHeightLocalityBatchWindow,
            "locality lost or changed a root or crossed its bounded scheduling window");
    }
    require(seen.size() == count && report.max_batch_work == 1u && report.max_batch_blocks == 1u,
        "locality changed exact root coverage or admission bounds");
    auto compact = input;
    compact.roots.clear();
    for (const auto& root : input.roots)
        compact.height_roots.push_back(GpuPaintPersistentHierarchyWorkingSegment::HeightRoot::from(root));
    std::vector<GpuPaintPersistentHierarchyWorkingSegment> compact_batches;
    require(gpu_paint_partition_height_range_segment(compact, compact_batches, 1u, 131072u, &report, &budget) &&
        compact_batches.size() == batches.size(), "compact staging needs the same locality ordering");
    for (size_t i = 0u; i < batches.size(); ++i)
        require(compact_batches[i].roots.empty() && compact_batches[i].height_roots.size() == 1u &&
            compact_batches[i].height_roots.front().facet_id == batches[i].roots.front().facet_id,
            "compact and expanded scheduling must agree without expanding compact staging");
    GpuPaintPersistentHierarchyWorkingWire wire;
    GpuPaintPersistentHierarchyWorkingReport wire_report;
    require(gpu_paint_build_persistent_hierarchy_working_wire(compact_batches, 2u, wire, wire_report) ==
        GpuPaintPersistentHierarchyWorkingStatus::Success && wire.roots.size() == count,
        "reordered descriptors must pass real wire validation");
    budget.repeated_input = true;
    require(gpu_paint_partition_height_range_segment(input, batches, 1u, 131072u, &report, &budget) &&
        report.locality_reordered_batches == 0u && report.locality_windows == 0u,
        "an earlier pending input must disable optional locality scheduling");
    for (uint32_t i = 0u; i < count; ++i)
        require(batches[i].roots.front().facet_id == i, "repeated height input changed canonical order");
    budget.repeated_input = false;
    const auto memory = surface_paint_host_memory().stats();
    struct RestoreLimit { uint64_t value; ~RestoreLimit() { surface_paint_host_memory().set_limit(value); } } restore{memory.limit_bytes};
    surface_paint_host_memory().set_limit(memory.used_bytes);
    require(gpu_paint_partition_height_range_segment(input, batches, 1u, 131072u, &report, &budget) &&
        report.locality_scratch_rejected && batches.size() == count &&
        surface_paint_host_memory().stats().used_bytes == memory.used_bytes,
        "optional locality scratch rejection must keep every root and obey the real host budget");
}

static void check_maximum_height_pin_prefix()
{
    // Simulate shared dependencies and already retained pins. Production probes
    // must choose the largest fitting original prefix without changing owners.
    const std::set<uint32_t> retained{7u, 8u};
    for (uint32_t count = 2u; count <= 128u; ++count) {
        for (uint32_t limit : {2u, 3u, 7u, 13u, 21u}) {
            const auto required = [&](uint32_t prefix) {
                auto needed = retained;
                for (uint32_t i = 0u; i < prefix; ++i) needed.insert(i / 3u);
                return needed.size();
            };
            if (required(count) <= limit) continue; // Production already accepts this full slice.
            uint32_t expected = 0u;
            while (expected + 1u < count && required(expected + 1u) <= limit) ++expected;
            const auto plan = gpu_paint_plan_maximum_page_pin_prefix(count, [&](uint32_t prefix) {
                require(prefix != 0u && prefix < count, "pin probe escaped the rejected current slice");
                return required(prefix) <= limit;
            });
            require(plan.segments == expected && plan.probes <= 7u && retained == std::set<uint32_t>({7u, 8u}),
                "pin prefix is not maximal, exceeds bounded probes, or mutated retained dependencies");
        }
    }
    const auto singleton = gpu_paint_plan_maximum_page_pin_prefix(1u, [](uint32_t) {
        throw std::runtime_error("an already rejected singleton cannot be subdivided"); return true;
    });
    require(singleton.segments == 0u && singleton.probes == 0u,
        "singleton rejection must retain checkpoint behavior");
    const auto wide = gpu_paint_plan_maximum_page_pin_prefix(UINT32_MAX,
        [](uint32_t prefix) { return prefix <= UINT32_MAX - 2u; });
    require(wide.segments == UINT32_MAX - 2u && wide.probes <= 32u,
        "maximum prefix arithmetic must not overflow");
}

// A late, proven interior hit makes earlier boundary predicates for the
// same facet redundant. A different facet with two boundary hits must keep
// both intervals, including their order and quantized coordinates.
static void check_height_overwrites(const GpuPaintPersistentHierarchyWorkingSegment& prototype)
{
    for (const uint32_t target : {0u, 4u}) {
        GpuPaintPersistentHierarchyWorkingWire wire;
        GpuPaintPersistentHierarchyWorkingWireAppendState append;
        std::vector<GpuPaintPersistentHierarchyWorkingSegment> contracts;
        const auto add = [&](uint32_t facet, int32_t z) {
            auto sample = prototype;
            sample.roots.resize(1);
            auto& root = sample.roots.front();
            root.facet_id = facet;
            root.az = root.bz = 0;
            root.cz = z;
            GpuPaintPersistentHierarchyWorkingReport report;
            require(gpu_paint_append_persistent_hierarchy_working_wire(sample, target, 4096u, wire,
                append, report) ==
                GpuPaintPersistentHierarchyWorkingStatus::Success, "Height seal input");
            sample.roots.clear();
            contracts.push_back(std::move(sample));
        };
        const int32_t edge = int32_t(prototype.fixed_point.outside_radius_q) + 1;
        for (uint32_t i = 0; i < 4096; ++i) add(i, edge);
        for (uint32_t i = 0; i < 4096; ++i) add(i, i == 17 ? -edge : 0);
        GpuPaintWorkingPageArchive baseline;
        baseline.source_root_count = 4096u;
        const auto original_hash = wire.prefix_payload_hashes.back();
        const auto unchanged = [&] {
            return wire.segments.size() == 8192u && wire.roots.size() == 8192u &&
                contracts.size() == 8192u && wire.prefix_payload_hashes.back() == original_hash;
        };
        {
            SurfacePaintHostMemoryScope scope(0u);
            const auto rejections = surface_paint_host_memory_thread_rejections();
            require(gpu_paint_prune_overwritten_height_roots(wire, contracts, 4096u, baseline) == 0u &&
                    unchanged() && scope.valid && scope.used_bytes == 0u &&
                    surface_paint_host_memory_thread_rejections() == rejections,
                    "Optional overwrite proof must keep existing input on allocation failure");
            scope.close();
        }
        wire.roots.back().clip_enabled = 1u;
        require(gpu_paint_prune_overwritten_height_roots(wire, contracts, 4096u, baseline) == 0u &&
                unchanged(), "Clipped input must not authorize an unconditional overwrite");
        wire.roots.back().clip_enabled = 0u;
        require(gpu_paint_prune_overwritten_height_roots(wire, contracts, 4096u, baseline) == 4095u &&
                wire.roots.size() == 4097 && wire.segments.size() == 4u &&
                wire.segments.size() == contracts.size(), "Height seal retained dominated boundary work");
        require(wire.roots.front().facet_id == 17u && wire.roots.front().cz == edge &&
                wire.roots[18].facet_id == 17u && wire.roots[18].cz == -edge &&
                wire.initial_height_facets.size() == 4096u && wire.target_state == target,
                "Height seal changed coverage or boundary history");
        uint64_t actual = 0, cached = 0;
        require(gpu_paint_persistent_hierarchy_working_wire_prefix_hash(wire, uint32_t(wire.segments.size()), actual) &&
                gpu_paint_persistent_hierarchy_working_wire_cached_prefix_hash(wire, uint32_t(wire.segments.size()), cached) &&
                actual == cached, "Height collapse must preserve exact wire hash evidence");
        add(17u, edge + 1);
        require(wire.roots.size() == 4098u && wire.initial_height_facets.size() == 4096u,
                "Height collapse lost append epochs");
    }
}

static void check_repeated_height_dependency_proofs(const GpuPaintPersistentHierarchyWorkingSegment& prototype)
{
    constexpr uint32_t count = 257u;
    auto input = prototype;
    input.roots.assign(count, prototype.roots.front());
    for (uint32_t i = 0u; i < count; ++i) {
        input.roots[i].facet_id = i;
        input.roots[i].az = input.roots[i].bz = input.roots[i].cz = 0;
    }
    auto predecessor = input;
    const int32_t outside = int32_t(predecessor.fixed_point.outside_radius_q + 1u);
    predecessor.roots[17].az = -outside;
    predecessor.roots[17].cz = outside;
    predecessor.roots[89] = predecessor.roots[17];
    predecessor.roots[89].facet_id = 89u;
    predecessor.roots[103].az = predecessor.roots[103].bz = predecessor.roots[103].cz = outside;
    // Boundary estimates can equal one when no additional lattice depth fits.
    predecessor.fixed_point.precision_edge_limit_q = uint32_t(kGpuPaintSparseFixedPointCoordinateLimit);
    require(gpu_paint_height_range_root_work_estimate(predecessor.roots[17], predecessor.fixed_point) == 1u,
        "depth-zero boundary must exercise the non-proof work estimate");
    GpuPaintPersistentHierarchyWorkingWire wire;
    GpuPaintPersistentHierarchyWorkingReport wire_report;
    require(gpu_paint_build_persistent_hierarchy_working_wire({predecessor}, 2u, wire, wire_report) ==
        GpuPaintPersistentHierarchyWorkingStatus::Success, "complete height predecessor must build");

    GpuPaintWorkingPageArchive archive;
    archive.source_root_count = count;
    auto directory = std::make_shared<GpuPaintArchiveRootDirectoryPage>();
    directory->fill(UINT32_MAX);
    archive.root_directory.push_back(directory);
    for (uint32_t facet = 0u; facet < count; ++facet) {
        auto blocks = std::make_shared<GpuPaintArchiveBlockReferences>();
        blocks->push_back(facet / 4u);
        (*directory)[facet] = facet;
        archive.roots.push_back({facet, {}, std::move(blocks), {}});
    }
    GpuPaintHeightRangePageBudget budget{&archive, kGpuPaintArchiveWorkingPinGuarantee, true, &wire};
    GpuPaintHeightRangeBatchReport report;
    std::vector<GpuPaintPersistentHierarchyWorkingSegment> batches;
    require(gpu_paint_partition_height_range_segment(input, batches, 31u, 131072u, &report, &budget) &&
        report.repeated_proven_roots == count - 2u && report.repeated_singleton_roots == 2u &&
        batches.size() < 20u, "whole-root pending history must avoid model-sized singleton descriptors");
    size_t cursor = 0u;
    for (const auto& batch : batches) {
        std::set<uint32_t> dependencies;
        for (const auto& root : batch.roots) {
            require(root.facet_id == cursor++, "proven grouping changed exact root order or coverage");
            if (root.facet_id == 17u || root.facet_id == 89u)
                require(batch.roots.size() == 1u, "uncertain depth-zero predecessor must remain independently schedulable");
            const auto* archived = archive.root(root.facet_id);
            dependencies.insert(archived->blocks->begin(), archived->blocks->end());
        }
        require(dependencies.size() <= budget.block_limit, "proven groups exceeded the real working pin guarantee");
    }
    require(cursor == count, "proven repeated partition lost accepted input");
    // Only a previous INSIDE permits elision. Boundary and OUTSIDE must survive,
    // even when both have a work estimate of one.
    {
        auto merge = budget;
        merge.merge_target = 2u;
        auto reduced = input;
        auto& overlap = reduced.roots.front();
        overlap.az = -outside;
        std::vector<GpuPaintPersistentHierarchyWorkingSegment> filtered;
        require(gpu_paint_partition_height_range_segment(reduced, filtered, 31u, 131072u, &report, &merge) &&
            report.elided_roots == count - 3u && report.root_count == 3u, "height overlap proof missed covered roots");
        std::vector<uint32_t> kept;
        for (const auto& batch : filtered)
            for (const auto& root : batch.roots) kept.push_back(root.facet_id);
        require(kept == std::vector<uint32_t>{17u, 89u, 103u}, "height overlap changed the boundary");
        merge.merge_target = 3u;
        require(gpu_paint_partition_height_range_segment(input, filtered, 31u, 131072u, &report, &merge) &&
            !report.elided_roots && report.root_count == count, "different targets cannot share coverage");
        merge.merge_target = 2u;
        reduced.roots.assign(1u, predecessor.roots[0]);
        for (unsigned i = 1; i < 12; ++i) reduced.roots.push_back(predecessor.roots[i]);
        require(gpu_paint_partition_height_range_segment(reduced, filtered, 31u, 131072u, &report, &merge) &&
            report.root_count == 1u && report.elided_roots == 11u, "fully redundant sample needs one serial witness");
        merge.predecessor_wire = nullptr;
        require(gpu_paint_partition_height_range_segment(input, filtered, 31u, 131072u, &report, &merge) &&
            !report.elided_roots && report.root_count == count, "missing history cannot prove coverage");
    }
    auto compact = input;
    for (const auto& root : input.roots)
        compact.height_roots.push_back(GpuPaintPersistentHierarchyWorkingSegment::HeightRoot::from(root));
    compact.roots.clear();
    require(gpu_paint_partition_height_range_segment(compact, batches, 31u, 131072u, &report, &budget) &&
        report.repeated_singleton_roots == 2u && batches.front().roots.empty(),
        "repeated proof must retain compact height staging");

    budget.merge_target = 2u;
    require(gpu_paint_partition_height_range_segment(compact, batches, 31u, 131072u, &report, &budget) &&
        report.elided_roots == count - 3u && report.root_count == 3u &&
        batches.front().roots.empty() && batches.front().height_roots.front().facet_id == 17u,
        "compact height staging must use the same coverage proof");
    budget.predecessor_wire = nullptr; // Compacted/unknown history cannot supply a whole-stroke proof.
    require(gpu_paint_partition_height_range_segment(input, batches, 31u, 131072u, &report, &budget) &&
        report.repeated_proven_roots == 0u && report.repeated_singleton_roots == count && batches.size() == count,
        "missing predecessor must retain the proven singleton fallback");
    budget.predecessor_wire = &wire;
    wire.segments.front().root_count = uint32_t(wire.roots.size()) + 1u;
    require(gpu_paint_partition_height_range_segment(input, batches, 31u, 131072u, &report, &budget) &&
        report.repeated_proven_roots == 0u && !report.elided_roots && batches.size() == count,
        "malformed predecessor must never grant grouped admission or elision");
}

static void check_repeated_height_empty_dependency_peers(const GpuPaintPersistentHierarchyWorkingSegment& prototype)
{
    constexpr uint32_t count = 257u;
    auto input = prototype;
    input.roots.assign(count, prototype.roots.front());
    for (uint32_t facet = 0u; facet < count; ++facet) {
        input.roots[facet].facet_id = facet;
        input.roots[facet].az = input.roots[facet].bz = input.roots[facet].cz = 0;
    }
    auto predecessor = input;
    const int32_t outside = int32_t(predecessor.fixed_point.outside_radius_q + 1u);
    for (uint32_t facet : {17u, 89u}) {
        predecessor.roots[facet].az = -outside;
        predecessor.roots[facet].cz = outside;
    }
    predecessor.fixed_point.precision_edge_limit_q = uint32_t(kGpuPaintSparseFixedPointCoordinateLimit);
    GpuPaintPersistentHierarchyWorkingWire wire;
    GpuPaintPersistentHierarchyWorkingReport wire_report;
    require(gpu_paint_build_persistent_hierarchy_working_wire({predecessor}, 2u, wire, wire_report) ==
        GpuPaintPersistentHierarchyWorkingStatus::Success, "empty-peer predecessor must build");

    GpuPaintWorkingPageArchive archive;
    archive.source_root_count = count;
    auto directory = std::make_shared<GpuPaintArchiveRootDirectoryPage>();
    directory->fill(UINT32_MAX);
    archive.root_directory.push_back(directory);
    for (uint32_t facet = 0u; facet < count; ++facet) {
        auto blocks = std::make_shared<GpuPaintArchiveBlockReferences>();
        if (facet == 17u || facet == 89u || facet == 100u)
            blocks->push_back(facet == 17u ? 0u : facet == 89u ? 1u : 2u);
        (*directory)[facet] = facet;
        archive.roots.push_back({facet, {}, std::move(blocks), {}});
    }
    GpuPaintHeightRangePageBudget budget{&archive, 1u, true, &wire};
    GpuPaintHeightRangeBatchReport report;
    std::vector<GpuPaintPersistentHierarchyWorkingSegment> batches;
    for (uint32_t limit : {1u, 2u, kGpuPaintArchiveWorkingPinGuarantee}) {
        budget.block_limit = limit;
        require(gpu_paint_partition_height_range_segment(input, batches, count, 131072u, &report, &budget) &&
            batches.size() == 3u && report.repeated_uncertain_roots == 2u &&
            report.repeated_grouped_uncertain_roots == 2u && report.repeated_singleton_roots == 0u &&
            report.repeated_zero_dependency_grouped_roots == 98u && report.repeated_dependency_splits == 2u,
            "proven empty peers should remove only safe repeated-height batch boundaries");
        uint32_t next_facet = 0u;
        for (const auto& batch : batches) {
            uint32_t uncertain = 0u;
            std::set<uint32_t> future_dependencies;
            for (const auto& root : batch.roots) {
                require(root.facet_id == next_facet &&
                    std::memcmp(&root, &input.roots[next_facet], sizeof(root)) == 0,
                    "empty-peer grouping changed original source order or frozen root payload");
                ++next_facet;
                if (root.facet_id == 17u || root.facet_id == 89u) {
                    ++uncertain;
                    // The uncertain root may fill an entire future pin unit.
                    // Empty peers still must not add any dependency to it.
                    for (uint32_t block = 0u; block < limit; ++block)
                        future_dependencies.insert(root.facet_id * limit + block);
                } else {
                    const auto* archived = archive.root(root.facet_id);
                    future_dependencies.insert(archived->blocks->begin(), archived->blocks->end());
                }
            }
            require(uncertain <= 1u && future_dependencies.size() <= limit &&
                batch.fixed_point.quantum_world == input.fixed_point.quantum_world &&
                batch.coverage.categorical_threshold_u16 == input.coverage.categorical_threshold_u16,
                "empty peers enlarged a future pin unit or changed the paint predicate");
        }
        require(next_facet == count, "empty-peer grouping lost a height root");
        GpuPaintPersistentHierarchyWorkingWire grouped_wire;
        require(gpu_paint_build_persistent_hierarchy_working_wire(batches, 2u, grouped_wire, wire_report) ==
            GpuPaintPersistentHierarchyWorkingStatus::Success && grouped_wire.roots.size() == count &&
            grouped_wire.initial_height_facets.size() == count,
            "grouped repeated roots must retain the complete canonical wire frontier");
    }
    auto compact = input;
    for (const auto& root : input.roots)
        compact.height_roots.push_back(GpuPaintPersistentHierarchyWorkingSegment::HeightRoot::from(root));
    compact.roots.clear();
    require(gpu_paint_partition_height_range_segment(compact, batches, count, 131072u, &report, &budget) &&
        batches.size() == 3u && batches.front().roots.empty() &&
        report.repeated_zero_dependency_grouped_roots == 98u,
        "safe peers must stay in compact height staging");
    require(gpu_paint_partition_height_range_segment(input, batches, 1u, 1u, &report, &budget) &&
        batches.size() == count && report.max_batch_work == 1u && report.repeated_singleton_roots == 2u,
        "dependency peers cannot relax source-count or refinement-work budgets");

    // An empty baseline and whole-root predecessor do not prove that this
    // sample is non-growing. Depth-zero boundary work can still estimate one.
    for (bool depth_zero : {false, true}) {
        auto current_boundary = input;
        current_boundary.roots[18u].az = -outside;
        current_boundary.roots[18u].cz = outside;
        if (depth_zero)
            current_boundary.fixed_point.precision_edge_limit_q = uint32_t(kGpuPaintSparseFixedPointCoordinateLimit);
        const uint64_t boundary_work = gpu_paint_height_range_root_work_estimate(
            current_boundary.roots[18u], current_boundary.fixed_point);
        require(depth_zero ? boundary_work == 1u : boundary_work > 1u,
            "current boundary fixture must retain its actual frozen refinement estimate");
        require(gpu_paint_partition_height_range_segment(current_boundary, batches, count, 131072u, &report, &budget) &&
            report.repeated_proven_roots == count - 2u && batches.size() >= 4u,
            "current boundary must not receive an empty-peer dependency proof");
        uint32_t next_facet = 0u;
        for (const auto& batch : batches) {
            bool has_uncertain = false, has_current_boundary = false;
            for (const auto& root : batch.roots) {
                require(root.facet_id == next_facet &&
                    std::memcmp(&root, &current_boundary.roots[next_facet], sizeof(root)) == 0,
                    "current boundary partition changed exact source order or payload");
                ++next_facet;
                has_uncertain |= root.facet_id == 17u || root.facet_id == 89u;
                has_current_boundary |= root.facet_id == 18u;
            }
            require(!has_uncertain || !has_current_boundary,
                "current boundary may not enlarge an uncertain root's future pin unit");
        }
        require(next_facet == count, "current boundary partition lost accepted roots");
    }

    budget.archive = nullptr;
    require(gpu_paint_partition_height_range_segment(input, batches, count, 131072u, &report, &budget) &&
        report.repeated_grouped_uncertain_roots == 0u && report.repeated_singleton_roots == 2u,
        "absent Page dependency metadata cannot prove an empty peer");
    budget.archive = &archive;
    budget.predecessor_wire = nullptr;
    require(gpu_paint_partition_height_range_segment(input, batches, count, 131072u, &report, &budget) &&
        batches.size() == count && report.repeated_uncertain_roots == count &&
        report.repeated_zero_dependency_grouped_roots == 0u,
        "unknown or compacted predecessors must retain exact singleton pin units");
    budget.predecessor_wire = &wire;
    auto malformed = wire;
    malformed.roots.push_back(malformed.roots.back());
    budget.predecessor_wire = &malformed;
    require(gpu_paint_partition_height_range_segment(input, batches, count, 131072u, &report, &budget) &&
        batches.size() == count && report.repeated_proven_roots == 0u,
        "an uncovered predecessor suffix cannot grant empty-peer grouping");
    malformed = wire;
    malformed.segments.front().target_state = 3u;
    require(gpu_paint_partition_height_range_segment(input, batches, count, 131072u, &report, &budget) &&
        batches.size() == count, "a target-mismatched predecessor cannot grant dependency proof");
    malformed = wire;
    --malformed.segments.front().root_count;
    require(gpu_paint_partition_height_range_segment(input, batches, count, 131072u, &report, &budget) &&
        batches.size() == count, "a truncated predecessor cannot prove complete dependency coverage");
    malformed = wire;
    malformed.roots[18u].az = -outside;
    malformed.roots[18u].cz = outside;
    require(malformed.prefix_payload_hashes == wire.prefix_payload_hashes &&
        gpu_paint_partition_height_range_segment(input, batches, count, 131072u, &report, &budget) &&
        report.repeated_uncertain_roots == 3u,
        "cached hash equality cannot prove that a changed predecessor root is non-growing");
    budget.predecessor_wire = &wire;
    {
        SurfacePaintHostMemoryScope scope(0u);
        const auto rejections = surface_paint_host_memory_thread_rejections();
        require(gpu_paint_partition_height_range_segment(input, batches, count, 131072u, &report, &budget) &&
            batches.size() == count && report.predecessor_proof_scratch_rejected &&
            report.predecessor_proof_capacity_bytes == 0u && scope.valid && scope.used_bytes == 0u &&
            surface_paint_host_memory_thread_rejections() == rejections,
            "optional dependency proof rejection must preserve the exact singleton fallback");
        scope.close();
    }
    auto invalid = input;
    invalid.roots.back() = invalid.roots.front();
    const auto previous_batches = batches.size();
    require(!gpu_paint_partition_height_range_segment(invalid, batches, count, 131072u, &report, &budget) &&
        batches.size() == previous_batches,
        "invalid repeated input must preserve the previously accepted output");
}

static void check_height_single_root_work_slices(const GpuPaintPersistentHierarchyWorkingSegment& prototype)
{
    auto input = prototype;
    input.roots.assign(1u, prototype.roots.front());
    input.roots.front().az = input.roots.front().bz = input.roots.front().cz = 0;
    GpuPaintPersistentHierarchyWorkingWire wire;
    GpuPaintPersistentHierarchyWorkingReport report;
    require(gpu_paint_build_persistent_hierarchy_working_wire({input}, 2u, wire, report) ==
        GpuPaintPersistentHierarchyWorkingStatus::Success, "singleton height scheduling prototype must build");
    const auto descriptor = wire.segments.front();
    constexpr uint32_t count = 10000u;
    wire.segments.assign(count, descriptor);
    wire.roots.assign(count, input.roots.front());
    for (uint32_t i = 0u; i < count; ++i) {
        wire.segments[i].root_offset = i;
        wire.roots[i].facet_id = i;
    }
    auto slice = gpu_paint_plan_height_single_root_slice(wire, 0u);
    require(slice.segment_count == kGpuPaintHeightSingleRootSliceRoots &&
        slice.estimated_work == slice.segment_count, "uniform singleton height must amortize bounded root dispatches");
    const auto frozen = gpu_paint_plan_height_replay_slice(wire, 0u);
    require(frozen.root_count >= 8192u && frozen.root_count <= 16384u &&
            frozen.segment_count == frozen.root_count &&
            gpu_paint_plan_height_replay_slice(wire, 0u, 512u).segment_count == 512u,
        "a frozen height replay must amortize two live quanta while respecting explicit pressure limits");
    require(gpu_paint_plan_height_single_root_slice(wire, count - 27u).segment_count == 27u &&
        gpu_paint_plan_height_single_root_slice(wire, count).segment_count == 0u &&
        gpu_paint_plan_height_single_root_slice(wire, 0u, 0u).segment_count == 0u &&
        gpu_paint_plan_height_single_root_slice(wire, 0u, 23u).segment_count == 23u &&
        gpu_paint_plan_height_single_root_slice(wire, 0u, 100u, 37u).segment_count == 37u,
        "root/work limits, reduced pressure quantum and exact tails must remain effective");
    wire.segments[17].root_count = 2u;
    require(gpu_paint_plan_height_single_root_slice(wire, 0u).segment_count == 17u &&
        gpu_paint_plan_height_single_root_slice(wire, 17u).segment_count == 0u,
        "root-count quantum must stop before a multi-root height descriptor");
    // A complete replay may batch adjacent, indivisible descriptors. The
    // old singleton-only planner stopped at every two-root peer.
    auto replay = wire;
    replay.segments.resize(19u);
    replay.segments[18].root_offset = 19u;
    const auto mixed = gpu_paint_plan_height_replay_slice(replay, 0u);
    require(mixed.segment_count == 19u && mixed.root_count == 20u && mixed.estimated_work == 20u,
        "Height replay must count every root when batching mixed descriptor sizes");
    require(gpu_paint_plan_height_replay_slice(replay, 0u, 18u).segment_count == 17u &&
            gpu_paint_plan_height_replay_slice(replay, 0u, 20u, 18u).segment_count == 17u &&
            gpu_paint_plan_height_replay_slice(replay, 17u, 2u).segment_count == 1u,
        "Height replay must not split a descriptor at either the root or work cap");
    {
        auto pressure = replay;
        pressure.segments.resize(3u);
        pressure.segments[0].root_count = 100u;
        pressure.segments[1].root_offset = 100u;
        pressure.segments[1].root_count = 656u;
        pressure.segments[2].root_offset = 756u;
        pressure.segments[2].root_count = 275u;
        uint32_t capacity = 262u;
        require(gpu_paint_bound_height_slice(pressure, 0u, 2u, capacity) == 1u && capacity == 262u,
                "756 roots must not upload into 262 records");
        require(gpu_paint_bound_height_slice(pressure, 1u, 3u, capacity) == 2u && capacity == 656u,
                "oversized descriptor needs a budgeted frontier before upload");
        capacity = 1u;
        require(gpu_paint_bound_height_slice(pressure, 2u, 3u, capacity) == 3u && capacity == 275u,
                "single-segment replay cannot retain a one-entry frontier");
    }
    replay.segments[18].root_offset = 18u;
    require(gpu_paint_plan_height_replay_slice(replay, 0u).segment_count == 0u,
        "Overlapping record offsets cannot authorize a larger replay dispatch");
    wire.segments[17].root_count = 1u;
    wire.segments[17].operation = uint32_t(GpuPaintWorkingOperation::Brush);
    require(gpu_paint_plan_height_single_root_slice(wire, 0u).segment_count == 17u,
        "height root quantum must not absorb another operation");
    wire.segments[17].operation = descriptor.operation;

    auto sliver = prototype.roots.back();
    sliver.az = -int32_t(prototype.fixed_point.outside_radius_q + 1u);
    sliver.bz = 0;
    sliver.cz = int32_t(prototype.fixed_point.outside_radius_q + 1u);
    const uint64_t work = gpu_paint_height_range_root_work_estimate(sliver, prototype.fixed_point);
    require(work > 1u, "dense height scheduling fixture must include refinement work");
    std::fill(wire.roots.begin(), wire.roots.end(), sliver);
    const auto dense_live = gpu_paint_plan_height_single_root_slice(wire, 0u);
    const auto dense_replay = gpu_paint_plan_height_replay_slice(wire, 0u);
    require(dense_replay.segment_count > dense_live.segment_count &&
            dense_replay.estimated_work == dense_replay.segment_count * work &&
            dense_replay.estimated_work <= 8'000'000u,
        "frozen dense input must coalesce work without losing the estimate bound");
    slice = gpu_paint_plan_height_single_root_slice(wire, 0u, 4096u, work * 2u);
    require(slice.segment_count == 2u && slice.estimated_work == work * 2u,
        "dense roots must be bounded by estimated work rather than 4096 descriptors");
    slice = gpu_paint_plan_height_single_root_slice(wire, 0u, 4096u, work - 1u);
    require(slice.segment_count == 1u && slice.estimated_work == work,
        "oversized single root must retain the exact shader continuation route");
    wire.segments.front().root_offset = count;
    require(gpu_paint_plan_height_single_root_slice(wire, 0u).segment_count == 0u,
        "invalid root range must not receive a larger scheduling quantum");
}

static void check_compact_height_inputs(const GpuPaintPersistentHierarchyWorkingSegment& prototype)
{
    auto compact = prototype;
    for (const auto& root : prototype.roots)
        compact.height_roots.push_back(GpuPaintPersistentHierarchyWorkingSegment::HeightRoot::from(root));
    compact.roots.clear();
    std::reverse(compact.height_roots.begin(), compact.height_roots.end());
    GpuPaintPersistentHierarchyWorkingWire compact_wire, expanded_wire;
    GpuPaintPersistentHierarchyWorkingReport report;
    require(gpu_paint_build_persistent_hierarchy_working_wire({compact}, 2u, compact_wire, report) ==
        GpuPaintPersistentHierarchyWorkingStatus::Success &&
        gpu_paint_build_persistent_hierarchy_working_wire({prototype}, 2u, expanded_wire, report) ==
        GpuPaintPersistentHierarchyWorkingStatus::Success,
        "compact and expanded height inputs must both build");
    require(compact_wire.prefix_payload_hashes == expanded_wire.prefix_payload_hashes &&
        compact_wire.roots.size() == expanded_wire.roots.size() &&
        std::memcmp(compact_wire.roots.data(), expanded_wire.roots.data(),
                    compact_wire.roots.size() * sizeof(compact_wire.roots.front())) == 0 &&
        compact_wire.initial_frontier.empty() &&
        compact_wire.initial_height_facets == std::vector<uint32_t>({1u, 2u, 4u}),
        "compact height storage must retain the exact GPU payload/hash and facet union");

    std::vector<GpuPaintPersistentHierarchyWorkingSegment> compact_batches, expanded_batches;
    GpuPaintHeightRangeBatchReport compact_report, expanded_report;
    require(gpu_paint_partition_height_range_segment(compact, compact_batches, 1u,
        kGpuPaintHeightRangeWorkPerBatch, &compact_report) &&
        gpu_paint_partition_height_range_segment(prototype, expanded_batches, 1u,
        kGpuPaintHeightRangeWorkPerBatch, &expanded_report) &&
        compact_report.total_estimated_work == expanded_report.total_estimated_work,
        "compact partitioning must preserve refinement demand and every source root");
    compact_wire = {};
    expanded_wire = {};
    GpuPaintPersistentHierarchyWorkingWireAppendState compact_state, expanded_state;
    for (size_t batch = 0u; batch < compact_batches.size(); ++batch) {
        require(compact_batches[batch].roots.empty() && compact_batches[batch].height_roots.size() == 1u,
            "partitioning must never eagerly expand a compact batch");
        require(gpu_paint_append_persistent_hierarchy_working_wire(compact_batches[batch], 2u, 5u,
            compact_wire, compact_state, report) == GpuPaintPersistentHierarchyWorkingStatus::Success &&
            gpu_paint_append_persistent_hierarchy_working_wire(expanded_batches[batch], 2u, 5u,
            expanded_wire, expanded_state, report) == GpuPaintPersistentHierarchyWorkingStatus::Success &&
            compact_wire.prefix_payload_hashes == expanded_wire.prefix_payload_hashes,
            "direct compact admission must preserve each exact prefix hash");
    }
    require(compact_wire.initial_frontier.empty() && compact_wire.initial_frontier_count() == 3u,
        "height host frontier must contain compact IDs only");
    uint64_t prefix_hash = 0u, cached_hash = 0u;
    require(gpu_paint_persistent_hierarchy_working_wire_prefix_hash(compact_wire,
        uint32_t(compact_wire.segments.size()), prefix_hash) &&
        gpu_paint_persistent_hierarchy_working_wire_cached_prefix_hash(compact_wire,
        uint32_t(compact_wire.segments.size()), cached_hash) && prefix_hash == cached_hash,
        "compact wire hash cache must equal a full payload validation");
    require(gpu_paint_admit_persistent_hierarchy_working_wire(compact_wire, 5u,
        std::numeric_limits<uint64_t>::max(), report) == GpuPaintPersistentHierarchyWorkingStatus::Success &&
        report.scratch_bytes == compact_wire.segments.size() * sizeof(compact_wire.segments.front()) +
            compact_wire.roots.size() * sizeof(compact_wire.roots.front()) +
            10u * sizeof(GpuPaintPersistentHierarchyWorkingFrontierGpuRecord) +
            sizeof(GpuPaintPersistentHierarchyWorkingControlGpuRecord),
        "compact host frontier must not reduce real 96-byte GPU frontier admission");

    const auto accepted_hashes = compact_wire.prefix_payload_hashes;
    auto invalid = compact;
    invalid.height_roots.clear();
    require(gpu_paint_append_persistent_hierarchy_working_wire(invalid, 2u, 5u,
        compact_wire, compact_state, report) == GpuPaintPersistentHierarchyWorkingStatus::EmptyRootSet &&
        gpu_paint_build_persistent_hierarchy_working_wire({invalid}, 2u, compact_wire, report) ==
            GpuPaintPersistentHierarchyWorkingStatus::EmptyRootSet &&
        compact_wire.prefix_payload_hashes == accepted_hashes,
        "contract-only session metadata must never be accepted as authority");
    invalid = compact;
    invalid.roots = prototype.roots;
    require(gpu_paint_append_persistent_hierarchy_working_wire(invalid, 2u, 5u,
        compact_wire, compact_state, report) == GpuPaintPersistentHierarchyWorkingStatus::InvalidArgument &&
        compact_wire.prefix_payload_hashes == accepted_hashes,
        "mixed compact/expanded storage must reject without accepted payload changes");
    invalid = compact;
    invalid.height_roots.push_back(invalid.height_roots.front());
    require(!gpu_paint_partition_height_range_segment(invalid, compact_batches, 1u) &&
        compact_batches.size() == prototype.roots.size(),
        "singleton partitioning must not hide duplicate compact source facets");
    compact_wire.initial_frontier.resize(1u);
    require(gpu_paint_admit_persistent_hierarchy_working_wire(compact_wire, 5u,
        std::numeric_limits<uint64_t>::max(), report) == GpuPaintPersistentHierarchyWorkingStatus::InvalidArgument,
        "mixed compact/generic frontier storage must reject");
    compact_wire.initial_frontier.clear();

    GpuPaintPersistentHierarchyWorkingWire suffix;
    GpuPaintPersistentHierarchyWorkingWireAppendState suffix_state;
    require(gpu_paint_compact_persistent_hierarchy_working_wire_prefix(compact_wire, compact_state,
        1u, 5u, suffix, suffix_state, report) == GpuPaintPersistentHierarchyWorkingStatus::Success &&
        suffix.initial_frontier.empty() && suffix.initial_height_facets == std::vector<uint32_t>({2u, 4u}),
        "verified prefix compaction must rebuild the exact compact frontier suffix");

    auto uniform = compact;
    uniform.height_roots.clear();
    constexpr uint32_t roots = kGpuPaintHeightRangeRootsPerBatch + 1u;
    for (uint32_t facet = 0u; facet < roots; ++facet)
        uniform.height_roots.push_back({roots - facet - 1u, 0, 0, 0});
    require(gpu_paint_partition_height_range_segment(std::move(uniform), compact_batches,
        kGpuPaintHeightRangeRootsPerBatch, kGpuPaintHeightRangeWorkPerBatch, &compact_report) &&
        compact_batches.size() == 2u && compact_report.total_estimated_work == roots,
        "uniform-only compact input must report zero split demand and retain the remainder batch");
    for (const auto& batch : compact_batches)
        require(batch.roots.empty() && batch.height_roots.size() <= kGpuPaintHeightRangeRootsPerBatch,
            "large compact inputs must remain compact XYZ batches until final wire admission");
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
    uint32_t next_facet = 0u;
    for (const auto& batch : batches) {
        require(!batch.roots.empty() && batch.roots.size() <= kGpuPaintHeightRangeRootsPerBatch,
            "no dispatch batch may contain the whole large height input");
        require(batch.operation == GpuPaintWorkingOperation::HeightRange &&
            batch.fixed_point.quantum_world == prototype.fixed_point.quantum_world &&
            batch.fixed_point.coordinate_error_q == prototype.fixed_point.coordinate_error_q &&
            batch.coverage.pattern_version == prototype.coverage.pattern_version,
            "partition must retain the frozen height lattice and coverage pattern");
        for (const auto& root : batch.roots)
            require(root.facet_id == next_facet++, "partition must preserve canonical source identity without loss or duplication");
        require(gpu_paint_append_persistent_hierarchy_working_wire(batch, 2, root_count, wire, append_state, report) ==
            GpuPaintPersistentHierarchyWorkingStatus::Success, "all height batches must append into one stroke wire");
    }
    require(next_facet == root_count && wire.roots.size() == root_count &&
        wire.initial_frontier.empty() && wire.initial_height_facets.size() == root_count,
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
    require(gpu_paint_persistent_hierarchy_frontier_growth_allowed(0, frontier | cow, capacity, true),
        "simultaneous frontier/COW overflow from the large height input must be recoverable");
    require(gpu_paint_persistent_hierarchy_frontier_growth_allowed(0, frontier | cow | work, capacity, true),
        "work-quantum exhaustion must not hide a recoverable capacity failure");
    require(gpu_paint_persistent_hierarchy_frontier_growth_allowed(0, frontier, capacity, false),
        "frontier-only overflow must retain its existing recovery");
    require(!gpu_paint_persistent_hierarchy_frontier_growth_allowed(0, frontier | cow, capacity, false),
        "mixed overflow must not promise growth when COW cannot grow");
    require(!gpu_paint_persistent_hierarchy_frontier_growth_allowed(1, frontier | cow, capacity, true) &&
        !gpu_paint_persistent_hierarchy_frontier_growth_allowed(0, frontier | (1u << 31), capacity, true),
        "shader and unknown faults must keep their own failure gates");
    require(!gpu_paint_persistent_hierarchy_frontier_growth_allowed(0, cow, capacity, true) &&
        !gpu_paint_persistent_hierarchy_frontier_growth_allowed(0, frontier, 0, true) &&
        !gpu_paint_persistent_hierarchy_frontier_growth_allowed(0, frontier,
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

    const uint32_t carried = gpu_paint_persistent_hierarchy_checkpoint_growth_preference(
        65'536u, 65'537u, 65'536u, capacity);
    require(carried == 131'072u &&
        gpu_paint_persistent_hierarchy_checkpoint_resume_preference(
            65'536u, carried, 65'536u, capacity) == carried,
        "layered overflow must survive archive publication instead of resetting to the same 64K window");
    require(gpu_paint_persistent_hierarchy_checkpoint_growth_preference(
                131'072u, 300'000u, 262'144u, capacity) == 300'000u &&
        gpu_paint_persistent_hierarchy_checkpoint_growth_preference(
                65'536u, 65'537u, 524'288u, capacity) == 524'288u,
        "checkpoint preference must retain stronger observed or previously selected demand");
    require(gpu_paint_persistent_hierarchy_checkpoint_growth_preference(
                UINT32_MAX - 1u, UINT32_MAX, 0u, UINT32_MAX) == UINT32_MAX &&
        gpu_paint_persistent_hierarchy_checkpoint_resume_preference(
                UINT32_MAX, UINT32_MAX, 65'536u, capacity) == capacity &&
        gpu_paint_persistent_hierarchy_checkpoint_resume_preference(
                1u, 0u, 65'536u, capacity) == 65'536u,
        "checkpoint scheduling preference must respect configured bounds without overflow");
    constexpr uint64_t resume_budget = 64ull << 20u;
    const auto smaller_resume = gpu_paint_plan_persistent_hierarchy_initial_capacities(
        carried, 65'536u, resume_budget + uint64_t(carried - 98'304u) *
            kGpuPaintPersistentHierarchyCowPeakBytesPerPage, resume_budget, 0u);
    require(smaller_resume.valid && smaller_resume.rebalanced &&
        smaller_resume.selected_cow_page_capacity < carried &&
        smaller_resume.selected_cow_page_capacity >= 65'536u &&
        smaller_resume.selected_peak_residency_bytes <= resume_budget,
        "archived complete prefix must allow its carried preference to shrink under the real budget");

    // Reproduce the 1 GiB Page startup rebalance:
    // a budget fitting only the failed capacity+1 must now reject;
    // a budget fitting real progress may rebalance, but must retain that floor.
    constexpr uint64_t budget = 1024ull * 1024ull * 1024ull;
    constexpr uint32_t requested_pages = 786432u;
    const auto plan = [&](uint32_t fits_pages) {
        return gpu_paint_plan_persistent_hierarchy_initial_capacities(requested_pages, floor,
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

static void check_paged_region_scheduling()
{
    // Production RegionCells keeps one complete facet span per descriptor.
    // A root record is one selected leaf; it is not a whole brush sample.
    auto options = gpu_paint_persistent_hierarchy_working_options_for_source(
        8461756u, true, 5ull << 30, true, true, false);
    options.max_single_root_segments_per_slice = 4096u;
    options.max_single_root_segments_per_catch_up_slice = 8192u;
    const auto make_wire = [](const std::vector<uint32_t>& counts) {
        GpuPaintPersistentHierarchyWorkingWire wire;
        uint32_t offset = 0u;
        for (uint32_t count : counts) {
            GpuPaintPersistentHierarchyWorkingSegmentGpuRecord descriptor{};
            descriptor.operation = uint32_t(GpuPaintWorkingOperation::RegionCells);
            descriptor.root_offset = offset; descriptor.root_count = count;
            wire.segments.push_back(descriptor); offset += count;
        }
        wire.roots.resize(offset);
        return wire;
    };
    const auto records = [](const GpuPaintPersistentHierarchyWorkingWire& wire,
                             uint32_t first, uint32_t count) {
        uint64_t total = 0u;
        for (uint32_t i = first; i < first + count; ++i) total += wire.segments.at(i).root_count;
        return total;
    };
    const auto boundary = make_wire({4095u, 1u, 2u, 4094u, 1u});
    auto caps = gpu_paint_working_slice_limits(boundary, 0u, options, true);
    require(caps.normal == 2u && caps.catch_up == 4u &&
        records(boundary, 0u, caps.normal) == 4096u && records(boundary, 0u, caps.catch_up) == 8192u,
        "Region mixed spans must budget actual leaf records, retaining full 4096/8192 prefixes");
    caps = gpu_paint_working_slice_limits(boundary, 2u, options, true);
    require(caps.normal == 2u && caps.catch_up == 3u &&
        gpu_paint_working_slice_limits(boundary, 4u, options, true).normal == 1u,
        "Region resumed and final partial batches must remain exact descriptor prefixes");
    const auto atomic = make_wire({4096u, 4096u, 1u});
    caps = gpu_paint_working_slice_limits(atomic, 0u, options, true);
    require(caps.normal == 1u && caps.catch_up == 2u,
        "Region maximal facet spans must stay indivisible inside the unchanged root-record budget");
    auto mixed_operation = make_wire({1u, 3u, 2u});
    mixed_operation.segments[2].operation = uint32_t(GpuPaintWorkingOperation::Brush);
    caps = gpu_paint_working_slice_limits(mixed_operation, 0u, options, true);
    require(caps.normal == 2u && caps.catch_up == 2u,
        "Region record batches must stop before a different operation");
    require(gpu_paint_working_slice_limits(boundary, 0u, options, false).normal ==
        options.max_segments_per_continuation_slice,
        "nonpaged Region scheduling must preserve its existing quantum");

    std::vector<uint32_t> counts(20000u);
    constexpr uint32_t shape[] = {1u, 3u, 7u, 2u};
    for (size_t i = 0u; i < counts.size(); ++i) counts[i] = shape[i % 4u];
    const auto wire = make_wire(counts);
    uint32_t ready = 0u, inactive = 0u, dispatches = 0u;
    while (ready < wire.segments.size() && dispatches < 100u) {
        caps = gpu_paint_working_slice_limits(wire, inactive, options, true);
        require(records(wire, inactive, caps.normal) <= 4096u &&
            records(wire, inactive, caps.catch_up) <= 8192u,
            "every mixed Region batch must honor both root-record limits");
        const auto count = gpu_paint_persistent_hierarchy_catch_up_slice_limit(
            uint32_t(wire.segments.size()), inactive, ready, caps.normal, caps.catch_up, 8192u);
        const uint32_t candidate = inactive + std::min(count, uint32_t(wire.segments.size()) - inactive);
        require(candidate > ready && records(wire, inactive, candidate - inactive) <= 8192u,
            "mixed Region ping-pong must catch up and progress within the record cap");
        inactive = ready; ready = candidate; ++dispatches;
    }
    require(ready == wire.segments.size() && dispatches < 100u,
        "large mixed Region selection must not degrade to one/eight descriptor submissions");
}

static void check_paged_brush_scheduling()
{
    constexpr uint64_t budget = 5ull << 30;
    const auto ordinary = gpu_paint_persistent_hierarchy_working_options_for_source(225154u, false, budget, false, true);
    const auto paged = gpu_paint_persistent_hierarchy_working_options_for_source(225154u, false, budget, true, true);
    const auto height = gpu_paint_persistent_hierarchy_working_options_for_source(225154u, true, budget, true, true);
    require(paged.max_cell_visits == ordinary.max_cell_visits &&
        paged.max_segment_cell_tests == ordinary.max_segment_cell_tests &&
        paged.frontier_capacity == ordinary.frontier_capacity &&
        paged.total_residency_budget_bytes == ordinary.total_residency_budget_bytes &&
        paged.cow_override_page_max_capacity == ordinary.cow_override_page_max_capacity,
        "root scheduling must not raise shader watchdog, memory or allocation limits");
    require(height.max_segments_per_continuation_slice == 64u &&
        height.max_segments_per_catch_up_slice == 128u && height.max_single_root_segments_per_slice == 0u,
        "height work batches must retain their own quantum");
    GpuPaintPersistentHierarchyWorkingWire wire;
    wire.segments.resize(20000u);
    for (auto& segment : wire.segments) {
        segment.operation = uint32_t(GpuPaintWorkingOperation::Brush);
        segment.root_count = 1u;
    }
    {
        auto production = paged;
        production.max_segments_per_continuation_slice = 512u;
        production.max_segments_per_catch_up_slice = 1024u;
        auto packets = wire;
        for (auto& segment : packets.segments) segment.root_count = 8u;
        require(gpu_paint_working_slice_limits(packets, 0u, production, true).normal == 512u &&
                gpu_paint_working_slice_limits(packets, 0u, production, true, true).normal == 1024u,
            "sealed brush must amortize disjoint work while the live brush retains its frame budget");
        packets.segments[800].root_count = 2'000u;
        require(gpu_paint_working_slice_limits(packets, 0u, production, true, true).normal == 800u,
            "sealed brush must charge whole packets against the root budget");
        packets.segments[700].operation = uint32_t(GpuPaintWorkingOperation::RegionCells);
        require(gpu_paint_working_slice_limits(packets, 0u, production, true, true).normal == 700u,
            "brush scheduling must stop before a different operation");
    }
    const auto caps = gpu_paint_working_slice_limits(wire, 0u, paged, true);
    require(caps.single_root_brush && caps.normal == 4096u && caps.catch_up == 8192u,
        "paged single-root units must not inherit the 32 whole-sample limit");
    require(gpu_paint_working_slice_limits(wire, 0u, ordinary, true).normal == 32u &&
        gpu_paint_working_slice_limits(wire, 0u, paged, false).normal == 32u,
        "unpartitioned brush and nonpaged scheduling helpers must retain their quantum");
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
    const auto height = gpu_paint_persistent_hierarchy_working_options_for_source(8461756u, true,
        kGpuPaintMemoryFallbackBudgetBytes, false, true);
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
    require(ready == requested && dispatches == (requested + 63u) / 64u,
        "Page height catch-up must preserve its admitted quantum until the exact tail");
    require(limit(requested, 16u, 24u, 8u, 16u, 4u) == 4u,
        "pressure reduction must still bound an enlarged catch-up quantum");


}

static void check_brush_after_height_residency()
{
    // Preserve the historical fixture's budget explicitly; production no
    // longer chooses 2 GiB merely because this source mesh is small.
    const auto brush = gpu_paint_persistent_hierarchy_working_options_for_source(1440u, false, 2ull << 30, true, true);
    // pid=24368, strokes 7/13: the committed source was already resident.
    // The old eager 8,390,048-record / 1,048,576-page shape exceeded 2 GiB
    // before the first 20-root brush sample could dispatch.
    constexpr uint32_t old_journal = 8'390'048u;
    constexpr uint32_t old_pages = 1'048'576u;
    constexpr uint64_t old_peak = 2'349'175'280ull;
    // The captured peak used ABI-13's two 64-byte frontier queues at the
    // then-default capacity. Preserve its fixed costs, reprice only those
    // queues for ABI 14, then apply the original journal/COW savings.
    constexpr uint64_t old_frontier_capacity = 1'048'576u;
    constexpr uint64_t old_frontier_record_bytes = 64u;
    const uint64_t bounded_peak = old_peak -
        2u * old_frontier_capacity * old_frontier_record_bytes +
        2u * old_frontier_capacity * sizeof(GpuPaintPersistentHierarchyWorkingFrontierGpuRecord) -
        uint64_t(old_journal) * 160u -
        uint64_t(old_pages - brush.cow_override_page_initial_capacity) *
            kGpuPaintPersistentHierarchyCowPeakBytesPerPage;
    require(bounded_peak < brush.total_residency_budget_bytes,
        "first brush sample after four height bands must fit existing residency budget");
    require(brush.cow_override_page_max_capacity == 2'097'152u,
        "Page startup must preserve COW growth");
    const auto pressure = gpu_paint_plan_persistent_hierarchy_initial_capacities(
        brush.cow_override_page_initial_capacity, brush.cow_override_page_minimum_capacity,
        brush.total_residency_budget_bytes + 16u * 1024u * 1024u,
        brush.total_residency_budget_bytes);
    require(pressure.valid && pressure.rebalanced &&
        pressure.selected_peak_residency_bytes <= brush.total_residency_budget_bytes,
        "empty small-mesh reserves must remain shrinkable under startup pressure");
    const auto height = gpu_paint_persistent_hierarchy_working_options_for_source(1440u, true,
        kGpuPaintMemoryFallbackBudgetBytes, false, true);
    const auto large = gpu_paint_persistent_hierarchy_working_options_for_source(100001u, false,
        kGpuPaintMemoryFallbackBudgetBytes, false, true);
    require(height.max_segments_per_continuation_slice == 64u &&
        height.max_segments_per_catch_up_slice == 128u &&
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
        allocations += wire.initial_height_facets.capacity() != previous_capacity;
        previous_capacity = wire.initial_height_facets.capacity();
        require(wire.initial_frontier.empty() && wire.initial_height_facets.back() == facet &&
            wire.initial_height_facets.size() == facet + 1u,
            "amortized growth must preserve all accepted roots and their order");
    }
    require(allocations < 32u, "height batches must not reallocate the accumulated frontier on every append");
    require(wire.initial_height_facets.capacity() <= kGpuPaintPersistentHierarchyWorkingMaxFrontier,
        "amortized growth must retain the existing frontier capacity ceiling");
}

static void check_large_store_startup_frontier()
{
    constexpr uint64_t budget = 1ull << 30;
    const auto options = gpu_paint_persistent_hierarchy_working_options_for_source(8461756u, false,
        budget, true, true);
    // Even after COW reserve reaches its floor, 16 MiB of queue pressure remains.
    const uint64_t requested_peak = budget + (16ull << 20) +
        uint64_t(options.cow_override_page_initial_capacity - options.cow_override_page_minimum_capacity) *
            kGpuPaintPersistentHierarchyCowPeakBytesPerPage;
    auto plan = gpu_paint_plan_persistent_hierarchy_initial_capacities(
        options.cow_override_page_initial_capacity, options.cow_override_page_minimum_capacity,
        requested_peak, budget);
    require(!plan.valid, "Page startup pressure requires more than COW reserve shrink");
    uint32_t frontier = options.frontier_capacity;
    uint64_t peak = requested_peak;
    while (!plan.valid) {
        const auto next = gpu_paint_persistent_hierarchy_smaller_startup_frontier(frontier, 573u, 0u);
        require(next != 0u && next < frontier, "empty startup must make bounded progress");
        // Two frontier queues and COW root lists shrink; dense COW directories
        // and immutable source storage stay fully charged.
        peak -= uint64_t(frontier - next) *
            (2u * sizeof(GpuPaintPersistentHierarchyWorkingFrontierGpuRecord) + 2u * 5u * sizeof(uint32_t));
        frontier = next;
        plan = gpu_paint_plan_persistent_hierarchy_initial_capacities(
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
        auto reduced_params = params;
        reduced_params.build_vertex_indices = false;
        MeshChunkTree reduced;
        reduced.build_from_mesh(mesh, reduced_params);
        require(reduced.facet_to_chunk() == tree.facet_to_chunk() &&
            reduced.chunks().size() == tree.chunks().size(),
            "omitting unused BVH lists must preserve exact facet membership");
        for (size_t c = 0u; c < reduced.chunks().size(); ++c) {
            const auto& minimal = reduced.chunks()[c];
            const auto& original = tree.chunks()[c];
            require(minimal.vertex_indices.empty() && minimal.neighbor_chunks.empty() &&
                !original.vertex_indices.empty() &&
                minimal.facet_indices == original.facet_indices &&
                (minimal.bbox_local.min.array() == original.bbox_local.min.array()).all() &&
                (minimal.bbox_local.max.array() == original.bbox_local.max.array()).all(),
                "minimal BVH must retain bounds and source facets without changing default construction");
        }
        check_pending_candidate_prefix(reduced);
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
            std::vector<int> reduced_candidates;
            reduced.query_bbox(query, reduced_candidates);
            require(reduced_candidates == candidates,
                "BVH list retirement must preserve query results");
            require(std::find(candidates.begin(), candidates.end(), tree.chunk_for_facet(int(facet))) != candidates.end(),
                "BVH queries must retain every intersecting source chunk after spatial repartition");
            if (target == 64u)
                require(candidates.size() <= 2u, "local grid query must not select distant slabs");
        }
    }
}

static void check_paged_history_facet_indices()
{
    GpuPaintHistoryFacetIndex index;
    constexpr uint32_t invalid = UINT32_MAX;
    index.assign(8461756u, invalid);
    require(index.allocated_bytes() < 200000u,
        "empty large-model execution indices must not allocate all facet entries");
    const auto& read_only = std::as_const(index);
    const uint64_t empty_bytes = index.allocated_bytes();
    require(read_only[0u] == invalid && read_only[1024u] == invalid &&
        read_only[index.size() - 1u] == invalid && index.allocated_bytes() == empty_bytes,
        "reading untouched facets must preserve the default without allocating pages");

    index.assign(2051u, invalid);
    std::vector<uint32_t> oracle(index.size(), invalid);
    for (uint32_t facet : {0u, 1023u, 1024u, 2048u, 2050u}) {
        index[facet] = facet + 7u;
        oracle[facet] = facet + 7u;
    }
    require(index.equals_dense(oracle), "paged heads must match an independent dense index");
    // Rebase/reset updates must preserve neighboring heads across page boundaries.
    for (uint32_t facet : {1023u, 2048u}) {
        index[facet] = invalid;
        oracle[facet] = invalid;
    }
    require(index.equals_dense(oracle), "rebasing selected heads changed an unrelated facet");
    index.clear();
    require(index.empty() && index.allocated_bytes() < 200000u,
        "retiring execution indices must release touched pages");
    index.assign(2051u, invalid);
    require(index.equals_dense(std::vector<uint32_t>(2051u, invalid)),
        "the next stroke must not inherit old facet chains");
    GpuPaintHistoryFacetIndex heads, tails;
    gpu_paint_assign_history_facet_indices(heads, tails, 31u, invalid);
    heads[0u] = 11u; tails[0u] = 22u;
    uint64_t one_directory_bytes = 0u;
    {
        GpuPaintHistoryFacetIndex probe;
        probe.assign(4097u, invalid);
        one_directory_bytes = probe.allocated_bytes();
    }
    struct RestoreLimit {
        uint64_t limit;
        ~RestoreLimit() { surface_paint_host_memory().set_limit(limit); }
    };
    {
        const auto before = surface_paint_host_memory().stats();
        RestoreLimit restore{before.limit_bytes};
        surface_paint_host_memory().set_limit(before.used_bytes + one_directory_bytes);
        bool rejected_pair = false;
        try { gpu_paint_assign_history_facet_indices(heads, tails, 4097u, invalid); }
        catch (const std::bad_alloc&) { rejected_pair = true; }
        require(rejected_pair && heads.size() == 31u && tails.size() == 31u &&
            std::as_const(heads)[0u] == 11u && std::as_const(tails)[0u] == 22u &&
            surface_paint_host_memory().stats().used_bytes == before.used_bytes,
            "rejecting the second directory must preserve both previous indices atomically");
    }
    GpuPaintHistoryFacetIndex moved = std::move(heads);
    std::swap(moved, tails);
    require(std::as_const(moved)[0u] == 22u && std::as_const(tails)[0u] == 11u &&
        moved.size() == 31u && tails.size() == 31u,
        "runtime ownership moves must preserve logical size, pages and index values");
    index[0u] = 42u;
    const auto ledger_before = surface_paint_host_memory().stats();
    const uint64_t bytes_before = index.allocated_bytes();
    RestoreLimit restore{ledger_before.limit_bytes};
    surface_paint_host_memory().set_limit(ledger_before.used_bytes);
    bool rejected = false;
    try { index.prepare(1024u); }
    catch (const std::bad_alloc&) { rejected = true; }
    require(rejected && read_only[0u] == 42u && read_only[1024u] == invalid &&
        index.allocated_bytes() == bytes_before &&
        surface_paint_host_memory().stats().used_bytes == ledger_before.used_bytes,
        "host-budget rejection must preserve existing chains and allocate no new page");
}

#include "test_indexed_source_visibility.ipp"
#include "test_height_uniform_root_bound.ipp"

#include "test_i1_builder_wire_cpu.ipp"
#include "test_height_single_interval_oracle.ipp"

#include "test_height_strict_cpu_forecaster_cli.ipp"

int main(int argc,char** argv) try
{
    if (argc != 1) return strict_height_forecaster_cli::run(argc,argv);
    check_i1_actual_height_builder_wire_cpu();
    indexed_source_visibility_test::run();
    check_height_uniform_root_bound();
    check_paged_history_facet_indices();
    check_spatial_chunk_compactness();
    const auto prototype = check_transform(Transform3d::Identity());
    check_compact_height_inputs(prototype);
    check_height_batches(prototype);
    check_height_page_contract(prototype);
    check_height_page_locality(prototype);
    check_maximum_height_pin_prefix();
    check_height_overwrites(prototype);
    check_repeated_height_dependency_proofs(prototype);
    check_repeated_height_empty_dependency_peers(prototype);
    check_height_single_root_work_slices(prototype);
    check_paged_brush_root_batches(prototype);
    check_paged_brush_bounded_batches(prototype);
    check_height_append_growth(prototype);
    check_tall_height_slivers();
    check_capacity_recovery();
    check_immediate_height_preview();
    check_height_continuation_scheduling();
    check_paged_brush_scheduling();
    check_paged_region_scheduling();
    check_brush_after_height_residency();
    check_large_store_startup_frontier();
    constexpr uint64_t device_budget = 5ull << 30;
    for (size_t facets : {size_t(1440), size_t(8461756)})
        for (bool height : {false, true})
            require(gpu_paint_persistent_hierarchy_working_options_for_source(facets, height, device_budget, false, true).
                total_residency_budget_bytes == device_budget, "device budget must survive every mesh/tool option path");
    Transform3d transform = Transform3d::Identity();
    transform.translate(Vec3d(17, -9, 53));
    transform.rotate(Eigen::AngleAxisd(0.7, Vec3d::UnitX()));
    transform.scale(Vec3d(-2, 3, .5));
    check_transform(transform);
    check_height_single_interval_oracle_literal();
    check_height_single_interval_oracle_controls();
    std::cout << "PASS height roots, affine transform, batched wire, tall cylinder slivers, operation ABI, capacity recovery, immediate preview and continuation scheduling\n";
}
catch (const std::exception& error)
{
    std::cerr << "FAIL: " << error.what() << '\n';
    return 1;
}
