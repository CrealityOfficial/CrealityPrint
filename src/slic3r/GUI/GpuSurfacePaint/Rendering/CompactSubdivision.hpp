#pragma once
#include "libslic3r/SurfacePaint/SurfacePaintTypes.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintSubdivision.hpp"
#include <array>

namespace Slic3r::GUI {
inline constexpr uint32_t kGpuPaintCompactBranchBit = 0x80000000u;
inline constexpr uint32_t kGpuPaintCompactSubdivisionMarker = 0x40000000u;
// Inactive ordinals are zero except slot 3, which identifies adaptive groups.
inline void gpu_paint_compact_pad_row(uint32_t* row, SurfacePaintSubdivision split)
{
    for (unsigned c = surface_paint_subdivision_child_count(split); c < 4u; ++c)
        row[c] = c == 3u ? kGpuPaintCompactSubdivisionMarker | uint32_t(split) : 0u;
}
inline bool gpu_paint_compact_row_subdivision(const uint32_t* row,
    SurfacePaintSubdivision& out, uint32_t group_count = kGpuPaintCompactBranchBit)
{
    auto split = SurfacePaintSubdivision::Red;
    if ((row[3] & 0xc0000000u) == kGpuPaintCompactSubdivisionMarker) {
        split = static_cast<SurfacePaintSubdivision>(row[3] & 7u);
        if (split == SurfacePaintSubdivision::Red || !surface_paint_subdivision_is_valid(split) ||
            row[3] != (kGpuPaintCompactSubdivisionMarker | uint32_t(split)) ||
            (surface_paint_subdivision_child_count(split) == 2u && row[2] != 0u)) return false;
    }
    for (unsigned c = 0; c < surface_paint_subdivision_child_count(split); ++c) {
        const auto token = row[c];
        if ((token & kGpuPaintCompactBranchBit) ? (token & ~kGpuPaintCompactBranchBit) >= group_count :
            token > kSurfacePaintMaterialCount) return false;
    }
    out = split;
    return true;
}
} // namespace Slic3r::GUI
