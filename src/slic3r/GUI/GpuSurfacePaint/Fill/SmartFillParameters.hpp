#pragma once
#include "libslic3r/Point.hpp"
#include <memory>
#include <vector>

namespace Slic3r::GUI::PageFill {
// Borrow the selector's immutable source topology; never copy/expand its painted tree.
struct SmartFillParameters {
    std::shared_ptr<const std::vector<Vec3i32>> neighbors;
    Matrix3f normal_matrix = Matrix3f::Identity();
    float overhang_angle = 0.f;
    bool operator==(const SmartFillParameters& other) const {
        return neighbors == other.neighbors && normal_matrix == other.normal_matrix &&
            overhang_angle == other.overhang_angle;
    }
    bool operator!=(const SmartFillParameters& other) const { return !(*this == other); }
};
}
