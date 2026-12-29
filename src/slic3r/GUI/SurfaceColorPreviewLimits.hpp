#ifndef slic3r_GUI_SurfaceColorPreviewLimits_hpp_
#define slic3r_GUI_SurfaceColorPreviewLimits_hpp_

#include <cstddef>

namespace Slic3r::GUI {

// Target for adaptive preview subdivision, not a source-mesh face limit.
// The budget always accommodates every original mesh facet.
inline constexpr std::size_t kSurfaceColorPreviewSubdivisionTargetTriangles = 600'000;

} // namespace Slic3r::GUI

#endif // slic3r_GUI_SurfaceColorPreviewLimits_hpp_
