#ifndef slic3r_GUI_GpuPaintLegacyAnnotationConsumerAdmission_hpp_
#define slic3r_GUI_GpuPaintLegacyAnnotationConsumerAdmission_hpp_

#include "../Authority/AuthorityProjectRegistry.hpp"
#include "../Compatibility/HierarchyCompatibilityBridge.hpp"
#include "libslic3r/Model.hpp"

#include <algorithm>
#include <array>
#include <new>
#include <vector>

namespace Slic3r {
namespace GUI {

struct GpuPaintLegacyAnnotationConsumerReport {
    SurfacePaintAnnotationTarget annotation_target = SurfacePaintAnnotationTarget::MmuSegmentation;
    const char* stage = "project_scope";
    GpuPaintAuthorityProjectReport project_report;
    size_t live_volumes = 0u;
    size_t authority_tokens = 0u;
    size_t checked_targets = 0u;
    size_t skipped_unbound_targets = 0u;
};

// Whole-Model mesh/ID consumers read all four legacy annotations. Page waits
// are handled by the GUI caller first; these exact registry admissions also
// cover retained Store-only authority after its logical painter disappeared.
// This consumer never adopts a project or materializes mutable geometry.
inline bool gpu_paint_admit_model_legacy_annotations(
    const Model& model,
    const std::array<GpuPaintAuthorityProjectRegistry*, 4>& registries,
    GpuPaintLegacyAnnotationConsumerReport& out_report)
{
    GpuPaintLegacyAnnotationConsumerReport report;
    report.project_report.project_identity = model.id().id;
    const auto fail = [&out_report, &report]() {
        out_report = report;
        return false;
    };
    std::array<bool, 4> bound{};
    // Check every scope before reconciliation can remove deleted-volume
    // records. A consumer cannot discard evidence from another project.
    for (size_t i = 0u; i < registries.size(); ++i) {
        report.annotation_target = surface_paint_annotation_targets[i];
        report.stage = "registry_target";
        if (registries[i] == nullptr ||
            registries[i]->annotation_target() != report.annotation_target)
            return fail();
        const auto& registry = *registries[i];
        report.stage = "project_scope";
        if (registry.project_identity() == 0u && registry.authority_volume_count() == 0u) {
            ++report.skipped_unbound_targets;
            continue;
        }
        if (model.id().id == 0u || registry.project_identity() != model.id().id) {
            report.project_report.status = GpuPaintAuthorityProjectStatus::ProjectMismatch;
            return fail();
        }
        bound[i] = true;
    }

    struct LiveVolume {
        const ModelVolume* volume = nullptr;
        GpuPaintAuthorityModelVolumeKey key;
    };
    std::vector<LiveVolume> live_volumes;
    bool geometry_observed = false;
    try {
        for (size_t i = 0u; i < registries.size(); ++i) {
            if (!bound[i])
                continue;
            auto& registry = *registries[i];
            report.annotation_target = surface_paint_annotation_targets[i];
            // No claim means this target has no newer GPU value to protect.
            // Avoid scanning huge legacy payloads for unused annotations.
            if (registry.authority_volume_count() == 0u) {
                ++report.checked_targets;
                continue;
            }
            if (!geometry_observed) {
                for (const ModelObject* object : model.objects) {
                    if (object == nullptr)
                        continue;
                    for (const ModelVolume* volume : object->volumes) {
                        if (volume == nullptr || !volume->is_model_part())
                            continue;
                        LiveVolume live;
                        live.volume = volume;
                        live.key.project_identity = model.id().id;
                        live.key.object_id = object->id().id;
                        live.key.volume_id = volume->id().id;
                        report.project_report.first_failed_object_id = live.key.object_id;
                        report.project_report.first_failed_volume_id = live.key.volume_id;
                        report.stage = "mesh_hash";
                        if (!gpu_paint_hierarchy_compatibility_mesh_hash(volume->mesh(), live.key.mesh_hash))
                            return fail();
                        live_volumes.emplace_back(std::move(live));
                    }
                }
                std::sort(live_volumes.begin(), live_volumes.end(),
                    [](const LiveVolume& lhs, const LiveVolume& rhs) {
                        return lhs.key.volume_id < rhs.key.volume_id;
                    });
                geometry_observed = true;
                report.live_volumes = live_volumes.size();
            }
            std::vector<GpuPaintAuthorityModelVolumeKey> live_keys;
            live_keys.reserve(live_volumes.size());
            for (const LiveVolume& live : live_volumes) {
                auto key = live.key;
                key.annotation_target = report.annotation_target;
                live_keys.emplace_back(std::move(key));
            }
            report.stage = "reconcile";
            const auto reconciled = registry.reconcile_live_model_keys(
                model.id().id, live_keys, report.project_report);
            if (reconciled != GpuPaintAuthorityProjectStatus::Applied &&
                reconciled != GpuPaintAuthorityProjectStatus::NoChange)
                return fail();

            std::vector<GpuPaintAuthorityProjectObservation> observations;
            observations.reserve(live_volumes.size());
            for (size_t j = 0u; j < live_volumes.size(); ++j) {
                const auto& live = live_volumes[j];
                report.project_report.first_failed_object_id = live.key.object_id;
                report.project_report.first_failed_volume_id = live.key.volume_id;
                report.stage = "annotation_token";
                uint64_t annotation_token = 0u;
                if (!gpu_paint_authority_annotation_token(
                        live.volume->surface_paint_annotation(report.annotation_target).get_data(),
                        annotation_token))
                    return fail();
                report.stage = "observe";
                GpuPaintAuthorityProjectObservation observation;
                const auto observed = registry.observe_volume(live_keys[j], annotation_token,
                    false, observation, report.project_report);
                if (observed != GpuPaintAuthorityProjectStatus::Ready &&
                    observed != GpuPaintAuthorityProjectStatus::NotApplicable)
                    return fail();
                observations.emplace_back(std::move(observation));
            }
            report.stage = "admit_all";
            std::vector<SurfacePaintAuthorityAdmissionToken> tokens;
            const auto admitted = registry.admit_all(
                model.id().id, observations, tokens, report.project_report);
            if (admitted != GpuPaintAuthorityProjectStatus::Ready &&
                admitted != GpuPaintAuthorityProjectStatus::NotApplicable)
                return fail();
            report.authority_tokens += tokens.size();
            ++report.checked_targets;
        }
    } catch (const std::bad_alloc&) {
        report.stage = "allocation";
        report.project_report.status = GpuPaintAuthorityProjectStatus::CoreRejected;
        report.project_report.core_status = SurfacePaintAuthorityObligationStatus::AllocationFailure;
        return fail();
    }
    report.stage = "ready";
    report.project_report.status = GpuPaintAuthorityProjectStatus::Ready;
    report.project_report.core_status = SurfacePaintAuthorityObligationStatus::Ready;
    report.project_report.first_failed_object_id = kGpuPaintAuthorityInvalidObjectId;
    report.project_report.first_failed_volume_id = kSurfacePaintAuthorityInvalidVolumeId;
    out_report = report;
    return true;
}

} // namespace GUI
} // namespace Slic3r
#endif
