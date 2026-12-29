#ifndef slic3r_SurfacePaintAnnotationTarget_hpp_
#define slic3r_SurfacePaintAnnotationTarget_hpp_

#include <array>
#include <cstddef>
#include <cstdint>

namespace Slic3r {

// A volume has independent paint values for each annotation. Geometry and
// compute code are shared; authority, history and publication are not.
enum class SurfacePaintAnnotationTarget : uint8_t {
    MmuSegmentation = 0,
    FdmSupports,
    Seam,
    FuzzySkin
};

inline constexpr std::array<SurfacePaintAnnotationTarget, 4>
    surface_paint_annotation_targets = {
        SurfacePaintAnnotationTarget::MmuSegmentation,
        SurfacePaintAnnotationTarget::FdmSupports,
        SurfacePaintAnnotationTarget::Seam,
        SurfacePaintAnnotationTarget::FuzzySkin};

constexpr bool surface_paint_annotation_target_valid(SurfacePaintAnnotationTarget target)
{
    return static_cast<size_t>(target) < surface_paint_annotation_targets.size();
}

constexpr const char* surface_paint_annotation_target_name(SurfacePaintAnnotationTarget target)
{
    switch (target) {
    case SurfacePaintAnnotationTarget::MmuSegmentation: return "mmu_segmentation";
    case SurfacePaintAnnotationTarget::FdmSupports: return "fdm_supports";
    case SurfacePaintAnnotationTarget::Seam: return "seam";
    case SurfacePaintAnnotationTarget::FuzzySkin: return "fuzzy_skin";
    }
    return "invalid";
}

} // namespace Slic3r
#endif
