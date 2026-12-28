// Test-only K4 forecaster. No GL/context, process, asset writer, K selection,
// future Page/annotation identity, or native/WORK/strict qualification producer.
#pragma once
#include "height_single_interval_oracle.hpp"
#include "slic3r/GUI/Camera.hpp"
#include "slic3r/GUI/CameraUtils.hpp"
#include "slic3r/GUI/MeshUtils.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Integration/AuthorityReloadImport.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Working/StrokePipeline.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/ModelVolume.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace Slic3r::GUI {
enum class StrictHeightTemplate : uint8_t { A, B };
enum class StrictHeightForecastStatus : uint8_t { Unknown, ConditionalComplete };

// Historical A4current3 before/front raw_snapshot_state.canvas and camera.
// This fixes the two NEW apps' admission condition; it is not an OS size claim.
inline constexpr int kStrictHeightForecastClientWidth = 1535;
inline constexpr int kStrictHeightForecastClientHeight = 992;
inline constexpr std::array<int,4> kStrictHeightForecastViewport{
    0,0,kStrictHeightForecastClientWidth,kStrictHeightForecastClientHeight};
inline constexpr double kStrictHeightForecastScale = 1.;
inline constexpr double kStrictHeightForecastFitMargin = 1.025;

struct StrictHeightFrozenContext {
    // Supplied from the intended isolated seed's actual rectangular build volume,
    // already in world coordinates (position included exactly once). Missing is
    // Unknown. No later Model/config may be substituted to fill these inputs.
    std::optional<BoundingBoxf3> rectangular_bed_world;
    std::optional<std::array<uint64_t,3>> exclusion_counts; // list,plate,derived
    std::optional<bool> color_exclusion_enabled;
    std::optional<double> object_clip_position;
    std::optional<bool> object_clip_plane_present;
    std::optional<bool> volume_clip_inactive;
    std::optional<std::array<uint32_t,2>> shader_z_f32_bits;
};

struct StrictHeightForecastSignature {
    std::array<int32_t,3> z{};
    uint32_t representative_facet = UINT32_MAX, multiplicity_K4 = 0u;
    // Actual admitted descriptor, preserving root_offset/count and all flags.
    GpuPaintPersistentHierarchyWorkingSegmentGpuRecord wire_record;
    HeightSingleIntervalOracleResult oracle;
};
struct StrictHeightForecastCase {
    StrictHeightTemplate kind = StrictHeightTemplate::A;
    std::shared_ptr<const TriangleMesh> source;
    SurfacePaintSparseStructuralSnapshotReceipt baseline;
    Transform3d LT = Transform3d::Identity();
    Transform3d view = Transform3d::Identity(), projection = Transform3d::Identity();
    BoundingBoxf3 selection_box, projection_reference_box;
    Point pixel{0,0};
    Vec3d seed_world = Vec3d::Zero(), seed_local = Vec3d::Zero();
    Vec3f hit = Vec3f::Zero(), normal = Vec3f::Zero(), q = Vec3f::Zero();
    uint32_t hit_facet = UINT32_MAX, project_calls = 0u;
    double zoom = 0., near_z = 0., far_z = 0., predicted_lower = 0., predicted_upper = 0.;
    double metric_lower = 0., metric_upper = 0.;
    PaintPrecisionContract precision;
    GpuPaintStrokeBrushSample sample;
    GpuPaintPersistentHierarchyWorkingSegment segment;
    GpuPaintPersistentHierarchyWorkingWire wire;
    uint64_t wire_prefix_hash = 0u;
    std::array<StrictHeightForecastSignature,2> signatures;
    uint32_t signature_count = 0u;
    uint64_t canonical_mixed_K4 = 0u, raw_refinement_upper_K4 = 0u;
    uint64_t canonical_mixed_per_component = 0u, raw_refinement_upper_per_component = 0u;
};
struct StrictHeightForecastPair {
    StrictHeightForecastStatus status = StrictHeightForecastStatus::Unknown;
    const char* reason = "unestablished";
    std::array<StrictHeightForecastCase,2> cases;
    uint64_t signature_cell_visits = 0u;
    // Always false. Conditional integer results are not a production receipt.
    bool accepted_input_verified = false, production_work_soundness_verified = false;
    bool strict_scale_qualified = false, I1_verified = false, N1_verified = false;
};

// The exact previously declared K4 component prefix, for future writer/loader
// controls and exact source validation. This function performs no file I/O.
inline TriangleMesh make_strict_height_k4_mesh(StrictHeightTemplate kind)
{
    indexed_triangle_set its;
    constexpr std::array<std::array<int,2>,4> corners{{{0,0},{255,0},{0,255},{255,255}}};
    constexpr std::array<std::array<int,3>,4> tetra{{{0,2,1},{0,1,3},{0,3,2},{1,2,3}}};
    constexpr std::array<std::array<int,3>,8> prism{{{0,2,1},{3,4,5},{0,1,4},{0,4,3},
        {1,2,5},{1,5,4},{2,0,3},{2,3,5}}};
    if (kind != StrictHeightTemplate::A && kind != StrictHeightTemplate::B) return TriangleMesh{};
    for (const auto& ij : corners) {
        const float x = 2.f + .5f*ij[0], y = 2.f + .5f*ij[1];
        const int base = int(its.vertices.size());
        its.vertices.emplace_back(x,y,0.f);
        its.vertices.emplace_back(x+.25f,y,0.f);
        its.vertices.emplace_back(x,y+.25f,0.f);
        if (kind == StrictHeightTemplate::A) {
            its.vertices.emplace_back(x,y,120.f);
            for (const auto& f : tetra) its.indices.emplace_back(base+f[0],base+f[1],base+f[2]);
        } else {
            its.vertices.emplace_back(x,y,100.f);
            its.vertices.emplace_back(x+.25f,y,100.f);
            its.vertices.emplace_back(x,y+.25f,100.f);
            for (const auto& f : prism) its.indices.emplace_back(base+f[0],base+f[1],base+f[2]);
        }
    }
    return TriangleMesh(std::move(its));
}

namespace strict_height_forecaster_detail {
struct Unknown { const char* reason; };
inline void need(bool okay, const char* reason) { if (!okay) throw Unknown{reason}; }
inline uint32_t float_bits(float value) noexcept
{ uint32_t bits; std::memcpy(&bits,&value,sizeof(bits)); return bits; }
inline bool exact_identity(const Transform3d& value) noexcept
{ return (value.matrix().array() == Transform3d::Identity().matrix().array()).all(); }
inline uint64_t weighted(uint64_t total, uint64_t value, uint64_t count)
{
    need(count == 0u || value <= (UINT64_MAX-total)/count, "count_overflow");
    return total + value*count;
}
inline void validate_context(const StrictHeightFrozenContext& c)
{
    need(c.rectangular_bed_world && c.exclusion_counts && c.color_exclusion_enabled &&
        c.object_clip_position && c.object_clip_plane_present && c.volume_clip_inactive &&
        c.shader_z_f32_bits, "missing_frozen_bed_or_clip");
    const auto& bed = *c.rectangular_bed_world;
    need(bed.defined && bed.min.allFinite() && bed.max.allFinite() && bed.min.z() == 0. &&
        (bed.min.array() < bed.max.array()).all(), "unsupported_rectangular_bed");
    const auto& e = *c.exclusion_counts;
    need(e[0] == e[1] && e[0] <= 3u && e[2] == 0u && !*c.color_exclusion_enabled,
        "effective_exclusions_not_proved_empty");
    need(std::isfinite(*c.object_clip_position) && *c.object_clip_position == 0. &&
        !*c.object_clip_plane_present && *c.volume_clip_inactive, "unsupported_object_or_volume_clip");
    need((*c.shader_z_f32_bits)[0] == float_bits(-.001f) &&
        (*c.shader_z_f32_bits)[1] == float_bits(std::numeric_limits<float>::infinity()),
        "unsupported_ground_shader_clip");
}

inline StrictHeightForecastCase one(StrictHeightTemplate kind, const Model& model,
    const StrictHeightFrozenContext& context, const PaintPrecisionContract& precision,
    uint64_t& remaining, bool (*stop)(void*) noexcept, void* stop_context)
{
    const auto stopped = [&] { need(!stop || !stop(stop_context), "cancelled_or_deadline"); };
    stopped();
    need(model.objects.size() == 1u && model.objects[0] &&
        model.objects[0]->instances.size() == 1u && model.objects[0]->instances[0] &&
        model.objects[0]->volumes.size() == 1u && model.objects[0]->volumes[0], "not_single_loaded_target");
    const auto& object = *model.objects[0];
    const auto& volume = *object.volumes[0];
    const auto& instance = *object.instances[0];
    need(volume.is_model_part(), "not_model_part");
    StrictHeightForecastCase out;
    out.kind = kind; out.source = volume.mesh_ptr();
    need(bool(out.source), "missing_immutable_source");
    out.LT = instance.get_matrix()*volume.get_matrix();
    // The production 3MF loader centers the raw mesh and adds this exact
    // volume translation. World geometry is unchanged; no transform is tuned.
    const Vec3d centre(65.875,65.875,kind == StrictHeightTemplate::A ? 60. : 50.);
    Transform3d centered_LT = Transform3d::Identity(); centered_LT.translation() = centre;
    need(exact_identity(instance.get_matrix()) &&
        (volume.get_matrix().matrix().array() == centered_LT.matrix().array()).all() &&
        (out.LT.matrix().array() == centered_LT.matrix().array()).all(),
        "source_or_instance_LT_not_the_declared_loader_centering");
    const auto expected = make_strict_height_k4_mesh(kind);
    const auto& its = out.source->its;
    need(its.vertices.size() == expected.its.vertices.size() && its.indices.size() == expected.its.indices.size(),
        "K4_source_count_mismatch");
    for (size_t i=0; i<its.vertices.size(); ++i) {
        const Vec3f centered = (expected.its.vertices[i].cast<double>()-centre).cast<float>();
        need((its.vertices[i].array() == centered.array()).all(), "K4_source_vertex_or_order_mismatch");
    }
    for (size_t i=0; i<its.indices.size(); ++i)
        need((its.indices[i].array() == expected.its.indices[i].array()).all(), "K4_source_facet_or_order_mismatch");
    const uint32_t facets = uint32_t(its.indices.size());
    const uint32_t b = kind == StrictHeightTemplate::A ? 1u : 0u;
    need((kind == StrictHeightTemplate::A) != volume.mmu_segmentation_facets.empty(), "initial_annotation_kind_mismatch");
    GpuPaintAuthorityReloadImportRequest request;
    request.volume_id = volume.id().id; request.facet_count = facets;
    request.new_epoch_revision = {1u,1u,0u,0u}; // this CPU import only, not future GUI identity
    request.structural_node_budget = facets; request.max_root_nodes = 1u;
    request.allow_empty_value = b == 0u; request.max_output_bytes = kGpuPaintEntryTaskCap;
    GpuPaintSparseHierarchyStoreOwner owner; GpuPaintAuthorityReloadImportReport imported;
    need(gpu_paint_import_authority_store_from_annotation(volume.mmu_segmentation_facets.get_data(),
        request, owner, imported) == GpuPaintAuthorityReloadImportStatus::Imported &&
        imported.semantic_equivalence_verified, "actual_annotation_import_failed");
    out.baseline = owner.store.snapshot_receipt();
    need(out.baseline.valid() && out.baseline.snapshot().default_state == SurfacePaintState::Unpainted &&
        out.baseline.snapshot().nodes.size() == (b == 1u ? facets : 0u), "actual_cpu_baseline_not_explicit_B_default0");
    for (const auto& node : out.baseline.snapshot().nodes)
        need(node.key.facet_id < facets && node.key.level == 0u && node.key.child_path == 0u &&
            node.kind == SurfacePaintHierarchyNodeKind::Uniform && uint32_t(node.state) == b,
            "old_mixed_sentinel_or_incomplete_root");
    for (uint32_t facet=0u; facet<facets; ++facet) {
        SurfacePaintState state = SurfacePaintState::Invalid;
        need(out.baseline.hierarchy_shared()->resolve_visible_state(surface_paint_root_cell_key(facet),state) &&
            uint32_t(state) == b, "full_source_B_not_resolved");
    }

    out.selection_box = object.instance_bounding_box(size_t(0));
    const auto source_box = out.source->bounding_box().transformed(out.LT);
    need(out.selection_box.defined && (out.selection_box.min.array() == source_box.min.array()).all() &&
        (out.selection_box.max.array() == source_box.max.array()).all() &&
        context.rectangular_bed_world->contains(out.selection_box), "selection_or_closed_bed_enclosure_mismatch");
    // Numerical reference depth box only. Orthographic front ray-line invariance
    // is the source theorem; this is NOT claimed to be GLCanvas::_max_bbox.
    out.projection_reference_box = out.selection_box;
    Camera camera;
    camera.enable_update_config_on_type_change(false); camera.set_type(Camera::EType::Ortho);
    camera.set_scene_box(out.selection_box);
    camera.set_viewport(0,0,kStrictHeightForecastViewport[2],kStrictHeightForecastViewport[3]);
    camera.select_view("front"); camera.zoom_to_box(out.selection_box,kStrictHeightForecastFitMargin);
    camera.apply_projection(out.projection_reference_box); // pure numerical method; never apply_viewport
    need(camera.get_viewport() == kStrictHeightForecastViewport && std::isfinite(camera.get_zoom()) &&
        camera.get_zoom() > 0. && camera.get_view_matrix().matrix().allFinite() &&
        camera.get_projection_matrix().matrix().allFinite(), "invalid_cpu_camera");
    out.seed_world = Vec3d(2.+.25/4.,2.,kind == StrictHeightTemplate::A ? 60. : 36.);
    out.seed_local = out.LT.inverse()*out.seed_world;
    out.pixel = CameraUtils::project(camera, out.LT*out.seed_local); ++out.project_calls;
    need(out.pixel.x() >= 0 && out.pixel.x() < kStrictHeightForecastViewport[2] &&
        out.pixel.y() >= 0 && out.pixel.y() < kStrictHeightForecastViewport[3], "unique_pixel_outside_declared_canvas");
    stopped();
    MeshRaycaster raycaster(out.source); // shared owner; no TriangleMesh copy
    size_t facet = SIZE_MAX;
    need(raycaster.unproject_on_mesh(Vec2d(double(out.pixel.x()),double(out.pixel.y())),out.LT,
        camera,out.hit,out.normal,nullptr,&facet,true), "unique_fixed_pixel_missed_source");
    need(facet == (kind == StrictHeightTemplate::A ? 1u : 3u) && out.hit.allFinite() && out.normal.allFinite(),
        "unique_fixed_pixel_hit_foreign_facet");
    out.hit_facet = uint32_t(facet);
    // Exact production gizmo operation sequence; never replace by the seed.
    const Vec3d hit_world = out.LT*out.hit.cast<double>();
    out.q = (out.LT.inverse()*hit_world).cast<float>();
    const double z0 = kind == StrictHeightTemplate::A ? 120. : 100.;
    const Vec3d q_world = out.LT*out.q.cast<double>();
    need(out.q.allFinite() && q_world.x() > 2. && q_world.z() > 0. && q_world.z() < z0 &&
        q_world.x() < 2.+.25*(kind == StrictHeightTemplate::A ? (1.-q_world.z()/z0) : q_world.z()/z0),
        "hit_not_strictly_in_the_predetermined_triangle");
    out.view = camera.get_view_matrix(); out.projection = camera.get_projection_matrix();
    out.zoom = camera.get_zoom(); out.near_z = camera.get_near_z(); out.far_z = camera.get_far_z();
    out.precision = precision;
    const auto metric = make_surface_paint_transform_metric(out.LT);
    need(metric.valid, "invalid_actual_metric");
    out.sample.cursor_type = TriangleSelector::HEIGHT_RANGE;
    out.sample.p0 = out.q; out.sample.radius = 8.f; out.sample.state_value = 2u;
    out.sample.facet_hint = int(facet);
    out.metric_lower = metric.local_to_world_linear.row(2).dot(out.q.cast<double>());
    out.metric_upper = out.metric_lower + 8.;
    out.predicted_lower = q_world.z(); out.predicted_upper = out.predicted_lower + 8.;
    MeshChunkTree tree; tree.build_from_mesh(*out.source,PaintChunkBuildParams{});
    GpuPaintPersistentHierarchySegmentBuildReport build;
    need(gpu_paint_build_height_range_segment(*out.source,tree,metric,out.sample,precision,out.segment,build) ==
        GpuPaintPersistentHierarchySegmentBuildStatus::Success, "actual_Height_builder_rejected");
    need(out.segment.roots.empty() && out.segment.fixed_point.max_lod == 16u &&
        out.segment.height_roots.size() == (kind == StrictHeightTemplate::A ? 12u : 24u),
        "actual_reached_roots_or_LOD_differ");
    std::vector<GpuPaintPersistentHierarchyWorkingSegment> batches;
    need(gpu_paint_partition_height_range_segment(out.segment,batches), "actual_height_partition_failed");
    GpuPaintPersistentHierarchyWorkingWireAppendState append;
    GpuPaintPersistentHierarchyWorkingReport admitted;
    for (const auto& batch : batches)
        need(gpu_paint_append_persistent_hierarchy_working_wire(batch,2u,facets,out.wire,append,admitted) ==
            GpuPaintPersistentHierarchyWorkingStatus::Success, "actual_wire_append_failed");
    need(!out.wire.segments.empty() && out.wire.roots.size() == out.segment.height_roots.size() &&
        gpu_paint_persistent_hierarchy_working_wire_prefix_hash(out.wire,uint32_t(out.wire.segments.size()),
            out.wire_prefix_hash), "incomplete_admitted_wire");

    std::array<bool,32> seen{};
    for (const auto& root : out.segment.height_roots) {
        const uint32_t local = root.facet_id % (kind == StrictHeightTemplate::A ? 4u : 8u);
        need(root.facet_id < facets && !seen[root.facet_id] &&
            local >= (kind == StrictHeightTemplate::A ? 1u : 2u), "reached_root_set_mismatch");
        seen[root.facet_id] = true;
        const std::array<int32_t,3> z{root.az,root.bz,root.cz};
        const int32_t d = *std::min_element(z.begin(),z.end()), u = *std::max_element(z.begin(),z.end());
        need(d < -int64_t(out.segment.fixed_point.outside_radius_q) &&
            u > int64_t(out.segment.fixed_point.outside_radius_q), "unexpected_non_crossing_signature");
        const bool ddu = z[0] == d && z[1] == d && z[2] == u;
        const bool other = kind == StrictHeightTemplate::A ?
            z[0] == d && z[1] == u && z[2] == d : z[0] == d && z[1] == u && z[2] == u;
        need(ddu || other, "unexpected_ordered_signature");
        auto& signature = out.signatures[ddu ? 0u : 1u];
        if (signature.multiplicity_K4 != 0u) need(signature.z == z, "extra_integer_signature");
        else {
            signature.z = z; signature.representative_facet = root.facet_id;
            ++out.signature_count;
            const GpuPaintPersistentHierarchyWorkingSegmentGpuRecord* record = nullptr;
            uint32_t actual_matches = 0u;
            for (const auto& wire_segment : out.wire.segments)
                for (uint64_t i=wire_segment.root_offset; i<uint64_t(wire_segment.root_offset)+wire_segment.root_count; ++i) {
                    need(i < out.wire.roots.size(), "wire_root_range_invalid");
                    const auto& wire_root = out.wire.roots[size_t(i)];
                    if (wire_root.facet_id != root.facet_id) continue;
                    need(wire_root.az == root.az && wire_root.bz == root.bz && wire_root.cz == root.cz &&
                        wire_root.ax == 0 && wire_root.ay == 0 && wire_root.bx == 0 && wire_root.by == 0 &&
                        wire_root.cx == 0 && wire_root.cy == 0, "admitted_root_not_builder_root");
                    record = &wire_segment; ++actual_matches;
                }
            need(actual_matches == 1u && record, "actual_signature_descriptor_not_unique");
            signature.wire_record = *record;
            need(remaining != 0u, "shared_signature_cell_budget_exhausted");
            signature.oracle = oracle_height_uniform_root(root,out.segment.fixed_point,*record,
                SurfacePaintState(b),2u,{remaining,262144u,1048576u,stop,stop_context});
            need(signature.oracle.visited_cells <= remaining, "oracle_visit_accounting_invalid");
            remaining -= signature.oracle.visited_cells;
            need(signature.oracle.status == HeightSingleIntervalOracleStatus::Complete &&
                !signature.oracle.accepted_input_verified && !signature.oracle.production_work_soundness_verified &&
                !signature.oracle.strict_scale_qualified, "signature_oracle_incomplete");
        }
        ++signature.multiplicity_K4;
    }
    need(out.signature_count == 2u && out.signatures[0].multiplicity_K4 == (kind == StrictHeightTemplate::A ? 8u : 12u) &&
        out.signatures[1].multiplicity_K4 == (kind == StrictHeightTemplate::A ? 4u : 12u), "K4_multiplicity_mismatch");
    for (const auto& s : out.signatures) {
        out.canonical_mixed_K4 = weighted(out.canonical_mixed_K4,s.oracle.canonical_mixed_count,s.multiplicity_K4);
        out.raw_refinement_upper_K4 = weighted(out.raw_refinement_upper_K4,s.oracle.raw_refinement_branches,s.multiplicity_K4);
    }
    need(out.canonical_mixed_K4 > 0u && out.canonical_mixed_K4 <= out.raw_refinement_upper_K4 &&
        out.canonical_mixed_K4%4u == 0u && out.raw_refinement_upper_K4%4u == 0u, "invalid_component_C_U");
    out.canonical_mixed_per_component = out.canonical_mixed_K4/4u;
    out.raw_refinement_upper_per_component = out.raw_refinement_upper_K4/4u;
    stopped();
    return out;
}
} // namespace strict_height_forecaster_detail

// All four unique signatures share this one hard 2M budget. No caller can reset
// the budget between A/B. Results/charged token owners must retire in the same
// active caller SurfacePaintHostMemoryScope; no adoption or new owner is added.
inline StrictHeightForecastPair forecast_strict_height_k4_pair(const Model& loaded_A,
    const Model& loaded_B, const StrictHeightFrozenContext& context,
    const PaintPrecisionContract& actual_precision,
    bool (*stop)(void*) noexcept = nullptr, void* stop_context = nullptr) noexcept
{
    constexpr uint64_t total_cells = 2'000'000u;
    uint64_t remaining = total_cells;
    try {
        strict_height_forecaster_detail::validate_context(context);
        strict_height_forecaster_detail::need(surface_paint_precision_contract_is_valid(actual_precision) &&
            actual_precision == surface_paint_default_precision_contract() && actual_precision.max_lod == 16u,
            "precision_not_the_declared_actual_default");
        StrictHeightForecastPair result;
        result.cases[0] = strict_height_forecaster_detail::one(StrictHeightTemplate::A,loaded_A,context,
            actual_precision,remaining,stop,stop_context);
        result.cases[1] = strict_height_forecaster_detail::one(StrictHeightTemplate::B,loaded_B,context,
            actual_precision,remaining,stop,stop_context);
        result.signature_cell_visits = total_cells-remaining;
        result.reason = "conditional_integer_forecast_only";
        result.status = StrictHeightForecastStatus::ConditionalComplete;
        return result;
    } catch (const strict_height_forecaster_detail::Unknown& error) {
        StrictHeightForecastPair rejected;
        rejected.reason = error.reason; rejected.signature_cell_visits = total_cells-remaining;
        return rejected;
    } catch (...) {
        StrictHeightForecastPair rejected;
        rejected.reason = "allocation_or_production_API_exception";
        rejected.signature_cell_visits = total_cells-remaining;
        return rejected;
    }
}
} // namespace Slic3r::GUI
