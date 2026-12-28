#ifndef slic3r_GUI_PreviewRenderPolicy_hpp_
#define slic3r_GUI_PreviewRenderPolicy_hpp_

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/ExtrusionEntity.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace Slic3r::GUI {

enum class PreviewLodMode { None, Legacy, RemoveMoire };

// The moire algorithm owns its own sampling policy; never combine the two LODs.
inline PreviewLodMode preview_lod_mode(bool legacy_lod, bool remove_moire)
{
    return remove_moire ? PreviewLodMode::RemoveMoire :
           legacy_lod ? PreviewLodMode::Legacy : PreviewLodMode::None;
}

inline bool legacy_preview_lod_enabled(PreviewLodMode mode, bool eligible)
{
    return mode == PreviewLodMode::Legacy && eligible;
}

// Sampling used before 5c7e5c2f4. Keep its thresholds independent of the new LOD.
inline int legacy_preview_layer_lod_stride(double pixels, float factor)
{
    if (pixels <= 0.1)
        return 2;
    const int stride = std::max(int(std::ceil(float(factor * pixels))), 3);
    return stride > 6 ? 0 : stride;
}

inline bool legacy_preview_surface_only(bool full_layers, bool last_step, bool all_filaments_visible,
                                        bool all_surface_with_shell, uint32_t present, uint32_t visible)
{
    const uint32_t required = (uint32_t{1} << erExternalPerimeter) |
        (present & ((uint32_t{1} << erTopSolidInfill) | (uint32_t{1} << erBottomSurface)));
    return full_layers && last_step && all_filaments_visible && all_surface_with_shell &&
           (visible & required) == required;
}

inline bool role_been_filtered_in_lite_mode(ExtrusionRole role)
{
    return role == erInternalInfill || role == erSolidInfill || role == erInternalBridgeInfill;
}

enum EViewType : unsigned char
{
    FeatureType = 0,
    Height,
    Width,
    Feedrate,
    FanSpeed,
    Temperature,
    VolumetricRate,
    Tool,
    ColorPrint,
    FilamentId,
    LayerTime,
    LayerTimeLog,
    Acceleration,
    Custom,
    FlushPurpose,
    Count
};

inline bool preserve_preview_path_boundary(EViewType view, ExtrusionRole role, bool mixed_model)
{
    return is_support(role) || (view == EViewType::ColorPrint && mixed_model);
}

inline bool supports_wall_lod(EViewType view)
{
    return view < EViewType::Count;
}

inline bool supports_color_band_recolor(EViewType view)
{
    return view == EViewType::Tool || view == EViewType::ColorPrint;
}

inline bool supports_wall_lod_role(EViewType, ExtrusionRole role, uint32_t roles)
{
    return role < erCount && (roles & (uint32_t{1} << role)) != 0;
}

inline uint32_t feature_type_wall_lod_mask(uint32_t visible)
{
    uint32_t roles = visible & ((uint32_t{1} << erWipeTower) | (uint32_t{1} << erSupportMaterial) |
                               (uint32_t{1} << erSupportMaterialInterface) | (uint32_t{1} << erSupportTransition));
    for (ExtrusionRole role : {erExternalPerimeter, erPerimeter, erInternalInfill}) {
        if (visible & (uint32_t{1} << role)) {
            roles |= uint32_t{1} << role;
            break;
        }
    }
    return roles;
}

inline bool preview_surface_only(bool full_layers, bool last_step, bool all_filaments_visible,
                                 bool all_surface_with_shell, uint32_t present_roles, uint32_t visible_roles)
{
    return full_layers && last_step && all_filaments_visible && all_surface_with_shell &&
           (present_roles & ~visible_roles) == 0;
}

inline bool preview_path_uses_layer_lod(EViewType view, ExtrusionRole role, bool /*surface_only*/,
                                       bool enabled, uint32_t wall_roles)
{
    if (!enabled || supports_wall_lod_role(view, role, wall_roles))
        return false;
    return role == erPerimeter || role == erGapFill || role == erSkinInfill ||
           role == erInternalInfill || role == erSolidInfill || role == erInternalBridgeInfill;
}

inline int preview_layer_lod_stride(double pixels, float factor)
{
    if (!std::isfinite(pixels) || pixels < 0.0)
        return 0;
    // Smaller strides omit layers more frequently. Close views still restore all layers.
    constexpr double sampling_scale = 0.8;
    const double stride = std::max(std::ceil(factor * pixels * sampling_scale), 2.0);
    return stride > 6.0 ? 0 : int(stride);
}

inline bool preview_layer_lod_skip(int stride, unsigned layer, unsigned bottom, unsigned top, bool protected_surface)
{
    return stride > 0 && layer > bottom && layer < top && !protected_surface && (top - layer) % stride == 0;
}

} // namespace Slic3r::GUI

#endif
