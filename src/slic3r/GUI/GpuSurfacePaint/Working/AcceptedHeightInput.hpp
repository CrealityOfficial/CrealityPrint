// Opt-in diagnostic capture only; no authority or input qualification.
#pragma once
#include "libslic3r/PaintProfiling.hpp"
#include "libslic3r/TriangleSelector.hpp"
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <limits>
#include <locale>
#include <type_traits>

namespace Slic3r::GUI {
enum class GpuPaintAcceptedHeightOrigin : uint32_t { Direct = 1u, Queued = 2u, QueuedBeforeBegin = 3u };
// O(1) observations of the containers/cached enable consumed by PartPlate.
// Raw nonempty is deliberately distinct from a complete four-point derived box.
struct GpuPaintAcceptedHeightBedExclusions {
    uint64_t list_raw_points=0u, plate_raw_points=0u, cached_derived_boxes=0u;
    bool observed=false, counts_bounded=false, cached_color_exclusion_enabled=false;
};
static_assert(std::is_trivially_copyable_v<GpuPaintAcceptedHeightBedExclusions>);
static_assert(sizeof(GpuPaintAcceptedHeightBedExclusions)<=32u);
template<class List,class Plate>
inline GpuPaintAcceptedHeightBedExclusions gpu_paint_i1_observe_bed_exclusions(
    const List& list,const Plate& plate) noexcept
{
    GpuPaintAcceptedHeightBedExclusions out;
    out.list_raw_points=uint64_t(list.exclude_area_point_count());
    out.plate_raw_points=uint64_t(plate.exclude_area_point_count());
    out.cached_derived_boxes=uint64_t(plate.cached_exclude_area_box_count());
    out.cached_color_exclusion_enabled=plate.cached_color_exclusion_enabled();
    out.observed=true;
    out.counts_bounded=out.list_raw_points<=64u && out.plate_raw_points<=64u && out.cached_derived_boxes<=16u;
    return out;
}
// Fixed scalar storage only: no heap polygon, mesh, history, owner or GL name.
struct GpuPaintAcceptedHeightContext {
    static constexpr size_t max_bed_vertices = 64u;
    GpuPaintAcceptedHeightOrigin origin = GpuPaintAcceptedHeightOrigin::Direct;
    uint64_t project = 0u, object = 0u, volume = 0u, instance = 0u;
    uint64_t geometry_owner = 0u, source_facets = 0u, source_vertices = 0u;
    uint64_t annotation_id = 0u, annotation_timestamp = 0u;
    uint64_t annotation_token = 0u, annotation_token_commit = 0u;
    uint64_t bbox_tree = 0u, bbox_mesh_revision = 0u, bbox_mesh_hash = 0u;
    uint64_t bed_owner = 0u, plate_list = 0u, plate = 0u, bed_vertices_original = 0u;
    int mesh_idx = -1, instance_index = -1, plate_index = -1;
    uint32_t canvas_mode = 0u, annotation_target = 0u, bed_vertex_count = 0u, bed_type = 0u;
    bool source_observed = false, object_clip_observed = false, object_clip_active = false;
    bool canvas_clip_observed = false, canvas_clip_active = false, volume_clip_active = false, shader_clip_observed = false;
    bool bed_observed = false, bed_valid = false, bed_shape_bounded = false, plate_observed = false;
    bool annotation_token_observed = false, source_bbox_observed = false;
    bool bed_exclusions_observed = false, bed_exclusions_empty = false, bed_z_observed = false;
    bool plate_assignment_observed = false, plate_instance_bound = false;
    bool bed_plate_shape_observed = false, bed_plate_shape_equal = false;
    std::array<double,16> local_to_world{};
    std::array<double,4> object_clip{};
    std::array<double,8> canvas_clips{};
    std::array<float,4> volume_clip{}, shader_object_clip{};
    std::array<float,2> shader_z_range{};
    std::array<uint32_t,2> shader_z_range_f32_bits{};
    double object_clip_position=0.;
    bool object_clipper_observed=false, object_clip_plane_present=false, shader_clip_canvas_matches=false;
    std::array<double,2> bed_position{};
    std::array<double,3> plate_origin{};
    std::array<double,6> source_bbox{};
    std::array<double,2> bed_z_bounds{};
    double bed_height = 0.;
    std::array<std::array<double,2>,max_bed_vertices> bed_xy{};
    GpuPaintAcceptedHeightBedExclusions bed_exclusion_descriptor{};
};
static_assert(std::is_trivially_copyable_v<GpuPaintAcceptedHeightContext>);
static_assert(sizeof(GpuPaintAcceptedHeightContext) <= 2048u);
inline bool gpu_paint_i1_opted_in() noexcept
{
    static const bool enabled = [] {
        const char* value = std::getenv("CREALITY_GPU_PAINT_I1_ACCEPTED_V2");
        return value != nullptr && std::strcmp(value,"1") == 0;
    }();
    try { return enabled && PaintProfiling::enabled(); }
    catch (...) { return false; }
}
inline std::array<char,17> gpu_paint_i1_hex(uint64_t value) noexcept
{
    std::array<char,17> result{};
    constexpr char digits[] = "0123456789abcdef";
    for (unsigned i=0u;i<16u;++i) result[15u-i]=digits[(value>>(4u*i))&15u];
    return result;
}
template<class Stream,class Range> inline void gpu_paint_i1_array(Stream& out,const char* key,const Range& values)
{
    out << ' ' << key << '=';
    bool comma=false;
    for(const auto value:values){if(comma)out<<',';out<<value;comma=true;}
}
inline std::array<uint32_t,2> gpu_paint_i1_f32_pair_bits(const std::array<float,2>& values) noexcept
{
    static_assert(sizeof(float)==sizeof(uint32_t));
    std::array<uint32_t,2> bits{};
    for(size_t i=0u;i<bits.size();++i)std::memcpy(&bits[i],&values[i],sizeof(float));
    return bits;
}
template<class Stream,class Context> inline void gpu_paint_i1_context(Stream& out,const Context* c)
{
    out << " context_observed=" << int(c!=nullptr && c->source_observed);
    if(c==nullptr)return;
    out << " input_origin=" << uint32_t(c->origin);
    if(!c->source_observed)return;
    if(c->source_observed){
        out << " project=" << gpu_paint_i1_hex(c->project).data()
            << " object=" << gpu_paint_i1_hex(c->object).data()
            << " volume=" << gpu_paint_i1_hex(c->volume).data()
            << " instance=" << gpu_paint_i1_hex(c->instance).data()
            << " instance_index=" << c->instance_index << " context_mesh_idx=" << c->mesh_idx
            << " geometry_owner=" << gpu_paint_i1_hex(c->geometry_owner).data()
            << " source_facets=" << gpu_paint_i1_hex(c->source_facets).data()
            << " source_vertices=" << gpu_paint_i1_hex(c->source_vertices).data()
            << " annotation_target=" << c->annotation_target
            << " annotation_id=" << gpu_paint_i1_hex(c->annotation_id).data()
            << " annotation_timestamp=" << gpu_paint_i1_hex(c->annotation_timestamp).data()
            << " canvas_mode=" << c->canvas_mode;
        out << " annotation_token_available=" << int(c->annotation_token_observed);
        if(c->annotation_token_observed)out << " model_annotation_token=" << gpu_paint_i1_hex(c->annotation_token).data()
            << " token_commit=" << gpu_paint_i1_hex(c->annotation_token_commit).data()
            << " annotation_token_scope=model_epoch_only";
        out << " source_bbox_available=" << int(c->source_bbox_observed);
        if(c->source_bbox_observed){
            out << " bbox_authority=phase1_same_immutable_mesh_chunk_tree"
                << " bbox_tree=" << gpu_paint_i1_hex(c->bbox_tree).data()
                << " bbox_mesh_revision=" << gpu_paint_i1_hex(c->bbox_mesh_revision).data()
                << " bbox_mesh_hash=" << gpu_paint_i1_hex(c->bbox_mesh_hash).data();
            gpu_paint_i1_array(out,"source_bbox_local",c->source_bbox);
        }
        gpu_paint_i1_array(out,"lt4x4_row_major",c->local_to_world);
    }
    out << " volume_clip_active=" << int(c->volume_clip_active)
        << " object_clip_observed=" << int(c->object_clip_observed)
        << " object_clip_active=" << int(c->object_clip_active)
        << " canvas_clip_observed=" << int(c->canvas_clip_observed)
        << " canvas_clip_active=" << int(c->canvas_clip_active);
    gpu_paint_i1_array(out,"volume_clip_f32",c->volume_clip);
    if(c->object_clip_observed)gpu_paint_i1_array(out,"object_clip_raw",c->object_clip);
    if(c->canvas_clip_observed)gpu_paint_i1_array(out,"canvas_clips_raw",c->canvas_clips);
    out << " object_clipper_observed=" << int(c->object_clipper_observed);
    if(c->object_clipper_observed)out << " object_clip_position=" << c->object_clip_position
        << " object_clip_plane_present=" << int(c->object_clip_plane_present)
        << " shader_clip_canvas_matches=" << int(c->shader_clip_canvas_matches);
    out << " shader_clip_observed=" << int(c->shader_clip_observed);
    if(c->shader_clip_observed){
        gpu_paint_i1_array(out,"shader_object_clip_f32",c->shader_object_clip);
        out << " shader_clip_source=actual_get_clipping_plane_data_v1"
            << " shader_z_lower_f32_bits=" << gpu_paint_i1_hex(c->shader_z_range_f32_bits[0]).data()
            << " shader_z_upper_f32_bits=" << gpu_paint_i1_hex(c->shader_z_range_f32_bits[1]).data();
        if(std::isfinite(c->shader_z_range[0]) && std::isfinite(c->shader_z_range[1]))
            gpu_paint_i1_array(out,"shader_z_range_f32",c->shader_z_range);
    }
    out << " bed_observed=" << int(c->bed_observed) << " bed_shape_bounded=" << int(c->bed_shape_bounded)
        << " plate_observed=" << int(c->plate_observed);
    if(c->bed_observed){
        out << " bed_owner=" << gpu_paint_i1_hex(c->bed_owner).data() << " bed_valid=" << int(c->bed_valid)
            << " bed_type=" << c->bed_type
            << " bed_original_vertices=" << gpu_paint_i1_hex(c->bed_vertices_original).data()
            << " bed_height=" << c->bed_height;
        gpu_paint_i1_array(out,"bed_position",c->bed_position);
        if(c->bed_shape_bounded){
            out << " bed_xy=";
            for(uint32_t i=0u;i<c->bed_vertex_count;++i){if(i)out<<';';out<<c->bed_xy[i][0]<<','<<c->bed_xy[i][1];}
        }
    }
    out << " bed_exclusions_observed=" << int(c->bed_exclusions_observed)
        << " bed_z_bounds_observed=" << int(c->bed_z_observed)
        << " plate_assignment_observed=" << int(c->plate_assignment_observed)
        << " bed_plate_shape_observed=" << int(c->bed_plate_shape_observed);
    if(c->bed_exclusions_observed)out << " bed_exclusions_empty=" << int(c->bed_exclusions_empty)
        << " bed_exclusions_source=actual_list_and_actual_plate_raw_container_empty";
    out << " bed_exclusion_descriptor_observed=" << int(c->bed_exclusion_descriptor.observed);
    if(c->bed_exclusion_descriptor.observed) {
        const auto& e=c->bed_exclusion_descriptor;
        out << " bed_exclusion_counts_bounded=" << int(e.counts_bounded)
            << " bed_exclusion_list_raw_points=" << e.list_raw_points
            << " bed_exclusion_plate_raw_points=" << e.plate_raw_points
            << " bed_exclusion_cached_derived_boxes=" << e.cached_derived_boxes
            << " bed_exclusion_cached_color_enabled=" << int(e.cached_color_exclusion_enabled);
    }
    if(c->bed_z_observed)gpu_paint_i1_array(out,"bed_z_bounds",c->bed_z_bounds);
    if(c->plate_assignment_observed)out << " plate_instance_bound=" << int(c->plate_instance_bound)
        << " plate_assignment_source=actual_obj_to_instance_set";
    if(c->bed_plate_shape_observed)out << " bed_plate_shape_equal=" << int(c->bed_plate_shape_equal)
        << " bed_plate_shape_source=actual_world_xy_ordered_exact_comparison";
    if(c->plate_observed){
        out << " plate=" << gpu_paint_i1_hex(c->plate).data() << " plate_index=" << c->plate_index
            << " plate_list=" << gpu_paint_i1_hex(c->plate_list).data();
        gpu_paint_i1_array(out,"plate_origin",c->plate_origin);
    }
}
template<class Stream,class Sample> inline void gpu_paint_i1_sample(Stream& out,const Sample& sample)
{
    out << " region_is_null=" << int(sample.region==nullptr) << " mode=" << unsigned(sample.mode)
        << " cursor_type=" << unsigned(sample.cursor_type) << " radius=" << sample.radius
        << " facet_hint=" << sample.facet_hint << " seed_cell_id=" << sample.seed_cell_id
        << " state_value=" << sample.state_value;
    const std::array<float,3> p0{{sample.p0[0],sample.p0[1],sample.p0[2]}};
    const std::array<float,3> p1{{sample.p1[0],sample.p1[1],sample.p1[2]}};
    const std::array<float,3> dir{{sample.dir[0],sample.dir[1],sample.dir[2]}};
    const std::array<float,3> bary{{sample.hit_barycentric[0],sample.hit_barycentric[1],sample.hit_barycentric[2]}};
    gpu_paint_i1_array(out,"p0",p0);gpu_paint_i1_array(out,"p1",p1);
    gpu_paint_i1_array(out,"dir",dir);gpu_paint_i1_array(out,"barycentric",bary);
}
template<class Stream,class Precision> inline void gpu_paint_i1_precision(Stream& out,const Precision& q)
{
    out << " precision_version=" << q.contract_version << " epsilon_abs=" << q.epsilon_abs
        << " quality_divisor=" << q.quality_divisor << " coverage_threshold=" << q.coverage_commit_threshold
        << " coverage_tie=" << q.coverage_tie_epsilon << " max_lod=" << q.max_lod
        << " max_cells=" << gpu_paint_i1_hex(q.max_cells).data();
}
template<class Stream,class Session> inline void gpu_paint_i1_session(Stream& out,const Session& s)
{
    const auto& p=s.resolved_path;const auto& m=s.transform_metric;
    out << " executor_stroke=" << gpu_paint_i1_hex(s.stroke_id).data()
        << " mesh_idx=" << s.mesh_idx
        << " mesh_revision=" << gpu_paint_i1_hex(s.mesh_revision).data()
        << " domain_revision=" << gpu_paint_i1_hex(s.domain_revision).data()
        << " base_commit=" << gpu_paint_i1_hex(s.base_commit_revision).data()
        << " accepted_sample_serial=" << gpu_paint_i1_hex(s.persistent_hierarchy_latest_accepted_sample_serial).data()
        << " working_update_serial=" << gpu_paint_i1_hex(s.persistent_hierarchy_update_serial).data()
        << " working_operation=" << unsigned(s.working_operation)
        << " path_version=" << p.contract_version << " path_precision=" << unsigned(p.precision)
        << " path_domain=" << unsigned(p.domain) << " path_topology=" << unsigned(p.topology)
        << " path_coverage=" << unsigned(p.coverage) << " path_commit=" << unsigned(p.commit)
        << " path_readback=" << unsigned(p.readback) << " path_render=" << unsigned(p.render)
        << " path_rollout=" << unsigned(p.rollout_stage) << " path_annotation=" << unsigned(p.annotation_target)
        << " path_preview=" << int(p.gpu_preview_enabled) << " path_downgraded=" << int(p.downgraded)
        << " path_fallback=" << unsigned(p.fallback_reason);
    gpu_paint_i1_precision(out,s.precision_contract);
    out << " metric_valid=" << int(m.valid) << " metric_sigma_min=" << m.min_singular_value;
    std::array<double,9> linear{},inverse{},normal{};
    for(size_t r=0u;r<3u;++r)for(size_t c=0u;c<3u;++c){
        linear[3u*r+c]=m.local_to_world_linear(r,c);inverse[3u*r+c]=m.world_to_local_linear(r,c);
        normal[3u*r+c]=m.local_to_world_normal(r,c);
    }
    gpu_paint_i1_array(out,"metric_linear",linear);gpu_paint_i1_array(out,"metric_inverse",inverse);
    gpu_paint_i1_array(out,"metric_normal",normal);
    const auto& b=s.authority_page_baseline;
    out << " predecessor_available=" << int(b.valid());
    if(b.valid()){
        const auto& i=b.semantic_identity;
        out << " predecessor_version=" << b.version << " predecessor_default=" << unsigned(b.default_state)
            << " predecessor_roots=" << gpu_paint_i1_hex(b.root_count).data()
            << " predecessor_mesh=" << gpu_paint_i1_hex(b.revision.mesh_revision).data()
            << " predecessor_domain=" << gpu_paint_i1_hex(b.revision.domain_revision).data()
            << " predecessor_commit=" << gpu_paint_i1_hex(b.revision.commit_revision).data()
            << " predecessor_stroke=" << gpu_paint_i1_hex(b.revision.stroke_id).data()
            << " page_version=" << i.version << " page_roots=" << gpu_paint_i1_hex(i.root_count).data()
            << " page_default=" << i.default_state << " page_chunk_roots=" << gpu_paint_i1_hex(i.chunk_roots).data()
            << " page_nodes=" << gpu_paint_i1_hex(i.logical_node_count).data()
            << " page_visible=" << gpu_paint_i1_hex(i.visible_hash).data()
            << " page_structure=" << gpu_paint_i1_hex(i.structure_hash).data();
    }
}
// Queue acceptance and executor records are separate, joined by actual qid.
// No polygon/context is retained in GpuPaintQueuedStroke or the session.
template<class Sample,class Precision> inline void gpu_paint_i1_queue_accepted(uint64_t queue_id,
    uint64_t ordinal,const Sample& sample,const Precision& precision,const GpuPaintAcceptedHeightContext& context) noexcept
{
    if(!gpu_paint_i1_opted_in() || sample.cursor_type!=TriangleSelector::HEIGHT_RANGE)return;
    PaintProfiling::log_info([&](auto& out){out.imbue(std::locale::classic());out << "native_pid=" << gpu_paint_i1_hex(PaintProfiling::process_id()).data() << ' ';
        out << std::setprecision(std::numeric_limits<double>::max_digits10)
            << "phase=gpu_paint_height_accepted_v2 event=queue_accepted schema=accepted_height_input_v2"
            << " status=unavailable reason=qualified_join_required"
            << " queue_id=" << gpu_paint_i1_hex(queue_id).data() << " queue_sample_ordinal=" << gpu_paint_i1_hex(ordinal).data();
        gpu_paint_i1_sample(out,sample);gpu_paint_i1_precision(out,precision);gpu_paint_i1_context(out,&context);
        out << " precision_source=frozen_queue resolved_path_available=0 I1_verified=0";
    });
}
template<class Session,class Transform> inline void gpu_paint_i1_executor(const Session& s,uint64_t queue_id,
    uint64_t preview_owner,uint64_t queue_count,uint64_t executor_instance,
    const Transform& frozen_cursor_lt,const Transform& guarded_model_lt) noexcept
{
    if(!gpu_paint_i1_opted_in())return;
    PaintProfiling::log_info([&](auto& out){out.imbue(std::locale::classic());out << "native_pid=" << gpu_paint_i1_hex(PaintProfiling::process_id()).data() << ' ';
        out << std::setprecision(std::numeric_limits<double>::max_digits10)
            << "phase=gpu_paint_height_accepted_v2 event=executor schema=accepted_height_input_v2 status=unavailable"
            << " queue_id=" << gpu_paint_i1_hex(queue_id).data() << " preview_owner=" << gpu_paint_i1_hex(preview_owner).data()
            << " queue_sample_count=" << gpu_paint_i1_hex(queue_count).data()
            << " executor_instance=" << gpu_paint_i1_hex(executor_instance).data()
            << " precision_source=actual_session_after_queue_override"
            << " executor_lt_contract=queued_dual_lt_v1"
            << " cursor_lt_source=actual_frozen_stroke_transform"
            << " model_lt_source=existing_current_transform_guard_time"
            << " builder_metric_source=actual_session_transform_metric"
            << " lt_guard_policy=production_isApprox_1e-10_not_exact_equality";
        // These are existing executor locals, not a new transform calculation.
        // The builder uses s.transform_metric; the selector uses frozen_cursor_lt.
        // A reader must not infer exact equality from the production guard.
        std::array<double,16> cursor_lt{},model_lt{};
        for(size_t r=0u;r<4u;++r)for(size_t c=0u;c<4u;++c){
            cursor_lt[4u*r+c]=frozen_cursor_lt.matrix()(r,c);
            model_lt[4u*r+c]=guarded_model_lt.matrix()(r,c);
        }
        gpu_paint_i1_array(out,"executor_frozen_cursor_lt4x4_row_major",cursor_lt);
        gpu_paint_i1_array(out,"executor_guarded_model_lt4x4_row_major",model_lt);
        gpu_paint_i1_session(out,s);out << " I1_verified=0";
    });
}
template<class Session,class Sample> inline void gpu_paint_i1_accepted(const Session& s,const Sample& sample,
    bool reused,const GpuPaintAcceptedHeightContext* context,uint64_t queue_id=0u,uint64_t queue_ordinal=0u) noexcept
{
    if(!gpu_paint_i1_opted_in() || sample.cursor_type!=TriangleSelector::HEIGHT_RANGE)return;
    const uint64_t replay=s.cpu_replay_samples.size();
    if(s.height_reused_sample_count>UINT64_MAX-replay)return;
    const uint64_t accepted=replay+s.height_reused_sample_count;
    PaintProfiling::log_info([&](auto& out){out.imbue(std::locale::classic());out << "native_pid=" << gpu_paint_i1_hex(PaintProfiling::process_id()).data() << ' ';
        out << std::setprecision(std::numeric_limits<double>::max_digits10)
            << "phase=gpu_paint_height_accepted_v2 event=accepted schema=accepted_height_input_v2"
            << " status=unavailable reason=qualified_join_required"
            << " accepted_ordinal=" << gpu_paint_i1_hex(accepted).data()
            << " replay_hash=" << gpu_paint_i1_hex(s.replay_input_hash).data()
            << " replay_count=" << gpu_paint_i1_hex(replay).data()
            << " reused_count=" << gpu_paint_i1_hex(s.height_reused_sample_count).data()
            << " reused=" << int(reused) << " queue_link_available=" << int(queue_id!=0u);
        if(queue_id)out << " queue_id=" << gpu_paint_i1_hex(queue_id).data()
            << " queue_sample_ordinal=" << gpu_paint_i1_hex(queue_ordinal).data();
        gpu_paint_i1_sample(out,sample);gpu_paint_i1_session(out,s);gpu_paint_i1_context(out,context);
        out << " predecessor_relation_record_required=1 bed_legal_proof_required=1 builder_record_required=1"
            << " I1_verified=0 acceptance_complete=0";
    });
}
template<class Session> inline void gpu_paint_i1_adopt(const Session& s,uint64_t queue_id,uint64_t preview_owner,
    bool original_authority_stroke) noexcept
{
    if(!gpu_paint_i1_opted_in() || s.cpu_replay_samples.empty() ||
        s.cpu_replay_samples.front().cursor_type!=TriangleSelector::HEIGHT_RANGE)return;
    PaintProfiling::log_info([&](auto& out){out.imbue(std::locale::classic());out << "native_pid=" << gpu_paint_i1_hex(PaintProfiling::process_id()).data() << ' ';out << "phase=gpu_paint_height_accepted_v2 event=adopted_direct"
        << " schema=accepted_height_input_v2 status=unavailable original_authority_stroke=" << int(original_authority_stroke)
        << " origin_policy=reference_existing_direct_raw_rows"
        << " executor_stroke=" << gpu_paint_i1_hex(s.stroke_id).data()
        << " queue_id=" << gpu_paint_i1_hex(queue_id).data() << " preview_owner=" << gpu_paint_i1_hex(preview_owner).data()
        << " replay_count=" << gpu_paint_i1_hex(s.cpu_replay_samples.size()).data()
        << " reused_count=" << gpu_paint_i1_hex(s.height_reused_sample_count).data()
        << " replay_hash=" << gpu_paint_i1_hex(s.replay_input_hash).data() << " context_recaptured=0 I1_verified=0";});
}
template<class Session> inline void gpu_paint_i1_finish(const Session& s) noexcept
{
    if(!gpu_paint_i1_opted_in() || s.cpu_replay_samples.empty() ||
        s.cpu_replay_samples.front().cursor_type!=TriangleSelector::HEIGHT_RANGE)return;
    const uint64_t replay=s.cpu_replay_samples.size();
    if(s.height_reused_sample_count>UINT64_MAX-replay)return;
    PaintProfiling::log_info([&](auto& out){out.imbue(std::locale::classic());out << "native_pid=" << gpu_paint_i1_hex(PaintProfiling::process_id()).data() << ' ';out << "phase=gpu_paint_height_accepted_v2 event=before_reset"
        << " schema=accepted_height_input_v2 status=unavailable executor_stroke=" << gpu_paint_i1_hex(s.stroke_id).data()
        << " final_accepted_count=" << gpu_paint_i1_hex(replay+s.height_reused_sample_count).data()
        << " final_replay_count=" << gpu_paint_i1_hex(replay).data()
        << " final_reused_count=" << gpu_paint_i1_hex(s.height_reused_sample_count).data()
        << " final_replay_hash=" << gpu_paint_i1_hex(s.replay_input_hash).data()
        << " terminal_commit_not_implied=1 I1_verified=0 acceptance_complete=0";});
}
} // namespace Slic3r::GUI
