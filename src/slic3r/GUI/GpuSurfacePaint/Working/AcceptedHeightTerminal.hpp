// Actual installed Page lineage before cleanup. Does not certify finalization.
#pragma once
#include "AcceptedHeightInput.hpp"
#include "PersistentHierarchyWorking.hpp"
#include "../Authority/CanonicalStoreValue.hpp"
#include "../Rendering/PageDisplayLeaseState.hpp"
#include "../Rendering/PagedStoreResidency.hpp"

namespace Slic3r::GUI {
// Scalar annotation cache epoch only; no token hash, owner or Published claim.
template<class Stream,class Resources>
inline bool gpu_paint_i1_history_annotation_cache(Stream& out,const Resources& resources,
    uint64_t actual_volume,uint64_t actual_annotation_timestamp)
{
    const bool valid=resources.authority_annotation_token_valid &&
        resources.authority_annotation_token!=0u &&
        resources.authority_annotation_token_volume_id==actual_volume &&
        resources.model_annotation_timestamp!=0u &&
        resources.model_annotation_timestamp==actual_annotation_timestamp;
    out << " i1_annotation_cache_observed=1 i1_annotation_cache_valid=" << int(valid);
    if(valid)out << " i1_annotation_cache_token=" << gpu_paint_i1_hex(resources.authority_annotation_token).data()
        << " i1_annotation_cache_volume=" << gpu_paint_i1_hex(resources.authority_annotation_token_volume_id).data()
        << " i1_annotation_cache_commit=" << gpu_paint_i1_hex(resources.authority_annotation_token_commit_revision).data()
        << " i1_annotation_cache_timestamp=" << gpu_paint_i1_hex(resources.model_annotation_timestamp).data();
    return valid;
}

template<class Stream, class Identity>
inline void gpu_paint_i1_terminal_page_identity(Stream& out, const char* prefix, const Identity& value)
{
    out << ' ' << prefix << "_version=" << value.version
        << ' ' << prefix << "_roots=" << gpu_paint_i1_hex(value.root_count).data()
        << ' ' << prefix << "_default=" << value.default_state
        << ' ' << prefix << "_chunk_roots=" << gpu_paint_i1_hex(value.chunk_roots).data()
        << ' ' << prefix << "_nodes=" << gpu_paint_i1_hex(value.logical_node_count).data()
        << ' ' << prefix << "_visible=" << gpu_paint_i1_hex(value.visible_hash).data()
        << ' ' << prefix << "_structure=" << gpu_paint_i1_hex(value.structure_hash).data();
}
template<class Stream, class Baseline>
inline void gpu_paint_i1_terminal_baseline(Stream& out, const char* prefix, const Baseline& value)
{
    out << ' ' << prefix << "_baseline_version=" << value.version
        << ' ' << prefix << "_mesh=" << gpu_paint_i1_hex(value.revision.mesh_revision).data()
        << ' ' << prefix << "_domain=" << gpu_paint_i1_hex(value.revision.domain_revision).data()
        << ' ' << prefix << "_commit=" << gpu_paint_i1_hex(value.revision.commit_revision).data()
        << ' ' << prefix << "_stroke=" << gpu_paint_i1_hex(value.revision.stroke_id).data()
        << ' ' << prefix << "_root_count=" << gpu_paint_i1_hex(value.root_count).data()
        << ' ' << prefix << "_default_state=" << unsigned(value.default_state)
        << ' ' << prefix << "_page_authority=" << int(value.page_authority)
        << ' ' << prefix << "_compatibility_identity_available=" << int(value.compatibility_identity_available)
        << ' ' << prefix << "_cpu_store_fallback_available=" << int(value.cpu_store_fallback_available)
        << ' ' << prefix << "_archive_owner=" << gpu_paint_i1_hex(uint64_t(reinterpret_cast<uintptr_t>(value.archive.get()))).data()
        << ' ' << prefix << "_receipt_owner=" << gpu_paint_i1_hex(uint64_t(reinterpret_cast<uintptr_t>(value.receipt.get()))).data()
        << ' ' << prefix << "_canonical_source_owner=" << gpu_paint_i1_hex(uint64_t(reinterpret_cast<uintptr_t>(value.canonical_source.get()))).data();
    gpu_paint_i1_terminal_page_identity(out, prefix, value.semantic_identity);
}

template<class Model, class Object, class Volume, class Resources, class Session, class Queue>
inline void gpu_paint_i1_terminal_page_installed(const Model& model, const Object& object,
    const Volume& volume, const Resources& resources, const Session& session, const Queue& queue,
    const GpuPaintCanonicalPageBaseline& target, GpuPaintAnnotationTarget annotation_target,
    uint64_t finalization_stroke, uint64_t expected_serial,
    uint64_t history_project, uint64_t history_object, uint64_t history_volume,
    uint64_t application_snapshot, bool no_change, bool page_publication_flag) noexcept
{
    if (!gpu_paint_i1_opted_in() || session.working_operation != GpuPaintWorkingOperation::HeightRange) return;
    try {
        const uint64_t replay = session.cpu_replay_samples.size();
        if (replay == 0u || session.height_reused_sample_count > UINT64_MAX - replay) return;
        const uint64_t accepted_count = replay + session.height_reused_sample_count;
        const auto& predecessor = session.authority_page_baseline;
        const auto* render = resources.render_mesh_resources;
        const auto residency = render ? render->paged_store_residency : nullptr;
        const auto owner = residency ? residency->canonical_store_owner() : nullptr;
        const auto& annotation = volume.surface_paint_annotation(annotation_target);
        const bool source_matches = object.get_model() == &model && model.id().id == history_project &&
            object.id().id == history_object && volume.id().id == history_volume &&
            resources.cpu_mesh == &volume.mesh() && resources.source_facet_count == volume.mesh().its.indices.size() &&
            resources.mesh_revision == session.mesh_revision && resources.domain_revision == session.domain_revision &&
            resources.authority_mesh_identity.get() == &volume.mesh() && resources.authority_mesh_hash_valid &&
            resources.authority_mesh_hash != 0u && resources.authority_mesh_hash_volume_id == volume.id().id &&
            resources.authority_mesh_hash_mesh_revision == session.mesh_revision;
        const bool installed = owner && residency && !owner->page_authority_circuit_broken() &&
            residency->status() == GpuPaintPagedStoreResidencyStatus::Ready &&
            render->page_authority_residency_pending == nullptr &&
            target.valid() && predecessor.valid() &&
            GpuPaintPageDisplayLeaseState::same_baseline(target, residency->page_baseline()) &&
            GpuPaintPageDisplayLeaseState::same_baseline(target, owner->current_page_baseline());
        const bool serials_match = session.active && finalization_stroke == session.stroke_id &&
            expected_serial != 0u && expected_serial == session.persistent_hierarchy_update_serial &&
            expected_serial == session.persistent_hierarchy_latest_accepted_sample_serial &&
            session.persistent_hierarchy_latest_ready_serial >= expected_serial &&
            !session.persistent_hierarchy_working_failed && !session.persistent_hierarchy_terminal_page_failed;
        const bool receipt_matches = no_change ?
            (session.persistent_hierarchy_terminal_page_no_change &&
             GpuPaintPageDisplayLeaseState::same_baseline(predecessor,target)) :
            (page_publication_flag && target.page_authority && target.receipt &&
             target.revision.mesh_revision == session.mesh_revision && target.revision.domain_revision == session.domain_revision &&
             session.base_commit_revision != UINT64_MAX && target.revision.commit_revision == session.base_commit_revision + 1u &&
             target.revision.stroke_id == session.stroke_id &&
             target.receipt->base_commit_revision() == session.base_commit_revision &&
             target.receipt->working_update_serial() == expected_serial &&
             target.receipt->predecessor_page_semantic_identity() == predecessor.semantic_identity &&
             session.persistent_hierarchy_latest_commit_qualified_serial == expected_serial);
        const bool queue_present = queue.executing != 0u;
        const auto* front = queue_present && !queue.pending.empty() ? queue.pending.front().get() : nullptr;
        const bool queue_matches = !queue_present || (front && front->id == queue.executing &&
            front->preview_owner_stroke_id == session.stroke_id && front->object_id == object.id().id &&
            front->volume_id == volume.id().id && front->mesh_idx == session.mesh_idx && front->mesh_revision == session.mesh_revision);
        const bool available = source_matches && installed && serials_match && receipt_matches && queue_matches;
        const bool token_observed = resources.authority_annotation_token_valid &&
            resources.authority_annotation_token_volume_id == volume.id().id &&
            resources.authority_annotation_token_commit_revision == session.base_commit_revision &&
            resources.model_annotation_timestamp != 0u && resources.model_annotation_timestamp == annotation.timestamp();
        PaintProfiling::log_info([&](auto& out) {
            out.imbue(std::locale::classic());
            out << "phase=gpu_paint_height_accepted_v2 event=terminal_page_installed schema=accepted_height_input_v2"
                << " native_pid=" << gpu_paint_i1_hex(PaintProfiling::process_id()).data()
                << " status=" << (available ? "available" : "unavailable")
                << " installed_page_lineage_available=" << int(available)
                << " route=" << (no_change ? "actual_no_change_current_page" : "actual_installed_page_authority")
                << " finalization_history_scene_required=1 business_completion_not_implied=1"
                << " executor_stroke=" << gpu_paint_i1_hex(session.stroke_id).data()
                << " finalization_stroke=" << gpu_paint_i1_hex(finalization_stroke).data()
                << " expected_serial=" << gpu_paint_i1_hex(expected_serial).data()
                << " accepted_serial=" << gpu_paint_i1_hex(session.persistent_hierarchy_latest_accepted_sample_serial).data()
                << " working_update_serial=" << gpu_paint_i1_hex(session.persistent_hierarchy_update_serial).data()
                << " ready_serial=" << gpu_paint_i1_hex(session.persistent_hierarchy_latest_ready_serial).data()
                << " commit_qualified_serial=" << gpu_paint_i1_hex(session.persistent_hierarchy_latest_commit_qualified_serial).data()
                << " final_accepted_ordinal=" << gpu_paint_i1_hex(accepted_count).data()
                << " final_replay_count=" << gpu_paint_i1_hex(replay).data()
                << " final_reused_count=" << gpu_paint_i1_hex(session.height_reused_sample_count).data()
                << " final_replay_hash=" << gpu_paint_i1_hex(session.replay_input_hash).data()
                << " target_state=" << session.cpu_replay_samples.front().state_value
                << " mesh_idx=" << session.mesh_idx
                << " project=" << gpu_paint_i1_hex(model.id().id).data()
                << " object=" << gpu_paint_i1_hex(object.id().id).data()
                << " volume=" << gpu_paint_i1_hex(volume.id().id).data()
                << " source_mesh_owner=" << gpu_paint_i1_hex(uint64_t(reinterpret_cast<uintptr_t>(resources.cpu_mesh))).data()
                << " source_tree_owner=" << gpu_paint_i1_hex(uint64_t(reinterpret_cast<uintptr_t>(resources.cpu_chunk_tree))).data()
                << " source_facets=" << gpu_paint_i1_hex(resources.source_facet_count).data()
                << " source_hash_available=" << int(source_matches)
                << " annotation_target=" << unsigned(annotation_target)
                << " terminal_annotation_id=" << gpu_paint_i1_hex(annotation.id().id).data()
                << " terminal_annotation_timestamp=" << gpu_paint_i1_hex(annotation.timestamp()).data()
                << " terminal_annotation_empty=" << int(annotation.empty())
                << " cached_model_token_available=" << int(token_observed)
                << " same_actual_source=" << int(source_matches) << " same_actual_installed_page=" << int(installed)
                << " serials_match=" << int(serials_match) << " receipt_lineage_matches=" << int(receipt_matches)
                << " queue_link_available=" << int(queue_present && queue_matches)
                << " queue_identity_matches=" << int(queue_matches)
                << " no_change=" << int(no_change) << " new_page_revision=" << int(!no_change)
                << " actual_page_publication_flag=" << int(page_publication_flag)
                << " application_snapshot_at_install=" << gpu_paint_i1_hex(application_snapshot).data();
            if (source_matches) out << " source_mesh_hash=" << gpu_paint_i1_hex(resources.authority_mesh_hash).data();
            if (owner) out << " page_owner=" << gpu_paint_i1_hex(uint64_t(reinterpret_cast<uintptr_t>(owner.get()))).data();
            if (token_observed) out << " cached_model_token=" << gpu_paint_i1_hex(resources.authority_annotation_token).data()
                << " cached_token_commit=" << gpu_paint_i1_hex(resources.authority_annotation_token_commit_revision).data();
            if (front && queue_matches) out << " queue_id=" << gpu_paint_i1_hex(front->id).data()
                << " preview_owner=" << gpu_paint_i1_hex(front->preview_owner_stroke_id).data()
                << " original_authority_stroke=" << int(front->original_authority_stroke)
                << " queue_input_count=" << gpu_paint_i1_hex(front->samples.size()).data()
                << " queue_next_sample=" << gpu_paint_i1_hex(front->next_sample).data();
            gpu_paint_i1_terminal_baseline(out,"predecessor",predecessor);
            gpu_paint_i1_terminal_baseline(out,"target",target);
            out << " new_receipt_available=" << int(!no_change && target.receipt != nullptr);
            if (!no_change && target.receipt) {
                out << " receipt_version=" << target.receipt->version()
                    << " receipt_provenance=" << unsigned(target.receipt->provenance())
                    << " receipt_base_commit=" << gpu_paint_i1_hex(target.receipt->base_commit_revision()).data()
                    << " receipt_working_serial=" << gpu_paint_i1_hex(target.receipt->working_update_serial()).data()
                    << " receipt_target_mesh=" << gpu_paint_i1_hex(target.receipt->revision().mesh_revision).data()
                    << " receipt_target_domain=" << gpu_paint_i1_hex(target.receipt->revision().domain_revision).data()
                    << " receipt_target_commit=" << gpu_paint_i1_hex(target.receipt->revision().commit_revision).data()
                    << " receipt_target_stroke=" << gpu_paint_i1_hex(target.receipt->revision().stroke_id).data();
                gpu_paint_i1_terminal_page_identity(out,"receipt_predecessor",target.receipt->predecessor_page_semantic_identity());
            }
            out << " before_reset_required=1 actual_finalization_complete_required=1 I1_verified=0 acceptance_complete=0";
        });
    } catch (...) {
        // Missing evidence cannot affect the actual installed paint value.
    }
}
} // namespace Slic3r::GUI
