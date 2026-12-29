#ifndef slic3r_GUI_GpuPaintFilamentRemapBoundary_hpp_
#define slic3r_GUI_GpuPaintFilamentRemapBoundary_hpp_

#include "../Compatibility/CompatibilityProjectCoordinator.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/PaintProfiling.hpp"

#include <algorithm>
#include <new>
#include <optional>
#include <vector>

namespace Slic3r::GUI {

// Capture AFTER exact publication/legacy-consumer admission, but
// BEFORE remapping IDs. Only identities/epochs are retained, never paint trees.
struct GpuPaintFilamentRemapBoundary {
    struct Epoch {
        uint64_t object_id;
        uint64_t volume_id;
        size_t annotation_timestamp;
        bool owned;
    };
    uint64_t project_id = 0u;
    std::vector<Epoch> epochs;
};

inline std::optional<GpuPaintFilamentRemapBoundary> gpu_paint_prepare_filament_remap(const Model& model)
{
    const auto& registry = gpu_paint_authority_project_registry(SurfacePaintAnnotationTarget::MmuSegmentation);
    if (!registry.on_owner_thread() || model.id().id == 0u ||
        (registry.project_identity() != 0u && registry.project_identity() != model.id().id) ||
        gpu_paint_project_page_state(model.id().id) != GpuPaintProjectPageState::NotRequired)
        return std::nullopt;
    try {
        GpuPaintFilamentRemapBoundary boundary;
        boundary.project_id = model.id().id;
        const auto owned = registry.authority_volume_ids();
        for (const auto* object : model.objects)
            for (const auto* volume : object->volumes)
                if (volume->is_model_part())
                    boundary.epochs.push_back({object->id().id, volume->id().id,
                        volume->mmu_segmentation_facets.timestamp(),
                        std::binary_search(owned.begin(), owned.end(), volume->id().id)});
        std::sort(boundary.epochs.begin(), boundary.epochs.end(), [](const auto& a, const auto& b) {
            return a.volume_id < b.volume_id;
        });
        return boundary;
    } catch (const std::bad_alloc&) {
        return std::nullopt; // No palette, annotation or history mutation yet.
    }
}

// The admitted, remapped Model is now the exact value. Retire only obsolete MMU
// owners, so entry or an in-place refresh imports that value, not old history.
// Unchanged volumes and support/seam/fuzzy authorities remain untouched.
inline bool gpu_paint_finish_filament_remap(const Model& model, const GpuPaintFilamentRemapBoundary& boundary)
{
    auto& registry = gpu_paint_authority_project_registry(SurfacePaintAnnotationTarget::MmuSegmentation);
    if (model.id().id != boundary.project_id || !registry.on_owner_thread() ||
        (registry.project_identity() != 0u && registry.project_identity() != boundary.project_id) ||
        gpu_paint_project_page_state(boundary.project_id) != GpuPaintProjectPageState::NotRequired)
        return false;
    size_t changed = 0u, retired = 0u;
    for (const auto* object : model.objects) {
        for (const auto* volume : object->volumes) {
            const auto epoch = std::lower_bound(boundary.epochs.begin(), boundary.epochs.end(), volume->id().id,
                [](const auto& item, uint64_t id) { return item.volume_id < id; });
            if (epoch == boundary.epochs.end() || epoch->volume_id != volume->id().id ||
                epoch->object_id != object->id().id ||
                epoch->annotation_timestamp == volume->mmu_segmentation_facets.timestamp())
                continue;
            ++changed;
            if (epoch->owned) {
                GpuPaintAuthorityProjectReport report;
                if (registry.forget_volume(boundary.project_id, object->id().id, volume->id().id, report) !=
                    GpuPaintAuthorityProjectStatus::Applied) {
                    PaintProfiling::log_info([&](auto& log) {
                        log << "phase=gpu_paint_filament_remap result=rejected stage=retire_owner"
                            << " project_id=" << boundary.project_id << " object_id=" << object->id().id
                            << " volume_id=" << volume->id().id << " status=" << static_cast<unsigned>(report.status);
                    });
                    return false;
                }
                ++retired;
            }
            GpuPaintAuthorityModelVolumeKey key;
            key.annotation_target = SurfacePaintAnnotationTarget::MmuSegmentation;
            key.project_identity = boundary.project_id;
            key.object_id = object->id().id;
            key.volume_id = volume->id().id;
            gpu_paint_invalidate_project_compatibility(key);
        }
    }
    PaintProfiling::log_info([&](auto& log) {
        log << "phase=gpu_paint_filament_remap result=completed project_id=" << boundary.project_id
            << " changed_volumes=" << changed << " retired_owners=" << retired;
    });
    return true;
}

} // namespace Slic3r::GUI

#endif
