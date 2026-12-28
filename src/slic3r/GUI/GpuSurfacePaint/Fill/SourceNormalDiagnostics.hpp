#pragma once
#include "BlockPredicates.hpp"
#include <iomanip>
#include <limits>
#include <locale>
#include <ostream>

namespace Slic3r::GUI::PageFill {
// Called only for a rejected normal, inside PaintProfiling's noexcept logger.
// max_digits10 preserves the actual float geometry, including very thin faces.
inline void write_invalid_source_normal(std::ostream& log, const InvalidSourceNormal& failure,
                                        float angle, const char* origin)
{
    log.imbue(std::locale::classic());
    log << std::defaultfloat << std::setprecision(std::numeric_limits<float>::max_digits10);
    const auto vector = [&](const Vec3f& value) {
        log << '(' << value.x() << ',' << value.y() << ',' << value.z() << ')';
    };
    log << "phase=gpu_paint_invalid_source_normal origin=" << origin
        << " source_facet=" << failure.source_facet
        << " index_base=0 coordinate_space=mesh_local vertex_indices=("
        << failure.vertex_indices[0] << ',' << failure.vertex_indices[1] << ',' << failure.vertex_indices[2] << ')';
    for (size_t i = 0; i < failure.vertices.size(); ++i) {
        log << " v" << i << '='; vector(failure.vertices[i]);
    }
    log << " normal="; vector(failure.normal);
    log << " normal_finite=" << (failure.normal.allFinite() ? 1 : 0)
        << " normal_squared_norm=" << failure.normal.squaredNorm()
        << " raw_cross="; vector(failure.raw_cross);
    log << " raw_cross_squared_norm=" << failure.raw_cross.squaredNorm()
        << " fill_angle_deg=" << angle;
}
} // namespace Slic3r::GUI::PageFill
