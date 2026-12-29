#ifndef slic3r_TextureMappingSurfaceSampler_hpp_
#define slic3r_TextureMappingSurfaceSampler_hpp_

#include "TextureMappingOffset.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace Slic3r {

class LayerRegion;
class ModelVolume;
class PrintObject;
class PrintObjectRegions;
class PrintRegion;
class SurfaceColorSourceResolverCache;

enum class TextureMappingSurfaceSamplerStatus : uint8_t {
    Ready,
    InvalidArguments,
    LayerObjectMismatch,
    NoModelObject,
    NoPrintObjectRegions,
    NoLayerRange,
    InvalidRegionOwnership,
    NoRegionSurfaceSource,
    NoActiveSurfaceColor,
    InvalidSurfaceSource,
    UnsupportedSurfaceSource,
    NoLayerIntersection,
    ResourceLimitExceeded
};

struct TextureMappingSurfaceSourceSelection {
    TextureMappingSurfaceSamplerStatus status { TextureMappingSurfaceSamplerStatus::InvalidArguments };
    std::vector<const ModelVolume *> model_part_volumes;

    bool ready() const noexcept { return status == TextureMappingSurfaceSamplerStatus::Ready; }
};

// Resolve exactly the model-part roots that can feed one LayerRegion at its
// slicing plane. The implementation mirrors PrintObjectSlice's layer-range
// boundary rule and validates every traversed ownership chain fail-closed.
TextureMappingSurfaceSourceSelection select_texture_mapping_surface_sources(
    const PrintObjectRegions *print_object_regions,
    const PrintRegion        *target_region,
    double                    slice_z);

namespace detail {

enum class TextureMappingSurfaceHitOrder : uint8_t {
    KeepCurrent,
    UseCandidate,
    Ambiguous
};

TextureMappingSurfaceHitOrder classify_texture_mapping_surface_hit(
    double candidate_distance_sq,
    size_t candidate_source_index,
    double current_distance_sq,
    size_t current_source_index,
    double tie_epsilon) noexcept;

} // namespace detail

struct TextureMappingSurfaceSamplerOptions {
    // The query radius is derived from both values. Keeping it tied to the
    // perimeter sampling pitch and deposited line width avoids accepting a
    // visually unrelated face merely because it shares the same grid cell.
    double sampling_resolution_mm { TextureMappingSidewallOptions::kDefaultSamplingResolutionMm };
    double line_width_mm { 0.4 };
    double plane_epsilon_mm { 1e-5 };

    // Fail-closed memory guards for damaged or adversarial meshes.
    size_t max_segments { 2'000'000 };
    size_t max_grid_entries { 16'000'000 };

    // Used only by the line-width point field. The strict surface sampler
    // keeps its existing segment/grid resource limits and query policy.
    size_t max_weight_field_samples { 2'000'000 };
};

// Serial preparation cache owned by one GCode export, never shared globally.
// The Print/model must remain immutable during that export. Switching Print
// owners clears its snapshots; clear explicitly before reusing the same Print
// for a later export. Samplers themselves remain immutable and thread safe.
class TextureMappingSurfaceSamplerCache final
{
public:
    TextureMappingSurfaceSamplerCache();
    ~TextureMappingSurfaceSamplerCache();
    TextureMappingSurfaceSamplerCache(const TextureMappingSurfaceSamplerCache &) = delete;
    TextureMappingSurfaceSamplerCache &operator=(const TextureMappingSurfaceSamplerCache &) = delete;
    void clear() noexcept;
    size_t size() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
    friend class TextureMappingSurfaceSampler;
    friend class TextureMappingLineWidthWeightField;
};

// Immutable, thread-safe adapter from perimeter samples in PrintObject-local
// scaled XY coordinates to colors stored on ModelVolume meshes. Construction
// intersects colored triangles with the layer plane once and indexes the
// resulting line segments in a sparse uniform grid; point queries do not scan
// the complete mesh.
class TextureMappingSurfaceSampler final
{
public:
    TextureMappingSurfaceSampler(const PrintObject                          &print_object,
                                 const LayerRegion                           &layer_region,
                                 const TextureMappingSurfaceSamplerOptions  &options = {},
                                 SurfaceColorSourceResolverCache             *resolver_cache = nullptr);
    TextureMappingSurfaceSampler(const PrintObject &, const LayerRegion &,
                                 const TextureMappingSurfaceSamplerOptions &,
                                 SurfaceColorSourceResolverCache *,
                                 TextureMappingSurfaceSamplerCache *export_cache);

    TextureMappingSurfaceSamplerStatus status() const noexcept;
    bool ready() const noexcept { return status() == TextureMappingSurfaceSamplerStatus::Ready; }

    double print_z_mm() const noexcept;
    double query_tolerance_mm() const noexcept;
    size_t source_count() const noexcept;
    size_t segment_count() const noexcept;

    TextureMappingRgbSampleResult sample(const Point &local_point_scaled) const;
    TextureMappingRgbSampleResult sample(const TextureMappingSurfaceSample &sample) const;

    // The callback owns the immutable index snapshot, so it remains valid if
    // this lightweight adapter is copied, moved, or destroyed. The referenced
    // PrintObject / ModelObject mesh data must still outlive the callback.
    TextureMappingRgbSampler rgb_sampler() const;

private:
    friend class TextureMappingLineWidthWeightField;
    struct Impl;
    std::shared_ptr<const Impl> m_impl;
};

// Line-width modulation queries the original perimeter centerline. Sample the
// owned mesh/plane intersections once, then interpolate a local XY material
// field instead of requiring a half-width-shifted point to hit a finite face.
// A nearest source/sample decides coverage: Miss and Error never borrow colors
// from surrounding Hit samples. Queries are immutable and thread safe.
class TextureMappingLineWidthWeightField final
{
public:
    TextureMappingLineWidthWeightField(const PrintObject                         &print_object,
                                      const LayerRegion                          &layer_region,
                                      const TextureMappingOffsetContext          &context,
                                      const TextureMappingSurfaceSamplerOptions &options = {},
                                      SurfaceColorSourceResolverCache            *resolver_cache = nullptr);
    TextureMappingLineWidthWeightField(const PrintObject &, const LayerRegion &,
                                      const TextureMappingOffsetContext &,
                                      const TextureMappingSurfaceSamplerOptions &,
                                      SurfaceColorSourceResolverCache *,
                                      TextureMappingSurfaceSamplerCache *export_cache);

    TextureMappingSurfaceSamplerStatus status() const noexcept;
    bool ready() const noexcept { return status() == TextureMappingSurfaceSamplerStatus::Ready; }

    double print_z_mm() const noexcept;
    // Local smoothing radius, not a maximum accepted distance to the mesh.
    double query_tolerance_mm() const noexcept;
    size_t source_count() const noexcept;
    size_t segment_count() const noexcept;
    size_t sample_count() const noexcept;

    TextureMappingRgbSampleResult sample(const Point &local_point_scaled) const;
    TextureMappingRgbSampleResult sample(const TextureMappingSurfaceSample &sample) const;
    TextureMappingRgbSampler rgb_sampler() const;

private:
    struct Impl;
    std::shared_ptr<const Impl> m_impl;
};

} // namespace Slic3r

#endif /* slic3r_TextureMappingSurfaceSampler_hpp_ */
