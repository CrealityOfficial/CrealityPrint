#ifndef slic3r_GUI_CompatibilityVolumeScope_hpp_
#define slic3r_GUI_CompatibilityVolumeScope_hpp_

#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"

#include <cstdint>

namespace Slic3r::GUI {

struct GpuPaintCompatibilityVolumeScope {
    ModelVolume* volume = nullptr;
    const char* failure = nullptr;
};

// Resources may outlive deletion or 3MF project replacement. A successful
// lookup with no volume proves absence, never equivalence to a same-index
// replacement. This only resolves scope: live mesh/Store/annotation validation
// and Plater's project-wide registry admission must still follow.
inline GpuPaintCompatibilityVolumeScope gpu_paint_compatibility_volume_scope(
    const Model* model, uint64_t volume_id)
{
    if (model == nullptr || volume_id == 0u)
        return {nullptr, "resource_identity_unavailable"};
    ModelVolume* found = nullptr;
    for (const ModelObject* object : model->objects) {
        if (object == nullptr)
            return {nullptr, "invalid_live_model"};
        for (ModelVolume* volume : object->volumes) {
            if (volume == nullptr)
                return {nullptr, "invalid_live_model"};
            if (volume->id().id != volume_id)
                continue;
            if (found != nullptr)
                return {nullptr, "duplicate_volume_id"};
            found = volume;
        }
    }
    // A surviving volume that changed type is identity drift, not deletion.
    if (found != nullptr && !found->is_model_part())
        return {nullptr, "volume_type_changed"};
    return {found, nullptr};
}

} // namespace Slic3r::GUI

#endif
