#ifndef slic3r_WipeTowerBrim_hpp_
#define slic3r_WipeTowerBrim_hpp_

#include "../ClipperUtils.hpp"
#include <algorithm>
#include <cmath>
#include <utility>

namespace Slic3r::WipeTowerBrim {

enum class Output { AllLoops, PreviewOutline };

// Millimetres, measured from the centreline of a single closed tower wall.
// The caller resolves automatic width and selects the material and layer.
struct Layout
{
    float spacing;
    int   loops;

    float width() const { return loops > 0 ? loops * spacing + spacing / 2.f : 0.f; }

    // Count actual wall layers above the bed. Stop tapering if the wall moves.
    int chamfer_loops(int level, bool same_depth) const
    {
        return same_depth && loops > 0 ? std::max(0, std::min(loops, int(3.f / spacing)) - level) : 0;
    }

    // Keep the original vertex order. Entry points, seams and wipes belong
    // to the writer. A failed expansion must never return a partial brim.
    Polygons centerlines(const Polygon& wall, Output output = Output::AllLoops) const
    {
        if (loops <= 0 || !wall.is_valid())
            return {};

        // Prepare historically offsets once. The writer rounds a single step
        // to scaled coordinates and expands the preceding loop, inside out.
        const bool outline = output == Output::PreviewOutline;
        const int count = outline ? 1 : loops;
        const coord_t step = scaled(outline ? loops * spacing : spacing);
        Polygons paths;
        paths.reserve(count);
        for (int i = 0; i < count; ++i) {
            Polygons expanded = offset(paths.empty() ? wall : paths.back(), step);
            if (expanded.empty())
                return {};
            paths.emplace_back(std::move(expanded.front()));
        }
        return paths;
    }
};

inline Layout make_layout(float requested_width, float line_width, float layer_height)
{
    const float spacing = line_width - layer_height * float(1. - M_PI_4);
    if (!(spacing > EPSILON) || !std::isfinite(spacing) || !(requested_width > 0.f) || !std::isfinite(requested_width))
        return {spacing, 0};
    // Preserve float rounding at the half-spacing threshold.
    return {spacing, int((requested_width + spacing / 2.f) / spacing)};
}

} // namespace Slic3r::WipeTowerBrim

#endif
