// Included after the production runtime fixture helpers. This is real hidden
// OpenGL execution; it does not start the painter's wx event loop.
#ifndef GPU_PAINT_TEST_BRUSH_PAGE_FILL_REPLAY_HPP
#define GPU_PAINT_TEST_BRUSH_PAGE_FILL_REPLAY_HPP

#include "slic3r/GUI/Gizmos/GLGizmoPainterBase.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/AuthorityReloadImport.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/StrokeQueue.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Working/PersistentHierarchySegmentBuilder.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintTopology.hpp"
#include "RegressionMetrics.hpp"
#include <set>
#include <array>
#include "fixtures/cone_single_color.hpp"
#include "libslic3r/AABBMesh.hpp"
#include "page_hover/ExportFixture.hpp"
#include "page_hover/hierarchy/BlockPredicates.hpp"
#include "libslic3r/Geometry.hpp"

namespace {
using FillMetrics = GpuPaintTest::CaseMetrics;

// A source-facet Gram solve in double is independent of the candidate's
// parameter routing. Orthogonal projection preserves the old bucket rule for
// legal ray hits rounded off the source plane by AABB's float distance.
Vec3d fill_reference_source_barycentric(const TriangleMesh& mesh, const GpuPaintStrokeBrushSample& sample)
{
    const auto& face = mesh.its.indices.at(size_t(sample.facet_hint));
    const Vec3d a = mesh.its.vertices[face[0]].cast<double>();
    const Vec3d u = mesh.its.vertices[face[1]].cast<double>() - a;
    const Vec3d v = mesh.its.vertices[face[2]].cast<double>() - a;
    const Vec3d point = sample.p0.cast<double>() - a;
    const double d00 = u.dot(u), d01 = u.dot(v), d11 = v.dot(v);
    const double denominator = d00 * d11 - d01 * d01;
    require(std::isfinite(denominator) && denominator > 0., "independent Fill source triangle");
    const double b = (d11 * point.dot(u) - d01 * point.dot(v)) / denominator;
    const double c = (d00 * point.dot(v) - d01 * point.dot(u)) / denominator;
    const Vec3d result(1. - b - c, b, c);
    require(result.allFinite() && result.minCoeff() > -1.e-7 && result.maxCoeff() < 1.0000001,
        "independent Fill ray source barycentric");
    return result;
}

TriangleMesh connected_fill_mesh()
{
    indexed_triangle_set triangles;
    triangles.vertices = {{0.f,0.f,0.f}, {2.f,0.f,0.f}, {0.f,2.f,0.f}, {2.f,2.f,0.f},
        {5.f,0.f,0.f}, {7.f,0.f,0.f}, {5.f,2.f,0.f}};
    triangles.indices = {{0,1,2}, {2,1,3}, {4,5,6}};
    return TriangleMesh(triangles);
}

struct ConnectedFillProbe : TriangleSelectorPatch {
    using TriangleSelectorPatch::TriangleSelectorPatch;

    void simulate_failed_hover_attempt()
    {
        ensure_state_materialized();
        set_gpu_fill_enabled(true);
        m_gpu_fill_attempt_revision = fill_region_revision();
        m_gpu_fill_attempt_topology_revision = fill_region_topology_revision();
        m_gpu_fill_angle = -1.f; m_gpu_fill_gap = false; m_gpu_fill_ready = false;
    }

    bool has_no_hover_csr() const
    {
        return m_gpu_fill_graph.facets.empty() && m_gpu_fill_graph.offsets.empty() &&
            m_gpu_fill_labels.empty() && m_gpu_fill_heads.empty() && m_gpu_fill_next.empty() &&
            m_gpu_fill_compute.retained_gpu_bytes() == 0u;
    }
    uint32_t state_at(const GpuPaintStrokeBrushSample& seed) const
    {
        const int leaf = select_unsplit_triangle(seed.p0, seed.facet_hint);
        require(leaf >= 0 && size_t(leaf) < m_triangles.size() && !m_triangles[leaf].is_split(),
            "connected Fill exact seed leaf");
        return uint32_t(m_triangles[leaf].get_state());
    }
    uint32_t state_at_source_hit(const TriangleMesh& mesh, const GpuPaintStrokeBrushSample& sample) const
    {
        EnforcerBlockerType state;
        require(query_source_facet_state_at_barycentric(sample.facet_hint,
            fill_reference_source_barycentric(mesh, sample).cast<float>(), state), "source-hit reference paint query");
        return uint32_t(state);
    }
    int legacy_leaf(const GpuPaintStrokeBrushSample& sample) const
    { return select_unsplit_triangle(sample.p0, sample.facet_hint); }
    bool source_is_mixed(int source) const
    {
        SourceFacetStateSummary summary;
        return query_source_facet_state_summary(source, summary) && summary.mixed;
    }
    uint64_t hover_host_bytes() const { return gpu_fill_host_bytes(); }
    uint64_t hover_gpu_requested_bytes() const { return m_gpu_fill_compute.retained_gpu_bytes(); }
#include "page_hover/hierarchy/SelectorOracle.ipp"

    // Connectivity comes exclusively from the original CPU bucket-fill. Union
    // transient selections before changing paint so duplicate/multiple seeds
    // cannot accidentally flood a newly erased background component.
    size_t cpu_reference_fill(const std::vector<GpuPaintStrokeBrushSample>& seeds, uint32_t target)
    {
        std::set<int> selected;
        for (const auto& seed : seeds) {
            require(legacy_leaf(seed) >= 0, "original CPU bucket oracle must resolve its independently mapped source hit");
            TriangleSelector::bucket_fill_select_triangles(seed.p0, seed.facet_hint, {}, -1.f, true, true);
            for (int i = 0; i < int(m_triangles.size()); ++i)
                if (m_triangles[i].valid() && !m_triangles[i].is_split() &&
                    m_triangles[i].is_selected_by_seed_fill()) selected.insert(i);
        }
        TriangleSelector::seed_fill_unselect_all_triangles();
        for (int leaf : selected) m_triangles[leaf].select_by_seed_fill();
        TriangleSelector::seed_fill_apply_on_triangles(EnforcerBlockerType(target));
        return selected.size();
    }
};

struct BrushPageFillFixture {
    TriangleMesh mesh;
    Fixture fixture;
    bool condition_reference_geometry = false;
    GLuint work = 0u, publish = 0u;
    GpuPaintPersistentHierarchyWorkingRuntimeOptions options;
    std::shared_ptr<GpuPaintPagedStoreResidency> source;
    std::shared_ptr<GpuPaintCanonicalStoreOwner> owner;
    SurfacePaintFacetTopology topology;
    GpuPaintPersistentHierarchySegmentGeometry geometry;
    GpuPaintStrokeQueue queue;
    uint64_t next_stroke = 301u;
    const std::vector<ColorRGBA> palette{{0.f,1.f,0.f,1.f}, {0.f,1.f,0.f,1.f},
        {1.f,1.f,0.f,1.f}, {1.f,0.f,0.f,1.f}, {0.f,0.f,1.f,1.f}};

    BrushPageFillFixture(GLuint work_program, GLuint publish_program,
        TriangleMesh source_mesh = connected_fill_mesh(), bool condition_reference = false, bool bootstrap_default_source = true)
        : mesh(std::move(source_mesh)), fixture(uint32_t(mesh.its.indices.size())),
          condition_reference_geometry(condition_reference), work(work_program), publish(publish_program)
    {
        options = gpu_paint_persistent_hierarchy_working_options_for_source(
            uint32_t(mesh.its.indices.size()), true, kGpuPaintMemoryFallbackBudgetBytes, false, true);
        options.frontier_capacity = 8192u;
        options.max_segments_per_continuation_slice = options.max_segments_per_catch_up_slice = 8u;
        options.max_segment_cell_tests = options.continuation_max_segment_cell_tests = 512u;
        if (bootstrap_default_source) {
            source = default_page_source(work, publish, uint32_t(mesh.its.indices.size()), 0u, options);
            owner = source->canonical_store_owner();
        }
        PaintTopologyBuildReport report;
        GpuPaintPersistentHierarchySegmentBuildReport prepared;
        require(surface_paint_build_facet_topology(mesh.its, topology, report) == PaintTopologyBuildResult::Success &&
            gpu_paint_prepare_persistent_hierarchy_segment_geometry(mesh, topology,
                make_surface_paint_transform_metric(Transform3d::Identity()), geometry, prepared) ==
                GpuPaintPersistentHierarchySegmentBuildStatus::Success,
            "connected fill real source geometry");
    }

    static GpuPaintStrokeBrushSample seed(bool island, uint32_t target)
    {
        GpuPaintStrokeBrushSample sample;
        sample.mode = GpuPaintStrokeBrushMode::Sphere;
        sample.cursor_type = TriangleSelector::SPHERE; sample.radius = .45f; sample.state_value = target;
        sample.p0 = sample.p1 = island ? Vec3f(5.6f,.6f,0.f) : Vec3f(.9f,.9f,0.f);
        sample.dir = Vec3f(0.f,0.f,-1.f); sample.facet_hint = sample.seed_cell_id = island ? 2 : 0;
        return sample;
    }

    void sample(FillMetrics& metrics, const char* phase, const ConnectedFillProbe* selector = nullptr)
    {
        metrics.sample(phase, queue.bytes(), queue.pending.size());
        metrics.checkpoints.back().paint_host_accounted_bytes = surface_paint_host_memory().stats().used_bytes;
        std::cout << "BrushPageFillMemory phase=" << phase << " runtime_requested_gpu_bytes="
            << gpu_paint_persistent_hierarchy_working_owned_resident_bytes(fixture.runtime)
            << " selector_hover_requested_gpu_bytes=" << (selector ? selector->hover_gpu_requested_bytes() : 0u)
            << " selector_hover_host_bytes=" << (selector ? selector->hover_host_bytes() : 0u)
            << " queue_accounted_bytes=" << queue.bytes() << '\n';
    }

    void commit_wire(const GpuPaintPersistentHierarchyWorkingWire& wire,
        GpuPaintCanonicalPageAuthorityOperation operation)
    {
        auto& runtime = fixture.runtime;
        gpu_paint_persistent_hierarchy_working_release(runtime);
        GpuPaintPersistentHierarchyWorkingRuntimeReport report;
        begin_page_runtime(runtime, source, next_stroke++, options, work, report);
        const auto started = std::chrono::steady_clock::now();
        const auto deadline = started + std::chrono::seconds(30);
        uint64_t last_completion = 0u, gpu_batches = 0u, visited = 0u, cell_tests = 0u;
        for (;;) {
            require(std::chrono::steady_clock::now() < deadline, "Brush-to-fill runtime must finish in finite time");
            const uint64_t completion = runtime.candidate.dispatch_pending ? runtime.candidate.completion_receipt_serial : 0u;
            const auto status = gpu_paint_persistent_hierarchy_working_poll(runtime, report);
            check_status(status, "Brush-to-fill poll");
            if (completion && completion != last_completion && !runtime.candidate.dispatch_pending &&
                (status == GpuPaintPersistentHierarchyWorkingRuntimeStatus::Success ||
                 status == GpuPaintPersistentHierarchyWorkingRuntimeStatus::Paused)) {
                last_completion = completion; ++gpu_batches;
                visited += report.visited_cell_count; cell_tests += report.segment_cell_test_count;
            }
            if (runtime.ready.publication_verified && !runtime.ready.continuation_pending &&
                runtime.ready.applied_segment_count == wire.segments.size() &&
                runtime.ready.update_serial == 1u && !runtime.candidate.dispatch_pending) break;
            check_status(gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire, work, 1u, options, report),
                "Brush-to-fill dispatch");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        std::cout << "BrushPageFillWork operation=" << uint32_t(operation)
            << " descriptors=" << wire.segments.size() << " logical_roots=" << wire.roots.size()
            << " gpu_batches=" << gpu_batches << " visited=" << visited << " cell_tests=" << cell_tests
            << " work_elapsed_ms=" << std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - started).count() << '\n';
        const auto receipt = seal_page_result(runtime, wire, work, options, owner, operation);
        publish_page_result(owner, receipt);
        source = stage_current_page(owner, work, publish, options);
        require(source->canonical_store_owner() == owner && owner->current_page_baseline().receipt == receipt,
            "Brush-to-fill publication must retain one canonical Page/history owner");
    }

    void brush(bool island)
    {
        auto sample = seed(island, 2u);
        require(gpu_paint_compute_facet_barycentric(mesh, uint32_t(sample.facet_hint), sample.p0,
            sample.hit_barycentric), "Brush-to-fill seed barycentric");
        GpuPaintPersistentHierarchyWorkingSegment segment;
        GpuPaintPersistentHierarchySegmentBuildReport report;
        require(gpu_paint_build_persistent_hierarchy_working_segment(mesh, topology, geometry, sample,
            surface_paint_default_precision_contract(), segment, report) ==
                GpuPaintPersistentHierarchySegmentBuildStatus::Success,
            "Brush-to-fill production Brush segment");
        GpuPaintPersistentHierarchyWorkingWire wire;
        GpuPaintPersistentHierarchyWorkingWireAppendState append;
        GpuPaintPersistentHierarchyWorkingReport wire_report;
        require(gpu_paint_append_persistent_hierarchy_working_wire(segment, 2u, 3u, wire, append, wire_report) ==
            GpuPaintPersistentHierarchyWorkingStatus::Success, "Brush-to-fill Brush wire");
        commit_wire(wire, GpuPaintCanonicalPageAuthorityOperation::Brush);
    }

    void drag(const std::vector<GpuPaintStrokeBrushSample>& samples, FillMetrics& metrics)
    {
        require(samples.size() >= 2u && queue.pending.empty() && !queue.failed, "cone drag starts idle");
        GpuPaintQueuedStroke input;
        input.object_id = 19u; input.volume_id = 99u; input.mesh_idx = 0; input.mesh_revision = 1u;
        input.operation = GpuPaintOperationKind::Brush; input.cursor = TriangleSelector::SPHERE;
        input.target = samples.front().state_value; input.radius = samples.front().radius;
        input.precision = surface_paint_default_precision_contract();
        input.precision.max_lod = 9u; input.precision.epsilon_abs = .75f;
        double longest_source_edge = 0.;
        for (const auto& face : mesh.its.indices)
            for (int edge = 0; edge < 3; ++edge)
                longest_source_edge = std::max(longest_source_edge,
                    (mesh.its.vertices[face[edge]].cast<double>() -
                        mesh.its.vertices[face[(edge + 1) % 3]].cast<double>()).norm());
        const double finest_source_edge = std::ldexp(longest_source_edge, -int(input.precision.max_lod));
        const double target_cell_size = surface_paint_target_cell_size(input.radius, input.precision);
        require(target_cell_size > 0. && finest_source_edge <= target_cell_size,
            "bounded cone Brush fixture must allow its original source edges to reach the requested precision");
        std::cout << "ConeBrushPrecision source_longest_edge=" << longest_source_edge
            << " max_lod=" << input.precision.max_lod << " finest_source_edge=" << finest_source_edge
            << " target_cell_size=" << target_cell_size << " source_precision_reachable=1\n";
        require(queue.begin(std::move(input), samples.front()), "cone Brush queue first sample");
        for (size_t i = 1u; i < samples.size(); ++i) require(queue.append(samples[i]), "cone Brush queue drag sample");
        queue.seal(); const auto queued = queue.pending.front();
        require(queued->sealed && queued->samples.size() == samples.size(), "cone sealed Brush samples");
        sample(metrics, "cone_sealed_brush_before_real_gpu_submission");
        GpuPaintPersistentHierarchyWorkingWire wire;
        GpuPaintPersistentHierarchyWorkingWireAppendState append;
        GpuPaintPersistentHierarchyWorkingReport wire_report;
        GpuPaintPersistentHierarchySegmentBuildReport report;
        PaintFacetReachabilityScratch reachability;
        for (const auto& point : queued->samples) {
            GpuPaintPersistentHierarchyWorkingSegment segment;
            require(gpu_paint_build_persistent_hierarchy_working_segment(mesh, topology, geometry, point,
                queued->precision, segment, report, &reachability) == GpuPaintPersistentHierarchySegmentBuildStatus::Success,
                "cone real Capsule drag production segment");
            require(gpu_paint_append_persistent_hierarchy_working_wire(segment, queued->target,
                uint32_t(mesh.its.indices.size()), wire, append, wire_report) == GpuPaintPersistentHierarchyWorkingStatus::Success,
                "cone real Capsule drag wire");
        }
        const auto cursor = owner->history_cursor();
        queue.executing = queued->id;
        commit_wire(wire, GpuPaintCanonicalPageAuthorityOperation::Brush);
        require(owner->history_cursor() == cursor + 1u && queue.mark_authority_committed(queued->id) &&
            queue.complete(queued->id) && queue.pending.empty() && !queue.failed,
            "cone real drag must publish exactly one Page/history transaction and complete its sealed queue");
        sample(metrics, "cone_real_capsule_drag_page_published");
    }

    SurfacePaintHierarchySnapshot snapshot() const
    { return page_snapshot(owner->current_page_baseline().receipt); }

    TriangleSelector::TriangleSplittingData exact_selector_data()
    {
        const auto before = owner->current_page_baseline();
        const auto cursor = owner->history_cursor();
        GpuPaintCanonicalStoreShadowReport projection_report;
        require(owner->require_cpu_store_projection(30000u, projection_report) != nullptr,
            "Brush Page must provide an exact derived Store for read-only region selection");
        std::unique_ptr<SurfacePaintCompatibilityEncodedReceipt> encoded;
        SurfacePaintSparseStructuralIdentity identity;
        GpuPaintPageCompatibilityArtifactReport report;
        require(before.receipt->materialize_compatibility_data(SurfacePaintCompatibilityBudget::unlimited(),
            encoded, identity, report) && encoded && encoded->valid() &&
            owner->current_page_baseline().receipt == before.receipt &&
            owner->current_page_baseline().semantic_identity == before.semantic_identity &&
            owner->history_cursor() == cursor,
            "read-only selection projection must not advance Page/history");
        return encoded->data();
    }

    SurfacePaintHierarchySnapshot cpu_reference(const TriangleSelector::TriangleSplittingData& data,
        const std::vector<GpuPaintStrokeBrushSample>& seeds, uint32_t target, size_t& selected)
    {
        TriangleMesh reference_mesh(mesh);
        std::vector<GpuPaintStrokeBrushSample> reference_seeds = seeds;
        if (condition_reference_geometry) {
            // angle=-1 connectivity depends on topology and paint, so this
            // invertible affine change cannot alter the bucket's component.
            // It only prevents the legacy float world-Gram seed test from
            // reproducing the candidate's conditioning bug inside our oracle.
            const Vec3f translation = mesh.bounding_box().center().cast<float>();
            for (auto& vertex : reference_mesh.its.vertices) {
                vertex -= translation; vertex.x() *= 128.f; vertex.y() *= 128.f;
            }
            for (auto& sample : reference_seeds) {
                const Vec3d bary = fill_reference_source_barycentric(mesh, sample);
                const auto& face = reference_mesh.its.indices[size_t(sample.facet_hint)];
                Vec3d point = Vec3d::Zero();
                for (int axis = 0; axis < 3; ++axis)
                    point += bary[axis] * reference_mesh.its.vertices[face[axis]].cast<double>();
                sample.p0 = sample.p1 = point.cast<float>();
                require((fill_reference_source_barycentric(reference_mesh, sample) - bary).cwiseAbs().maxCoeff() < 2.e-6,
                    "affine-conditioned CPU oracle must retain the original source barycentric coordinate");
            }
        }
        ConnectedFillProbe oracle(reference_mesh, palette);
        oracle.deserialize(data, true);
        selected = oracle.cpu_reference_fill(reference_seeds, target);
        GpuPaintAuthorityReloadImportRequest request;
        request.volume_id = 99u; request.facet_count = uint32_t(mesh.its.indices.size()); request.new_epoch_revision = {1u,1u,1u,0u};
        request.structural_node_budget = 1000000u; request.allow_empty_value = true;
        GpuPaintSparseHierarchyStoreOwner store;
        GpuPaintAuthorityReloadImportReport report;
        require(gpu_paint_import_authority_store_from_annotation(oracle.serialize(), request, store, report) ==
            GpuPaintAuthorityReloadImportStatus::Imported, "original CPU bucket fill exact canonical reference");
        return store.store.snapshot_receipt().snapshot();
    }

    bool fill(const std::vector<GpuPaintStrokeBrushSample>& seeds, uint32_t target, FillMetrics& metrics)
    {
        require(!seeds.empty() && queue.pending.empty() && !queue.failed, "fill starts with an idle real input queue");
        GpuPaintQueuedStroke input;
        input.object_id = 19u; input.volume_id = 99u; input.mesh_idx = 0;
        input.mesh_revision = 1u; input.cursor = TriangleSelector::SPHERE;
        input.target = target; input.radius = seeds.front().radius; input.operation = GpuPaintOperationKind::Fill; input.fill_angle = -1.f;
        require(queue.begin(std::move(input), seeds.front()), "real same-color fill queue admission");
        for (size_t i = 1u; i < seeds.size(); ++i) require(queue.append(seeds[i]), "real multi-seed queue append");
        queue.seal();
        const auto sealed = queue.pending.front();
        require(sealed->sealed && !queue.capturing && sealed->operation == GpuPaintOperationKind::Fill,
            "same-color selection must consume the sealed immutable queued click");
        const auto& frozen_samples = sealed->samples;
        const auto id = sealed->id;
        const auto before = owner->current_page_baseline();
        const auto cursor = owner->history_cursor(), depth = owner->history_size();
        sample(metrics, "accepted_fill_before_exact_projection");
        const auto data = exact_selector_data();
        ConnectedFillProbe selector(mesh, palette);
        selector.deserialize(data, true);
        selector.simulate_failed_hover_attempt();
        const auto selector_before = selector.serialize();
        const auto content_revision = selector.fill_region_revision();
        const auto topology_revision = selector.fill_region_topology_revision();
        size_t selected = 0u;
        const auto reference = cpu_reference(data, frozen_samples, target, selected);
        sample(metrics, "exact_page_selector_and_cpu_bucket_reference", &selector);
        GpuPaintRegionEdit edit;
        require(selector.build_gpu_region_edit(GpuPaintOperationKind::Fill, frozen_samples.front().p0,
            frozen_samples.front().facet_hint, target, -1.f, 0.f, edit, &frozen_samples),
            "FAILED_HOVER_CACHE_RED: exact same-color Fill must resolve after this revision's hover graph failure");
        require(selector.serialize() == selector_before && selector.fill_region_revision() == content_revision &&
            selector.fill_region_topology_revision() == topology_revision && selector.has_no_hover_csr() &&
            owner->current_page_baseline().receipt == before.receipt && owner->history_cursor() == cursor &&
            queue.pending.front()->id == id && !queue.failed,
            "read-only connected Fill must preserve selector/Page/history/input and avoid full-leaf hover CSR");
        sample(metrics, "readonly_connected_region_resolved_without_hover_csr", &selector);
        std::cout << "BrushPageFillSelection target=" << target << " seeds=" << frozen_samples.size()
            << " consumed_sealed_queue_samples=1 source_facet=" << frozen_samples.front().facet_hint
            << " seed_cell_id=" << frozen_samples.front().seed_cell_id
            << " legacy_world_leaf=" << selector.legacy_leaf(frozen_samples.front())
            << " original_cpu_selected_leaves=" << selected << " logical_region_cells=" << edit.cells.size() << '\n';
        queue.executing = id;
        if (edit.cells.empty()) {
            require(reference == snapshot() && owner->history_size() == depth &&
                owner->current_page_baseline().receipt == before.receipt && queue.complete(id),
                "repeated same-color Fill must complete without a Page revision or history entry");
            sample(metrics, "noop_fill_completed_without_history");
            return false;
        }
        require(edit.cells.size() <= selected, "region compression must not produce more cells than selected leaves");
        edit.base_revision = before.revision;
        std::vector<GpuPaintPersistentHierarchyWorkingSegment> segments;
        require(gpu_paint_build_region_segments(edit, uint32_t(mesh.its.indices.size()), segments, 1u), "resolved Fill RegionCells batches");
        // Hard work gate: count exact selected cells per source facet. A
        // command per cell would pass the color oracle but regress pen-up cost.
        std::vector<size_t> facet_cells(mesh.its.indices.size(), 0u);
        for (const auto& cell : edit.cells) {
            require(cell.key.facet_id < facet_cells.size(), "Fill regression source facet range");
            ++facet_cells[cell.key.facet_id];
        }
        size_t descriptor_bound = 0u;
        for (size_t count : facet_cells) descriptor_bound += (count + 4095u) / 4096u;
        require(segments.size() <= descriptor_bound,
            "Brush-to-fill must pack connected cells into bounded facet spans");
        GpuPaintPersistentHierarchyWorkingWire wire;
        GpuPaintPersistentHierarchyWorkingWireAppendState append;
        GpuPaintPersistentHierarchyWorkingReport report;
        for (const auto& segment : segments)
            require(gpu_paint_append_persistent_hierarchy_working_wire(segment, target, uint32_t(mesh.its.indices.size()), wire, append, report) ==
                GpuPaintPersistentHierarchyWorkingStatus::Success, "resolved Fill GPU wire");
        commit_wire(wire, GpuPaintCanonicalPageAuthorityOperation::RegionCells);
        require(snapshot() == reference && owner->history_cursor() == cursor + 1u &&
            owner->history_size() == cursor + 1u && queue.mark_authority_committed(id) && queue.complete(id) &&
            queue.pending.empty() && !queue.failed && queue.bytes() == 0u,
            "GPU same-color Fill must exactly match original CPU connectivity and publish one Page transaction");
        sample(metrics, "regioncells_gpu_page_published_and_queue_released", &selector);
        return true;
    }

    void navigate(GpuPaintCanonicalStoreHistoryDirection direction,
        const SurfacePaintHierarchySnapshot& expected, FillMetrics& metrics)
    {
        GpuPaintCanonicalStoreHistoryPreflight preflight;
        GpuPaintCanonicalPageBaseline target;
        GpuPaintCanonicalStoreShadowReport report;
        require(owner->prepare_page_history_transition(direction, preflight, target, report) ==
            GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
            owner->commit_history_transition(preflight, report) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched,
            "Brush-to-fill exact Page history transition");
        source = stage_current_page(owner, work, publish, options);
        require(snapshot() == expected && !queue.failed && queue.pending.empty(),
            "Brush-to-fill Undo/Redo changed exact paint or retained a failed queue");
        sample(metrics, direction == GpuPaintCanonicalStoreHistoryDirection::Undo ? "undo_exact_page" : "redo_exact_page");
    }
};

#include "page_hover/HeightThenDrag.hpp"

void brush_page_connected_fill_replay(GLuint work, GLuint publish, FillMetrics& metrics)
{
    BrushPageFillFixture fixture(work, publish);
    fixture.brush(false); fixture.sample(metrics, "first_cross_facet_mixed_brush_page");
    fixture.brush(true); fixture.sample(metrics, "second_disconnected_same_color_brush_page");
    GpuPaintHoverTest::export_fixture(fixture.mesh, fixture.topology, fixture.owner->current_page_baseline().receipt);
    export_hover_height_then_drag(work, publish);
    const auto brush = fixture.snapshot();
    require(fixture.owner->history_size() == 2u && fixture.owner->current_page_baseline().page_authority,
        "Fill predecessor must be two real GPU Brush Page transactions");
    {
        ConnectedFillProbe painted(fixture.mesh, fixture.palette);
        painted.deserialize(fixture.exact_selector_data(), true);
        painted.export_hierarchy_selector_oracle();
        require(painted.source_is_mixed(0) && painted.source_is_mixed(1) && painted.source_is_mixed(2) &&
            painted.state_at(BrushPageFillFixture::seed(false, 2u)) == 2u &&
            painted.state_at(BrushPageFillFixture::seed(true, 2u)) == 2u,
            "real Brush predecessor must cross a source edge and contain a disconnected same-color Mixed island");
    }
    const auto first = BrushPageFillFixture::seed(false, 3u);
    require(fixture.fill({first}, 3u, metrics), "first same-color fill must change paint");
    const auto filled = fixture.snapshot();
    require(filled != brush, "same-color Fill must change only the chosen connected component");
    {
        ConnectedFillProbe painted(fixture.mesh, fixture.palette);
        painted.deserialize(fixture.exact_selector_data(), true);
        auto background = BrushPageFillFixture::seed(false, 0u);
        background.p0 = background.p1 = Vec3f(1.8f, 1.8f, 0.f); background.facet_hint = 1;
        require(painted.state_at(first) == 3u && painted.state_at(BrushPageFillFixture::seed(true, 2u)) == 2u &&
            painted.state_at(background) == 0u,
            "same-color Fill must retain disconnected color-2 island and unpainted background");
    }
    require(!fixture.fill({first}, 3u, metrics), "repeated same-color Fill must be a no-op");
    fixture.navigate(GpuPaintCanonicalStoreHistoryDirection::Undo, brush, metrics);
    fixture.navigate(GpuPaintCanonicalStoreHistoryDirection::Redo, filled, metrics);
    fixture.navigate(GpuPaintCanonicalStoreHistoryDirection::Undo, brush, metrics);
    auto left_erase = BrushPageFillFixture::seed(false, 0u);
    auto island_erase = BrushPageFillFixture::seed(true, 0u);
    require(fixture.fill({left_erase, left_erase, island_erase}, 0u, metrics),
        "multi-seed erase must deduplicate and fill both disconnected original-color components");
    const auto erased = fixture.snapshot();
    require(erased.nodes.empty() && erased.default_state == SurfacePaintState::Unpainted,
        "erasing both Brush islands must restore the exact implicit default paint");
    fixture.navigate(GpuPaintCanonicalStoreHistoryDirection::Undo, brush, metrics);
    fixture.navigate(GpuPaintCanonicalStoreHistoryDirection::Redo, erased, metrics);
    GpuPaintCanonicalStoreHistoryPreflight no_redo;
    GpuPaintCanonicalPageBaseline target;
    GpuPaintCanonicalStoreShadowReport report;
    require(fixture.owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Redo,
        no_redo, target, report) == GpuPaintCanonicalStoreShadowStatus::MissingHistory &&
        fixture.owner->history_size() == 3u && fixture.owner->history_cursor() == 3u,
        "Fill after Undo must replace the previous Fill redo branch with exactly one transaction");
    require(glGetError() == GL_NO_ERROR, "Brush-to-connected-Fill GL error");
}

std::vector<GpuPaintStrokeBrushSample> cone_fill_drag_samples(const TriangleMesh& mesh,
    double height, uint32_t target)
{
    AABBMesh raycaster(mesh, true);
    const Vec3d centre = mesh.bounding_box().center();
    const Vec3d direction = Vec3d(.173, 1., 0.).normalized();
    const Vec3d right = Vec3d(1., -.173, 0.).normalized();
    std::vector<GpuPaintStrokeBrushSample> samples;
    for (unsigned i = 0u; i < 3u; ++i) {
        const double offset = -2. + 2. * double(i);
        const Vec3d origin = Vec3d(centre.x(), centre.y(), mesh.bounding_box().min.z() + height) -
            200. * direction + offset * right;
        const auto hit = raycaster.query_ray_hit(origin, direction);
        require(hit.is_hit(), "bounded cone synthetic drag must use a real original-mesh AABB source ray hit");
        GpuPaintStrokeBrushSample sample;
        sample.mode = i ? GpuPaintStrokeBrushMode::Capsule : GpuPaintStrokeBrushMode::Sphere;
        sample.cursor_type = TriangleSelector::SPHERE; sample.radius = 4.66f; sample.state_value = target;
        sample.p0 = hit.position().cast<float>(); sample.p1 = i ? samples.back().p0 : sample.p0;
        sample.dir = direction.cast<float>(); sample.facet_hint = sample.seed_cell_id = hit.face();
        require(gpu_paint_compute_facet_barycentric(mesh, uint32_t(sample.facet_hint), sample.p0,
            sample.hit_barycentric), "bounded cone source ray barycentric");
        fill_reference_source_barycentric(mesh, sample);
        samples.push_back(sample);
    }
    return samples;
}

void cone_three_drag_sealed_source_click_replay(GLuint work, GLuint publish, FillMetrics& metrics)
{
    BrushPageFillFixture fixture(work, publish, gpu_paint_test_cone_single_color_mesh(), true);
    require(fixture.mesh.its.indices.size() == 720u && fixture.mesh.its.vertices.size() == 362u,
        "cone source-click replay must use the unchanged compiled 720-face STL geometry");
    const auto first_drag = cone_fill_drag_samples(fixture.mesh, 30., 2u);
    const auto second_drag = cone_fill_drag_samples(fixture.mesh, 75., 2u);
    const auto far_drag = cone_fill_drag_samples(fixture.mesh, 130., 4u);
    fixture.drag(first_drag, metrics); fixture.drag(second_drag, metrics); fixture.drag(far_drag, metrics);
    const auto brushes = fixture.snapshot();
    require(fixture.owner->history_size() == 3u && fixture.owner->history_cursor() == 3u,
        "cone same-color Fill predecessor must be three genuinely GPU-produced queued drag Page receipts");
    auto click = first_drag[1]; click.state_value = 3u; click.p1 = click.p0;
    require(click.seed_cell_id == click.facet_hint,
        "single click must retain the source facet ID, never a pre-resolved selector leaf index");
    {
        ConnectedFillProbe painted(fixture.mesh, fixture.palette);
        painted.deserialize(fixture.exact_selector_data(), true);
        require(painted.source_is_mixed(click.facet_hint) && painted.state_at_source_hit(fixture.mesh, click) == 2u &&
            painted.state_at_source_hit(fixture.mesh, second_drag[1]) == 2u &&
            painted.state_at_source_hit(fixture.mesh, far_drag[1]) == 4u,
            "three cone drags must create a selected yellow component, a disconnected yellow island and far blue paint");
        std::cout << "ConeQueuedSourceClick geometry=original_720_facet_stl trajectory=synthetic_three_capsule_drags"
            << " precision_max_lod=9 source_facet=" << click.facet_hint << " source_seed_cell_id=" << click.seed_cell_id
            << " legacy_world_leaf=" << painted.legacy_leaf(click)
            << " source_barycentric=" << fill_reference_source_barycentric(fixture.mesh, click).transpose()
            << " predecessor_gpu_brush_history=3 original_user_trajectory_available=0\n";
    }
    require(fixture.fill({click}, 3u, metrics),
        "queued cone source-facet click must resolve same-color Fill after three GPU drags without a paused queue");
    const auto filled = fixture.snapshot();
    require(filled != brushes, "cone connected Fill must change its selected yellow component");
    {
        ConnectedFillProbe painted(fixture.mesh, fixture.palette);
        painted.deserialize(fixture.exact_selector_data(), true);
        require(painted.state_at_source_hit(fixture.mesh, click) == 3u &&
            painted.state_at_source_hit(fixture.mesh, second_drag[1]) == 2u &&
            painted.state_at_source_hit(fixture.mesh, far_drag[1]) == 4u,
            "cone Fill must protect the disconnected same-color island and distant differently colored stroke");
    }
    require(!fixture.fill({click}, 3u, metrics), "cone repeated source click must finish as a history-free no-op");
    fixture.navigate(GpuPaintCanonicalStoreHistoryDirection::Undo, brushes, metrics);
    fixture.navigate(GpuPaintCanonicalStoreHistoryDirection::Redo, filled, metrics);

    // A finite but out-of-source immutable click must reject before any Page,
    // history, selector or queued-input mutation. Cancel only this test input
    // after checking the failed resolver's atomic contract.
    auto outside = click; outside.p0 = outside.p1 = Vec3f::Constant(1000000.f);
    GpuPaintQueuedStroke input;
    input.object_id = 19u; input.volume_id = 99u; input.mesh_idx = 0; input.mesh_revision = 1u;
    input.operation = GpuPaintOperationKind::Fill; input.cursor = TriangleSelector::SPHERE;
    input.target = 3u; input.radius = outside.radius; input.fill_angle = -1.f;
    require(fixture.queue.begin(std::move(input), outside), "finite invalid cone source click queue admission");
    fixture.queue.seal(); const auto queued = fixture.queue.pending.front();
    const auto before = fixture.owner->current_page_baseline(); const auto cursor = fixture.owner->history_cursor();
    ConnectedFillProbe selector(fixture.mesh, fixture.palette);
    selector.deserialize(fixture.exact_selector_data(), true); selector.simulate_failed_hover_attempt();
    const auto selector_before = selector.serialize(); const auto revision = selector.fill_region_revision();
    GpuPaintRegionEdit rejected;
    require(!selector.build_gpu_region_edit(GpuPaintOperationKind::Fill, queued->samples.front().p0,
        queued->samples.front().facet_hint, 3u, -1.f, 0.f, rejected, &queued->samples) && rejected.cells.empty() &&
        selector.serialize() == selector_before && selector.fill_region_revision() == revision &&
        selector.has_no_hover_csr() && fixture.owner->current_page_baseline().receipt == before.receipt &&
        fixture.owner->history_cursor() == cursor && fixture.queue.pending.front() == queued &&
        queued->sealed && queued->next_sample == 0u && !queued->authority_committed && !fixture.queue.failed,
        "invalid source click must reject atomically without mutating its sealed queue or prior GPU Page/history");
    fixture.sample(metrics, "cone_invalid_source_click_rejected_atomically", &selector);
    fixture.queue.executing = queued->id;
    require(fixture.queue.complete(queued->id), "cancel only the rejected cone source test input");

    fixture.navigate(GpuPaintCanonicalStoreHistoryDirection::Undo, brushes, metrics);
    click.state_value = 0u;
    require(fixture.fill({click}, 0u, metrics), "cone source-click erase after Undo must commit its own branch");
    const auto erased = fixture.snapshot();
    {
        ConnectedFillProbe painted(fixture.mesh, fixture.palette);
        painted.deserialize(fixture.exact_selector_data(), true);
        require(painted.state_at_source_hit(fixture.mesh, click) == 0u &&
            painted.state_at_source_hit(fixture.mesh, second_drag[1]) == 2u &&
            painted.state_at_source_hit(fixture.mesh, far_drag[1]) == 4u,
            "cone connected erase must leave distant and disconnected paint intact");
    }
    fixture.navigate(GpuPaintCanonicalStoreHistoryDirection::Undo, brushes, metrics);
    fixture.navigate(GpuPaintCanonicalStoreHistoryDirection::Redo, erased, metrics);
    GpuPaintCanonicalStoreHistoryPreflight no_redo; GpuPaintCanonicalPageBaseline target;
    GpuPaintCanonicalStoreShadowReport report;
    require(fixture.owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Redo,
        no_redo, target, report) == GpuPaintCanonicalStoreShadowStatus::MissingHistory &&
        fixture.owner->history_size() == 4u && fixture.owner->history_cursor() == 4u &&
        fixture.queue.pending.empty() && fixture.queue.bytes() == 0u && !fixture.queue.failed,
        "cone erase must replace the prior Fill redo branch with exactly one transaction and release all input");
    require(glGetError() == GL_NO_ERROR, "cone three-drag source-click Fill GL error");
    std::cout << "ConeQueuedSourceClickResult sealed_samples_consumed=1 exact_bucket_reference_equal=1"
        << " disconnected_same_color_preserved=1 far_color_preserved=1 invalid_source_atomic=1"
        << " noop_history_preserved=1 undo_redo_branch_verified=1 queue_paused=0\n";
}
} // namespace

void test_brush_page_fill_runtime(GLuint work, GLuint publish, const char* output)
{
    GpuPaintTest::RegressionMetrics metrics("gpu_paint_brush_page_connected_fill_gl",
        "Hidden OpenGL production Brush SegmentBuilder/work shader, native Page receipts, exact selector sync, "
        "same-color Fill resolve, RegionCells GPU commit and Page history; original CPU bucket-fill is the exact oracle. "
        "A failed same-revision hover cache is injected as the reported precondition. No wx painter event loop, "
        "actual 3MF import, large-model latency or physical VRAM measurement; GPU byte counters are requested allocations. "
        "The original 720-face cone uses three real queued GPU Capsule drags with bounded max_lod=9, then sealed source-ray clicks; "
        "this is a synthetic path, not the unavailable 13.8M-node user trajectory. Its angle=-1 CPU bucket oracle uses affine-conditioned "
        "geometry and independently mapped source barycentrics while topology and paint remain unchanged.");
    metrics.run("brush_page_failed_hover_connected_fill_multiseed_erase_and_history", [&](auto& sample) {
        brush_page_connected_fill_replay(work, publish, sample);
    });
    metrics.run("cone_three_gpu_drags_sealed_source_click_fill_and_history", [&](auto& sample) {
        cone_three_drag_sealed_source_click_replay(work, publish, sample);
    });
    metrics.write(output ? output : "gpu_paint_brush_page_connected_fill_gl_metrics.json");
    require(metrics.passed(), "Brush Page connected Fill regression failed; see per-case metrics");
}
#endif
