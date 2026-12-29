#pragma once
#include "PendingPreviewFormat.hpp"
#include <array>
#include <cstdint>

namespace Slic3r::GUI {

// Kind 4 is an exact physical Page leaf, not a brush footprint or a whole
// source facet. Split uint32 words into exactly representable binary32 halves;
// the GLSL 1.40 draw path cannot rely on floatBitsToUint. Depths through 31
// retain all path bits. Keep in sync with pending_triangle_contains().
inline std::array<std::array<float, 4>, kGpuPaintPendingRecordTexels>
gpu_paint_pending_triangle(const std::array<uint32_t, 4>& key, const std::array<uint32_t,3>& ancestor_splits, uint32_t target)
{
    std::array<std::array<float, 4>, kGpuPaintPendingRecordTexels> words{};
    words[0] = {float(key[0] & 65535u), float(key[0] >> 16u),
        float(key[1] & 65535u), float(key[1] >> 16u)};
    words[1] = {float(key[2] & 65535u), float(key[2] >> 16u), float(key[3]), float(target)};
    words[2][3] = 4.f;
    words[3] = {float(ancestor_splits[0]&65535u),float(ancestor_splits[0]>>16),
        float(ancestor_splits[1]&65535u),float(ancestor_splits[1]>>16)};
    words[4][0]=float(ancestor_splits[2]&65535u);words[4][1]=float(ancestor_splits[2]>>16);
    return words;
}

} // namespace Slic3r::GUI
