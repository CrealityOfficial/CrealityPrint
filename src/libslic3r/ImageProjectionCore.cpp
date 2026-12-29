#include "ImageProjectionCore.hpp"

#include "TriangleMesh.hpp"
#include "AABBTreeIndirect.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <limits>

namespace Slic3r {
namespace {

constexpr double kProjectionEpsilon = 1e-12;
constexpr double kTransparentThreshold = 0.5 / 255.0;
constexpr uint32_t kMaximumSupportedDepth = 24;
constexpr double kAutomaticTargetImageFraction = 1.0 / 128.0;
constexpr double kMinimumAutomaticTargetPixelSpan = 2.0;

struct RgbaDouble
{
    double r = 0.0;
    double g = 0.0;
    double b = 0.0;
    double a = 0.0;
};

struct ScreenTriangle
{
    std::array<Vec2d, 3> vertices;
    bool                  valid = false;
};

struct ProjectionBuilder
{
    const RgbaRaster                    &raster;
    const indexed_triangle_set          &mesh;
    const ImageProjectionParameters     &parameters;
    const ImageProjectionCancelFn       &should_cancel;
    RgbaFacetsData                       candidate;
    size_t                               extra_nodes_available = 0;
    size_t                               node_count = 0;
    size_t                               leaf_count = 0;
    bool                                 budget_limited = false;
    bool                                 canceled = false;
    Vec3d                                normalized_camera_forward = Vec3d::Zero();
    double                               normal_orientation = 1.0;
    double                               target_leaf_pixel_span = 0.0;

    bool append_triangle(size_t triangle_idx);
    bool append_node(const std::array<Vec3d, 3> &world_vertices, uint32_t depth, bool front_facing);
    uint32_t sample_color_at(const Vec3d &world_point) const;
    uint32_t sample_color(const std::array<Vec3d, 3> &world_vertices) const;
    double sampled_color_delta(const std::array<Vec3d, 3> &world_vertices,
                               uint32_t &centroid_color) const;
};

bool finite_transform(const Transform3d &transform)
{
    return transform.matrix().allFinite();
}

bool valid_viewport(const std::array<int, 4> &viewport)
{
    return viewport[2] > 0 && viewport[3] > 0;
}

bool valid_mesh(const indexed_triangle_set &mesh)
{
    if (mesh.vertices.empty() || mesh.indices.empty() ||
        mesh.indices.size() > size_t(std::numeric_limits<int32_t>::max()))
        return false;

    for (const Vec3f &vertex : mesh.vertices) {
        if (!vertex.allFinite())
            return false;
    }
    for (const stl_triangle_vertex_indices &triangle : mesh.indices) {
        for (int corner = 0; corner < 3; ++corner) {
            if (triangle[corner] < 0 || size_t(triangle[corner]) >= mesh.vertices.size())
                return false;
        }
    }
    return true;
}

bool valid_parameters(const ImageProjectionParameters &parameters, size_t triangle_count)
{
    const double linear_determinant = parameters.mesh_to_world.linear().determinant();
    return finite_transform(parameters.mesh_to_world) &&
           std::isfinite(linear_determinant) && std::abs(linear_determinant) > kProjectionEpsilon &&
           parameters.view_projection.allFinite() &&
           parameters.camera_forward_world.allFinite() &&
           valid_viewport(parameters.viewport_xywh) &&
           parameters.overlay.valid() &&
           std::isfinite(parameters.image_opacity) &&
           parameters.image_opacity >= 0.0 && parameters.image_opacity <= 1.0 &&
           std::isfinite(parameters.front_face_max_dot) &&
           parameters.front_face_max_dot >= -1.0 && parameters.front_face_max_dot <= 1.0 &&
           (!parameters.front_faces_only ||
            parameters.camera_forward_world.squaredNorm() > kProjectionEpsilon) &&
           parameters.minimum_projected_subdivision_depth <= kMaximumSupportedDepth &&
           parameters.max_subdivision_depth <= kMaximumSupportedDepth &&
           std::isfinite(parameters.target_leaf_pixel_span) &&
           parameters.target_leaf_pixel_span >= 0.0 &&
           std::isfinite(parameters.color_split_threshold) &&
           parameters.color_split_threshold >= 0.0 &&
           parameters.node_budget <= size_t(std::numeric_limits<int32_t>::max()) / 4u &&
           triangle_count <= parameters.node_budget;
}

RgbaDouble unpack_rgba(uint32_t packed)
{
    return {
        double((packed >> 24) & 0xffu) / 255.0,
        double((packed >> 16) & 0xffu) / 255.0,
        double((packed >> 8) & 0xffu) / 255.0,
        double(packed & 0xffu) / 255.0
    };
}

uint8_t pack_channel(double value)
{
    return uint8_t(std::lround(std::clamp(value, 0.0, 1.0) * 255.0));
}

uint32_t pack_rgba(const RgbaDouble &color)
{
    return (uint32_t(pack_channel(color.r)) << 24) |
           (uint32_t(pack_channel(color.g)) << 16) |
           (uint32_t(pack_channel(color.b)) << 8) |
           uint32_t(pack_channel(color.a));
}

RgbaDouble raster_pixel(const RgbaRaster &raster, size_t x, size_t y)
{
    const size_t offset = (y * size_t(raster.width) + x) * 4;
    return {
        double(raster.pixels_rgba[offset + 0]) / 255.0,
        double(raster.pixels_rgba[offset + 1]) / 255.0,
        double(raster.pixels_rgba[offset + 2]) / 255.0,
        raster.alpha_mode == RgbaRasterAlphaMode::Opaque ?
            1.0 : double(raster.pixels_rgba[offset + 3]) / 255.0
    };
}

RgbaDouble lerp(const RgbaDouble &lhs, const RgbaDouble &rhs, double t)
{
    return {
        lhs.r + (rhs.r - lhs.r) * t,
        lhs.g + (rhs.g - lhs.g) * t,
        lhs.b + (rhs.b - lhs.b) * t,
        lhs.a + (rhs.a - lhs.a) * t
    };
}

RgbaDouble sample_bilinear(const RgbaRaster &raster, const Vec2d &uv)
{
    const double x = std::clamp(uv.x(), 0.0, 1.0) * double(raster.width > 1 ? raster.width - 1 : 0);
    const double y = std::clamp(uv.y(), 0.0, 1.0) * double(raster.height > 1 ? raster.height - 1 : 0);
    const size_t x0 = std::min<size_t>(size_t(std::floor(x)), size_t(raster.width - 1));
    const size_t y0 = std::min<size_t>(size_t(std::floor(y)), size_t(raster.height - 1));
    const size_t x1 = std::min<size_t>(x0 + 1, size_t(raster.width - 1));
    const size_t y1 = std::min<size_t>(y0 + 1, size_t(raster.height - 1));
    const double tx = x - double(x0);
    const double ty = y - double(y0);
    RgbaDouble c00 = raster_pixel(raster, x0, y0);
    RgbaDouble c10 = raster_pixel(raster, x1, y0);
    RgbaDouble c01 = raster_pixel(raster, x0, y1);
    RgbaDouble c11 = raster_pixel(raster, x1, y1);

    if (raster.alpha_mode == RgbaRasterAlphaMode::Straight) {
        auto premultiply = [](RgbaDouble &color) {
            color.r *= color.a;
            color.g *= color.a;
            color.b *= color.a;
        };
        premultiply(c00);
        premultiply(c10);
        premultiply(c01);
        premultiply(c11);
    }

    RgbaDouble result = lerp(lerp(c00, c10, tx), lerp(c01, c11, tx), ty);
    if (raster.alpha_mode == RgbaRasterAlphaMode::Straight) {
        if (result.a > kProjectionEpsilon) {
            result.r /= result.a;
            result.g /= result.a;
            result.b /= result.a;
        } else {
            result.r = result.g = result.b = 0.0;
        }
    }
    return result;
}

RgbaDouble source_over(const RgbaDouble &background, const RgbaDouble &overlay, double opacity)
{
    const double alpha = std::clamp(overlay.a, 0.0, 1.0) * opacity;
    if (alpha <= kTransparentThreshold)
        return background;

    const double background_alpha = std::clamp(background.a, 0.0, 1.0);
    const double output_alpha = std::clamp(alpha + background_alpha * (1.0 - alpha), 0.0, 1.0);
    if (output_alpha <= kProjectionEpsilon)
        return { overlay.r, overlay.g, overlay.b, 0.0 };
    const double background_factor = background_alpha * (1.0 - alpha);
    return {
        (overlay.r * alpha + background.r * background_factor) / output_alpha,
        (overlay.g * alpha + background.g * background_factor) / output_alpha,
        (overlay.b * alpha + background.b * background_factor) / output_alpha,
        output_alpha
    };
}

bool project_world_to_screen(const Matrix4d &view_projection,
                             const std::array<int, 4> &viewport,
                             const Vec3d &world,
                             Vec2d &screen,
                             bool require_xy_clip)
{
    const Vec4d clip = view_projection * Vec4d(world.x(), world.y(), world.z(), 1.0);
    if (!clip.allFinite() || clip.w() <= kProjectionEpsilon)
        return false;
    const Vec3d ndc = clip.head<3>() / clip.w();
    if (!ndc.allFinite() || ndc.z() < -1.0 || ndc.z() > 1.0 ||
        (require_xy_clip && (ndc.x() < -1.0 || ndc.x() > 1.0 || ndc.y() < -1.0 || ndc.y() > 1.0)))
        return false;

    screen.x() = double(viewport[0]) + (ndc.x() * 0.5 + 0.5) * double(viewport[2]);
    screen.y() = double(viewport[1]) + (1.0 - (ndc.y() * 0.5 + 0.5)) * double(viewport[3]);
    return screen.allFinite();
}

Vec2d rotate_screen_offset(const Vec2d &offset, double radians)
{
    const double c = std::cos(radians);
    const double s = std::sin(radians);
    return { offset.x() * c - offset.y() * s,
             offset.x() * s + offset.y() * c };
}

bool screen_to_overlay_uv(const ImageProjectionOverlay &overlay,
                          const Vec2d &screen,
                          Vec2d &uv,
                          bool reject_outside)
{
    const Vec2d center(overlay.left_px + 0.5 * overlay.width_px,
                       overlay.top_px + 0.5 * overlay.height_px);
    const Vec2d local = rotate_screen_offset(screen - center, -overlay.rotation_radians);
    uv.x() = (local.x() + 0.5 * overlay.width_px) / overlay.width_px;
    uv.y() = (local.y() + 0.5 * overlay.height_px) / overlay.height_px;
    if (!uv.allFinite())
        return false;
    if (!reject_outside)
        return true;
    constexpr double edge_tolerance = 1e-9;
    if (uv.x() < -edge_tolerance || uv.x() > 1.0 + edge_tolerance ||
        uv.y() < -edge_tolerance || uv.y() > 1.0 + edge_tolerance)
        return false;
    uv.x() = std::clamp(uv.x(), 0.0, 1.0);
    uv.y() = std::clamp(uv.y(), 0.0, 1.0);
    return true;
}

ScreenTriangle project_triangle(const std::array<Vec3d, 3> &world_vertices,
                                const ImageProjectionParameters &parameters)
{
    ScreenTriangle result;
    for (size_t corner = 0; corner < 3; ++corner) {
        if (!project_world_to_screen(parameters.view_projection,
                                     parameters.viewport_xywh,
                                     world_vertices[corner],
                                     result.vertices[corner],
                                     false))
            return result;
    }
    result.valid = true;
    return result;
}

bool triangle_intersects_overlay_bounds(const ScreenTriangle &triangle,
                                        const ImageProjectionOverlay &overlay)
{
    if (!triangle.valid)
        return false;
    std::array<Vec2d, 3> uv;
    for (size_t corner = 0; corner < 3; ++corner) {
        if (!screen_to_overlay_uv(overlay, triangle.vertices[corner], uv[corner], false))
            return false;
    }
    const double min_u = std::min({ uv[0].x(), uv[1].x(), uv[2].x() });
    const double max_u = std::max({ uv[0].x(), uv[1].x(), uv[2].x() });
    const double min_v = std::min({ uv[0].y(), uv[1].y(), uv[2].y() });
    const double max_v = std::max({ uv[0].y(), uv[1].y(), uv[2].y() });
    return max_u >= 0.0 && min_u <= 1.0 && max_v >= 0.0 && min_v <= 1.0;
}

double triangle_image_pixel_span(const ScreenTriangle &triangle,
                                 const ImageProjectionOverlay &overlay,
                                 const RgbaRaster &raster)
{
    if (!triangle.valid)
        return 0.0;
    std::array<Vec2d, 3> image_points;
    for (size_t corner = 0; corner < 3; ++corner) {
        Vec2d uv;
        if (!screen_to_overlay_uv(overlay, triangle.vertices[corner], uv, false))
            return 0.0;
        image_points[corner] = Vec2d(uv.x() * double(raster.width), uv.y() * double(raster.height));
    }
    return std::max({ (image_points[1] - image_points[0]).norm(),
                      (image_points[2] - image_points[1]).norm(),
                      (image_points[0] - image_points[2]).norm() });
}

std::array<std::array<Vec3d, 3>, 4> split_triangle(const std::array<Vec3d, 3> &vertices)
{
    const Vec3d ab = 0.5 * (vertices[0] + vertices[1]);
    const Vec3d bc = 0.5 * (vertices[1] + vertices[2]);
    const Vec3d ca = 0.5 * (vertices[2] + vertices[0]);
    return {
        std::array<Vec3d, 3> { vertices[0], ab, ca },
        std::array<Vec3d, 3> { ab, vertices[1], bc },
        std::array<Vec3d, 3> { bc, vertices[2], ca },
        std::array<Vec3d, 3> { ab, bc, ca }
    };
}

void append_nibble(std::vector<bool> &bits, unsigned code)
{
    for (unsigned bit = 0; bit < 4; ++bit)
        bits.push_back((code & (1u << bit)) != 0);
}

bool front_facing(const std::array<Vec3d, 3> &world_vertices,
                  const Vec3d &normalized_camera_forward,
                  double maximum_dot,
                  double normal_orientation)
{
    Vec3d normal = (world_vertices[1] - world_vertices[0]).cross(world_vertices[2] - world_vertices[0]);
    if (!normal.allFinite() || normal.squaredNorm() <= kProjectionEpsilon)
        return false;
    normal.normalize();
    normal *= normal_orientation;
    return normal.dot(normalized_camera_forward) <= maximum_dot;
}

std::string background_metadata(uint32_t rgba)
{
    char buffer[48];
    std::snprintf(buffer,
                  sizeof(buffer),
                  "{\"background_color\":\"#%02X%02X%02X%02X\"}",
                  unsigned((rgba >> 24) & 0xffu),
                  unsigned((rgba >> 16) & 0xffu),
                  unsigned((rgba >> 8) & 0xffu),
                  unsigned(rgba & 0xffu));
    return buffer;
}

double packed_rgba_delta(uint32_t lhs, uint32_t rhs)
{
    const auto channel_delta = [lhs, rhs](unsigned shift) {
        const int lhs_channel = int((lhs >> shift) & 0xffu);
        const int rhs_channel = int((rhs >> shift) & 0xffu);
        return double(std::abs(lhs_channel - rhs_channel)) / 255.0;
    };
    return std::max({ channel_delta(24), channel_delta(16),
                      channel_delta(8), channel_delta(0) });
}

uint32_t ProjectionBuilder::sample_color_at(const Vec3d &world_point) const
{
    Vec2d screen;
    if (!project_world_to_screen(parameters.view_projection,
                                 parameters.viewport_xywh,
                                 world_point,
                                 screen,
                                 true))
        return parameters.background_rgba;
    Vec2d uv;
    if (!screen_to_overlay_uv(parameters.overlay, screen, uv, true))
        return parameters.background_rgba;

    const RgbaDouble overlay = sample_bilinear(raster, uv);
    if (parameters.apply_transparency_as_background) {
        RgbaDouble stored = overlay;
        stored.a = std::clamp(stored.a * parameters.image_opacity, 0.0, 1.0);
        return pack_rgba(stored);
    }
    return pack_rgba(source_over(unpack_rgba(parameters.background_rgba),
                                 overlay,
                                 parameters.image_opacity));
}

uint32_t ProjectionBuilder::sample_color(const std::array<Vec3d, 3> &world_vertices) const
{
    return sample_color_at((world_vertices[0] + world_vertices[1] + world_vertices[2]) / 3.0);
}

double ProjectionBuilder::sampled_color_delta(
    const std::array<Vec3d, 3> &world_vertices,
    uint32_t &centroid_color) const
{
    const std::array<uint32_t, 3> vertex_colors {
        sample_color_at(world_vertices[0]),
        sample_color_at(world_vertices[1]),
        sample_color_at(world_vertices[2])
    };
    centroid_color = sample_color(world_vertices);
    return std::max({ packed_rgba_delta(vertex_colors[0], vertex_colors[1]),
                      packed_rgba_delta(vertex_colors[1], vertex_colors[2]),
                      packed_rgba_delta(vertex_colors[2], vertex_colors[0]),
                      packed_rgba_delta(vertex_colors[0], centroid_color),
                      packed_rgba_delta(vertex_colors[1], centroid_color),
                      packed_rgba_delta(vertex_colors[2], centroid_color) });
}

bool ProjectionBuilder::append_node(const std::array<Vec3d, 3> &world_vertices,
                                    uint32_t depth,
                                    bool is_front_facing)
{
    if (should_cancel && should_cancel()) {
        canceled = true;
        return false;
    }

    ++node_count;
    const ScreenTriangle screen_triangle = project_triangle(world_vertices, parameters);
    const bool overlay_intersection = is_front_facing &&
        triangle_intersects_overlay_bounds(screen_triangle, parameters.overlay);
    const double pixel_span = overlay_intersection ?
        triangle_image_pixel_span(screen_triangle, parameters.overlay, raster) : 0.0;
    const uint32_t minimum_depth = std::min(parameters.minimum_projected_subdivision_depth,
                                             parameters.max_subdivision_depth);
    const bool may_split = overlay_intersection && depth < parameters.max_subdivision_depth;
    const bool minimum_depth_split = may_split && depth < minimum_depth;
    const bool spatial_resolution_split = may_split && pixel_span > target_leaf_pixel_span;
    uint32_t sampled_centroid_color = parameters.background_rgba;
    bool has_sampled_centroid = false;
    bool color_detail_split = false;
    if (spatial_resolution_split && !minimum_depth_split && !parameters.force_target_resolution) {
        const double max_delta = sampled_color_delta(world_vertices, sampled_centroid_color);
        has_sampled_centroid = true;
        color_detail_split = max_delta > parameters.color_split_threshold;
    }
    const bool wants_split = minimum_depth_split ||
        (spatial_resolution_split &&
         (parameters.force_target_resolution || color_detail_split));

    if (wants_split && extra_nodes_available >= 4) {
        extra_nodes_available -= 4;
        append_nibble(candidate.bitstream, 3u);
        const auto children = split_triangle(world_vertices);
        // Orca's facet tree codec and SurfaceColorSourceResolver consume the
        // four children in descending index order.
        for (int child = 3; child >= 0; --child) {
            if (!append_node(children[size_t(child)], depth + 1, is_front_facing))
                return false;
        }
        return true;
    }

    if (wants_split)
        budget_limited = true;
    append_nibble(candidate.bitstream, 0u);
    candidate.colors_rgba.push_back(is_front_facing ?
        (has_sampled_centroid ? sampled_centroid_color : sample_color(world_vertices)) :
        parameters.background_rgba);
    ++leaf_count;
    return true;
}

bool ProjectionBuilder::append_triangle(size_t triangle_idx)
{
    if (should_cancel && should_cancel()) {
        canceled = true;
        return false;
    }
    if (candidate.bitstream.size() > size_t(std::numeric_limits<int32_t>::max()) ||
        candidate.colors_rgba.size() > size_t(std::numeric_limits<int32_t>::max()))
        return false;

    candidate.triangles_to_split.push_back({ int32_t(triangle_idx),
                                             int32_t(candidate.bitstream.size()),
                                             int32_t(candidate.colors_rgba.size()) });
    const stl_triangle_vertex_indices &indices = mesh.indices[triangle_idx];
    std::array<Vec3d, 3> world_vertices;
    for (size_t corner = 0; corner < 3; ++corner)
        world_vertices[corner] = parameters.mesh_to_world * mesh.vertices[size_t(indices[int(corner)])].cast<double>();

    const bool is_front_facing = !parameters.front_faces_only ||
        front_facing(world_vertices,
                     normalized_camera_forward,
                     parameters.front_face_max_dot,
                     normal_orientation);
    return append_node(world_vertices, 0, is_front_facing);
}

} // namespace

bool ImageProjectionOverlay::valid() const
{
    return std::isfinite(left_px) && std::isfinite(top_px) &&
           std::isfinite(width_px) && width_px > 0.0 &&
           std::isfinite(height_px) && height_px > 0.0 &&
           std::isfinite(rotation_radians);
}

std::array<Vec2d, 4> image_projection_overlay_corners(const ImageProjectionOverlay &overlay)
{
    const Vec2d center(overlay.left_px + 0.5 * overlay.width_px,
                       overlay.top_px + 0.5 * overlay.height_px);
    const double half_width = 0.5 * overlay.width_px;
    const double half_height = 0.5 * overlay.height_px;
    const std::array<Vec2d, 4> local_corners {
        Vec2d(-half_width, -half_height),
        Vec2d( half_width, -half_height),
        Vec2d( half_width,  half_height),
        Vec2d(-half_width,  half_height)
    };

    std::array<Vec2d, 4> result;
    for (size_t corner = 0; corner < result.size(); ++corner)
        result[corner] = center + rotate_screen_offset(local_corners[corner], overlay.rotation_radians);
    return result;
}

bool image_projection_overlay_contains(const ImageProjectionOverlay &overlay,
                                       const Vec2d &screen_px,
                                       double padding_px)
{
    if (!overlay.valid() || !screen_px.allFinite() ||
        !std::isfinite(padding_px) || padding_px < 0.0)
        return false;

    const Vec2d center(overlay.left_px + 0.5 * overlay.width_px,
                       overlay.top_px + 0.5 * overlay.height_px);
    const Vec2d local = rotate_screen_offset(screen_px - center, -overlay.rotation_radians);
    return std::abs(local.x()) <= 0.5 * overlay.width_px + padding_px &&
           std::abs(local.y()) <= 0.5 * overlay.height_px + padding_px;
}

ImageProjectionResult project_rgba_raster_to_facets(
    const RgbaRaster &raster,
    const indexed_triangle_set &mesh,
    const ImageProjectionParameters &parameters,
    const ImageProjectionCancelFn &should_cancel)
{
    ImageProjectionResult result;
    if (!raster.valid()) {
        result.status = ImageProjectionStatus::InvalidRaster;
        return result;
    }
    if (!valid_mesh(mesh)) {
        result.status = ImageProjectionStatus::InvalidMesh;
        return result;
    }
    if (!valid_parameters(parameters, mesh.indices.size())) {
        result.status = mesh.indices.size() > parameters.node_budget ?
            ImageProjectionStatus::BudgetTooSmall : ImageProjectionStatus::InvalidParameters;
        return result;
    }
    if (should_cancel && should_cancel()) {
        result.status = ImageProjectionStatus::Canceled;
        return result;
    }

    ProjectionBuilder builder { raster, mesh, parameters, should_cancel };
    builder.extra_nodes_available = parameters.node_budget - mesh.indices.size();
    builder.target_leaf_pixel_span = parameters.target_leaf_pixel_span > 0.0 ?
        parameters.target_leaf_pixel_span :
        std::max(double(std::max(raster.width, raster.height)) * kAutomaticTargetImageFraction,
                 kMinimumAutomaticTargetPixelSpan);
    if (parameters.front_faces_only)
        builder.normalized_camera_forward = parameters.camera_forward_world.normalized();
    builder.normal_orientation = parameters.mesh_to_world.linear().determinant() < 0.0 ? -1.0 : 1.0;
    builder.candidate.triangles_to_split.reserve(mesh.indices.size());
    builder.candidate.bitstream.reserve(mesh.indices.size() * 4);
    builder.candidate.colors_rgba.reserve(mesh.indices.size());
    builder.candidate.metadata_json = background_metadata(parameters.background_rgba);

    for (size_t triangle_idx = 0; triangle_idx < mesh.indices.size(); ++triangle_idx) {
        if (!builder.append_triangle(triangle_idx)) {
            result.status = builder.canceled ? ImageProjectionStatus::Canceled : ImageProjectionStatus::InternalError;
            return result;
        }
    }

    if (!builder.candidate.valid()) {
        result.status = ImageProjectionStatus::InternalError;
        return result;
    }
    result.status = builder.budget_limited ?
        ImageProjectionStatus::SuccessBudgetLimited : ImageProjectionStatus::Success;
    result.facets = std::move(builder.candidate);
    result.node_count = builder.node_count;
    result.leaf_count = builder.leaf_count;
    return result;
}

namespace {

constexpr float kAtlasMinimumIslandDimension = 1e-4f;
constexpr double kAtlasRasterTolerance = 0.7072;
constexpr int32_t kGeneratedAtlasUvMapVersion = 1;
constexpr size_t kInvalidAtlasTriangle = std::numeric_limits<size_t>::max();

enum class AtlasBuildStatus : uint8_t {
    Success,
    Failed,
    BudgetTooSmall,
    Canceled
};

struct AtlasIsland
{
    size_t tri_idx = 0;
    std::array<Vec2f, 3> local_uvs;
    float width = 0.f;
    float height = 0.f;
    int rect_width = 0;
    int rect_height = 0;
    int x = 0;
    int y = 0;
};

struct AtlasLayout
{
    int padding_px = 0;
    float scale = 0.f;
    std::vector<AtlasIsland> islands;
    std::vector<int> island_by_triangle;
};

struct AtlasProjectedTriangle
{
    std::array<Vec3d, 3> world_vertices;
    std::array<Vec2d, 3> screen_vertices;
    std::array<double, 3> ndc_depths;
    bool projected = false;
    bool front_facing = false;
};

struct AtlasVisibilityTriangle
{
    std::array<Vec2d, 3> vertices;
    std::array<double, 3> depths;
    size_t key;
};

struct AtlasVisibilityMap
{
    double left = 0.0;
    double top = 0.0;
    double scale = 0.0;
    int width = 0;
    int height = 0;
    std::vector<double> depth;
    std::vector<size_t> triangle_indices;
    std::vector<AtlasVisibilityTriangle> triangles;
    AABBTreeIndirect::Tree2d triangle_tree;

    bool valid() const
    {
        return width > 0 && height > 0 && scale > 0.0 &&
               depth.size() == size_t(width) * size_t(height) &&
               triangle_indices.size() == depth.size();
    }
};

bool atlas_cancel_requested(const ImageProjectionCancelFn &should_cancel)
{
    return should_cancel && should_cancel();
}

bool atlas_pixel_count(uint32_t size, size_t &count)
{
    if (size == 0 || size > uint32_t(std::numeric_limits<int>::max()))
        return false;
    const size_t value = size_t(size);
    if (value > std::numeric_limits<size_t>::max() / value)
        return false;
    count = value * value;
    return count <= std::numeric_limits<size_t>::max() / 4u;
}

bool valid_atlas_projection_parameters(const ImageProjectionAtlasParameters &parameters)
{
    const ImageProjectionParameters &projection = parameters.projection;
    const double linear_determinant = projection.mesh_to_world.linear().determinant();
    size_t ignored_pixel_count = 0;
    return finite_transform(projection.mesh_to_world) &&
           std::isfinite(linear_determinant) && std::abs(linear_determinant) > kProjectionEpsilon &&
           projection.view_projection.allFinite() &&
           projection.camera_forward_world.allFinite() &&
           valid_viewport(projection.viewport_xywh) &&
           projection.overlay.valid() &&
           std::isfinite(projection.image_opacity) &&
           projection.image_opacity >= 0.0 && projection.image_opacity <= 1.0 &&
           std::isfinite(projection.front_face_max_dot) &&
           projection.front_face_max_dot >= -1.0 && projection.front_face_max_dot <= 1.0 &&
           (!projection.front_faces_only ||
            projection.camera_forward_world.squaredNorm() > kProjectionEpsilon) &&
           atlas_pixel_count(parameters.atlas_size, ignored_pixel_count) &&
           parameters.preferred_padding_texels <= 2 &&
           (!parameters.occlusion_enabled ||
            (parameters.visibility_map_max_dimension > 0 &&
             parameters.visibility_map_max_dimension <= uint32_t(std::numeric_limits<int>::max()) &&
             parameters.visibility_pixel_budget > 0 &&
             std::isfinite(parameters.visibility_depth_tolerance) &&
             parameters.visibility_depth_tolerance >= 0.0));
}

bool project_world_to_screen_and_depth(const Matrix4d &view_projection,
                                       const std::array<int, 4> &viewport,
                                       const Vec3d &world,
                                       Vec2d &screen,
                                       double &ndc_depth,
                                       bool require_xy_clip)
{
    const Vec4d clip = view_projection * Vec4d(world.x(), world.y(), world.z(), 1.0);
    if (!clip.allFinite() || clip.w() <= kProjectionEpsilon)
        return false;
    const Vec3d ndc = clip.head<3>() / clip.w();
    if (!ndc.allFinite() || ndc.z() < -1.0 || ndc.z() > 1.0 ||
        (require_xy_clip &&
         (ndc.x() < -1.0 || ndc.x() > 1.0 || ndc.y() < -1.0 || ndc.y() > 1.0)))
        return false;

    screen.x() = double(viewport[0]) + (ndc.x() * 0.5 + 0.5) * double(viewport[2]);
    screen.y() = double(viewport[1]) + (1.0 - (ndc.y() * 0.5 + 0.5)) * double(viewport[3]);
    ndc_depth = ndc.z();
    return screen.allFinite() && std::isfinite(ndc_depth);
}

bool make_atlas_island(const std::array<Vec3d, 3> &vertices,
                       size_t triangle_idx,
                       AtlasIsland &island)
{
    const double edge_01 = (vertices[1] - vertices[0]).norm();
    const double edge_12 = (vertices[2] - vertices[1]).norm();
    const double edge_20 = (vertices[0] - vertices[2]).norm();

    int a = 0;
    int b = 1;
    int c = 2;
    double base_length = edge_01;
    if (edge_12 > base_length) {
        a = 1;
        b = 2;
        c = 0;
        base_length = edge_12;
    }
    if (edge_20 > base_length) {
        a = 2;
        b = 0;
        c = 1;
        base_length = edge_20;
    }
    if (!std::isfinite(base_length) || base_length <= kProjectionEpsilon)
        return false;

    const Vec3d base = vertices[size_t(b)] - vertices[size_t(a)];
    const Vec3d side = vertices[size_t(c)] - vertices[size_t(a)];
    const double projected = side.dot(base) / base_length;
    const double height_sq = std::max(0.0, side.squaredNorm() - projected * projected);
    const double height = std::sqrt(height_sq);
    if (!std::isfinite(projected) || !std::isfinite(height))
        return false;

    std::array<Vec2f, 3> local_uvs;
    local_uvs[size_t(a)] = Vec2f(0.f, 0.f);
    local_uvs[size_t(b)] = Vec2f(float(base_length), 0.f);
    local_uvs[size_t(c)] = Vec2f(float(projected), float(height));
    if (!local_uvs[0].allFinite() || !local_uvs[1].allFinite() || !local_uvs[2].allFinite())
        return false;

    const float min_x = std::min({ local_uvs[0].x(), local_uvs[1].x(), local_uvs[2].x() });
    const float min_y = std::min({ local_uvs[0].y(), local_uvs[1].y(), local_uvs[2].y() });
    const float max_x = std::max({ local_uvs[0].x(), local_uvs[1].x(), local_uvs[2].x() });
    const float max_y = std::max({ local_uvs[0].y(), local_uvs[1].y(), local_uvs[2].y() });
    for (Vec2f &uv : local_uvs)
        uv -= Vec2f(min_x, min_y);

    island.tri_idx = triangle_idx;
    island.local_uvs = local_uvs;
    island.width = std::max(max_x - min_x, kAtlasMinimumIslandDimension);
    island.height = std::max(max_y - min_y, kAtlasMinimumIslandDimension);
    return std::isfinite(island.width) && std::isfinite(island.height);
}

AtlasBuildStatus pack_atlas_islands(std::vector<AtlasIsland> &islands,
                                    uint32_t texture_size,
                                    int padding_px,
                                    float scale,
                                    const ImageProjectionCancelFn &should_cancel)
{
    if (islands.empty() || texture_size == 0 || !std::isfinite(scale) || scale <= 0.f)
        return AtlasBuildStatus::Failed;

    const int atlas_size = int(texture_size);
    for (AtlasIsland &island : islands) {
        if (atlas_cancel_requested(should_cancel))
            return AtlasBuildStatus::Canceled;
        const double scaled_width = std::ceil(double(island.width) * double(scale));
        const double scaled_height = std::ceil(double(island.height) * double(scale));
        if (!std::isfinite(scaled_width) || !std::isfinite(scaled_height) ||
            scaled_width > double(std::numeric_limits<int>::max() - 1 - padding_px * 2) ||
            scaled_height > double(std::numeric_limits<int>::max() - 1 - padding_px * 2))
            return AtlasBuildStatus::Failed;
        const int content_width = std::max(1, int(scaled_width)) + 1;
        const int content_height = std::max(1, int(scaled_height)) + 1;
        island.rect_width = content_width + padding_px * 2;
        island.rect_height = content_height + padding_px * 2;
        if (island.rect_width > atlas_size || island.rect_height > atlas_size)
            return AtlasBuildStatus::Failed;
    }

    std::vector<size_t> order(islands.size());
    for (size_t idx = 0; idx < order.size(); ++idx)
        order[idx] = idx;
    std::sort(order.begin(), order.end(), [&islands](size_t lhs, size_t rhs) {
        const AtlasIsland &a = islands[lhs];
        const AtlasIsland &b = islands[rhs];
        if (a.rect_height != b.rect_height)
            return a.rect_height > b.rect_height;
        if (a.rect_width != b.rect_width)
            return a.rect_width > b.rect_width;
        return a.tri_idx < b.tri_idx;
    });

    int x = 0;
    int y = 0;
    int row_height = 0;
    for (const size_t island_idx : order) {
        if (atlas_cancel_requested(should_cancel))
            return AtlasBuildStatus::Canceled;
        AtlasIsland &island = islands[island_idx];
        if (x + island.rect_width > atlas_size) {
            y += row_height;
            x = 0;
            row_height = 0;
        }
        if (y + island.rect_height > atlas_size)
            return AtlasBuildStatus::Failed;
        island.x = x;
        island.y = y;
        x += island.rect_width;
        row_height = std::max(row_height, island.rect_height);
    }
    return AtlasBuildStatus::Success;
}

AtlasBuildStatus pack_atlas_layout(AtlasLayout &atlas,
                                   uint32_t texture_size,
                                   uint32_t preferred_padding_texels,
                                   const ImageProjectionCancelFn &should_cancel)
{
    if (atlas.islands.empty())
        return AtlasBuildStatus::Failed;

    float max_dimension = 0.f;
    for (const AtlasIsland &island : atlas.islands) {
        if (atlas_cancel_requested(should_cancel))
            return AtlasBuildStatus::Canceled;
        max_dimension = std::max({ max_dimension, island.width, island.height });
    }
    if (!std::isfinite(max_dimension) || max_dimension <= float(kProjectionEpsilon))
        return AtlasBuildStatus::Failed;

    for (int padding_px = int(preferred_padding_texels); padding_px >= 0; --padding_px) {
        const float available = float(int(texture_size) - padding_px * 2 - 1);
        if (available <= 0.f)
            continue;

        float high = available / max_dimension;
        if (!std::isfinite(high) || high <= 0.f)
            continue;

        bool found = false;
        std::vector<AtlasIsland> best;
        float best_scale = 0.f;
        float upper = high;
        for (int attempt = 0; attempt < 12; ++attempt) {
            if (atlas_cancel_requested(should_cancel))
                return AtlasBuildStatus::Canceled;
            std::vector<AtlasIsland> candidate = atlas.islands;
            const AtlasBuildStatus packed = pack_atlas_islands(
                candidate, texture_size, padding_px, high, should_cancel);
            if (packed == AtlasBuildStatus::Canceled)
                return packed;
            if (packed == AtlasBuildStatus::Success) {
                found = true;
                best = std::move(candidate);
                best_scale = high;
                break;
            }
            upper = high;
            high *= 0.5f;
        }
        if (!found)
            continue;

        float low = best_scale;
        high = upper;
        for (int iteration = 0; iteration < 24; ++iteration) {
            if (atlas_cancel_requested(should_cancel))
                return AtlasBuildStatus::Canceled;
            const float mid = (low + high) * 0.5f;
            std::vector<AtlasIsland> candidate = atlas.islands;
            const AtlasBuildStatus packed = pack_atlas_islands(
                candidate, texture_size, padding_px, mid, should_cancel);
            if (packed == AtlasBuildStatus::Canceled)
                return packed;
            if (packed == AtlasBuildStatus::Success) {
                low = mid;
                best = std::move(candidate);
                best_scale = mid;
            } else {
                high = mid;
            }
        }

        atlas.padding_px = padding_px;
        atlas.scale = best_scale;
        atlas.islands = std::move(best);
        std::fill(atlas.island_by_triangle.begin(), atlas.island_by_triangle.end(), -1);
        for (size_t island_idx = 0; island_idx < atlas.islands.size(); ++island_idx) {
            const size_t triangle_idx = atlas.islands[island_idx].tri_idx;
            if (triangle_idx < atlas.island_by_triangle.size())
                atlas.island_by_triangle[triangle_idx] = int(island_idx);
        }
        return AtlasBuildStatus::Success;
    }
    return AtlasBuildStatus::BudgetTooSmall;
}

bool barycentric_weights_2d(const Vec2d &point,
                            const Vec2d &a,
                            const Vec2d &b,
                            const Vec2d &c,
                            Vec3d &weights)
{
    const Vec2d v0 = b - a;
    const Vec2d v1 = c - a;
    const Vec2d v2 = point - a;
    const double d00 = v0.dot(v0);
    const double d01 = v0.dot(v1);
    const double d11 = v1.dot(v1);
    const double d20 = v2.dot(v0);
    const double d21 = v2.dot(v1);
    const double denominator = d00 * d11 - d01 * d01;
    if (std::abs(denominator) <= kProjectionEpsilon)
        return false;

    weights.y() = (d11 * d20 - d01 * d21) / denominator;
    weights.z() = (d00 * d21 - d01 * d20) / denominator;
    weights.x() = 1.0 - weights.y() - weights.z();
    return weights.allFinite();
}

Vec3d normalized_nonnegative_barycentric(Vec3d weights)
{
    weights.x() = std::max(weights.x(), 0.0);
    weights.y() = std::max(weights.y(), 0.0);
    weights.z() = std::max(weights.z(), 0.0);
    const double sum = weights.sum();
    if (sum <= kProjectionEpsilon)
        return Vec3d::Constant(1.0 / 3.0);
    return weights / sum;
}

double distance_to_segment_2d(const Vec2d &point, const Vec2d &a, const Vec2d &b)
{
    const Vec2d segment = b - a;
    const double length_squared = segment.squaredNorm();
    if (length_squared <= kProjectionEpsilon)
        return (point - a).norm();
    const double t = std::clamp((point - a).dot(segment) / length_squared, 0.0, 1.0);
    return (point - (a + segment * t)).norm();
}

bool conservative_barycentric_weights_2d(const Vec2d &point,
                                         const Vec2d &a,
                                         const Vec2d &b,
                                         const Vec2d &c,
                                         double tolerance,
                                         Vec3d &weights)
{
    if (!barycentric_weights_2d(point, a, b, c, weights))
        return false;
    if (weights.x() >= -1e-4 && weights.y() >= -1e-4 && weights.z() >= -1e-4)
        return true;

    const double distance = std::min({ distance_to_segment_2d(point, a, b),
                                       distance_to_segment_2d(point, b, c),
                                       distance_to_segment_2d(point, c, a) });
    if (distance > tolerance)
        return false;
    weights = normalized_nonnegative_barycentric(weights);
    return true;
}

// Bilinear filtering can read texel centers almost one pixel away on each
// axis. Fill that full footprint inside the owning island, using the closest
// point on the surface rather than extrapolating beyond the triangle.
bool atlas_texture_barycentric_weights_2d(const Vec2d &point,
                                         const std::array<Vec2d, 3> &vertices,
                                         Vec3d &weights)
{
    if (!barycentric_weights_2d(point, vertices[0], vertices[1], vertices[2], weights))
        return false;
    if (weights.minCoeff() >= 0.0)
        return true;

    double nearest_distance_squared = std::numeric_limits<double>::infinity();
    Vec3d nearest_weights = Vec3d::Zero();
    for (size_t edge = 0; edge < 3; ++edge) {
        const size_t next = (edge + 1) % 3;
        const Vec2d segment = vertices[next] - vertices[edge];
        const double length_squared = segment.squaredNorm();
        const double t = length_squared > 0.0 ?
            std::clamp((point - vertices[edge]).dot(segment) / length_squared, 0.0, 1.0) : 0.0;
        const double distance_squared = (point - (vertices[edge] + t * segment)).squaredNorm();
        if (distance_squared < nearest_distance_squared) {
            nearest_distance_squared = distance_squared;
            nearest_weights = Vec3d::Zero();
            nearest_weights[int(edge)] = 1.0 - t;
            nearest_weights[int(next)] = t;
        }
    }
    // sqrt(2), with a small allowance for stored float UV coordinates.
    constexpr double filter_radius = 1.415;
    if (nearest_distance_squared > filter_radius * filter_radius)
        return false;
    weights = nearest_weights;
    return true;
}

bool make_projected_triangle(const indexed_triangle_set &mesh,
                             size_t triangle_idx,
                             const Transform3d &mesh_to_world,
                             const ImageProjectionParameters &projection,
                             AtlasProjectedTriangle &result)
{
    const stl_triangle_vertex_indices &indices = mesh.indices[triangle_idx];
    for (size_t corner = 0; corner < 3; ++corner) {
        result.world_vertices[corner] =
            mesh_to_world * mesh.vertices[size_t(indices[int(corner)])].cast<double>();
        if (!result.world_vertices[corner].allFinite())
            return false;
    }
    for (size_t corner = 0; corner < 3; ++corner) {
        if (!project_world_to_screen_and_depth(projection.view_projection,
                                               projection.viewport_xywh,
                                               result.world_vertices[corner],
                                               result.screen_vertices[corner],
                                               result.ndc_depths[corner],
                                               false))
            return true;
    }
    result.projected = true;
    return true;
}

bool projected_triangle_intersects_overlay(const AtlasProjectedTriangle &triangle,
                                           const ImageProjectionOverlay &overlay)
{
    ScreenTriangle screen_triangle;
    screen_triangle.vertices = triangle.screen_vertices;
    screen_triangle.valid = triangle.projected;
    return triangle_intersects_overlay_bounds(screen_triangle, overlay);
}

AtlasBuildStatus build_target_atlas_geometry(const indexed_triangle_set &mesh,
                                             const ImageProjectionAtlasParameters &parameters,
                                             const ImageProjectionCancelFn &should_cancel,
                                             AtlasLayout &layout,
                                             std::vector<AtlasProjectedTriangle> &triangles)
{
    const ImageProjectionParameters &projection = parameters.projection;
    triangles.resize(mesh.indices.size());
    layout.island_by_triangle.assign(mesh.indices.size(), -1);
    layout.islands.reserve(mesh.indices.size());

    Vec3d camera_forward = Vec3d::Zero();
    if (projection.front_faces_only)
        camera_forward = projection.camera_forward_world.normalized();
    const double normal_orientation =
        projection.mesh_to_world.linear().determinant() < 0.0 ? -1.0 : 1.0;

    for (size_t triangle_idx = 0; triangle_idx < mesh.indices.size(); ++triangle_idx) {
        if (atlas_cancel_requested(should_cancel))
            return AtlasBuildStatus::Canceled;
        AtlasProjectedTriangle &triangle = triangles[triangle_idx];
        if (!make_projected_triangle(mesh,
                                     triangle_idx,
                                     projection.mesh_to_world,
                                     projection,
                                     triangle))
            return AtlasBuildStatus::Failed;
        triangle.front_facing = !projection.front_faces_only ||
            front_facing(triangle.world_vertices,
                         camera_forward,
                         projection.front_face_max_dot,
                         normal_orientation);

        AtlasIsland island;
        if (make_atlas_island(triangle.world_vertices, triangle_idx, island))
            layout.islands.emplace_back(std::move(island));
    }
    if (layout.islands.empty())
        return AtlasBuildStatus::Failed;
    return pack_atlas_layout(layout,
                             parameters.atlas_size,
                             parameters.preferred_padding_texels,
                             should_cancel);
}

AtlasBuildStatus initialize_visibility_map(const ImageProjectionAtlasParameters &parameters,
                                           AtlasVisibilityMap &visibility)
{
    if (!parameters.occlusion_enabled)
        return AtlasBuildStatus::Success;

    const std::array<Vec2d, 4> corners =
        image_projection_overlay_corners(parameters.projection.overlay);
    double left = corners[0].x();
    double right = corners[0].x();
    double top = corners[0].y();
    double bottom = corners[0].y();
    for (const Vec2d &corner : corners) {
        left = std::min(left, corner.x());
        right = std::max(right, corner.x());
        top = std::min(top, corner.y());
        bottom = std::max(bottom, corner.y());
    }

    const std::array<int, 4> &viewport = parameters.projection.viewport_xywh;
    left = std::max(left, double(viewport[0]));
    right = std::min(right, double(viewport[0]) + double(viewport[2]));
    top = std::max(top, double(viewport[1]));
    bottom = std::min(bottom, double(viewport[1]) + double(viewport[3]));
    const double bounds_width = right - left;
    const double bounds_height = bottom - top;
    if (!(bounds_width > 0.0) || !(bounds_height > 0.0))
        return AtlasBuildStatus::Success;

    const double max_dimension = std::max(bounds_width, bounds_height);
    const double scale = max_dimension > double(parameters.visibility_map_max_dimension) ?
        double(parameters.visibility_map_max_dimension) / max_dimension : 1.0;
    const int width = std::max(1, int(std::ceil(bounds_width * scale)));
    const int height = std::max(1, int(std::ceil(bounds_height * scale)));
    if (size_t(width) > std::numeric_limits<size_t>::max() / size_t(height))
        return AtlasBuildStatus::BudgetTooSmall;
    const size_t pixel_count = size_t(width) * size_t(height);
    if (pixel_count > parameters.visibility_pixel_budget)
        return AtlasBuildStatus::BudgetTooSmall;

    visibility.left = left;
    visibility.top = top;
    visibility.scale = scale;
    visibility.width = width;
    visibility.height = height;
    visibility.depth.assign(pixel_count, std::numeric_limits<double>::infinity());
    visibility.triangle_indices.assign(pixel_count, kInvalidAtlasTriangle);
    return AtlasBuildStatus::Success;
}

AtlasBuildStatus rasterize_visibility_triangle(AtlasVisibilityMap &visibility,
                                               const AtlasProjectedTriangle &triangle,
                                               size_t triangle_key,
                                               const ImageProjectionOverlay &overlay,
                                               const ImageProjectionCancelFn &should_cancel)
{
    if (!visibility.valid() || !triangle.projected ||
        !projected_triangle_intersects_overlay(triangle, overlay))
        return AtlasBuildStatus::Success;

    const double min_screen_x = std::min({ triangle.screen_vertices[0].x(),
                                           triangle.screen_vertices[1].x(),
                                           triangle.screen_vertices[2].x() });
    const double max_screen_x = std::max({ triangle.screen_vertices[0].x(),
                                           triangle.screen_vertices[1].x(),
                                           triangle.screen_vertices[2].x() });
    const double min_screen_y = std::min({ triangle.screen_vertices[0].y(),
                                           triangle.screen_vertices[1].y(),
                                           triangle.screen_vertices[2].y() });
    const double max_screen_y = std::max({ triangle.screen_vertices[0].y(),
                                           triangle.screen_vertices[1].y(),
                                           triangle.screen_vertices[2].y() });
    const double visibility_right = visibility.left + double(visibility.width) / visibility.scale;
    const double visibility_bottom = visibility.top + double(visibility.height) / visibility.scale;
    if (max_screen_x < visibility.left || min_screen_x > visibility_right ||
        max_screen_y < visibility.top || min_screen_y > visibility_bottom)
        return AtlasBuildStatus::Success;

    visibility.triangles.push_back({ triangle.screen_vertices, triangle.ndc_depths, triangle_key });

    const int min_x = std::clamp(
        int(std::floor((min_screen_x - visibility.left) * visibility.scale)) - 1,
        0,
        visibility.width - 1);
    const int max_x = std::clamp(
        int(std::ceil((max_screen_x - visibility.left) * visibility.scale)) + 1,
        0,
        visibility.width - 1);
    const int min_y = std::clamp(
        int(std::floor((min_screen_y - visibility.top) * visibility.scale)) - 1,
        0,
        visibility.height - 1);
    const int max_y = std::clamp(
        int(std::ceil((max_screen_y - visibility.top) * visibility.scale)) + 1,
        0,
        visibility.height - 1);

    for (int y = min_y; y <= max_y; ++y) {
        if (atlas_cancel_requested(should_cancel))
            return AtlasBuildStatus::Canceled;
        for (int x = min_x; x <= max_x; ++x) {
            const Vec2d pixel(visibility.left + (double(x) + 0.5) / visibility.scale,
                              visibility.top + (double(y) + 0.5) / visibility.scale);
            Vec3d weights = Vec3d::Zero();
            if (!conservative_barycentric_weights_2d(pixel,
                                                       triangle.screen_vertices[0],
                                                       triangle.screen_vertices[1],
                                                       triangle.screen_vertices[2],
                                                       kAtlasRasterTolerance / visibility.scale,
                                                       weights))
                continue;
            const double depth = triangle.ndc_depths[0] * weights.x() +
                                 triangle.ndc_depths[1] * weights.y() +
                                 triangle.ndc_depths[2] * weights.z();
            const size_t pixel_idx = size_t(y) * size_t(visibility.width) + size_t(x);
            if (depth < visibility.depth[pixel_idx] ||
                (depth == visibility.depth[pixel_idx] &&
                 triangle_key < visibility.triangle_indices[pixel_idx])) {
                visibility.depth[pixel_idx] = depth;
                visibility.triangle_indices[pixel_idx] = triangle_key;
            }
        }
    }
    return AtlasBuildStatus::Success;
}

AtlasBuildStatus rasterize_visibility_mesh(AtlasVisibilityMap &visibility,
                                           const indexed_triangle_set &mesh,
                                           const Transform3d &mesh_to_world,
                                           const ImageProjectionParameters &projection,
                                           size_t &next_triangle_key,
                                           const ImageProjectionCancelFn &should_cancel)
{
    for (size_t triangle_idx = 0; triangle_idx < mesh.indices.size(); ++triangle_idx) {
        if (atlas_cancel_requested(should_cancel))
            return AtlasBuildStatus::Canceled;
        AtlasProjectedTriangle triangle;
        if (!make_projected_triangle(mesh,
                                     triangle_idx,
                                     mesh_to_world,
                                     projection,
                                     triangle))
            return AtlasBuildStatus::Failed;
        const AtlasBuildStatus status = rasterize_visibility_triangle(
            visibility,
            triangle,
            next_triangle_key++,
            projection.overlay,
            should_cancel);
        if (status != AtlasBuildStatus::Success)
            return status;
    }
    return AtlasBuildStatus::Success;
}

AtlasBuildStatus build_visibility_index(AtlasVisibilityMap &visibility,
                                       const ImageProjectionCancelFn &should_cancel)
{
    struct Input {
        size_t index;
        AABBTreeIndirect::Tree2d::BoundingBox bounds;
        Vec2d center;
        size_t idx() const { return index; }
        const AABBTreeIndirect::Tree2d::BoundingBox &bbox() const { return bounds; }
        const Vec2d &centroid() const { return center; }
    };
    std::vector<Input> input;
    input.reserve(visibility.triangles.size());
    for (size_t index = 0; index < visibility.triangles.size(); ++index) {
        if (atlas_cancel_requested(should_cancel))
            return AtlasBuildStatus::Canceled;
        const auto &triangle = visibility.triangles[index];
        const Vec2d minimum = triangle.vertices[0].cwiseMin(triangle.vertices[1]).cwiseMin(triangle.vertices[2]);
        const Vec2d maximum = triangle.vertices[0].cwiseMax(triangle.vertices[1]).cwiseMax(triangle.vertices[2]);
        input.push_back({ index, AABBTreeIndirect::Tree2d::BoundingBox(
            minimum - Vec2d::Constant(1e-7), maximum + Vec2d::Constant(1e-7)), (minimum + maximum) * 0.5 });
    }
    visibility.triangle_tree.build(std::move(input));
    return atlas_cancel_requested(should_cancel) ? AtlasBuildStatus::Canceled : AtlasBuildStatus::Success;
}

bool atlas_point_visible(const AtlasVisibilityMap &visibility,
                         const Vec2d &screen,
                         double ndc_depth,
                         double depth_tolerance,
                         size_t target_triangle_key)
{
    if (!visibility.valid())
        return true;
    const int x = int(std::floor((screen.x() - visibility.left) * visibility.scale));
    const int y = int(std::floor((screen.y() - visibility.top) * visibility.scale));
    if (x < 0 || x >= visibility.width || y < 0 || y >= visibility.height)
        return false;

    const size_t center_idx = size_t(y) * size_t(visibility.width) + size_t(x);
    const double front_depth = visibility.depth[center_idx];
    if (!std::isfinite(front_depth) ||
        visibility.triangle_indices[center_idx] == target_triangle_key ||
        ndc_depth <= front_depth + depth_tolerance)
        return true;

    // A coarse visibility texel stores depth at its center. On a sloped target
    // that center may fall on the adjacent triangle even though this sample is
    // on the same visible surface. A one-texel neighborhood preserves that
    // target identity without weakening depth rejection for unrelated keys.
    const int min_x = std::max(0, x - 1);
    const int max_x = std::min(visibility.width - 1, x + 1);
    const int min_y = std::max(0, y - 1);
    const int max_y = std::min(visibility.height - 1, y + 1);
    for (int nearby_y = min_y; nearby_y <= max_y; ++nearby_y) {
        for (int nearby_x = min_x; nearby_x <= max_x; ++nearby_x) {
            const size_t nearby_idx =
                size_t(nearby_y) * size_t(visibility.width) + size_t(nearby_x);
            if (visibility.triangle_indices[nearby_idx] == target_triangle_key)
                return true;
        }
    }
    // Coarse texels compare depth at their centers. On sloped or very small
    // faces this can reject a visible sample even when no nearby texel stores
    // its triangle key. Confirm such rejections at the actual screen point;
    // do not increase the depth tolerance or admit samples behind real geometry.
    bool target_covered = false;
    bool occluded = false;
    AABBTreeIndirect::traverse(visibility.triangle_tree,
        [&](const auto &node) { return node.bbox.contains(screen); },
        [&](const auto &node) {
            const auto &triangle = visibility.triangles[node.idx];
            const Vec2d ab = triangle.vertices[1] - triangle.vertices[0];
            const Vec2d ac = triangle.vertices[2] - triangle.vertices[0];
            const Vec2d ap = screen - triangle.vertices[0];
            const double determinant = cross2(ab, ac);
            if (!std::isfinite(determinant) || determinant == 0.0)
                return true;
            const double b = cross2(ap, ac) / determinant;
            const double c = cross2(ab, ap) / determinant;
            const Vec3d weights(1.0 - b - c, b, c);
            if (!weights.allFinite() || weights.minCoeff() < -1e-8)
                return true;
            target_covered = target_covered || triangle.key == target_triangle_key;
            const double depth = triangle.depths[0] * weights.x() +
                triangle.depths[1] * weights.y() + triangle.depths[2] * weights.z();
            if (std::isfinite(depth) && ndc_depth > depth + depth_tolerance) {
                occluded = true;
                return false;
            }
            return true;
        });
    return target_covered && !occluded;
}

AtlasBuildStatus initialize_atlas_texture(const AtlasLayout &layout,
                                          size_t triangle_count,
                                          const ImageProjectionAtlasParameters &parameters,
                                          const ImageProjectionCancelFn &should_cancel,
                                          ImageTextureData &texture)
{
    size_t pixel_count = 0;
    if (!atlas_pixel_count(parameters.atlas_size, pixel_count) ||
        pixel_count > parameters.atlas_pixel_budget)
        return AtlasBuildStatus::BudgetTooSmall;

    const RgbaDouble packed_background = unpack_rgba(parameters.projection.background_rgba);
    const std::array<uint8_t, 4> background {
        pack_channel(packed_background.r),
        pack_channel(packed_background.g),
        pack_channel(packed_background.b),
        uint8_t(parameters.preserve_source_coverage ? 0 : 255)
    };
    texture.image.width = parameters.atlas_size;
    texture.image.height = parameters.atlas_size;
    texture.image.alpha_mode = parameters.preserve_source_coverage ?
        RgbaRasterAlphaMode::Straight : RgbaRasterAlphaMode::Opaque;
    texture.image.pixels_rgba.resize(pixel_count * 4u);
    for (size_t pixel_idx = 0; pixel_idx < pixel_count; ++pixel_idx) {
        if ((pixel_idx & 16383u) == 0u && atlas_cancel_requested(should_cancel))
            return AtlasBuildStatus::Canceled;
        const size_t offset = pixel_idx * 4u;
        texture.image.pixels_rgba[offset + 0] = background[0];
        texture.image.pixels_rgba[offset + 1] = background[1];
        texture.image.pixels_rgba[offset + 2] = background[2];
        texture.image.pixels_rgba[offset + 3] = background[3];
    }

    texture.triangle_uvs.resize(triangle_count);
    texture.sampling.address_u = SurfaceTextureAddressMode::Clamp;
    texture.sampling.address_v = SurfaceTextureAddressMode::Clamp;
    texture.sampling.filter = SurfaceTextureFilterMode::Bilinear;
    texture.sampling.uv_origin = SurfaceUvOrigin::BottomLeft;
    texture.uv_map_generator_version = kGeneratedAtlasUvMapVersion;

    const float texture_size = float(parameters.atlas_size);
    for (const AtlasIsland &island : layout.islands) {
        if (atlas_cancel_requested(should_cancel))
            return AtlasBuildStatus::Canceled;
        SurfaceTriangleUv &triangle_uv = texture.triangle_uvs[island.tri_idx];
        triangle_uv.valid = 1;
        for (size_t corner = 0; corner < 3; ++corner) {
            const Vec2f pixel(float(island.x + layout.padding_px) + 0.5f +
                                  island.local_uvs[corner].x() * layout.scale,
                              float(island.y + layout.padding_px) + 0.5f +
                                  island.local_uvs[corner].y() * layout.scale);
            triangle_uv.uv[corner] = Vec2f(
                std::clamp(pixel.x() / texture_size, 0.f, 1.f),
                std::clamp(pixel.y() / texture_size, 0.f, 1.f));
        }
    }
    return AtlasBuildStatus::Success;
}

AtlasBuildStatus paint_atlas_texture(const RgbaRaster &source,
                                     const AtlasLayout &layout,
                                     const std::vector<AtlasProjectedTriangle> &triangles,
                                     const AtlasVisibilityMap &visibility,
                                     const ImageProjectionAtlasParameters &parameters,
                                     const ImageProjectionCancelFn &should_cancel,
                                     ImageTextureData &texture,
                                     size_t &painted_texel_count)
{
    const ImageProjectionParameters &projection = parameters.projection;
    RgbaDouble background = unpack_rgba(projection.background_rgba);
    background.a = 1.0;

    for (const AtlasIsland &island : layout.islands) {
        if (atlas_cancel_requested(should_cancel))
            return AtlasBuildStatus::Canceled;
        if (island.tri_idx >= triangles.size())
            return AtlasBuildStatus::Failed;
        const AtlasProjectedTriangle &triangle = triangles[island.tri_idx];
        if (!triangle.projected || !triangle.front_facing)
            continue;

        std::array<Vec2d, 3> pixel_vertices;
        for (size_t corner = 0; corner < 3; ++corner) {
            pixel_vertices[corner] = Vec2d(
                double(island.x + layout.padding_px) + 0.5 +
                    double(island.local_uvs[corner].x()) * double(layout.scale),
                double(island.y + layout.padding_px) + 0.5 +
                    double(island.local_uvs[corner].y()) * double(layout.scale));
        }
        const double min_u = std::min({ pixel_vertices[0].x(), pixel_vertices[1].x(), pixel_vertices[2].x() });
        const double max_u = std::max({ pixel_vertices[0].x(), pixel_vertices[1].x(), pixel_vertices[2].x() });
        const double min_v = std::min({ pixel_vertices[0].y(), pixel_vertices[1].y(), pixel_vertices[2].y() });
        const double max_v = std::max({ pixel_vertices[0].y(), pixel_vertices[1].y(), pixel_vertices[2].y() });
        const int min_x = std::clamp(int(std::floor(min_u)) - layout.padding_px,
                                     island.x,
                                     island.x + island.rect_width - 1);
        const int max_x = std::clamp(int(std::ceil(max_u)) + layout.padding_px,
                                     island.x,
                                     island.x + island.rect_width - 1);
        const int min_y = std::clamp(int(std::floor(min_v)) - layout.padding_px,
                                     island.y,
                                     island.y + island.rect_height - 1);
        const int max_y = std::clamp(int(std::ceil(max_v)) + layout.padding_px,
                                     island.y,
                                     island.y + island.rect_height - 1);

        for (int y = min_y; y <= max_y; ++y) {
            if (atlas_cancel_requested(should_cancel))
                return AtlasBuildStatus::Canceled;
            for (int x = min_x; x <= max_x; ++x) {
                Vec3d barycentric = Vec3d::Zero();
                if (!atlas_texture_barycentric_weights_2d(
                        Vec2d(double(x) + 0.5, double(y) + 0.5),
                        pixel_vertices, barycentric))
                    continue;

                const Vec3d world_point =
                    triangle.world_vertices[0] * barycentric.x() +
                    triangle.world_vertices[1] * barycentric.y() +
                    triangle.world_vertices[2] * barycentric.z();
                Vec2d screen;
                double ndc_depth = 0.0;
                if (!project_world_to_screen_and_depth(projection.view_projection,
                                                       projection.viewport_xywh,
                                                       world_point,
                                                       screen,
                                                       ndc_depth,
                                                       true))
                    continue;
                Vec2d source_uv;
                if (!screen_to_overlay_uv(projection.overlay, screen, source_uv, true))
                    continue;
                if (parameters.occlusion_enabled &&
                    !atlas_point_visible(visibility,
                                         screen,
                                         ndc_depth,
                                         parameters.visibility_depth_tolerance,
                                         island.tri_idx))
                    continue;

                const RgbaDouble sampled = sample_bilinear(source, source_uv);
                const RgbaDouble composed = parameters.preserve_source_coverage ?
                    RgbaDouble { sampled.r, sampled.g, sampled.b,
                        std::clamp(sampled.a * projection.image_opacity, 0.0, 1.0) } :
                    source_over(background, sampled, projection.image_opacity);
                const uint32_t raster_y = parameters.atlas_size - 1u - uint32_t(y);
                const size_t offset =
                    (size_t(raster_y) * size_t(parameters.atlas_size) + size_t(x)) * 4u;
                texture.image.pixels_rgba[offset + 0] = pack_channel(composed.r);
                texture.image.pixels_rgba[offset + 1] = pack_channel(composed.g);
                texture.image.pixels_rgba[offset + 2] = pack_channel(composed.b);
                texture.image.pixels_rgba[offset + 3] = pack_channel(composed.a);
                ++painted_texel_count;
            }
        }
    }
    return AtlasBuildStatus::Success;
}

AtlasBuildStatus build_atlas_visibility(
    const indexed_triangle_set &target_mesh,
    const std::vector<AtlasProjectedTriangle> &target_triangles,
    const ImageProjectionAtlasParameters &parameters,
    const ImageProjectionCancelFn &should_cancel,
    AtlasVisibilityMap &visibility)
{
    AtlasBuildStatus status = initialize_visibility_map(parameters, visibility);
    if (status != AtlasBuildStatus::Success || !visibility.valid())
        return status;

    // Reserve [0, target triangle count) as a stable key namespace. Painting
    // can then distinguish coarse-map self hits from genuinely closer sibling
    // geometry without relying on floating-point depth equality.
    size_t next_triangle_key = 0;
    for (const AtlasProjectedTriangle &triangle : target_triangles) {
        if (atlas_cancel_requested(should_cancel))
            return AtlasBuildStatus::Canceled;
        status = rasterize_visibility_triangle(
            visibility,
            triangle,
            next_triangle_key++,
            parameters.projection.overlay,
            should_cancel);
        if (status != AtlasBuildStatus::Success)
            return status;
    }

    for (const ImageProjectionMeshTransform &occluder : parameters.occluders) {
        if (atlas_cancel_requested(should_cancel))
            return AtlasBuildStatus::Canceled;
        const bool is_target_mesh = occluder.mesh == &target_mesh;
        const bool is_target_transform =
            (occluder.mesh_to_world.matrix().array() ==
             parameters.projection.mesh_to_world.matrix().array()).all();
        if (is_target_mesh && is_target_transform)
            continue;
        status = rasterize_visibility_mesh(visibility,
                                           *occluder.mesh,
                                           occluder.mesh_to_world,
                                           parameters.projection,
                                           next_triangle_key,
                                           should_cancel);
        if (status != AtlasBuildStatus::Success)
            return status;
    }
    return build_visibility_index(visibility, should_cancel);
}

} // namespace

ImageProjectionAtlasResult build_mesh_texture_atlas_layout(
    const indexed_triangle_set &mesh,
    const MeshTextureAtlasLayoutParameters &parameters,
    const ImageProjectionCancelFn &should_cancel)
{
    ImageProjectionAtlasResult result;
    size_t pixel_count = 0;
    if (!atlas_pixel_count(parameters.atlas_size, pixel_count) ||
        parameters.preferred_padding_texels > 2) {
        result.status = ImageProjectionStatus::InvalidParameters;
        return result;
    }
    if (pixel_count > parameters.atlas_pixel_budget) {
        result.status = ImageProjectionStatus::BudgetTooSmall;
        return result;
    }
    if (mesh.indices.empty() || mesh.vertices.empty() ||
        mesh.indices.size() > size_t(std::numeric_limits<int>::max())) {
        result.status = ImageProjectionStatus::InvalidMesh;
        return result;
    }
    AtlasLayout layout;
    layout.island_by_triangle.assign(mesh.indices.size(), -1);
    layout.islands.reserve(mesh.indices.size());
    for (size_t triangle = 0; triangle < mesh.indices.size(); ++triangle) {
        if (atlas_cancel_requested(should_cancel)) {
            result.status = ImageProjectionStatus::Canceled;
            return result;
        }
        std::array<Vec3d, 3> vertices;
        for (int corner = 0; corner < 3; ++corner) {
            const int index = mesh.indices[triangle][corner];
            if (index < 0 || size_t(index) >= mesh.vertices.size() ||
                !mesh.vertices[size_t(index)].allFinite()) {
                result.status = ImageProjectionStatus::InvalidMesh;
                return result;
            }
            vertices[size_t(corner)] = mesh.vertices[size_t(index)].cast<double>();
        }
        AtlasIsland island;
        if (make_atlas_island(vertices, triangle, island))
            layout.islands.push_back(std::move(island));
    }
    if (layout.islands.empty()) {
        result.status = ImageProjectionStatus::InvalidMesh;
        return result;
    }
    AtlasBuildStatus status = pack_atlas_layout(layout, parameters.atlas_size,
        parameters.preferred_padding_texels, should_cancel);
    ImageTextureData texture;
    if (status == AtlasBuildStatus::Success) {
        ImageProjectionAtlasParameters storage;
        storage.atlas_size = parameters.atlas_size;
        storage.atlas_pixel_budget = parameters.atlas_pixel_budget;
        storage.preferred_padding_texels = parameters.preferred_padding_texels;
        storage.preserve_source_coverage = true;
        storage.projection.background_rgba = 0;
        status = initialize_atlas_texture(layout, mesh.indices.size(), storage,
            should_cancel, texture);
    }
    if (status != AtlasBuildStatus::Success) {
        result.status = status == AtlasBuildStatus::Canceled ? ImageProjectionStatus::Canceled :
            status == AtlasBuildStatus::BudgetTooSmall ? ImageProjectionStatus::BudgetTooSmall :
            ImageProjectionStatus::InternalError;
        return result;
    }
    if (!texture.valid()) {
        result.status = ImageProjectionStatus::InternalError;
        return result;
    }
    result.status = layout.padding_px < int(parameters.preferred_padding_texels) ?
        ImageProjectionStatus::SuccessBudgetLimited : ImageProjectionStatus::Success;
    result.texture = std::move(texture);
    result.padding_texels = uint32_t(layout.padding_px);
    return result;
}

ImageProjectionAtlasResult project_rgba_raster_to_atlas(
    const RgbaRaster &raster,
    const indexed_triangle_set &mesh,
    const ImageProjectionAtlasParameters &parameters,
    const ImageProjectionCancelFn &should_cancel)
{
    ImageProjectionAtlasResult result;
    if (!raster.valid()) {
        result.status = ImageProjectionStatus::InvalidRaster;
        return result;
    }
    if (!valid_mesh(mesh)) {
        result.status = ImageProjectionStatus::InvalidMesh;
        return result;
    }
    if (!valid_atlas_projection_parameters(parameters)) {
        result.status = ImageProjectionStatus::InvalidParameters;
        return result;
    }

    size_t pixel_count = 0;
    atlas_pixel_count(parameters.atlas_size, pixel_count);
    if (pixel_count > parameters.atlas_pixel_budget) {
        result.status = ImageProjectionStatus::BudgetTooSmall;
        return result;
    }
    for (const ImageProjectionMeshTransform &occluder : parameters.occluders) {
        if (occluder.mesh == nullptr || !valid_mesh(*occluder.mesh)) {
            result.status = ImageProjectionStatus::InvalidMesh;
            return result;
        }
        if (!finite_transform(occluder.mesh_to_world)) {
            result.status = ImageProjectionStatus::InvalidParameters;
            return result;
        }
    }
    if (atlas_cancel_requested(should_cancel)) {
        result.status = ImageProjectionStatus::Canceled;
        return result;
    }

    AtlasLayout layout;
    std::vector<AtlasProjectedTriangle> target_triangles;
    AtlasBuildStatus build_status = build_target_atlas_geometry(
        mesh, parameters, should_cancel, layout, target_triangles);
    if (build_status != AtlasBuildStatus::Success) {
        result.status = build_status == AtlasBuildStatus::Canceled ?
            ImageProjectionStatus::Canceled :
            (build_status == AtlasBuildStatus::BudgetTooSmall ?
                 ImageProjectionStatus::BudgetTooSmall : ImageProjectionStatus::InvalidMesh);
        return result;
    }

    AtlasVisibilityMap visibility;
    build_status = build_atlas_visibility(
        mesh, target_triangles, parameters, should_cancel, visibility);
    if (build_status != AtlasBuildStatus::Success) {
        result.status = build_status == AtlasBuildStatus::Canceled ?
            ImageProjectionStatus::Canceled :
            (build_status == AtlasBuildStatus::BudgetTooSmall ?
                 ImageProjectionStatus::BudgetTooSmall : ImageProjectionStatus::InternalError);
        return result;
    }

    ImageTextureData candidate;
    build_status = initialize_atlas_texture(
        layout, mesh.indices.size(), parameters, should_cancel, candidate);
    if (build_status != AtlasBuildStatus::Success) {
        result.status = build_status == AtlasBuildStatus::Canceled ?
            ImageProjectionStatus::Canceled :
            (build_status == AtlasBuildStatus::BudgetTooSmall ?
                 ImageProjectionStatus::BudgetTooSmall : ImageProjectionStatus::InternalError);
        return result;
    }

    size_t painted_texel_count = 0;
    build_status = paint_atlas_texture(raster,
                                       layout,
                                       target_triangles,
                                       visibility,
                                       parameters,
                                       should_cancel,
                                       candidate,
                                       painted_texel_count);
    if (build_status != AtlasBuildStatus::Success) {
        result.status = build_status == AtlasBuildStatus::Canceled ?
            ImageProjectionStatus::Canceled : ImageProjectionStatus::InternalError;
        return result;
    }
    if (!candidate.valid()) {
        result.status = ImageProjectionStatus::InternalError;
        return result;
    }

    result.status = layout.padding_px < int(parameters.preferred_padding_texels) ?
        ImageProjectionStatus::SuccessBudgetLimited : ImageProjectionStatus::Success;
    result.texture = std::move(candidate);
    result.padding_texels = uint32_t(layout.padding_px);
    result.painted_texel_count = painted_texel_count;
    return result;
}

std::optional<ImageProjectionOverlay> fit_image_projection_overlay(
    const RgbaRaster &raster,
    const std::vector<ImageProjectionMeshTransform> &meshes,
    const Matrix4d &view_projection,
    const std::array<int, 4> &viewport_xywh,
    double padding_fraction,
    double rotation_radians)
{
    if (!raster.valid() || meshes.empty() || !view_projection.allFinite() ||
        !valid_viewport(viewport_xywh) || !std::isfinite(padding_fraction) || padding_fraction < 0.0 ||
        !std::isfinite(rotation_radians))
        return std::nullopt;

    double min_x = std::numeric_limits<double>::infinity();
    double min_y = std::numeric_limits<double>::infinity();
    double max_x = -std::numeric_limits<double>::infinity();
    double max_y = -std::numeric_limits<double>::infinity();
    double min_rotated_x = std::numeric_limits<double>::infinity();
    double min_rotated_y = std::numeric_limits<double>::infinity();
    double max_rotated_x = -std::numeric_limits<double>::infinity();
    double max_rotated_y = -std::numeric_limits<double>::infinity();
    bool any_projected = false;

    for (const ImageProjectionMeshTransform &entry : meshes) {
        if (entry.mesh == nullptr || !finite_transform(entry.mesh_to_world) || !valid_mesh(*entry.mesh))
            return std::nullopt;
        for (const stl_triangle_vertex_indices &triangle : entry.mesh->indices) {
            for (int corner = 0; corner < 3; ++corner) {
                const Vec3f &vertex = entry.mesh->vertices[size_t(triangle[corner])];
                Vec2d screen;
                if (!project_world_to_screen(view_projection,
                                             viewport_xywh,
                                             entry.mesh_to_world * vertex.cast<double>(),
                                             screen,
                                             false))
                    continue;
                const Vec2d rotated = rotate_screen_offset(screen, -rotation_radians);
                min_x = std::min(min_x, screen.x());
                min_y = std::min(min_y, screen.y());
                max_x = std::max(max_x, screen.x());
                max_y = std::max(max_y, screen.y());
                min_rotated_x = std::min(min_rotated_x, rotated.x());
                min_rotated_y = std::min(min_rotated_y, rotated.y());
                max_rotated_x = std::max(max_rotated_x, rotated.x());
                max_rotated_y = std::max(max_rotated_y, rotated.y());
                any_projected = true;
            }
        }
    }
    if (!any_projected)
        return std::nullopt;

    const Vec2d center(0.5 * (min_x + max_x), 0.5 * (min_y + max_y));
    const Vec2d rotated_center = rotate_screen_offset(center, -rotation_radians);
    double content_width = 2.0 * std::max({ std::abs(min_rotated_x - rotated_center.x()),
                                            std::abs(max_rotated_x - rotated_center.x()),
                                            0.5 });
    double content_height = 2.0 * std::max({ std::abs(min_rotated_y - rotated_center.y()),
                                             std::abs(max_rotated_y - rotated_center.y()),
                                             0.5 });
    content_width *= 1.0 + 2.0 * padding_fraction;
    content_height *= 1.0 + 2.0 * padding_fraction;
    const double image_aspect = double(raster.width) / double(raster.height);
    double width = content_width;
    double height = content_height;
    if (width / height < image_aspect)
        width = height * image_aspect;
    else
        height = width / image_aspect;

    ImageProjectionOverlay result;
    result.left_px = center.x() - 0.5 * width;
    result.top_px = center.y() - 0.5 * height;
    result.width_px = width;
    result.height_px = height;
    result.rotation_radians = rotation_radians;
    return result.valid() ? std::optional<ImageProjectionOverlay>(result) : std::nullopt;
}

} // namespace Slic3r
