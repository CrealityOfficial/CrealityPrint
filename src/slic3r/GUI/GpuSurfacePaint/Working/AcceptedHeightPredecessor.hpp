// Acceptance-time relation, not a later display/N1 observation.
#pragma once
#include "AcceptedHeightInput.hpp"
#include "PersistentHierarchyWorking.hpp"
#include "../Authority/AuthorityProjectRegistry.hpp"
#include "../Rendering/PageDisplayLeaseState.hpp"

namespace Slic3r::GUI {
template<class Model, class Object, class Volume, class Resources, class RenderResources, class Session>
inline void gpu_paint_i1_predecessor_at_begin(const Model& model, const Object& object,
    const Volume& volume, const Resources& resources, const RenderResources* render,
    const Session& session, GpuPaintAnnotationTarget target) noexcept
{
    if (!gpu_paint_i1_opted_in() || session.working_operation != GpuPaintWorkingOperation::HeightRange) return;
    try {
        const auto& annotation = volume.surface_paint_annotation(target);
        const auto& baseline = session.authority_page_baseline;
        const auto residency = render ? render->paged_store_residency : nullptr;
        const auto owner = residency ? residency->canonical_store_owner() : nullptr;
        const bool same_source = object.get_model() == &model &&
            resources.cpu_mesh == &volume.mesh() && resources.source_facet_count == volume.mesh().its.indices.size() &&
            resources.mesh_revision == session.mesh_revision && resources.domain_revision == session.domain_revision &&
            resources.authority_mesh_hash_valid && resources.authority_mesh_hash != 0u &&
            resources.authority_mesh_hash_volume_id == volume.id().id &&
            resources.authority_mesh_hash_mesh_revision == session.mesh_revision;
        const bool same_page = same_source && owner && !owner->page_authority_circuit_broken() &&
            baseline.valid() && GpuPaintPageDisplayLeaseState::same_baseline(baseline, residency->page_baseline()) &&
            GpuPaintPageDisplayLeaseState::same_baseline(baseline, owner->current_page_baseline());
        const bool token_observed = same_source && resources.authority_annotation_token_valid &&
            resources.authority_annotation_token_volume_id == volume.id().id &&
            resources.authority_annotation_token_commit_revision == session.base_commit_revision &&
            resources.model_annotation_timestamp != 0u && resources.model_annotation_timestamp == annotation.timestamp();
        GpuPaintAuthorityModelVolumeKey key;
        key.project_identity = model.id().id; key.object_id = object.id().id; key.volume_id = volume.id().id;
        key.mesh_hash = same_source ? resources.authority_mesh_hash : 0u; key.annotation_target = target;
        const char* relation = "unknown_pending_or_stale_publication";
        bool relation_available = false, registry_checked = false;
        GpuPaintAuthorityCompatibilityReceipt receipt;
        GpuPaintAuthorityProjectReport report;
        if (same_page && !baseline.receipt && !baseline.page_authority &&
            baseline.default_state == SurfacePaintState::Unpainted && annotation.empty()) {
            // PageBaseline::valid proves the trusted canonical empty archive.
            relation = "implicit_default_empty_model";
            relation_available = true;
        } else if (same_page && token_observed && resources.authority_annotation_token != 0u) {
            auto& registry = gpu_paint_authority_project_registry(target);
            registry_checked = true;
            const auto status = baseline.page_authority ?
                registry.lease_canonical_page_for_scene_render(key, owner, baseline,
                    resources.authority_annotation_token, receipt, report) :
                registry.verify_published_store_projection(key, owner, baseline,
                    resources.authority_annotation_token, report);
            relation_available = status == GpuPaintAuthorityProjectStatus::Ready;
            if (relation_available) relation = baseline.page_authority ?
                "published_exact_page" : "published_exact_store_projection";
        }
        PaintProfiling::log_info([&](auto& out) {
            out.imbue(std::locale::classic());
            out << std::setprecision(std::numeric_limits<double>::max_digits10)
                << "phase=gpu_paint_height_accepted_v2 event=predecessor_at_begin schema=accepted_height_input_v2"
                << " native_pid=" << gpu_paint_i1_hex(PaintProfiling::process_id()).data()
                << " status=" << (relation_available ? "available" : "unavailable")
                << " preceding_page_annotation_relation_available=" << int(relation_available)
                << " relation=" << relation << " relation_source=actual_successful_begin_before_any_sample"
                << " project=" << gpu_paint_i1_hex(model.id().id).data()
                << " object=" << gpu_paint_i1_hex(object.id().id).data()
                << " volume=" << gpu_paint_i1_hex(volume.id().id).data()
                << " geometry_owner=" << gpu_paint_i1_hex(uint64_t(reinterpret_cast<uintptr_t>(&volume.mesh()))).data()
                << " source_facets=" << gpu_paint_i1_hex(volume.mesh().its.indices.size()).data()
                << " annotation_target=" << unsigned(target)
                << " annotation_id=" << gpu_paint_i1_hex(annotation.id().id).data()
                << " annotation_timestamp=" << gpu_paint_i1_hex(annotation.timestamp()).data()
                << " annotation_empty=" << int(annotation.empty())
                << " cached_model_token_available=" << int(token_observed)
                << " same_actual_source=" << int(same_source) << " same_actual_page_owner=" << int(same_page)
                << " registry_checked=" << int(registry_checked);
            if (token_observed) out << " cached_model_token=" << gpu_paint_i1_hex(resources.authority_annotation_token).data()
                << " cached_token_commit=" << gpu_paint_i1_hex(resources.authority_annotation_token_commit_revision).data();
            if (same_source) out << " source_mesh_hash=" << gpu_paint_i1_hex(resources.authority_mesh_hash).data();
            if (owner) out << " page_owner=" << gpu_paint_i1_hex(uint64_t(reinterpret_cast<uintptr_t>(owner.get()))).data();
            if (registry_checked) out << " registry_status=" << unsigned(report.status)
                << " registry_core_status=" << unsigned(report.core_status)
                << " registry_published_token=" << gpu_paint_i1_hex(report.published_annotation_token).data();
            // This is the actual post-begin session. Queue precision override
            // occurs later; only the predecessor/path fields are used here.
            gpu_paint_i1_session(out, session);
            out << " precision_scope=begin_before_possible_queue_override"
                << " accepted_event_required=1 I1_verified=0 acceptance_complete=0";
        });
    } catch (...) {
        // Missing evidence cannot alter or reject the real successful begin.
    }
}
} // namespace Slic3r::GUI
