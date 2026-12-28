#pragma once
#include <array>
#include <cstdint>

namespace Slic3r::GUI {
// Two RGBA32UI texels per independently interpretable canonical member.
using GpuPaintGapPreviewRow = std::array<uint32_t, 8>;
inline constexpr uint64_t kGpuPaintGapPreviewMaxBytes = 32ull << 20;
inline constexpr bool gpu_paint_gap_preview_fits(uint64_t members, uint64_t texels)
{
    return members <= kGpuPaintGapPreviewMaxBytes / sizeof(GpuPaintGapPreviewRow) &&
           members <= texels / 2u;
}
static_assert(sizeof(GpuPaintGapPreviewRow) == 32u);
}
