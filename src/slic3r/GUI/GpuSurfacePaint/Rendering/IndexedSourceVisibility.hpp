#ifndef slic3r_GUI_IndexedSourceVisibility_hpp_
#define slic3r_GUI_IndexedSourceVisibility_hpp_

#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/SurfacePaint/SurfacePaintHostMemory.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <utility>

namespace Slic3r::GUI {

inline constexpr uint32_t kGpuPaintSourceVisibilityMaxSegments = 4096u;
inline constexpr uint32_t kGpuPaintSourceVisibilityMinFacets = 4096u;
inline constexpr uint32_t kGpuPaintSourceVisibilityMaxDraws = 128u;
inline constexpr uint64_t kGpuPaintSourceVisibilityBudget = 1u << 20u;

struct GpuPaintIndexedSourceVisibilitySegment {
    uint32_t first_facet = 0u, facet_count = 0u;
    std::array<double, 3> low{}, high{}, normal_low{}, normal_high{};
    double plane_max = 0.;
    bool bounds_valid = true, facing_valid = true;
};

// Even replacing a populated directory retains less than 1 MiB in old+new
// vector payloads plus allocator charges. There is no per-facet retained table.
static_assert(2u * uint64_t(sizeof(GpuPaintIndexedSourceVisibilitySegment)) *
    kGpuPaintSourceVisibilityMaxSegments + 64u <= kGpuPaintSourceVisibilityBudget);

struct GpuPaintIndexedSourceVisibility {
    SurfacePaintHostVector<GpuPaintIndexedSourceVisibilitySegment,
        SurfacePaintHostMemoryKind::Directory> segments;
    uint32_t source_facets = 0u;
    bool valid() const noexcept { return source_facets != 0u && !segments.empty(); }
    void clear() noexcept { decltype(segments)().swap(segments); source_facets = 0u; }
    uint64_t allocated_bytes() const noexcept { return segments.capacity() * sizeof(segments.front()); }
};

// Skipping source shading is safe only when the later compact pass replaces
// those exact raster samples opaquely. Geometry and the source depth draw stay
// unchanged, including front/back rendering, mirrors and coincident facets.
struct GpuPaintCompactSourceShadeContract {
    bool exact_compact = false;
    bool exact_root_labels = false;
    bool centroid_surface = false;
    bool source_surface_depth = false;
    bool opaque_palette = false;
    bool overwrite_blend = false;
    bool replacement_raster_state = false;
    bool transient_free = false;
    bool diagnostics_free = false;
    bool shader_supported = false;
};

inline bool gpu_paint_skip_compact_replaced_source_shading(
    const GpuPaintCompactSourceShadeContract& contract) noexcept
{
    return contract.exact_compact && contract.exact_root_labels &&
        contract.centroid_surface && contract.source_surface_depth &&
        contract.opaque_palette && contract.overwrite_blend &&
        contract.replacement_raster_state &&
        contract.transient_free && contract.diagnostics_free &&
        contract.shader_supported;
}

// Indexed source order is immutable: a range always maps directly to the
// original glDrawElements index offset first_facet * 3. No mesh copy or reorder.
inline bool gpu_paint_build_indexed_source_visibility(
    const indexed_triangle_set& mesh, GpuPaintIndexedSourceVisibility& destination) noexcept
{
    if (mesh.indices.empty() || mesh.indices.size() > UINT32_MAX) {
        destination.clear();
        return false;
    }
    const auto old_rejections = surface_paint_host_memory_thread_rejections();
    try {
        GpuPaintIndexedSourceVisibility candidate;
        candidate.source_facets = uint32_t(mesh.indices.size());
        const uint32_t count = std::min(kGpuPaintSourceVisibilityMaxSegments,
            std::max(1u, candidate.source_facets / kGpuPaintSourceVisibilityMinFacets));
        candidate.segments.resize(count);
        for (uint32_t part = 0u; part < count; ++part) {
            auto& bounds = candidate.segments[part];
            bounds.first_facet = uint32_t(uint64_t(candidate.source_facets) * part / count);
            const uint32_t end = uint32_t(uint64_t(candidate.source_facets) * (part + 1u) / count);
            bounds.facet_count = end - bounds.first_facet;
            bounds.low.fill(std::numeric_limits<double>::infinity());
            bounds.high.fill(-std::numeric_limits<double>::infinity());
            bounds.normal_low = bounds.low;
            bounds.normal_high = bounds.high;
            bounds.plane_max = -std::numeric_limits<double>::infinity();
            for (uint32_t facet = bounds.first_facet; facet < end; ++facet) {
                const auto& triangle = mesh.indices[facet];
                std::array<Vec3d, 3> p;
                bool finite = true;
                for (size_t corner = 0u; corner < 3u; ++corner) {
                    const auto vertex = triangle[int(corner)];
                    if (vertex < 0 || size_t(vertex) >= mesh.vertices.size()) {
                        destination.clear();
                        return false;
                    }
                    p[corner] = mesh.vertices[size_t(vertex)].cast<double>();
                    finite = finite && p[corner].allFinite();
                }
                if (!finite) { bounds.bounds_valid = bounds.facing_valid = false; continue; }
                double magnitude = 0.;
                for (const auto& vertex : p)
                    for (size_t axis = 0u; axis < 3u; ++axis) {
                        bounds.low[axis] = std::min(bounds.low[axis], vertex[int(axis)]);
                        bounds.high[axis] = std::max(bounds.high[axis], vertex[int(axis)]);
                        magnitude = std::max(magnitude, std::abs(vertex[int(axis)]));
                    }
                const Vec3d normal = (p[1] - p[0]).cross(p[2] - p[0]);
                const double plane = -normal.dot(p[0]);
                // Inputs are exact source floats promoted to doubles. These
                // deliberately loose guards include subtraction/cross/dot
                // rounding even for large translated or almost-flat triangles.
                const double normal_guard = 1e-12 * (1. + magnitude * magnitude);
                const double plane_guard = 1e-12 * (1. + magnitude * magnitude * magnitude);
                if (!normal.allFinite() || !std::isfinite(plane) ||
                    normal.squaredNorm() <= 4. * normal_guard * normal_guard) {
                    bounds.facing_valid = false;
                    continue;
                }
                for (size_t axis = 0u; axis < 3u; ++axis) {
                    bounds.normal_low[axis] = std::min(bounds.normal_low[axis], normal[int(axis)] - normal_guard);
                    bounds.normal_high[axis] = std::max(bounds.normal_high[axis], normal[int(axis)] + normal_guard);
                }
                bounds.plane_max = std::max(bounds.plane_max, plane + plane_guard);
            }
        }
        destination = std::move(candidate);
        return true;
    } catch (...) {
        // Optional display acceleration cannot poison working admission.
        surface_paint_host_memory_thread_rejections() = old_rejections;
        destination.clear();
        return false;
    }
}

struct GpuPaintIndexedSourceVisibilityQuery {
    // OpenGL column vectors: clip = projection * view * model * local.
    Eigen::Matrix4d local_to_clip = Eigen::Matrix4d::Identity();
    // Optional absolute coefficient error bound, e.g. for composing the actual
    // float matrices sent to GLSL. Nonfinite/negative bounds fail visible.
    Eigen::Matrix4d clip_coefficient_error = Eigen::Matrix4d::Zero();
    // The GL owner must verify BACK culling and front winding against the model
    // view determinant. A mirror alone must never enable this proof.
    bool allow_backface = false;
    bool perspective = true;
    // Perspective: local camera position. Orthographic: local direction toward
    // camera (inverse model-view applied to direction +Z, no translation).
    Vec3d local_to_camera = Vec3d::Zero();
};

struct GpuPaintIndexedSourceDrawRange {
    uint32_t first_facet = 0u, facet_count = 0u;
};
struct GpuPaintIndexedSourceDrawPlan {
    bool enabled = false;
    std::array<GpuPaintIndexedSourceDrawRange, kGpuPaintSourceVisibilityMaxDraws> ranges{};
    uint32_t range_count = 0u, visible_facets = 0u;
    uint32_t frustum_culled_facets = 0u, backface_culled_facets = 0u;
};

inline bool gpu_paint_source_segment_outside_frustum(
    const GpuPaintIndexedSourceVisibilitySegment& bounds,
    const GpuPaintIndexedSourceVisibilityQuery& query) noexcept
{
    if (!bounds.bounds_valid) return false;
    for (size_t axis = 0u; axis < 3u; ++axis)
        if (!std::isfinite(bounds.low[axis]) || !std::isfinite(bounds.high[axis]) ||
            bounds.low[axis] > bounds.high[axis]) return false;
    for (int plane_axis = 0; plane_axis < 3; ++plane_axis)
        for (double sign : {-1., 1.}) {
            double upper = query.local_to_clip(3, 3) + sign * query.local_to_clip(plane_axis, 3);
            double scale = 1. + std::abs(query.local_to_clip(3, 3)) +
                std::abs(query.local_to_clip(plane_axis, 3));
            double error = query.clip_coefficient_error(3, 3) + query.clip_coefficient_error(plane_axis, 3);
            for (int axis = 0; axis < 3; ++axis) {
                const double coefficient = query.local_to_clip(3, axis) + sign * query.local_to_clip(plane_axis, axis);
                const double extent = std::max(std::abs(bounds.low[size_t(axis)]), std::abs(bounds.high[size_t(axis)]));
                upper += coefficient * (coefficient >= 0. ? bounds.high[size_t(axis)] : bounds.low[size_t(axis)]);
                scale += (std::abs(query.local_to_clip(3, axis)) + std::abs(query.local_to_clip(plane_axis, axis))) * extent;
                error += (query.clip_coefficient_error(3, axis) + query.clip_coefficient_error(plane_axis, axis)) * extent;
            }
            // Homogeneous half-space extrema are valid for the entire AABB,
            // including near-plane intersections and triangles crossing w=0.
            if (std::isfinite(upper) && std::isfinite(scale) && std::isfinite(error) &&
                upper < -(1e-5 * scale + error)) return true;
        }
    return false;
}

inline bool gpu_paint_source_segment_back_facing(
    const GpuPaintIndexedSourceVisibilitySegment& bounds,
    const GpuPaintIndexedSourceVisibilityQuery& query) noexcept
{
    if (!query.allow_backface || !bounds.facing_valid || !bounds.bounds_valid || !query.local_to_camera.allFinite() ||
        (!query.perspective && query.local_to_camera.isZero())) return false;
    double upper = query.perspective ? bounds.plane_max : 0.;
    double scale = 1. + std::abs(upper);
    for (size_t axis = 0u; axis < 3u; ++axis) {
        if (!std::isfinite(bounds.normal_low[axis]) || !std::isfinite(bounds.normal_high[axis]) ||
            bounds.normal_low[axis] > bounds.normal_high[axis]) return false;
        const double camera = query.local_to_camera[int(axis)];
        upper += camera * (camera >= 0. ? bounds.normal_high[axis] : bounds.normal_low[axis]);
        scale += std::abs(camera) * std::max(std::abs(bounds.normal_low[axis]), std::abs(bounds.normal_high[axis]));
    }
    if (!std::isfinite(upper) || !std::isfinite(scale) || upper >= -1e-5 * scale) return false;
    // Geometric back-facing alone is insufficient for a very thin triangle:
    // shader float transforms can change its projected winding. Bound the
    // error of all six products in the homogeneous (clip x,y,w) determinant.
    std::array<double, 3> clip_max{}, clip_error{};
    constexpr std::array<int, 3> clip_rows{0, 1, 3};
    for (size_t component = 0u; component < clip_rows.size(); ++component) {
        const int row = clip_rows[component];
        clip_max[component] = std::abs(query.local_to_clip(row, 3));
        clip_error[component] = query.clip_coefficient_error(row, 3);
        for (int axis = 0; axis < 3; ++axis) {
            if (!std::isfinite(bounds.low[size_t(axis)]) || !std::isfinite(bounds.high[size_t(axis)]) ||
                bounds.low[size_t(axis)] > bounds.high[size_t(axis)]) return false;
            const double extent = std::max(std::abs(bounds.low[size_t(axis)]), std::abs(bounds.high[size_t(axis)]));
            clip_max[component] += std::abs(query.local_to_clip(row, axis)) * extent;
            clip_error[component] += query.clip_coefficient_error(row, axis) * extent;
        }
        clip_error[component] += 32. * std::numeric_limits<double>::epsilon() * (1. + clip_max[component]);
        if (!std::isfinite(clip_max[component]) || !std::isfinite(clip_error[component]) ||
            clip_error[component] < 0.) return false;
    }
    const double x = clip_max[0], y = clip_max[1], w = clip_max[2];
    const double ex = clip_error[0], ey = clip_error[1], ew = clip_error[2];
    const double orientation_error = 6. * (ex*y*w + x*ey*w + x*y*ew +
        ex*ey*w + ex*y*ew + x*ey*ew + ex*ey*ew);
    const Vec3d row_x = query.local_to_clip.block<1, 3>(0, 0).transpose();
    const Vec3d row_y = query.local_to_clip.block<1, 3>(1, 0).transpose();
    const Vec3d row_w = query.local_to_clip.block<1, 3>(3, 0).transpose();
    const double facing_to_orientation = query.perspective ? std::abs(row_x.cross(row_y).dot(row_w)) :
        std::abs(row_x.cross(row_y).dot(query.local_to_camera) / query.local_to_camera.squaredNorm());
    const double projected_upper = facing_to_orientation * upper;
    const double threshold = orientation_error + facing_to_orientation * 1e-5 * scale;
    return std::isfinite(facing_to_orientation) && facing_to_orientation > 0. &&
        std::isfinite(projected_upper) && std::isfinite(threshold) && projected_upper < -threshold;
}

inline GpuPaintIndexedSourceDrawPlan gpu_paint_plan_indexed_source_visibility(
    const GpuPaintIndexedSourceVisibility& index,
    const GpuPaintIndexedSourceVisibilityQuery& query) noexcept
{
    GpuPaintIndexedSourceDrawPlan full;
    full.visible_facets = index.source_facets;
    if (!index.valid() || index.segments.size() > kGpuPaintSourceVisibilityMaxSegments ||
        !query.local_to_clip.allFinite() || !query.clip_coefficient_error.allFinite() ||
        (query.clip_coefficient_error.array() < 0.).any()) return full;
    GpuPaintIndexedSourceDrawPlan plan;
    uint64_t expected_facet = 0u;
    for (const auto& segment : index.segments) {
        if (!segment.facet_count || segment.first_facet != expected_facet ||
            uint64_t(segment.first_facet) + segment.facet_count > index.source_facets) return full;
        expected_facet += segment.facet_count;
        if (gpu_paint_source_segment_outside_frustum(segment, query)) {
            plan.frustum_culled_facets += segment.facet_count;
            continue;
        }
        if (gpu_paint_source_segment_back_facing(segment, query)) {
            plan.backface_culled_facets += segment.facet_count;
            continue;
        }
        plan.visible_facets += segment.facet_count;
        if (plan.range_count && uint64_t(plan.ranges[plan.range_count - 1u].first_facet) +
                plan.ranges[plan.range_count - 1u].facet_count == segment.first_facet) {
            plan.ranges[plan.range_count - 1u].facet_count += segment.facet_count;
        } else {
            if (plan.range_count == plan.ranges.size()) return full;
            plan.ranges[plan.range_count++] = {segment.first_facet, segment.facet_count};
        }
    }
    if (expected_facet != index.source_facets ||
        uint64_t(index.source_facets - plan.visible_facets) * 20u < index.source_facets) return full;
    plan.enabled = true;
    return plan;
}

} // namespace Slic3r::GUI
#endif
