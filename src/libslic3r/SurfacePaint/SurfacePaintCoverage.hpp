#ifndef slic3r_SurfacePaint_SurfacePaintCoverage_hpp_
#define slic3r_SurfacePaint_SurfacePaintCoverage_hpp_

// Deterministic CPU reference for the surface-paint coverage contract. This
// module owns no committed paint state and has no GL/thread affinity. GPU
// implementations must match these quantization, threshold, and failure
// semantics; callers own the input footprint and the authority-specific
// admission and publication of the resulting paint state.

#include "SurfacePaintTypes.hpp"

#include <vector>
#include <string>

namespace Slic3r {

bool surface_paint_validate_precision_contract(const PaintPrecisionContract& contract,
                                               std::string* reason = nullptr);

// Quantizes with round-to-nearest and a deterministic half-up tie break. The
// input is clamped to [0, 1], so malformed estimators cannot wrap a u16 value.
uint16_t surface_paint_quantize_coverage(float fraction);
float surface_paint_dequantize_coverage(uint16_t value);

PaintCoverageEstimate surface_paint_make_coverage_estimate(
    float coverage_fraction,
    float error_fraction,
    PaintFootprintRelation relation);

// Frozen categorical authority predicate shared with the GPU coverage pass.
// Outside is always rejected and Inside is always accepted. Boundary compares
// the saturating integer lower bound max(coverage_u16 - error_bound_u16, 0)
// against the already-quantized threshold. Equality commits.
bool surface_paint_coverage_meets_categorical_threshold_u16(
    PaintFootprintRelation relation,
    uint16_t coverage_u16,
    uint16_t error_bound_u16,
    uint16_t threshold_u16);

// Outside never commits. Inside commits as a conservative fast path; Boundary
// requires the lower bound (coverage - error) to meet the configured threshold.
// Within coverage_tie_epsilon, the quantized coverage value is the deterministic
// tie-break. New authority code should use the integer predicate above directly.
bool surface_paint_coverage_meets_commit_threshold(
    const PaintCoverageEstimate& estimate,
    const PaintPrecisionContract& contract);

// Converts a quantized coverage estimate into painted area. The triangle area
// is expressed in the same surface units as the reference area; the estimate
// is a value snapshot and owns no storage or synchronization. Invalid
// coverage relations, negative areas, and non-finite inputs return the largest
// finite float so tests cannot silently accept malformed reference data.
float surface_paint_estimated_painted_area(float triangle_area,
                                           const PaintCoverageEstimate& estimate);

// Returns |reference - estimate| / |reference|. Zero-vs-zero is defined as
// zero, while a non-zero estimate against a zero reference returns one. This
// finite convention makes degenerate fixtures deterministic and keeps the
// metric suitable for golden/property tests without an infinity comparison.
float surface_paint_painted_area_relative_error(float reference_area,
                                                float estimated_area);

// Computes the symmetric Hausdorff distance between two sampled boundary
// point sets in world units. This is deliberately a test/reference helper,
// not a continuous-boundary solver: callers own sampling density and must use
// the same coordinate space on both sides. Empty-vs-empty is zero; exactly
// one empty set returns the largest finite float.
float surface_paint_boundary_hausdorff_error(const std::vector<Vec3f>& first,
                                             const std::vector<Vec3f>& second);

} // namespace Slic3r

#endif // slic3r_SurfacePaint_SurfacePaintCoverage_hpp_
