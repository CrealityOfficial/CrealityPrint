#ifndef slic3r_SurfacePaintSubdivision_hpp_
#define slic3r_SurfacePaintSubdivision_hpp_

#include <cstdint>

namespace Slic3r {

// Mixed-node descriptor. The special side is opposite its named vertex.
enum class SurfacePaintSubdivision : uint8_t {
    Red      = 0,
    Bisect0  = 1,
    Bisect1  = 2,
    Bisect2  = 3,
    Trisect0 = 4,
    Trisect1 = 5,
    Trisect2 = 6,
    Invalid  = 7
};

constexpr bool surface_paint_subdivision_is_valid(SurfacePaintSubdivision split) { return split < SurfacePaintSubdivision::Invalid; }

constexpr uint8_t surface_paint_subdivision_split_sides(SurfacePaintSubdivision split)
{
    if (!surface_paint_subdivision_is_valid(split))
        return 0;
    if (split == SurfacePaintSubdivision::Red)
        return 3;
    return split < SurfacePaintSubdivision::Trisect0 ? 1 : 2;
}

constexpr uint8_t surface_paint_subdivision_child_count(SurfacePaintSubdivision split)
{
    return surface_paint_subdivision_is_valid(split) ? 1 + surface_paint_subdivision_split_sides(split) : 0;
}

constexpr uint8_t surface_paint_subdivision_special_side(SurfacePaintSubdivision split)
{
    if (!surface_paint_subdivision_is_valid(split))
        return 0xff;
    return split == SurfacePaintSubdivision::Red ? 0 : (static_cast<uint8_t>(split) - 1) % 3;
}

constexpr bool surface_paint_subdivision_from_selector(uint8_t sides, uint8_t special, SurfacePaintSubdivision& out)
{
    if (special > 2 || sides == 0 || sides > 3 || (sides == 3 && special != 0))
        return false;
    out = sides == 3 ? SurfacePaintSubdivision::Red : static_cast<SurfacePaintSubdivision>((sides == 1 ? 1 : 4) + special);
    return true;
}

} // namespace Slic3r
#endif
