#pragma once

#include "libslic3r/TriangleSelector.hpp"

#include <string>

namespace legacy_conversion_test {

// Six depth-9 red trees contain 2,097,150 nodes. The final one-edge
// partition forces the production entry path through legacy conversion.
inline Slic3r::TriangleSelector::TriangleSplittingData large_annotation(int red_roots = 6)
{
    std::string tree = "88443";
    for (unsigned depth = 1; depth < 9; ++depth)
        tree = tree + tree + tree + tree + '3';
    const std::string tail = "841";
    Slic3r::TriangleSelector::TriangleSplittingData data;
    for (int facet = 0; facet <= red_roots; ++facet) {
        data.triangles_to_split.emplace_back(facet, int(data.bitstream.size()));
        const std::string& text = facet < red_roots ? tree : tail;
        for (auto it = text.rbegin(); it != text.rend(); ++it) {
            const unsigned nibble = unsigned(*it - '0');
            for (unsigned bit = 0; bit < 4; ++bit)
                data.bitstream.push_back((nibble & (1u << bit)) != 0u);
        }
    }
    data.update_used_states(0u);
    return data;
}

} // namespace legacy_conversion_test
