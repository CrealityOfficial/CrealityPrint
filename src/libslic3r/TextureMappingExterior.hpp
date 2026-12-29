#ifndef slic3r_TextureMappingExterior_hpp_
#define slic3r_TextureMappingExterior_hpp_

#include "BoundingBox.hpp"
#include "TextureMappingOffset.hpp"

#include <vector>

namespace Slic3r {

// Classifies a region boundary against the exact union of every unmodulated
// region on one object layer. A boundary is eligible only when its inward side
// is material and its outward side is outside the layer-wide material. This
// keeps modifier and model-part interfaces out of sidewall sampling.
class TextureMappingLayerExteriorFilter final
{
public:
    explicit TextureMappingLayerExteriorFilter(ExPolygons layer_material);

    bool valid() const noexcept;

    TextureMappingProtectionDecision classify_sample(
        const TextureMappingSurfaceSample &sample,
        double                             probe_distance_mm) const;

    // Allow means at least one boundary segment is a true layer exterior;
    // Protect means every valid segment is internal; Invalid is malformed data.
    TextureMappingProtectionDecision classify_region(
        const SurfaceCollection &region_slices,
        double                   probe_distance_mm) const;

private:
    bool contains_strict(const Point &point) const;

    ExPolygons                m_layer_material;
    std::vector<BoundingBox>  m_bounding_boxes;
};

} // namespace Slic3r

#endif /* slic3r_TextureMappingExterior_hpp_ */
