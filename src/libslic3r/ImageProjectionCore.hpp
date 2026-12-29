#ifndef slic3r_ImageProjectionCore_hpp_
#define slic3r_ImageProjectionCore_hpp_

#include "Point.hpp"
#include "SurfaceColorData.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <vector>

struct indexed_triangle_set;

namespace Slic3r {

// Screen-space rectangle occupied by the source image. Coordinates use the
// same top-left origin as RgbaRaster; rotation is around the rectangle center.
struct ImageProjectionOverlay
{
    double left_px          = 0.0;
    double top_px           = 0.0;
    double width_px         = 0.0;
    double height_px        = 0.0;
    double rotation_radians = 0.0;

    bool valid() const;
};

// Returns the corners produced by rotating the local top-left, top-right,
// bottom-right and bottom-left corners around the overlay center. Coordinates
// are framebuffer pixels with a top-left origin.
std::array<Vec2d, 4> image_projection_overlay_corners(const ImageProjectionOverlay &overlay);

// Tests a framebuffer-pixel point against the rotated overlay. Non-negative
// padding expands every local edge and is intended for mouse hit targets.
bool image_projection_overlay_contains(const ImageProjectionOverlay &overlay,
                                       const Vec2d &screen_px,
                                       double padding_px = 0.0);

struct ImageProjectionParameters
{
    Transform3d       mesh_to_world       = Transform3d::Identity();
    Matrix4d          view_projection     = Matrix4d::Identity();
    Vec3d             camera_forward_world = Vec3d(0.0, 0.0, -1.0);
    std::array<int, 4> viewport_xywh       { 0, 0, 1, 1 };
    ImageProjectionOverlay overlay;

    // Packed RRGGBBAA, matching RgbaFacetsData and the Orca 3MF codec.
    uint32_t background_rgba = 0xffffffffu;
    double   image_opacity   = 1.0;

    // False matches normal source-over painting. True stores the projected
    // RGB and its effective alpha, allowing metadata background handling by
    // downstream ImageMap consumers.
    bool apply_transparency_as_background = false;
    bool front_faces_only                 = true;
    // camera_forward_world points from the camera into the scene. A surface
    // is accepted when dot(world_normal, camera_forward_world) is at most this
    // value. The default rejects facets within one degree of edge-on so a
    // zero-area screen projection cannot consume the subdivision budget.
    double front_face_max_dot = -0.01745240643728351;

    // Projected triangles receive at least this many logical color-tree
    // subdivisions. The effective value is capped by max_subdivision_depth.
    uint32_t minimum_projected_subdivision_depth = 1;
    // Depth 9 lets a low-facet square resolve beyond the old 128-cell edge
    // ceiling; the global node budget remains the hard resource bound.
    uint32_t max_subdivision_depth               = 9;

    // Zero selects the ImageMap default: max(max(image width, image height) /
    // 128, 2 px). A positive value is an explicit override, mainly useful for
    // deterministic callers and tests.
    double target_leaf_pixel_span = 0.0;

    // ImageMap treats the target span as a spatial-resolution floor. Keeping
    // this enabled prevents small text or thin lines between sparse color
    // probes from disappearing. Tests and constrained callers may disable it
    // to retain the older color-adaptive early-out.
    bool force_target_resolution = true;

    // When force_target_resolution is false, continue subdividing beyond the
    // minimum only while vertex/centroid RGBA samples differ by more than this
    // normalized channel delta.
    double color_split_threshold = 0.012;
    size_t node_budget           = 2200000;
};

enum class ImageProjectionStatus : uint8_t {
    Success = 0,
    SuccessBudgetLimited,
    InvalidRaster,
    InvalidMesh,
    InvalidParameters,
    BudgetTooSmall,
    Canceled,
    InternalError
};

struct ImageProjectionResult
{
    ImageProjectionStatus status = ImageProjectionStatus::InvalidParameters;
    RgbaFacetsData        facets;
    size_t                node_count = 0;
    size_t                leaf_count = 0;

    bool succeeded() const
    {
        return status == ImageProjectionStatus::Success ||
               status == ImageProjectionStatus::SuccessBudgetLimited;
    }
    bool budget_limited() const { return status == ImageProjectionStatus::SuccessBudgetLimited; }
};

using ImageProjectionCancelFn = std::function<bool()>;

// Pure worker-safe projection. The returned payload is all-or-nothing: every
// source triangle receives a valid color tree on success, while failure and
// cancellation return an empty payload.
ImageProjectionResult project_rgba_raster_to_facets(
    const RgbaRaster &raster,
    const indexed_triangle_set &mesh,
    const ImageProjectionParameters &parameters,
    const ImageProjectionCancelFn &should_cancel = {});

struct ImageProjectionMeshTransform
{
    const indexed_triangle_set *mesh = nullptr;
    Transform3d                 mesh_to_world = Transform3d::Identity();
};

// ImageMap-compatible atlas output. The source projection settings are shared
// with the legacy facet producer; subdivision-only fields in projection are
// ignored. atlas_size is exposed so constrained callers and tests can request
// a smaller square atlas while production retains the 4096 x 4096 baseline.
struct ImageProjectionAtlasParameters
{
    ImageProjectionParameters projection;
    uint32_t atlas_size               = 4096;
    size_t   atlas_pixel_budget       = size_t(4096) * size_t(4096);
    uint32_t preferred_padding_texels = 2;

    // Keep coverage for object-bound targets; legacy callers bake the background.
    bool preserve_source_coverage = false;

    // The deterministic software visibility map uses rasterized NDC depth.
    // Unlike the GUI implementation it has no section-plane or exact ray/BVH
    // mode; provide occluders below to include sibling model-part volumes.
    bool     occlusion_enabled             = true;
    uint32_t visibility_map_max_dimension  = 2048;
    size_t   visibility_pixel_budget       = size_t(2048) * size_t(2048);
    double   visibility_depth_tolerance    = 1e-5;

    // Empty uses the target mesh and projection.mesh_to_world. A non-empty
    // list is the complete frozen set of model-part occluders for object-level
    // visibility; include the target mesh as well as sibling volumes.
    std::vector<ImageProjectionMeshTransform> occluders;
};

struct ImageProjectionAtlasResult
{
    ImageProjectionStatus status = ImageProjectionStatus::InvalidParameters;
    ImageTextureData      texture;
    uint32_t              padding_texels = 0;
    size_t                painted_texel_count = 0;

    bool succeeded() const
    {
        return status == ImageProjectionStatus::Success ||
               status == ImageProjectionStatus::SuccessBudgetLimited;
    }
    bool budget_limited() const { return status == ImageProjectionStatus::SuccessBudgetLimited; }
};

// Worker-safe UV layout only: no camera, projection, visibility or source image.
// The returned transparent image and unique per-triangle UVs are disposable;
// callers may fill it with point-sampled target colors without modifying a model.
struct MeshTextureAtlasLayoutParameters
{
    uint32_t atlas_size = 4096;
    size_t atlas_pixel_budget = size_t(4096) * size_t(4096);
    uint32_t preferred_padding_texels = 2;
};

ImageProjectionAtlasResult build_mesh_texture_atlas_layout(
    const indexed_triangle_set &mesh,
    const MeshTextureAtlasLayoutParameters &parameters = {},
    const ImageProjectionCancelFn &should_cancel = {});

// Builds an atlas with one deterministic UV island per valid
// source triangle. Legacy output composites source alpha over background RGB;
// preserve_source_coverage retains source RGBA and leaves uncovered texels transparent.
// background alpha and projection.apply_transparency_as_background are ignored.
// Cancellation and failure return an empty texture.
ImageProjectionAtlasResult project_rgba_raster_to_atlas(
    const RgbaRaster &raster,
    const indexed_triangle_set &mesh,
    const ImageProjectionAtlasParameters &parameters,
    const ImageProjectionCancelFn &should_cancel = {});

// Fits an aspect-preserving image overlay around the projected bounds of one
// or more mesh snapshots. The target is contained after transforming it into
// the overlay's rotated local coordinates. Empty or non-projectable input
// fails.
std::optional<ImageProjectionOverlay> fit_image_projection_overlay(
    const RgbaRaster &raster,
    const std::vector<ImageProjectionMeshTransform> &meshes,
    const Matrix4d &view_projection,
    const std::array<int, 4> &viewport_xywh,
    double padding_fraction = 0.0,
    double rotation_radians = 0.0);

} // namespace Slic3r

#endif // slic3r_ImageProjectionCore_hpp_
