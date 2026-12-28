// Actual Height-builder -> admitted wire observations. No input reconstruction.
#pragma once
#include "AcceptedHeightInput.hpp"
#include "PersistentHierarchyWorking.hpp"

namespace Slic3r::GUI {
struct GpuPaintAcceptedHeightBuilderSnapshot {
    GpuPaintSparseFixedPointContract fixed_point;
    GpuPaintSparseCoverageContract coverage;
    uint32_t source_facets = 0u;
    uint32_t selected_roots = 0u;
    uint64_t segment_roots = 0u;
    uint64_t source_mesh_owner = 0u, source_tree_owner = 0u;
    uint64_t wire_segments_before = 0u;
    uint64_t wire_roots_before = 0u;
    bool observed = false;
};
static_assert(std::is_trivially_copyable_v<GpuPaintAcceptedHeightBuilderSnapshot>);
static_assert(sizeof(GpuPaintAcceptedHeightBuilderSnapshot) <= 192u);

template<class Sample, class Segment, class Report, class Wire, class Resources>
inline GpuPaintAcceptedHeightBuilderSnapshot gpu_paint_i1_capture_height_builder(
    const Sample& sample, const Segment& segment, const Report& report,
    const Wire& wire, const Resources& resources) noexcept
{
    GpuPaintAcceptedHeightBuilderSnapshot value;
    if (!gpu_paint_i1_opted_in() || sample.region ||
        sample.cursor_type != TriangleSelector::HEIGHT_RANGE) return value;
    // Caller is strictly after the real builder returned Success, before move.
    value.fixed_point = segment.fixed_point;
    value.coverage = segment.coverage;
    value.source_facets = report.source_facet_count;
    value.selected_roots = report.fixed_root_count;
    value.segment_roots = segment.height_roots.size();
    value.source_mesh_owner = uint64_t(reinterpret_cast<uintptr_t>(resources.cpu_mesh));
    value.source_tree_owner = uint64_t(reinterpret_cast<uintptr_t>(resources.cpu_chunk_tree));
    value.wire_segments_before = wire.segments.size();
    value.wire_roots_before = wire.roots.size();
    value.observed = true;
    return value;
}

template<class Session, class Sample, class Dispatch>
inline void gpu_paint_i1_height_builder_admitted(
    const Session& session, const Sample& sample, const Dispatch& result,
    const GpuPaintAcceptedHeightBuilderSnapshot& value) noexcept
{
    if (!value.observed || !result.hierarchy_accepted ||
        !gpu_paint_i1_opted_in()) return;
    const auto& wire = session.persistent_hierarchy_latest_working_wire;
    const auto& fp = value.fixed_point;
    const auto& coverage = value.coverage;
    const uint64_t replay = session.cpu_replay_samples.size();
    if (session.height_reused_sample_count >= UINT64_MAX - replay) return;
    const uint64_t proposed_ordinal = replay + session.height_reused_sample_count + 1u;
    const bool sizes_match = wire.segments.size() > value.wire_segments_before &&
        wire.roots.size() >= value.wire_roots_before &&
        wire.roots.size() - value.wire_roots_before == value.segment_roots &&
        value.segment_roots == value.selected_roots &&
        wire.segments.size() <= UINT32_MAX;
    uint64_t wire_hash = 0u;
    const bool hash_available = sizes_match &&
        gpu_paint_persistent_hierarchy_working_wire_cached_prefix_hash(
            wire, uint32_t(wire.segments.size()), wire_hash);
    const auto* first = sizes_match ? &wire.segments[size_t(value.wire_segments_before)] : nullptr;
    const auto* last = sizes_match ? &wire.segments.back() : nullptr;
    const auto matches = [&](const auto* descriptor) {
        return descriptor && descriptor->operation == uint32_t(GpuPaintWorkingOperation::HeightRange) &&
            descriptor->relation_dimensions == fp.relation_dimensions && descriptor->brush_end_q == fp.brush_end_q &&
            descriptor->inside_radius_q == fp.inside_radius_q && descriptor->outside_radius_q == fp.outside_radius_q &&
            descriptor->precision_edge_limit_q == fp.precision_edge_limit_q && descriptor->max_lod == fp.max_lod &&
            descriptor->inside_proof_enabled == fp.inside_proof_enabled && descriptor->sample_count == coverage.sample_count &&
            descriptor->coverage_radius_q == coverage.coverage_radius_q &&
            descriptor->categorical_threshold_u16 == coverage.categorical_threshold_u16 &&
            descriptor->target_state == sample.state_value && descriptor->reserved2 == 0u;
    };
    const auto& append = session.persistent_hierarchy_working_wire_append_state;
    const bool append_contract_matches = append.initialized &&
        append.source_facet_count == value.source_facets &&
        append.coverage_pattern_version == coverage.pattern_version &&
        append.coverage_sample_count == coverage.sample_count &&
        append.coverage_threshold_u16 == coverage.categorical_threshold_u16 &&
        append.max_lod == fp.max_lod;
    const bool contract_available = hash_available && append_contract_matches && matches(first) && matches(last);
    PaintProfiling::log_info([&](auto& out) {
        out.imbue(std::locale::classic());
        out << std::setprecision(std::numeric_limits<double>::max_digits10)
            << "phase=gpu_paint_height_accepted_v2 event=builder_admitted schema=accepted_height_input_v2"
            << " native_pid=" << gpu_paint_i1_hex(PaintProfiling::process_id()).data()
            << " status=" << (contract_available ? "available" : "unavailable")
            << " builder_input_available=" << int(contract_available)
            << " builder_source=actual_height_builder_success_then_complete_wire_append"
            << " builder_reference_serial=" << gpu_paint_i1_hex(result.accepted_serial).data()
            << " accepted_ordinal=" << gpu_paint_i1_hex(proposed_ordinal).data()
            << " replay_count_before=" << gpu_paint_i1_hex(replay).data()
            << " reused_count_before=" << gpu_paint_i1_hex(session.height_reused_sample_count).data()
            << " replay_hash_before=" << gpu_paint_i1_hex(session.replay_input_hash).data()
            << " executor_stroke=" << gpu_paint_i1_hex(session.stroke_id).data()
            << " mesh_idx=" << session.mesh_idx
            << " mesh_revision=" << gpu_paint_i1_hex(session.mesh_revision).data()
            << " domain_revision=" << gpu_paint_i1_hex(session.domain_revision).data()
            << " base_commit=" << gpu_paint_i1_hex(session.base_commit_revision).data()
            << " working_update_serial=" << gpu_paint_i1_hex(session.persistent_hierarchy_update_serial).data()
            << " working_operation=" << unsigned(session.working_operation)
            << " actual_source_root_count=" << gpu_paint_i1_hex(value.source_facets).data()
            << " selected_root_count=" << gpu_paint_i1_hex(value.selected_roots).data()
            << " actual_segment_root_count=" << gpu_paint_i1_hex(value.segment_roots).data()
            << " source_mesh_owner=" << gpu_paint_i1_hex(value.source_mesh_owner).data()
            << " source_tree_owner=" << gpu_paint_i1_hex(value.source_tree_owner).data()
            << " quantum_world=" << fp.quantum_world
            << " relation_dimensions=" << fp.relation_dimensions
            << " brush_end_q=" << fp.brush_end_q
            << " inside_radius_q=" << fp.inside_radius_q
            << " outside_radius_q=" << fp.outside_radius_q
            << " coverage_radius_q=" << coverage.coverage_radius_q
            << " precision_edge_limit_q=" << fp.precision_edge_limit_q
            << " coordinate_error_q=" << fp.coordinate_error_q
            << " inside_proof_enabled=" << fp.inside_proof_enabled
            << " max_lod=" << fp.max_lod
            << " source_root_level=0 source_root_level_source=canonical_source_facet_root_abi"
            << " coverage_pattern_version=" << coverage.pattern_version
            << " coverage_sample_count=" << coverage.sample_count
            << " categorical_threshold_u16=" << coverage.categorical_threshold_u16
            << " boundary_precision_metric_version=" << kGpuPaintSparseBoundaryPrecisionMetricVersion
            << " wire_abi_version=" << wire.abi_version
            << " wire_target_state=" << wire.target_state
            << " wire_segments_before=" << gpu_paint_i1_hex(value.wire_segments_before).data()
            << " wire_roots_before=" << gpu_paint_i1_hex(value.wire_roots_before).data()
            << " wire_segments_after=" << gpu_paint_i1_hex(wire.segments.size()).data()
            << " wire_roots_after=" << gpu_paint_i1_hex(wire.roots.size()).data()
            << " wire_initial_frontier_count=" << gpu_paint_i1_hex(wire.initial_frontier_count()).data()
            << " wire_compacted_segment_count=" << gpu_paint_i1_hex(session.persistent_hierarchy_compacted_segment_count).data()
            << " wire_compaction_count=" << session.persistent_hierarchy_wire_compaction_count
            << " wire_hash_available=" << int(hash_available)
            << " wire_append_contract_matches=" << int(append_contract_matches)
            << " wire_append_source_root_count=" << gpu_paint_i1_hex(append.source_facet_count).data()
            << " wire_hash_source=existing_O1_append_cache";
        if (hash_available) out << " wire_prefix_hash=" << gpu_paint_i1_hex(wire_hash).data();
        if (first && last) out << " first_new_descriptor_root_offset=" << first->root_offset
            << " first_new_descriptor_root_count=" << first->root_count
            << " first_new_descriptor_error_bound_u16=" << first->error_bound_u16
            << " last_new_descriptor_root_offset=" << last->root_offset
            << " last_new_descriptor_root_count=" << last->root_count
            << " last_new_descriptor_error_bound_u16=" << last->error_bound_u16;
        gpu_paint_i1_sample(out, sample);
        out << " sample_acceptance_required=1 committed_value_not_implied=1 I1_verified=0 acceptance_complete=0";
    });
}

template<class Session, class Sample>
inline void gpu_paint_i1_height_builder_reuse(const Session& session, const Sample& sample) noexcept
{
    if (!gpu_paint_i1_opted_in() || sample.cursor_type != TriangleSelector::HEIGHT_RANGE ||
        sample.region) return;
    const uint64_t replay = session.cpu_replay_samples.size();
    if (session.height_reused_sample_count > UINT64_MAX - replay) return;
    PaintProfiling::log_info([&](auto& out) {
        out.imbue(std::locale::classic());
        out << std::setprecision(std::numeric_limits<double>::max_digits10)
            << "phase=gpu_paint_height_accepted_v2 event=builder_reused schema=accepted_height_input_v2"
            << " native_pid=" << gpu_paint_i1_hex(PaintProfiling::process_id()).data()
            << " status=unavailable builder_input_available=0"
            << " builder_link_available=" << int(session.persistent_hierarchy_latest_accepted_sample_serial != 0u)
            << " builder_reference_serial=" << gpu_paint_i1_hex(session.persistent_hierarchy_latest_accepted_sample_serial).data()
            << " executor_stroke=" << gpu_paint_i1_hex(session.stroke_id).data()
            << " accepted_ordinal=" << gpu_paint_i1_hex(replay + session.height_reused_sample_count).data()
            << " replay_count=" << gpu_paint_i1_hex(replay).data()
            << " reused_count=" << gpu_paint_i1_hex(session.height_reused_sample_count).data()
            << " replay_hash=" << gpu_paint_i1_hex(session.replay_input_hash).data()
            << " reuse_predicate=actual_gpu_paint_height_samples_equivalent"
            << " new_builder_invocations=0 new_wire_records=0 origin_record_required=1 required_origin_event=builder_admitted";
        gpu_paint_i1_sample(out, sample);
        out << " I1_verified=0 acceptance_complete=0";
    });
}
} // namespace Slic3r::GUI
