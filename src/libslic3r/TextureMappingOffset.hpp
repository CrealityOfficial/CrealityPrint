#ifndef slic3r_TextureMappingOffset_hpp_
#define slic3r_TextureMappingOffset_hpp_

#include "ColorSolver.hpp"
#include "SurfaceCollection.hpp"
#include "TextureMapping.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

namespace Slic3r {

enum class TextureMappingSidewallExecutionMode : uint8_t {
    PerimeterPathV2,
    LineWidth,
    LegacyPerimeterPathReserved
};

enum class TextureMappingBayerCoordinateSpace : uint8_t {
    LocalXY,
    WorldXY
};

struct TextureMappingOrderedBayerOptions {
    TextureMappingBayerCoordinateSpace coordinate_space {
        TextureMappingBayerCoordinateSpace::LocalXY
    };
    double  cell_size_mm { TextureMappingSidewallOptions::kDefaultSamplingResolutionMm };
    // Continuous origin in the selected coordinate space. Production sidewall
    // paths use the PrintObject XY bounding-box minimum, matching Orca's
    // floor((sample_xy - object_bbox_min) / cell_size) anchoring.
    double  origin_x_mm { 0.0 };
    double  origin_y_mm { 0.0 };
    int64_t phase_x { 0 };
    int64_t phase_y { 0 };
    bool    advance_y_with_layer { false };
};

enum class TextureMappingBoundaryKind : uint8_t {
    Contour,
    Hole
};

// A sampler always receives local coordinates. A caller that supplies
// local_to_world also receives the corresponding world point in the same query.
// This keeps the core independent from ModelVolume and transformation classes.
struct TextureMappingSurfaceSample {
    Point                local_point_scaled;
    Vec2d                local_position_mm { Vec2d::Zero() };
    std::optional<Vec3d> world_position_mm;
    Vec2d                inward_unit { Vec2d::Zero() };
    double               distance_along_boundary_mm { 0.0 };
    double               boundary_length_mm { 0.0 };
    size_t               layer_index { 0 };
    size_t               boundary_index { 0 };
    size_t               sample_index { 0 };
    TextureMappingBoundaryKind boundary_kind { TextureMappingBoundaryKind::Contour };
};

using TextureMappingLocalToWorld =
    std::function<std::optional<Vec3d>(const Vec2d &local_position_mm, size_t layer_index)>;

enum class TextureMappingSampleOutcome : uint8_t {
    Hit,
    Miss,
    Error
};

enum class TextureMappingSampleError : uint8_t {
    None,
    SamplerNotReady,
    InvalidQuery,
    MissingRequiredSurface,
    AmbiguousSurface,
    InvalidSource,
    UnsupportedSource,
    TriangleOutOfRange,
    InvalidUv,
    NonFiniteColor,
    MissingBackground,
    SolverFailed,
    ResourceLimitExceeded,
    CallbackFailure
};

struct TextureMappingRgbSampleResult {
    TextureMappingSampleOutcome outcome { TextureMappingSampleOutcome::Error };
    SolverColorRGB              rgb { { 0.f, 0.f, 0.f } };
    TextureMappingSampleError   error { TextureMappingSampleError::InvalidSource };
    std::array<float, 4>        raw_weights { { 0.f, 0.f, 0.f, 0.f } };
    uint8_t                     raw_channels { 0 };
    // RGB-derived component weights before compact normalization, TD, strength
    // and minimum-visibility calibration. Distinct from raw atlas controls.
    std::array<float, 4>        component_weights {};
    uint8_t                     component_channels { 0 };

    static TextureMappingRgbSampleResult hit(const SolverColorRGB &value) noexcept
    {
        return { TextureMappingSampleOutcome::Hit, value, TextureMappingSampleError::None };
    }

    static TextureMappingRgbSampleResult raw_hit(const std::array<float, 4> &weights, uint8_t channels) noexcept
    {
        TextureMappingRgbSampleResult result = hit({ { weights[0], weights[1], weights[2] } });
        result.raw_weights = weights;
        result.raw_channels = channels;
        return result;
    }

    static TextureMappingRgbSampleResult component_hit(
        const std::array<float, 4> &weights, uint8_t channels) noexcept
    {
        TextureMappingRgbSampleResult result = hit({ { 0.f, 0.f, 0.f } });
        result.component_weights = weights;
        result.component_channels = channels;
        return result;
    }

    static TextureMappingRgbSampleResult miss() noexcept
    {
        return { TextureMappingSampleOutcome::Miss, {}, TextureMappingSampleError::None };
    }

    static TextureMappingRgbSampleResult failure(TextureMappingSampleError reason) noexcept
    {
        return { TextureMappingSampleOutcome::Error, {}, reason };
    }
};

using TextureMappingRgbSampler =
    std::function<TextureMappingRgbSampleResult(const TextureMappingSurfaceSample &sample)>;

enum class TextureMappingProtectionDecision : uint8_t {
    Allow,
    Protect,
    Invalid
};

using TextureMappingProtectionPredicate =
    std::function<TextureMappingProtectionDecision(const TextureMappingSurfaceSample &sample)>;

// Masks are expressed in the same scaled local XY coordinates as the source
// ExPolygon. Exact seam or feature-distance policies can be supplied through
// predicate. Empty protection is valid and intentionally means "protect none".
struct TextureMappingProtection {
    const ExPolygons *seam_mask { nullptr };
    const ExPolygons *small_perimeter_mask { nullptr };
    const ExPolygons *top_visible_wall_mask { nullptr };
    double            small_perimeter_threshold_mm { 0.0 };
    TextureMappingProtectionPredicate predicate;
    // V2 top-mask queries use the unmodulated external-wall centerline, matching
    // LineWidth. Color, seam and exterior queries stay on the source boundary.
    // Zero preserves explicit masks expressed directly at the source boundary.
    double top_visible_wall_centerline_offset_mm { 0.0 };
};

// Caller-owned cache for immutable candidate tables and the most recent solve.
// It is intentionally unsynchronized: the wall preparation prepass owns one
// instance and consumes it serially, then destroys it before perimeter workers.
class TextureMappingCandidateSetCache final
{
public:
    TextureMappingCandidateSetCache() = default;
    TextureMappingCandidateSetCache(const TextureMappingCandidateSetCache &) = delete;
    TextureMappingCandidateSetCache &operator=(const TextureMappingCandidateSetCache &) = delete;

    std::shared_ptr<const ColorSolverCandidateSet> resolve(
        const std::vector<SolverColorRGB> &component_colors,
        MixModel                           mix_model);
    // Reuse the complete result when consecutive component queries share the
    // same immutable candidates, metric and exact (unquantized) target RGB.
    // Returning a value keeps callers' weight adjustments out of the cache.
    ColorSolverResult solve_closest_mix(
        const std::shared_ptr<const ColorSolverCandidateSet> &candidates,
        const SolverColorRGB                                &target_rgb,
        ColorMetric                                          metric);
    size_t entry_count() const noexcept { return m_entries.size(); }
    void   clear() noexcept
    {
        m_last_candidates.reset();
        m_last_result = {};
        m_entries.clear();
    }

private:
    struct Entry {
        std::vector<SolverColorRGB>                 component_colors;
        MixModel                                    mix_model { MixModel::PigmentPainter };
        std::shared_ptr<const ColorSolverCandidateSet> candidates;
    };
    std::vector<Entry> m_entries;
    // Retain ownership so a freed candidate address cannot match a new set.
    std::shared_ptr<const ColorSolverCandidateSet> m_last_candidates;
    ColorMetric                                   m_last_metric { ColorMetric::OklabSoftCap4Dark4 };
    SolverColorRGB                                m_last_target_rgb { { 0.f, 0.f, 0.f } };
    ColorSolverResult                             m_last_result;
};

struct TextureMappingOffsetContext {
    TextureMappingSidewallExecutionMode mode {
        TextureMappingSidewallExecutionMode::PerimeterPathV2
    };
    TextureMappingSidewallOptions sidewall_options;
    TextureMappingSolverOptions   solver_options;

    // Ordered exactly like TextureMappingZone::component_ids. The active index
    // is zero based within these vectors, never a physical or runtime tool ID.
    std::vector<SolverColorRGB> component_colors;
    size_t                active_component_index { 0 };
    std::optional<size_t> previous_component_index;
    size_t                layer_index { 0 };

    double base_outer_width_mm { 0.4 };
    double layer_height_mm { 0.2 };
    double global_strength { 1.0 };
    double maximum_outer_width_mm { 0.95 };
    double minimum_outer_width_mm { 0.32 };
    // Optional V2 protection derived from the actual perimeter flow (half the
    // external wall width plus its geometry tolerance). Leave unset to retain
    // the legacy geometry-only API behavior. Thin source material is restored
    // locally rather than reducing modulation throughout the object.
    std::optional<double> printable_guard_distance_mm;
    // Borrowed only for the synchronous V2 call. Actual repair additions from
    // the prepared upper layer are clipped to the current source. Only missing
    // material is restored; already supported additions stop propagating.
    const ExPolygons *inherited_thin_recovery { nullptr };
    std::optional<TextureMappingOrderedBayerOptions> ordered_bayer;
    TextureMappingLocalToWorld local_to_world;

    // Null selects generic_color_mix_predictor(). The pointee must outlive a
    // modulation call; ownership deliberately remains with the integration.
    const ColorMixPredictor *mix_predictor { nullptr };

    // Optional cache owned by the surrounding slicing phase. SidewallEvaluator
    // retains a shared candidate set only for the synchronous modulation call.
    TextureMappingCandidateSetCache *candidate_set_cache { nullptr };

    // Optional cancellation check for V2 geometry work, including protected
    // samples which do not invoke the RGB sampler. Throws CanceledException.
    std::function<void()> throw_if_canceled;
};

// Resolves RGB source samples once, before spatial interpolation, into all
// components' uncalibrated visibility. Owns its context and prepared solver
// state; a custom predictor or candidate cache need only outlive construction.
// A singleton resolves a Hit to weight 1, including stale multi-channel raw
// controls, and does not require dithering coordinates. For multiple components
// raw atlas controls, already-resolved samples and Miss/Error pass through
// unchanged. Dithered RGB
// also passes through so Bayer selection uses the actual path coordinates.
// resolve() maintains a private cache and must be consumed serially.
class TextureMappingMaterialWeightResolver final
{
public:
    explicit TextureMappingMaterialWeightResolver(const TextureMappingOffsetContext &context);
    ~TextureMappingMaterialWeightResolver();
    TextureMappingMaterialWeightResolver(TextureMappingMaterialWeightResolver &&) noexcept;
    TextureMappingMaterialWeightResolver &operator=(TextureMappingMaterialWeightResolver &&) noexcept;
    TextureMappingMaterialWeightResolver(const TextureMappingMaterialWeightResolver &) = delete;
    TextureMappingMaterialWeightResolver &operator=(const TextureMappingMaterialWeightResolver &) = delete;

    bool valid() const noexcept;
    TextureMappingRgbSampleResult resolve(const TextureMappingRgbSampleResult &sample) const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

// The raw atlas supplies one visibility control per component, so it must not
// pass through the RGB inverse solver. Compute these coefficients once per
// component and use the same calibration for slicing and color preview.
struct TextureMappingRawVisibilityCalibration {
    float td_width_factor { 1.f };
    float component_strength { 1.f };
    float minimum_component_visibility { 0.f };

    float apply(float raw_visibility) const noexcept;
};

std::optional<TextureMappingRawVisibilityCalibration> texture_mapping_raw_visibility_calibration(
    const TextureMappingOffsetContext &context) noexcept;

enum class TextureMappingGeometryOutcome : uint8_t {
    Modulated,
    Unchanged,
    ReservedMode,
    InvalidContext,
    GeometryRejected
};

struct TextureMappingGeometryReport {
    TextureMappingGeometryOutcome outcome { TextureMappingGeometryOutcome::Unchanged };
    size_t input_surface_count { 0 };
    size_t modulated_surface_count { 0 };
    size_t unchanged_surface_count { 0 };
    size_t fallback_surface_count { 0 };
    size_t sampled_point_count { 0 };
    // Successful local thin-material recovery, including a wholly thin source
    // retained unchanged. These surfaces are not geometry-error fallbacks.
    size_t recovered_surface_count { 0 };

    bool used_fallback() const noexcept { return fallback_surface_count != 0; }
};

struct TextureMappingExPolygonResult {
    ExPolygons                   expolygons;
    TextureMappingGeometryReport report;
    // Only known thin recovery, not the whole original surface returned by a
    // generic geometry-error fallback. Remains available on Unchanged output.
    ExPolygons                   thin_recovery_material;
};

struct TextureMappingSurfaceCollectionResult {
    SurfaceCollection            surfaces;
    TextureMappingGeometryReport report;
    ExPolygons                   thin_recovery_material;
};

// Computes the active component visibility and its requested inward offset for
// one already-located Hit sample. nullopt means invalid input or solver failure
// and must be promoted to a slicing error by an executable modulation path.
// Visibility includes compact normalization and material calibration. The
// preview-only minimum-visibility threshold is deliberately not applied here.
// A sole component is fully visible and requests zero inward offset.
std::optional<float> texture_mapping_active_component_visibility(
    const TextureMappingOffsetContext &context,
    const TextureMappingSurfaceSample &sample,
    const SolverColorRGB              &target_rgb);

std::optional<float> texture_mapping_surface_inset_mm(
    const TextureMappingOffsetContext &context,
    const TextureMappingSurfaceSample &sample,
    const SolverColorRGB              &target_rgb);

std::optional<float> texture_mapping_surface_inset_mm(
    const TextureMappingOffsetContext &context,
    const TextureMappingSurfaceSample &sample,
    const TextureMappingRgbSampleResult &target);

TextureMappingExPolygonResult texture_mapping_modulate_expolygon_perimeter_path_v2(
    const ExPolygon                   &source,
    const TextureMappingOffsetContext &context,
    const TextureMappingRgbSampler    &rgb_sampler,
    const TextureMappingProtection    &protection = {});

TextureMappingSurfaceCollectionResult texture_mapping_modulate_surfaces_perimeter_path_v2(
    const SurfaceCollection            &source,
    const TextureMappingOffsetContext  &context,
    const TextureMappingRgbSampler     &rgb_sampler,
    const TextureMappingProtection     &protection = {});

} // namespace Slic3r

#endif /* slic3r_TextureMappingOffset_hpp_ */
