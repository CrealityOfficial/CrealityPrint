#ifndef slic3r_GUI_ImageProjectionController_hpp_
#define slic3r_GUI_ImageProjectionController_hpp_

#include "libslic3r/ImageProjectionCore.hpp"
#include "libslic3r/ImageMapRawFilamentOffsetAtlas.hpp"
#include "libslic3r/ObjectID.hpp"
#include "libslic3r/TextureMapping.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <wx/string.h>

namespace Slic3r {

class TriangleMesh;

namespace GUI {

class Plater;

// Conservative identity and revision baseline for one model-part volume. The
// shared mesh is immutable and also prevents pointer-address reuse while an
// editor session is alive; no live ModelVolume pointer crosses an event.
struct ImageProjectionVolumeTarget
{
    ObjectID                            volume_id;
    std::shared_ptr<const TriangleMesh> mesh_identity;
    Transform3d                         mesh_to_world = Transform3d::Identity();
    uint64_t                            color_source_timestamp = 0;
    uint64_t                            mmu_source_timestamp = 0;
    uint64_t                            config_timestamp = 0;
};

struct ImageProjectionMaterialBaseline
{
    std::string material_id;
    ObjectID    material_object_id;
    ObjectID    material_config_id;
    uint64_t    config_timestamp = 0;
};

// Assignment-bearing model parts and parameter modifiers are tracked
// separately from projection geometry. This catches compatible-looking edits
// to inherited/material/MMU assignments while a worker result is in flight.
struct ImageProjectionAssignmentVolumeBaseline
{
    ObjectID                            volume_id;
    bool                                is_model_part = false;
    uint64_t                            config_timestamp = 0;
    uint64_t                            mmu_source_timestamp = 0;
    ImageProjectionMaterialBaseline     material;
};

struct ImageProjectionLayerRangeBaseline
{
    double   lower_z = 0.0;
    double   upper_z = 0.0;
    uint64_t config_timestamp = 0;
};

// Value request transferred out of TextureMappingDialog after its modal loop
// has ended. Nothing in this object refers to the dialog or to wx controls.
struct ImageProjectionEditRequest
{
    ObjectID                    model_id;
    ObjectID                    object_id;
    ObjectID                    instance_id;
    uint64_t                    object_config_timestamp = 0;
    uint64_t                    zone_stable_id = 0;
    TextureMappingIdContext     id_context;
    TextureMappingManager       old_texture_mapping;
    TextureMappingManager       draft_texture_mapping;
    std::string                 persisted_definitions_before_dialog;
    std::string                 manager_definitions_before_dialog;
    std::string                 persisted_mixed_definitions_before_dialog;
    std::string                 manager_mixed_definitions_before_dialog;
    std::string                 draft_definitions;
    std::vector<std::string>    filament_colors;
    std::vector<std::string>    filament_presets;
    RgbaRaster                  raster;
    ImageMapRawFilamentOffsetAtlas raw_atlas;
    uint32_t                    background_rgba = 0xffffffffu;
    bool                        preserve_source_coverage = false;
    bool                        auto_project = false;
    bool                        return_to_texture_mapping = false;
    std::vector<ImageProjectionVolumeTarget> volumes;
    std::vector<ImageProjectionAssignmentVolumeBaseline> assignment_volumes;
    std::vector<ImageProjectionLayerRangeBaseline> layer_ranges;
};

struct ImageProjectionVolumeOutput
{
    ObjectID         volume_id;
    ImageTextureData texture;
    RawAtlasInput raw_atlas;
};

struct ImageProjectionJobOutput
{
    ImageProjectionStatus                    status = ImageProjectionStatus::InternalError;
    bool                                     budget_limited = false;
    std::vector<ImageProjectionVolumeOutput> volumes;
};

// Owns the Prepare editor session, its dedicated worker and stale-completion
// guards. The supplied commit callback is invoked on the UI thread only after
// a complete worker result is available.
class ImageProjectionController final
{
public:
    using CommitFn = std::function<bool(const ImageProjectionEditRequest &,
                                        ImageProjectionJobOutput &&,
                                        wxString &)>;

    ImageProjectionController(Plater &plater, CommitFn commit);
    ~ImageProjectionController();

    ImageProjectionController(const ImageProjectionController &) = delete;
    ImageProjectionController &operator=(const ImageProjectionController &) = delete;

    bool start(std::unique_ptr<ImageProjectionEditRequest> request);
    void invalidate();
    void shutdown();
    bool has_session() const;

private:
    struct priv;
    std::unique_ptr<priv> p;
};

} // namespace GUI
} // namespace Slic3r

#endif // slic3r_GUI_ImageProjectionController_hpp_
