// Included after the common production-runtime fixture helpers in
// test_working_archive_runtime_gl.cpp. This is a hidden-context replay, not UI automation.
#ifndef GPU_PAINT_TEST_CONE_PENUP_MESH_REPLAY_HPP
#define GPU_PAINT_TEST_CONE_PENUP_MESH_REPLAY_HPP
#include "RegressionMetrics.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Policy/MemoryBudget.hpp"
#include "fixtures/cone_single_color.hpp"
#include "libslic3r/AABBMesh.hpp"
#include <cstdlib>
#include <optional>

namespace {
void require_exact_cone_snapshot(const SurfacePaintHierarchySnapshot& actual,
    const SurfacePaintHierarchySnapshot& reference, const char* direction)
{
    if (actual == reference) return;
    // These snapshots were already validated by materialize_store. Compact
    // adoption shares immutable node blocks; query never builds a map or
    // copies the millions of nodes merely to diagnose a small difference.
    SurfacePaintSparseHierarchy actual_tree(actual.default_state), reference_tree(reference.default_state);
    require(surface_paint_hierarchy_from_canonical_snapshot(actual, actual_tree) &&
        surface_paint_hierarchy_from_canonical_snapshot(reference, reference_tree), "cone compact diff lookup");
    size_t ai = 0u, ri = 0u, differences = 0u;
    std::vector<uint32_t> facets;
    bool witness_found = false;
    const auto describe = [](const SurfacePaintHierarchyNodeSnapshot* node) {
        if (!node) { std::cout << "absent"; return; }
        std::cout << "kind:" << unsigned(node->kind) << ",state:" << unsigned(node->state);
    };
    while (ai < actual.nodes.size() || ri < reference.nodes.size()) {
        const auto* a = ai < actual.nodes.size() ? &actual.nodes[ai] : nullptr;
        const auto* r = ri < reference.nodes.size() ? &reference.nodes[ri] : nullptr;
        if (a && r && *a == *r) { ++ai; ++ri; continue; }
        if (a && r && a->key != r->key) {
            if (a->key < r->key) r = nullptr; else a = nullptr;
        }
        const auto& key = a ? a->key : r->key;
        if (facets.empty() || facets.back() != key.facet_id) facets.push_back(key.facet_id);
        if (differences++ < 32u) {
            std::cout << "ConeNodeDiff direction=" << direction << " facet=" << key.facet_id
                << " level=" << key.level << " path=" << key.child_path << " reference=";
            describe(r); std::cout << " actual="; describe(a); std::cout << '\n';
        }
        if (!witness_found && ((a && a->kind == SurfacePaintHierarchyNodeKind::Uniform) ||
                (r && r->kind == SurfacePaintHierarchyNodeKind::Uniform))) {
            SurfacePaintDyadicTriangle triangle;
            require(surface_paint_cell_dyadic_triangle(key, triangle), "cone diff dyadic cell geometry");
            SurfacePaintRationalBarycentric centroid;
            centroid.denominator = uint64_t(3u) << triangle.level;
            for (const auto& vertex : triangle.vertices)
                for (size_t coordinate = 0u; coordinate < 3u; ++coordinate)
                    centroid.numerator[coordinate] += vertex.numerator[coordinate];
            SurfacePaintCellKey actual_key, reference_key;
            SurfacePaintState actual_state, reference_state;
            require(actual_tree.query(key.facet_id, centroid, actual_key, actual_state) &&
                reference_tree.query(key.facet_id, centroid, reference_key, reference_state),
                "cone exact rational diff queries");
            if (actual_state != reference_state) {
                witness_found = true;
                std::cout << "ConeColourWitness direction=" << direction << " facet=" << key.facet_id
                    << " barycentric_numerators=" << centroid.numerator[0] << ',' << centroid.numerator[1]
                    << ',' << centroid.numerator[2] << " denominator=" << centroid.denominator
                    << " reference_state=" << unsigned(reference_state) << " actual_state=" << unsigned(actual_state)
                    << " reference_leaf_level=" << reference_key.level << " reference_leaf_path=" << reference_key.child_path
                    << " actual_leaf_level=" << actual_key.level << " actual_leaf_path=" << actual_key.child_path << '\n';
            }
        }
        if (a) ++ai;
        if (r) ++ri;
    }
    std::cout << "ConeExactDiff direction=" << direction << " differing_node_records=" << differences
        << " reference_nodes=" << reference.nodes.size() << " actual_nodes=" << actual.nodes.size()
        << " reference_default=" << unsigned(reference.default_state) << " actual_default=" << unsigned(actual.default_state)
        << " colour_witness_found=" << witness_found << " changed_facets=";
    for (const auto facet : facets) std::cout << facet << ',';
    std::cout << '\n';
    require(actual == reference, "cone scratch recovery changed exact Page colour or structure");
}

SurfacePaintHierarchySnapshot cone_penup_replay(GLuint program, GLuint publish_program,
    bool horizontal, bool reference, GpuPaintTest::CaseMetrics& metrics)
{
    constexpr uint32_t samples = 101u;
    constexpr float radius = 4.66f;
    const auto mesh = gpu_paint_test_cone_single_color_mesh();
    const auto bbox = mesh.bounding_box();
    require(mesh.its.indices.size() == 720u && mesh.its.vertices.size() == 362u &&
        std::abs(bbox.size().z() - 291.5888977) < .001 &&
        std::abs(bbox.size().x() - 41.4343872) < .001,
        "cone replay must use the unchanged reported STL geometry");
    AABBMesh raycaster(mesh, true); // Same ray intersection implementation as MeshRaycaster.
    SurfacePaintFacetTopology topology;
    PaintTopologyBuildReport topology_report;
    require(surface_paint_build_facet_topology(mesh.its, topology, topology_report) ==
        PaintTopologyBuildResult::Success, "cone source topology");
    const auto metric = make_surface_paint_transform_metric(Transform3d::Identity());
    GpuPaintPersistentHierarchySegmentGeometry geometry;
    GpuPaintPersistentHierarchySegmentBuildReport build_report;
    require(gpu_paint_prepare_persistent_hierarchy_segment_geometry(mesh, topology,
        metric, geometry, build_report) == GpuPaintPersistentHierarchySegmentBuildStatus::Success,
        "cone source world geometry");
    PaintFacetReachabilityScratch reachability;
    std::vector<GpuPaintPersistentHierarchyWorkingSegment> segments;
    segments.reserve(samples);
    Vec3f previous = Vec3f::Zero();
    double surface_path_length = 0.;
    const auto centre = bbox.center();
    const Vec3d ray_direction = Vec3d(.173, 1., 0.).normalized();
    const Vec3d screen_right = Vec3d(1., -.173, 0.).normalized();
    // An exactly axis-aligned ray through x=150 coincides with a facet seam
    // and a zero-width AABB slab. Preserve a diagnostic of that initial fixture
    // rather than dropping the missing sample or loosening the all-hit check.
    const Vec3d seam_origin(centre.x(), bbox.min.y() - 100., bbox.min.z() + 30.);
    const auto seam_hit = raycaster.query_ray_hit(seam_origin, Vec3d::UnitY());
    std::cout << "ConeRayFixture axis_seam_control_hit=" << seam_hit.is_hit()
        << " origin=" << seam_origin.transpose() << " bbox_min=" << bbox.min.transpose()
        << " bbox_max=" << bbox.max.transpose() << " replay_direction=" << ray_direction.transpose() << '\n';
    for (uint32_t i = 0u; i < samples; ++i) {
        const double offset = -12. + 24. * double(i) / double(samples - 1u);
        const Vec3d origin = Vec3d(centre.x(), centre.y(), bbox.min.z() + 30.) -
            200. * ray_direction + offset * (horizontal ? screen_right : Vec3d(0., 0., 1.));
        const auto hit = raycaster.query_ray_hit(origin, ray_direction);
        if (!hit.is_hit())
            std::cerr << "ConeRayFixture missing_sample=" << i << " horizontal=" << horizontal
                << " origin=" << origin.transpose() << " direction=" << ray_direction.transpose()
                << " bbox_min=" << bbox.min.transpose() << " bbox_max=" << bbox.max.transpose() << '\n';
        require(hit.is_hit(), "all equal-spacing cone screen rays must hit the original mesh");
        GpuPaintStrokeBrushSample point;
        point.mode = i == 0u ? GpuPaintStrokeBrushMode::Sphere : GpuPaintStrokeBrushMode::Capsule;
        point.cursor_type = TriangleSelector::SPHERE; point.radius = radius; point.state_value = 2u;
        point.p0 = hit.position().cast<float>(); point.p1 = i == 0u ? point.p0 : previous;
        point.dir = ray_direction.cast<float>(); point.facet_hint = point.seed_cell_id = hit.face();
        require(gpu_paint_compute_facet_barycentric(mesh, uint32_t(hit.face()), point.p0,
            point.hit_barycentric), "cone raycast facet barycentric");
        if (i) surface_path_length += (point.p0 - previous).cast<double>().norm();
        previous = point.p0;
        GpuPaintPersistentHierarchyWorkingSegment segment;
        require(gpu_paint_build_persistent_hierarchy_working_segment(mesh, topology,
            geometry, point, surface_paint_default_precision_contract(), segment,
            build_report, &reachability) == GpuPaintPersistentHierarchySegmentBuildStatus::Success &&
            segment.fixed_point.relation_dimensions == 3u,
            "same Sphere radius and precision must build the complete cone path");
        segments.push_back(std::move(segment));
    }
    metrics.sample_host("actual_cone_raycast_and_101_segments_prepared",
        surface_paint_host_memory().stats().used_bytes);
    Fixture fixture(720u);
    auto& runtime = fixture.runtime;
    auto options = gpu_paint_persistent_hierarchy_working_options_for_source(
        720u, false, reference ? 2ull << 30u : kGpuPaintMemoryFallbackBudgetBytes, true, true);
    // Match WorkingBridge's paged Brush descriptor quantum. Its actual input
    // partition below consults the current archive's eight-root/block limits.
    options.max_segments_per_continuation_slice = 512u;
    options.max_segments_per_catch_up_slice = 1024u;
    // Only the reference admits a larger scratch pool. The candidate keeps the
    // application's 256 MiB pool. Both start the pen-up drain from the logged
    // overflow-learned 2,560,000 frontier preference and the same exact archive.
    if (reference) {
        options.scratch_budget_bytes = 1ull << 30u;
        options.max_segments_per_continuation_slice = options.max_segments_per_catch_up_slice = 1u;
        options.max_single_root_segments_per_slice = options.max_single_root_segments_per_catch_up_slice = 1u;
    }
    const auto penup_options = options;
    // Set up the exact same first-sample archive with one descriptor per slice
    // in both budgets. The pending-suffix scheduling difference starts at Up.
    options.max_segments_per_continuation_slice = options.max_segments_per_catch_up_slice = 1u;
    options.max_single_root_segments_per_slice = options.max_single_root_segments_per_catch_up_slice = 1u;
    auto source = default_page_source(program, publish_program, 720u, 0u, options);
    const auto owner = source->canonical_store_owner();
    const auto original = owner->current_page_baseline();
    GpuPaintPersistentHierarchyWorkingRuntimeReport report;
    begin_page_runtime(runtime, source, 31u, options, program, report);
    GpuPaintPersistentHierarchyWorkingWire wire;
    GpuPaintPersistentHierarchyWorkingWireAppendState append;
    GpuPaintPersistentHierarchyWorkingReport wire_report;
    const auto append_segment = [&](const auto& segment) {
        const auto view = gpu_paint_persistent_hierarchy_working_last_ready_view(runtime);
        const auto display_owner = source->page_cache_owner();
        const auto* cache = view.cow_parent_page_cache ? view.cow_parent_page_cache : display_owner.get();
        const auto* archive = cache && cache->archive ? cache->archive.get() : nullptr;
        std::vector<GpuPaintPersistentHierarchyWorkingSegment> partitioned;
        GpuPaintPagedBrushBatchReport batch_report;
        require(gpu_paint_partition_paged_brush_segment(segment, archive, partitioned, &batch_report),
            "cone input must use the production archive-aware paged Brush partition");
        for (const auto& batch : partitioned)
            require(gpu_paint_append_persistent_hierarchy_working_wire(batch, 2u, 720u,
                wire, append, wire_report) == GpuPaintPersistentHierarchyWorkingStatus::Success,
                "cone frozen wire append");
    };
    uint64_t update_serial = 1u;
    append_segment(segments.front());
    const auto first_sample_descriptors = wire.segments.size();
    const auto check_replay_status = [&](Status status, const char* phase) {
        if (status == Status::PublicationRejected) {
            const auto capacity = gpu_paint_classify_persistent_hierarchy_capacity(report, options);
            std::cout << "ConeCapacity phase=" << phase << " issue_flags=" << capacity.issue_flags
                << " retryable_growth=" << capacity.retryable_after_capacity_growth
                << " errors=" << report.error_flags << " overflows=" << report.overflow_flags
                << " root_count=" << report.cow_root_override_count
                << " root_capacity=" << report.cow_root_override_capacity
                << " page_count=" << report.cow_override_page_count
                << " page_capacity=" << report.cow_override_page_capacity
                << " growth_count=" << report.cow_override_capacity_grow_count
                << " next_page_capacity_hint=" << runtime.cow_override_page_capacity_hint << '\n';
            if (capacity.retryable_after_capacity_growth &&
                runtime.cow_override_page_capacity_hint > report.cow_override_page_capacity)
                return; // Identical recovery qualification used by WorkingBridge.
        }
        if (status == Status::InvalidArgument)
            std::cerr << "ConeInvalidRequest phase=" << phase << " update_serial=" << update_serial
                << " latest_serial=" << runtime.latest_requested_update_serial
                << " latest_wire_hash=" << runtime.latest_requested_wire_hash
                << " wire_descriptors=" << wire.segments.size()
                << " initial_frontier=" << wire.initial_frontier_count()
                << " ready_applied=" << runtime.ready.applied_segment_count
                << " ready_serial=" << runtime.ready.update_serial
                << " wire_base=" << runtime.wire_base_segment_count
                << " checkpoint_rebase_required=" << runtime.checkpoint_wire_compaction_required << '\n';
        check_status(status, phase);
    };
    uint64_t resident_valid_sample_max = 0u, resident_unavailable_samples = 0u;
    uint32_t dispatch_count = 0u, repeated_empty_checkpoints = 0u;
    uint64_t actual_gpu_submissions = 0u, segment_cell_tests = 0u, visited_cells = 0u;
    uint32_t maximum_cache_blocks = 0u, cache_growth_publications = 0u;
    bool cache_growth_validation_qualified = false, cache_growth_device_telemetry_valid = false;
    uint32_t cache_growth_eligibility_checkpoints = 0u;
    uint64_t observed_device_budget_bytes = 0u, observed_ssbo_limit_bytes = 0u, observed_tbo_limit_bytes = 0u;
    uint64_t cache_valid_sample_max_bytes = 0u;
    uint64_t checkpoint_prefix = UINT64_MAX, last_archived_prefix = 0u, last_ready_prefix = 0u;
    uint64_t max_published_segment_delta = 0u, multi_descriptor_publications = 0u;
    uint64_t advancing_checkpoint_rearms = 0u, unchanged_checkpoint_preservations = 0u;
    const auto drain = [&](bool materialize, bool penup) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(180);
        const uint64_t transition_limit = std::max<uint64_t>(2048u,
            16u * (runtime.wire_base_segment_count + wire.segments.size()) + 256u);
        if (materialize) {
            runtime.cow_checkpoint_required = true;
            runtime.cow_checkpoint_page_capacity_hint = 0u;
        }
        for (;;) {
            require(std::chrono::steady_clock::now() < deadline, "cone replay bounded drain timeout");
            const auto batch_limit_before_poll = runtime.continuation_segment_batch_limit;
            const auto previous_cache = gpu_paint_persistent_hierarchy_working_last_ready_view(runtime).cow_parent_page_cache;
            const auto previous_cache_buffer = previous_cache ? previous_cache->buffer : 0u;
            const auto previous_cache_blocks = previous_cache ? previous_cache->cached_block_capacity : 0u;
            const auto polled = gpu_paint_persistent_hierarchy_working_poll(runtime, report);
            check_replay_status(polled, "cone replay poll");
            if (polled == Status::Success || polled == Status::Paused) {
                segment_cell_tests += report.segment_cell_test_count;
                visited_cells += report.visited_cell_count;
            }
            if (runtime.ready.publication_verified && !runtime.ready.dispatch_pending) {
                const auto prefix = runtime.ready.wire_base_segment_count + runtime.ready.applied_segment_count;
                require(prefix >= last_ready_prefix, "cone READY publication cannot discard accepted geometry");
                if (prefix > last_ready_prefix) {
                    const auto delta = prefix - last_ready_prefix;
                    if (penup) {
                        max_published_segment_delta = std::max(max_published_segment_delta, delta);
                        if (delta > 1u) ++multi_descriptor_publications;
                    }
                    last_ready_prefix = prefix;
                }
            }
            const auto owned = gpu_paint_persistent_hierarchy_working_owned_resident_bytes(runtime);
            if (owned == UINT64_MAX)
                ++resident_unavailable_samples; // Incomplete ownership transition, not a byte count.
            else
                resident_valid_sample_max = std::max(resident_valid_sample_max, owned);
            const auto current_cache = gpu_paint_persistent_hierarchy_working_last_ready_view(runtime).cow_parent_page_cache;
            if (current_cache) {
                maximum_cache_blocks = std::max(maximum_cache_blocks, current_cache->cached_block_capacity);
                cache_valid_sample_max_bytes = std::max(cache_valid_sample_max_bytes, current_cache->resident_bytes);
            }
            // Views borrow the runtime owner; an unpublished candidate may
            // not destroy it. Verified replacement can retire that old owner.
            if (!report.cow_checkpoint_published)
                require(!previous_cache_buffer || glIsBuffer(previous_cache_buffer),
                    "an unverified checkpoint cannot destroy the previous runtime cache owner");
            if (report.cow_checkpoint_published) {
                require(current_cache && glIsBuffer(current_cache->buffer),
                    "verified checkpoint must retain a live new current cache owner");
                if (current_cache && current_cache->cached_block_capacity > previous_cache_blocks)
                    ++cache_growth_publications;
                if (!reference && penup && current_cache && current_cache->archive &&
                    current_cache->archive->blocks.size() > 192u && runtime.ready.publication_verified &&
                    runtime.ready.continuation_pending && !runtime.candidate.dispatch_pending &&
                    !runtime.candidate.work_continuation_pending && owned != UINT64_MAX) {
                    ++cache_growth_eligibility_checkpoints;
                    const auto device = gpu_paint_query_memory_budget(owned);
                    const auto& telemetry = device.telemetry;
                    const bool coherent = telemetry.source != GpuPaintMemorySource::Unavailable &&
                        telemetry.gpu_available_valid && (telemetry.gpu_total_bytes == 0u ||
                            telemetry.gpu_available_bytes <= telemetry.gpu_total_bytes);
                    GLint64 ssbo = 0;
                    GLint tbo = 0;
                    glGetInteger64v(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &ssbo);
                    glGetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE, &tbo);
                    const uint64_t ssbo_bytes = ssbo > 0 ? uint64_t(ssbo) : 0u;
                    const uint64_t tbo_bytes = tbo > 0 ? uint64_t(tbo) * sizeof(uint32_t) : 0u;
                    cache_growth_device_telemetry_valid = cache_growth_device_telemetry_valid || coherent;
                    observed_device_budget_bytes = std::max(observed_device_budget_bytes, device.budget_bytes);
                    observed_ssbo_limit_bytes = std::max(observed_ssbo_limit_bytes, ssbo_bytes);
                    observed_tbo_limit_bytes = std::max(observed_tbo_limit_bytes, tbo_bytes);
                    // This 720-facet fixture has tiny source metadata: two
                    // <=160 MiB COW images + 256 MiB scratch + 128 MiB cache
                    // leave ample reserve inside its unchanged 1 GiB quota.
                    cache_growth_validation_qualified = cache_growth_validation_qualified ||
                        (coherent && device.selected && device.budget_bytes >= options.total_residency_budget_bytes &&
                            ssbo_bytes >= (128ull << 20u) && tbo_bytes >= (128ull << 20u));
                }
                const auto absolute_prefix = runtime.wire_base_segment_count + runtime.ready.applied_segment_count;
                if (absolute_prefix > last_archived_prefix) {
                    require(runtime.continuation_segment_batch_limit == 0u,
                        "verified advancing Brush checkpoint must rearm its configured batch quantum");
                    ++advancing_checkpoint_rearms;
                } else {
                    require(absolute_prefix == last_archived_prefix &&
                        runtime.continuation_segment_batch_limit == batch_limit_before_poll,
                        "unchanged archived prefix cannot rearm the rejected batch shape");
                    ++unchanged_checkpoint_preservations;
                }
                last_archived_prefix = absolute_prefix;
                if (penup) {
                    repeated_empty_checkpoints = absolute_prefix == checkpoint_prefix ?
                        repeated_empty_checkpoints + 1u : 0u;
                    checkpoint_prefix = absolute_prefix;
                    require(repeated_empty_checkpoints < 3u,
                        "cone pen-up repeated an unchanged empty archive instead of making progress");
                }
                if (gpu_paint_working_history_may_retire(GpuPaintWorkingOperation::Brush) &&
                    gpu_paint_checkpoint_requires_wire_compaction(runtime.ready.applied_segment_count)) {
                    const auto remove = runtime.ready.applied_segment_count -
                        gpu_paint_persistent_hierarchy_checkpoint_retained_segment_count(runtime.ready.applied_segment_count);
                    GpuPaintPersistentHierarchyWorkingWire suffix;
                    GpuPaintPersistentHierarchyWorkingWireAppendState suffix_append;
                    require(gpu_paint_compact_persistent_hierarchy_working_wire_prefix(wire, append,
                        remove, 720u, suffix, suffix_append, wire_report) ==
                        GpuPaintPersistentHierarchyWorkingStatus::Success,
                        "cone pressure checkpoint wire compaction");
                    const auto removed_roots = wire.segments[remove].root_offset;
                    require(gpu_paint_persistent_hierarchy_working_rebase_compacted_wire(runtime,
                        wire, suffix, remove, removed_roots, update_serial, report) == Status::Success,
                        "cone pressure checkpoint exact wire rebase");
                    wire = std::move(suffix); append = std::move(suffix_append);
                }
            }
            const auto view = gpu_paint_persistent_hierarchy_working_last_ready_view(runtime);
            const bool complete = runtime.ready.publication_verified && !runtime.ready.continuation_pending &&
                !runtime.candidate.dispatch_pending && runtime.ready.applied_segment_count == wire.segments.size();
            if (complete && (!materialize || (!runtime.cow_checkpoint_required &&
                    view.cow_parent_page_cache && view.cow_root_override_count == 0u && view.cow_override_page_count == 0u)))
                break;
            if (!runtime.candidate.dispatch_pending) {
                const auto status = gpu_paint_persistent_hierarchy_working_dispatch(runtime, wire,
                    program, update_serial, options, report);
                check_replay_status(status, "cone replay dispatch");
                if (runtime.candidate.dispatch_pending) ++actual_gpu_submissions;
                // Pending/Busy archive preparation without a new GPU batch is
                // a poll, not a work quantum. Its deadline remains binding.
                if (runtime.candidate.dispatch_pending || status == Status::Paused)
                    require(++dispatch_count <= transition_limit,
                        "cone replay submitted batches and policy transitions must remain bounded");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };
    // A completed first sample and its exact archive reproduce the retained
    // prefix condition in the log. This explicit archive/learned-capacity setup
    // is injected; the original GUI mouse trace was not present in the log.
    drain(false, false);
    drain(true, false);
    require(runtime.ready.applied_segment_count == first_sample_descriptors &&
        runtime.ready.cow_root_override_count == 0u && runtime.ready.cow_override_page_count == 0u &&
        runtime.wire_base_segment_count == 0u,
        "cone archived first sample must retain every geometry descriptor until a Brush coverage seal exists");
    // An explicit low-level archive of the identical prefix is a negative
    // control: it must preserve a rejected adaptive limit, not rearm it merely
    // because an upload fence completed. This is setup, before the measured Up.
    runtime.continuation_segment_batch_limit = 1u;
    drain(true, false);
    require(advancing_checkpoint_rearms != 0u && unchanged_checkpoint_preservations != 0u &&
        runtime.continuation_segment_batch_limit == 1u,
        "cone setup must exercise both progressing and unchanged checkpoint policies");
    for (size_t i = 1u; i < segments.size(); ++i) append_segment(segments[i]);
    const auto frozen_descriptor_total = runtime.wire_base_segment_count + wire.segments.size();
    options = penup_options;
    update_serial = samples; // Appended accepted samples require a new wire/update identity.
    std::cout << "ConeFrozenInput samples=" << samples << " descriptor_count=" << frozen_descriptor_total
        << " update_serial=" << update_serial << " first_sample_descriptors=" << first_sample_descriptors << '\n';
    runtime.frontier_capacity_hint = 2'560'000u;
    runtime.continuation_segment_batch_limit = reference ? 1u : 32u;
    metrics.sample_host("penup_frozen_suffix_and_exact_first_sample_archive",
        surface_paint_host_memory().stats().used_bytes);
    const auto penup_started = std::chrono::steady_clock::now();
    drain(false, true);
    require(runtime.wire_base_segment_count + runtime.ready.applied_segment_count == frozen_descriptor_total &&
        runtime.ready.update_serial == update_serial &&
        owner->current_page_baseline().receipt == original.receipt &&
        owner->history_size() == 0u, "private cone drain must retain all input without publishing history");
    std::cout << "ConeCacheGrowth direction=" << (horizontal ? "horizontal" : "vertical")
        << " reference=" << reference << " validation_qualified=" << cache_growth_validation_qualified
        << " eligibility_checkpoints=" << cache_growth_eligibility_checkpoints
        << " device_telemetry_valid=" << cache_growth_device_telemetry_valid
        << " observed_device_budget_bytes=" << observed_device_budget_bytes
        << " observed_ssbo_limit_bytes=" << observed_ssbo_limit_bytes
        << " observed_tbo_limit_bytes=" << observed_tbo_limit_bytes
        << " maximum_cache_blocks=" << maximum_cache_blocks << " growth_publications=" << cache_growth_publications
        << " fallback_reason=" << (reference ? "single_descriptor_oracle" :
            cache_growth_validation_qualified ? "growth_required" : "unknown_or_constrained_device") << '\n';
    require(!cache_growth_validation_qualified || (maximum_cache_blocks > 192u && cache_growth_publications != 0u),
        "a qualified real cone must publish budgeted cache growth beyond the original 192-slot window");
    if (reference)
        require(max_published_segment_delta == 1u && multi_descriptor_publications == 0u,
            "one-descriptor reference must retain its independent scheduling quantum");
    else
        require(max_published_segment_delta > 1u && multi_descriptor_publications != 0u,
            "normal cone drain must recover real multi-descriptor publications after checkpoints");
    const auto receipt = seal_page_result(runtime, wire, program, options, owner,
        GpuPaintCanonicalPageAuthorityOperation::Brush, update_serial);
    const auto penup_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - penup_started).count();
    metrics.sample_host("penup_terminal_page_receipt_ready", surface_paint_host_memory().stats().used_bytes);
    SurfacePaintSparseStructuralStore projected;
    require(receipt->materialize_store(16'000'000u, projected), "cone exact Page projection");
    auto result = projected.snapshot_receipt().snapshot();
    require(!result.nodes.empty(), "cone replay must actually paint the original long facets");
    publish_page_result(owner, receipt);
    const auto painted = owner->current_page_baseline();
    GpuPaintCanonicalStoreHistoryPreflight history;
    GpuPaintCanonicalPageBaseline target;
    GpuPaintCanonicalStoreShadowReport history_report;
    require(owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Undo,
        history, target, history_report) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
        target.semantic_identity == original.semantic_identity &&
        owner->commit_history_transition(history, history_report) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched,
        "cone Page Undo must restore exact original");
    require(owner->prepare_page_history_transition(GpuPaintCanonicalStoreHistoryDirection::Redo,
        history, target, history_report) == GpuPaintCanonicalStoreShadowStatus::HistoryPrepared &&
        target.semantic_identity == painted.semantic_identity &&
        owner->commit_history_transition(history, history_report) == GpuPaintCanonicalStoreShadowStatus::HistorySwitched &&
        owner->current_page_baseline().receipt == receipt,
        "cone Page Redo must restore exact terminal receipt");
    metrics.sample_host("exact_projection_and_page_undo_redo_verified", surface_paint_host_memory().stats().used_bytes);
    const auto process = GpuPaintTest::process_memory();
    std::cout << "ConeReplay direction=" << (horizontal ? "horizontal" : "vertical")
        << " reference=" << reference << " facets=720 samples=" << samples
        << " descriptor_count=" << frozen_descriptor_total << " first_sample_descriptors=" << first_sample_descriptors
        << " sphere_radius=" << radius
        << " screen_path_mm=24 screen_step_mm=0.24 surface_path_mm=" << surface_path_length
        << " precision_epsilon=" << surface_paint_default_precision_contract().epsilon_abs
        << " scratch_budget_bytes=" << options.scratch_budget_bytes
        << " residency_budget_bytes=" << options.total_residency_budget_bytes
        << " setup_slice_segments=1 initial_slice_segments=" << (reference ? 1u : 32u)
        << " ordinary_quantum=" << options.max_segments_per_continuation_slice
        << " single_root_quantum=" << options.max_single_root_segments_per_slice
        << " penup_to_receipt_ms=" << penup_ms << " submitted_batches_and_policy_transitions=" << dispatch_count
        << " actual_gpu_submissions=" << actual_gpu_submissions << " segment_cell_tests=" << segment_cell_tests
        << " visited_cells=" << visited_cells
        << " maximum_cache_blocks=" << maximum_cache_blocks << " cache_growth_publications=" << cache_growth_publications
        << " cache_valid_sample_max_bytes=" << cache_valid_sample_max_bytes
        << " checkpoints=" << runtime.cow_checkpoint_count << " snapshot_nodes=" << result.nodes.size()
        << " max_published_segment_delta=" << max_published_segment_delta
        << " multi_descriptor_publications=" << multi_descriptor_publications
        << " advancing_checkpoint_rearms=" << advancing_checkpoint_rearms
        << " unchanged_checkpoint_preservations=" << unchanged_checkpoint_preservations
        << " gpu_owned_resident_accounted_valid_sample_max_bytes=" << resident_valid_sample_max
        << " gpu_owned_resident_accounted_unavailable_sample_count=" << resident_unavailable_samples
        << " paint_host_accounted_bytes=" << surface_paint_host_memory().stats().used_bytes
        << " cpu_private_bytes=" << process.private_bytes.value_or(0u) << '\n';
    return result;
}
} // namespace

void test_cone_penup_mesh_runtime(GLuint program, GLuint publish_program, const char* output)
{
    const char* direction_env = std::getenv("GPU_PAINT_CONE_REPLAY_DIRECTION");
    const std::string direction = direction_env ? direction_env : "";
    require(direction.empty() || direction == "horizontal" || direction == "vertical",
        "GPU_PAINT_CONE_REPLAY_DIRECTION accepts horizontal or vertical only");
    if (!direction.empty())
        std::cout << "ConeDiagnosticMode direction=" << direction << " expected_cases=2 standard_suite_cases=4\n";
    GpuPaintTest::RegressionMetrics metrics("gpu_paint_cone_penup_gl",
        "Real OpenGL production AABB raycast, topology, SegmentBuilder, frozen Brush wire, runtime drain, Page receipt/projection and Undo/Redo on the exact 720-facet STL; Sphere radius 4.66, two 24mm orthographic paths of 101 samples. Archived first-sample and logged 2560000 frontier preference are injected scheduling state; this is an approximate model replay, not the unavailable original GUI mouse trace or interactive latency/VRAM benchmark.");
    std::optional<SurfacePaintHierarchySnapshot> horizontal, vertical;
    if (direction.empty() || direction == "horizontal") {
        metrics.run("original_cone_horizontal_high_budget_exact_reference", [&](auto& sample) {
            horizontal = cone_penup_replay(program, publish_program, true, true, sample);
        });
        metrics.run("original_cone_horizontal_256MiB_scratch_exact_bounded_result", [&](auto& sample) {
            require(horizontal.has_value(), "horizontal reference must succeed before budget comparison");
            const auto actual = cone_penup_replay(program, publish_program, true, false, sample);
            require_exact_cone_snapshot(actual, *horizontal, "horizontal");
        });
        horizontal.reset();
    }
    if (direction.empty() || direction == "vertical") {
        metrics.run("original_cone_vertical_high_budget_exact_reference", [&](auto& sample) {
            vertical = cone_penup_replay(program, publish_program, false, true, sample);
        });
        metrics.run("original_cone_vertical_256MiB_scratch_exact_bounded_result", [&](auto& sample) {
            require(vertical.has_value(), "vertical reference must succeed before budget comparison");
            const auto actual = cone_penup_replay(program, publish_program, false, false, sample);
            require_exact_cone_snapshot(actual, *vertical, "vertical");
        });
        vertical.reset();
    }
    metrics.write(output ? output : "gpu_paint_cone_penup_gl_metrics.json");
    require(metrics.passed(), "actual cone GL pen-up regression failed; see per-case metrics");
}
#endif
