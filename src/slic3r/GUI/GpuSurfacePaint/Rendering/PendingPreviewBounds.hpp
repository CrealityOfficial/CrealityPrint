#ifndef slic3r_GUI_PendingPreviewBounds_hpp_
#define slic3r_GUI_PendingPreviewBounds_hpp_
#include "libslic3r/BoundingBox.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <utility>
#include <vector>

namespace Slic3r::GUI {
// A conservative bound only: never changes the exact fragment footprint. All
// arguments are in an orthonormal frame (a circle group's axis points near Z).
inline BoundingBoxf3 gpu_pending_capsule_bounds(const Vec3d& a, const Vec3d& b,
    const Vec3d& direction, double radius, bool projected, const BoundingBoxf3& mesh)
{
    const Vec3d low = a.cwiseMin(b).array() - radius;
    const Vec3d high = a.cwiseMax(b).array() + radius;
    if (!projected) return BoundingBoxf3(low, high);
    // A projected capsule is unbounded along direction. Intersect its swept
    // AABB with the source mesh bounds to bound that parameter conservatively.
    // Use the entire endpoint box, not just the first endpoint/ray.
    double first = -std::numeric_limits<double>::infinity();
    double last = std::numeric_limits<double>::infinity();
    for (int axis = 0; axis != 3; ++axis) {
        if (std::abs(direction[axis]) < 1e-12) continue;
        const double t0 = (mesh.min[axis] - high[axis]) / direction[axis];
        const double t1 = (mesh.max[axis] - low[axis]) / direction[axis];
        first = std::max(first, std::min(t0, t1));
        last = std::min(last, std::max(t0, t1));
    }
    // Invalid/degenerate data disables rejection; it cannot hide accepted input.
    if (!std::isfinite(first) || !std::isfinite(last) || first > last) return mesh;
    const Vec3d d0 = first * direction, d1 = last * direction;
    return BoundingBoxf3(low + d0.cwiseMin(d1), high + d0.cwiseMax(d1));
}

// Invert the actual float-packed rejection box used by the fragment shader.
// A failed/ill-conditioned inverse disables candidate culling.
inline BoundingBoxf3 gpu_pending_group_local_bounds(const Vec3d& low, const Vec3d& high,
    const Matrix3d& local_to_frame, const BoundingBoxf3& mesh,
    std::array<Vec3d, 8>* corners = nullptr)
{
    if (!mesh.defined || !low.allFinite() || !high.allFinite() ||
        !local_to_frame.allFinite() || std::abs(local_to_frame.determinant()) < 1e-20)
        return {};
    const Matrix3d inverse = local_to_frame.inverse();
    if (!inverse.allFinite() || inverse.norm() * local_to_frame.norm() > 1e6)
        return {};
    const double extent = mesh.min.cwiseAbs().cwiseMax(mesh.max.cwiseAbs()).maxCoeff();
    const double margin = 1e-4 + 1e-5 * local_to_frame.norm() * std::max(1., extent);
    BoundingBoxf3 result;
    for (int corner = 0; corner < 8; ++corner) {
        const Vec3d point((corner & 1) ? high.x() + margin : low.x() - margin,
            (corner & 2) ? high.y() + margin : low.y() - margin,
            (corner & 4) ? high.z() + margin : low.z() - margin);
        const Vec3d local = inverse * point;
        result.merge(local);
        if (corners) (*corners)[corner] = local;
    }
    return result;
}

// Conservative pixel rectangle of a source chunk. Near-plane crossings need
// the full viewport: projecting only its corners would underbound clipping.
inline std::array<int, 4> gpu_paint_projected_corners(const std::array<Vec3d, 8>& corners,
    const Eigen::Matrix4d& model_view, const Eigen::Matrix4d& projection, int width, int height)
{
    const std::array<int, 4> full{0, 0, width, height};
    if (width <= 0 || height <= 0) return full;
    // Match the uploaded float matrices and bound either GPU multiplication
    // order. Cancellation at large model coordinates must widen, not shrink,
    // the rectangle; near-plane uncertainty disables regional rendering.
    const Eigen::Matrix4d mv = model_view.cast<float>().cast<double>();
    const Eigen::Matrix4d pr = projection.cast<float>().cast<double>();
    const Eigen::Matrix4d mvp = pr * mv;
    const Eigen::Matrix4d error_matrix =
        (64. * std::numeric_limits<float>::epsilon()) * pr.cwiseAbs() * mv.cwiseAbs();
    double left = std::numeric_limits<double>::infinity(), bottom = left;
    double right = -left, top = -left;
    for (const Vec3d& corner : corners) {
        const Eigen::Vector4d point(corner.x(), corner.y(), corner.z(), 1.);
        const Eigen::Vector4d clip = mvp * point;
        const Eigen::Vector4d error = error_matrix * point.cwiseAbs();
        const double w0 = clip.w() - error.w(), w1 = clip.w() + error.w();
        if (!clip.allFinite() || !error.allFinite() || w0 <= 0. || clip.z()-error.z() <= -w0) return full;
        left = std::min({left, (clip.x()-error.x())/w0, (clip.x()-error.x())/w1});
        right = std::max({right, (clip.x()+error.x())/w0, (clip.x()+error.x())/w1});
        bottom = std::min({bottom, (clip.y()-error.y())/w0, (clip.y()-error.y())/w1});
        top = std::max({top, (clip.y()+error.y())/w0, (clip.y()+error.y())/w1});
    }
    const auto pixel = [](double ndc, int size, double margin) {
        return int(std::clamp((ndc + 1.) * .5 * size + margin, 0., double(size)));
    };
    return {pixel(left,width,-2.), pixel(bottom,height,-2.),
            pixel(right,width,3.), pixel(top,height,3.)};
}

inline std::array<int, 4> gpu_paint_projected_bounds(const BoundingBoxf3& box,
    const Eigen::Matrix4d& model_view, const Eigen::Matrix4d& projection, int width, int height)
{
    if (!box.defined) return {0,0,width,height};
    std::array<Vec3d, 8> corners;
    for (int i = 0; i < 8; ++i)
        corners[i] = Vec3d((i&1) ? box.max.x() : box.min.x(),
            (i&2) ? box.max.y() : box.min.y(), (i&4) ? box.max.z() : box.min.z());
    return gpu_paint_projected_corners(corners, model_view, projection, width, height);
}

inline bool gpu_pending_group_intersects_chunk(const BoundingBoxf3& chunk,
    const Matrix3d& frame, const Vec3d& low, const Vec3d& high)
{
    if (!chunk.defined) return true;
    const Vec3d center = frame * ((chunk.min+chunk.max)*.5);
    const Vec3d extent = frame.cwiseAbs() * ((chunk.max-chunk.min)*.5);
    const double margin = 1e-4 + 1e-5 * frame.norm() *
        std::max(1., chunk.min.cwiseAbs().cwiseMax(chunk.max.cwiseAbs()).maxCoeff());
    return !((center-extent).array() > high.array()+margin).any() &&
           !((center+extent).array() < low.array()-margin).any();
}

inline void gpu_paint_merge_source_ranges(std::vector<std::pair<int, int>>& ranges)
{
    std::sort(ranges.begin(), ranges.end());
    size_t count = 0;
    for (const auto range : ranges) {
        if (count != 0 && range.first <= ranges[count-1].second)
            ranges[count-1].second = std::max(ranges[count-1].second, range.second);
        else ranges[count++] = range;
    }
    ranges.resize(count);
}
} // namespace Slic3r::GUI
#endif
