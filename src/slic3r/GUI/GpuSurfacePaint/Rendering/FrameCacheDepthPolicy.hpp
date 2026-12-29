#ifndef slic3r_GUI_FrameCacheDepthPolicy_hpp_
#define slic3r_GUI_FrameCacheDepthPolicy_hpp_

namespace Slic3r::GUI {

// Keeping input-independent committed pixels does not authorize their depth
// for another draw mode. A source-surface consumer must match that depth role.
inline bool gpu_paint_frame_cache_depth_role_matches(
    bool cached_source_surface_depth, bool source_surface_depth) noexcept
{
    return cached_source_surface_depth == source_surface_depth;
}

inline bool gpu_paint_frame_cache_restores_source_depth(
    bool cache_restored, bool depth_restored,
    bool cached_source_surface_depth) noexcept
{
    return cache_restored && depth_restored && cached_source_surface_depth;
}

} // namespace Slic3r::GUI

#endif
