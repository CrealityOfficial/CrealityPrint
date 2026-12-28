#include "slic3r/GUI/Gizmos/GLGizmoPainterBase.hpp"
#include "slic3r/GUI/Gizmos/GLGizmosCommon.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Selection.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/Utils/UndoRedo.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/PaintProfiling.hpp"
#include "../Rendering/PagedStoreResidency.hpp"
#include "MultipartHeight.hpp"
#include "../Policy/MemoryBudget.hpp"

namespace Slic3r::GUI {

uint64_t GLGizmoPainterBase::gpu_height_sibling_bytes(size_t current) const
{
    // The active part accounts for its own source, scratch and pending
    // display. Each sibling can still have both the old and the new image.
    const auto* group = !m_gpu_paint_queue.pending.empty() ?
        m_gpu_paint_queue.pending.front()->multipart.get() : nullptr;
    uint64_t bytes = 0;
    for (size_t j = 0; j < m_gpu_paint_resources->mesh_count(); ++j) {
        const auto* mesh = m_gpu_paint_resources->mesh(int(j));
        if (!mesh || j == current) continue;
        if (mesh->paged_store_residency)
            bytes = gpu_paint_memory_add(bytes, mesh->paged_store_residency->resident_bytes());
        if (mesh->page_authority_residency_pending)
            bytes = gpu_paint_memory_add(bytes, mesh->page_authority_residency_pending->resident_bytes());
        if (group && j < group->parts.size() && group->parts[j].display)
            bytes = gpu_paint_memory_add(bytes, group->parts[j].display->resident_bytes());
    }
    return bytes;
}

bool GLGizmoPainterBase::prepare_gpu_height_part(GpuPaintQueuedStroke& input) try
{
    auto& group = *input.multipart;
    if (!m_parent.make_current_for_postinit()) {
        input.preparation_poll_after_us = PaintProfiling::timestamp_us() + uint64_t(kGpuPaintCpuWaitIntervalMs) * 1000u;
        schedule_gpu_paint_queue();
        return false;
    }
    const auto* object = m_c && m_c->selection_info() ? m_c->selection_info()->model_object() : nullptr;
    const int instance = m_parent.get_selection().get_instance_idx();
    if (!object || object->id().id != input.object_id || instance < 0 ||
        size_t(instance) >= object->instances.size() ||
        object->instances[instance]->id().id != group.instance_id ||
        !m_gpu_paint_resources || m_gpu_paint_resources->mesh_count() != group.parts.size()) {
        fail_gpu_paint_queue("height_object_changed");
        return false;
    }
    const auto* mi = object->instances[instance];
    // Recheck even the already computed parts before committing the group.
    size_t index = 0;
    for (const auto* volume : object->volumes) {
        if (!volume->is_model_part()) continue;
        const auto* mesh = m_gpu_paint_resources->mesh(int(index));
        if (index >= group.parts.size() || !mesh || group.parts[index].volume_id != volume->id().id ||
            group.parts[index].mesh_revision != mesh->mesh_revision) {
            fail_gpu_paint_queue("height_part_changed");
            return false;
        }
        Transform3d transform = mi->get_transformation().get_matrix() * volume->get_matrix();
        if (m_parent.get_canvas_type() == GLCanvas3D::CanvasAssembleView) {
            transform = mi->get_assemble_transformation().get_matrix() * volume->get_matrix();
            transform.translate(volume->get_transformation().get_offset() * (GLVolume::explosion_ratio - 1.0) +
                mi->get_offset_to_assembly() * (GLVolume::explosion_ratio - 1.0));
        }
        if (!transform.matrix().isApprox(group.parts[index++].transform.matrix(), 1e-10)) {
            fail_gpu_paint_queue("height_part_moved");
            return false;
        }
    }
    if (index != group.parts.size()) {
        fail_gpu_paint_queue("height_parts_missing");
        return false;
    }

    for (; group.index < group.parts.size(); ++group.index) {
        const auto& part = group.parts[group.index];
        auto local = std::make_unique<GpuPaintQueuedStroke>();
        for (const auto& sample : input.samples) {
            const double lower = GpuPaintMultipartHeight::lower_z(input, sample);
            if (part.intersects(lower, sample.radius))
                local->samples.push_back(part.project(sample, lower));
        }
        if (local->samples.empty()) continue;
        local->id = input.id;
        local->object_id = input.object_id;
        local->mesh_idx = int(group.index);
        local->volume_id = part.volume_id;
        local->mesh_revision = part.mesh_revision;
        local->transform = part.transform;
        local->clipping = part.clipping;
        local->camera = (part.transform.inverse() * (input.transform * input.camera.cast<double>())).cast<float>();
        local->precision = input.precision;
        local->target = input.target;
        local->cursor = input.cursor;
        local->radius = input.radius;
        local->triangle_splitting = input.triangle_splitting;
        local->sealed = true;
        group.job = std::move(local);
        return true;
    }
    commit_gpu_height_group(input);
    return false;
} catch (...) {
    fail_gpu_paint_queue("height_part_preparation");
    return false;
}

void GLGizmoPainterBase::finish_gpu_height_part(std::shared_ptr<const GpuPaintCanonicalPageReceipt> receipt)
{
    auto& queue = m_gpu_paint_queue;
    auto& group = *queue.pending.front()->multipart;
    auto& part = group.parts[group.index];
    if (receipt) {
        auto* render = m_gpu_paint_resources->mesh(int(group.index));
        part.display = std::move(render->page_authority_residency_pending);
        group.changed.push_back(part.volume_id);
        if (group.action.empty()) group.action = m_gpu_paint_finalization_action_name;
    }

    // Keep the parent input visible while retiring just this private scratch.
    accumulate_gpu_preview_stroke_profile(m_gpu_paint_stroke_session);
    cancel_gpu_paint_preview_stroke();
    reset_gpu_paint_finalization();
    if (m_paint_stroke_active) {
        m_stroke_profile.gpu_commit_route = GpuPaintCommitRoute::PageNative;
        group.gpu_samples += m_stroke_profile.gpu_stroke_sample_count;
        group.gpu_fallbacks += m_stroke_profile.gpu_fallback_count;
        finish_stroke_profile(receipt ? "height_part_prepared" : "height_part_unchanged", 0u);
    }
    group.job.reset();
    ++group.index;
    queue.executing = 0u;
    schedule_gpu_paint_queue();
    m_parent.set_as_dirty();
    m_parent.request_extra_frame();
}

void GLGizmoPainterBase::install_gpu_height_part(int index, uint64_t revision)
{
    auto* render = m_gpu_paint_resources->mesh(index);
    auto* resources = gpu_paint_stroke_mesh(index);
    auto* mirror = m_cpu_facet_state_mirror->mesh(index);
    resources->hierarchy_compatibility_materialization.request_cancel();
    resources->hierarchy_compatibility_materialization.reset();
    resources->hierarchy_compatibility_pending.reset();
    resources->hierarchy_compatibility_exact_autostart_pending = false;
    resources->hierarchy_compatibility_auto_publish_suppressed = false;
    if (m_gpu_paint_renderer) m_gpu_paint_renderer->release_page_height_snapshot(*render);
    mirror->commit_revision = revision;
    mirror->domain_cell_states_authoritative = false;
    render->uploaded_domain_cell_states_exact = false;
    gpu_paint_persistent_hierarchy_invalidate_renderer_qualification(render->persistent_hierarchy);
    gpu_paint_invalidate_committed_active_roots(*render);
    render->hover_frame_cache_valid = false;
    render->hover_frame_cache_adoption_receipt = {};
    if (resources->persistent_hierarchy_commit_handoff_pending)
        m_gpu_paint_stroke_pipeline->complete_persistent_hierarchy_commit_handoff(*resources);
    resources->preview_copy_required = true;
    resources->preview_matches_committed = false;
    resources->preview_commit_revision = 0u;
}

void GLGizmoPainterBase::commit_gpu_height_group(GpuPaintQueuedStroke& input)
{
    auto& group = *input.multipart;
    auto& queue = m_gpu_paint_queue;
    const auto id = input.id;
    if (!group.changed.empty()) {
        std::vector<uint64_t> ids, signatures;
        if (!prepare_gpu_paint_history_identity(ids, signatures)) {
            fail_gpu_paint_queue("height_history_identity"); return;
        }
        for (size_t j = 0; j < group.parts.size(); ++j) {
            const auto& part = group.parts[j];
            if (!part.display) continue;
            const auto* render = m_gpu_paint_resources->mesh(int(j));
            if (!render || !render->paged_store_residency || !gpu_paint_stroke_mesh(int(j)) ||
                !m_cpu_facet_state_mirror->mesh(int(j)) || part.display->status() != GpuPaintPagedStoreResidencyStatus::Ready ||
                part.display->canonical_store_owner() != render->paged_store_residency->canonical_store_owner()) {
                fail_gpu_paint_queue("height_display_stale"); return;
            }
        }
        auto* plater = wxGetApp().plater();
        const size_t before = plater->get_active_snapshot_time();
        auto history = m_gpu_paint_history_paint_snapshot_volumes;
        auto proofs = m_gpu_paint_history_transition_predecessors;
        const auto previous = history.extract(before);
        history.erase(history.lower_bound(before), history.end());
        // Allocate every node before TakeSnapshot, including the carried edge
        // when a new gesture replaces the old Redo branch.
        std::map<size_t, uint64_t> nodes;
        if (previous) nodes.emplace(0u, previous.mapped());
        nodes.emplace(1u, group.changed.front());
        GpuPaintApplicationHistoryProofs edges;
        const auto prior = proofs.find(before);
        if (previous && prior != proofs.end()) edges.emplace(0u, prior->second);
        edges.emplace(1u, GpuPaintApplicationHistoryProof{0u, group.changed.front(),
            std::vector<uint64_t>(group.changed.begin() + 1, group.changed.end())});
        auto old_proofs = proofs;
        proofs.erase(proofs.lower_bound(before), proofs.end());
        const auto old_project = m_gpu_paint_history_project_identity;
        const auto old_object = m_gpu_paint_history_object_id;
        std::unique_ptr<Plater::TakeSnapshot> snapshot;
        size_t after = before;
        const bool committed = group.batch.commit([&] {
            group.taking_snapshot = true;
            publish_gpu_paint_history_identity(std::move(ids), std::move(signatures));
            snapshot = std::make_unique<Plater::TakeSnapshot>(plater, group.action, UndoRedo::SnapshotType::GizmoAction);
            after = plater->get_active_snapshot_time();
            return after > before;
        });
        if (!committed) {
            if (group.taking_snapshot) {
                m_gpu_paint_history_volume_ids.swap(ids);
                m_gpu_paint_history_mesh_signatures.swap(signatures);
                m_gpu_paint_history_project_identity = old_project;
                m_gpu_paint_history_object_id = old_object;
                m_gpu_paint_history_transition_predecessors.swap(old_proofs);
            }
            fail_gpu_paint_queue("height_group_rejected"); return;
        }
        // No GL allocation or callback between the checked owner and display swaps.
        for (size_t j = 0; j < group.parts.size(); ++j) {
            auto& part = group.parts[j];
            if (part.display)
                m_gpu_paint_resources->mesh(int(j))->paged_store_residency.swap(part.display);
        }
        edges.at(1u).predecessor = after - 1u;
        for (size_t key : {0u, 1u}) {
            auto node = nodes.extract(key);
            if (node) { node.key() = after - 1u + key; history.insert(std::move(node)); }
            auto edge = edges.extract(key);
            if (edge) { edge.key() = after - 1u + key; proofs.insert(std::move(edge)); }
        }
        while (history.size() > kGpuPaintApplicationHistoryProofLimit) history.erase(history.begin());
        while (proofs.size() > kGpuPaintApplicationHistoryProofLimit) proofs.erase(proofs.begin());
        m_gpu_paint_history_paint_snapshot_volumes.swap(history);
        m_gpu_paint_history_transition_predecessors.swap(proofs);
        m_gpu_paint_history_reconcile_progress = {};
        m_gpu_paint_history_snapshot_time = after;
        m_gpu_paint_history_snapshot_time_valid = true;
        m_gpu_paint_page_legacy_materialization_required = true;
        group.taking_snapshot = false;
        for (size_t j = 0; j < group.parts.size(); ++j) {
            if (group.parts[j].display)
                install_gpu_height_part(int(j), m_gpu_paint_resources->mesh(int(j))->
                    paged_store_residency->staged_page_baseline().revision.commit_revision);
        }
    }
    // Keep per-part summaries above, but report the complete gesture to
    // observers. The last candidate can be an empty gap in a disconnected mesh.
    m_stroke_profile.gpu_stroke_sample_count = group.gpu_samples;
    m_stroke_profile.gpu_fallback_count = group.gpu_fallbacks;
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_multipart_height result=" << (group.changed.empty() ? "no_change" : "page_committed")
            << " queue_id=" << id << " parts=" << group.parts.size()
            << " changed=" << group.changed.size() << " samples=" << input.samples.size()
            << " gpu_samples=" << group.gpu_samples << " gpu_fallbacks=" << group.gpu_fallbacks;
    });
    queue.executing = id;
    queue.complete(id);
    resume_gpu_paint_queue_after_region();
}

} // namespace Slic3r::GUI
