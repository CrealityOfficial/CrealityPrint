#pragma once
#include "libslic3r/SurfacePaint/SurfacePaintSubdivision.hpp"

namespace Slic3r::GUI {
inline constexpr uint32_t kGpuPaintSparseSubdivisionMask = 7u << 3u;
constexpr SurfacePaintSubdivision gpu_paint_sparse_subdivision(uint32_t tag)
{
    return static_cast<SurfacePaintSubdivision>((tag & kGpuPaintSparseSubdivisionMask) >> 3u);
}
constexpr uint32_t gpu_paint_sparse_mixed_tag(SurfacePaintSubdivision split)
{
    return 3u | (static_cast<uint32_t>(split) << 3u);
}
constexpr uint32_t gpu_paint_sparse_logical_tag(uint32_t tag)
{
    return tag & (7u | kGpuPaintSparseSubdivisionMask);
}
constexpr bool gpu_paint_sparse_node_tag_valid(uint32_t tag)
{
    // Working flags occupy bits 8..9 and the sixteen coverage bits occupy 10..25.
    constexpr uint32_t known = 0x3fu | (3u << 8u) | (0xffffu << 10u);
    if ((tag & ~known) != 0u) return false;
    const auto split = gpu_paint_sparse_subdivision(tag);
    return (tag & 7u) == 3u ? surface_paint_subdivision_is_valid(split) :
        (tag & 7u) == 1u && split == SurfacePaintSubdivision::Red;
}
} // namespace Slic3r::GUI
