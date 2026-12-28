#ifndef slic3r_TextureMappingLineWidthGeometry_hpp_
#define slic3r_TextureMappingLineWidthGeometry_hpp_

#include "Point.hpp"
#include "Polyline.hpp"

#include <cstddef>
#include <functional>
#include <optional>
#include <vector>

namespace Slic3r {

// Final, validated line-width motion. Width and flow are attributes of the
// entire finite segment. The compatibility fitter retains exact attributes.
struct TextureMappingLineWidthSegment {
    Point start, target;
    double flow_scale { 1.0 };
    double target_width_mm { 0.0 };
    size_t source_segment_index { 0 };
    bool starts_new_chain { false };
    // Protected source spans retain their original geometry and attributes.
    bool preserve_geometry { false };
};

struct TextureMappingLineWidthMotionRun {
    Polyline polyline;
    double flow_scale { 1.0 };
    double target_width_mm { 0.0 };
    size_t first_segment { 0 }, end_segment { 0 }; // Original range, end exclusive.
};

struct TextureMappingLineWidthSourceSpeed {
    double source_begin_mm { 0.0 }, source_end_mm { 0.0 };
    double speed_mm_s { 0.0 };
    bool overhang_fan { false };
};

struct TextureMappingLineWidthSpeedState {
    double speed_mm_s { 0.0 };
    bool overhang_fan { false };
};

// Transfer pre-modulation speed/fan sections without moving final geometry.
// A final segment inherits the minimum speed and combined fan demand over its
// entire source sampling span. Boundaries can conservatively extend by one
// sampling span; trimmed, repeated and skipped source owners remain valid.
// Source distances must increase strictly, and speed sections must cover the
// complete source interval without gaps or overlaps (apart from roundoff).
// Invalid/incomplete input returns nullopt; cancellation propagates.
std::optional<std::vector<TextureMappingLineWidthSpeedState>> texture_mapping_line_width_speed_states(
    const std::vector<TextureMappingLineWidthSegment> &segments,
    const std::vector<double> &source_distances_mm,
    const std::vector<TextureMappingLineWidthSourceSpeed> &source_speeds,
    const std::function<void()> &cancel = {});

// Fit only continuous final geometry with exactly equal width and flow. Each
// run retains its endpoints, source range and any travel/attribute boundary.
// Work is split into at most 2048-point fits with shared exact endpoints.
// Malformed input (including segments skipped by the ordinary EPSILON test)
// returns no runs, so the caller can keep its original segment emitter.
// Cancellation propagates without publishing a partial result.
std::vector<TextureMappingLineWidthMotionRun> texture_mapping_line_width_motion_runs(
    const std::vector<TextureMappingLineWidthSegment> &segments,
    double scaled_tolerance,
    const std::function<void()> &cancel = {});

// Simplify final Mapping motion independently of the arc fitting switch.
// With merge_similar_attributes, each bounded run uses source-length-weighted
// width and flow, with at most 1% relative flow deviation. Centerline error plus
// half the maximum width deviation stays within scaled_tolerance. Total material
// over the complete input path uses a 0.1% budget with arc fitting off, or the
// existing ArcFitter length tolerance with it on. Extrusion uses actual output
// length; attributes are never raised to compensate for a shorter chord. Protected spans, exact endpoints, sharp
// turns, chain gaps and source order remain fixed. Cancellation propagates.
std::vector<TextureMappingLineWidthMotionRun> texture_mapping_simplified_motion_runs(
    const std::vector<TextureMappingLineWidthSegment> &segments,
    double scaled_tolerance,
    bool enable_arc_fitting,
    bool merge_similar_attributes,
    const std::function<void()> &cancel = {});

// Compact one continuous Mapping wipe chain, independently of arc fitting.
// Default/invalid tolerance removes only exactly collinear, same-direction points.
// A positive scaled tolerance also permits bounded DP simplification, validated
// against complete original chords. Keep endpoints, sharp turns, reversals,
// duplicate boundaries and the original closed seam; discard stale fitting data.
void texture_mapping_compact_line_width_wipe_path(Polyline &path, double scaled_tolerance = 0.0);

struct TextureMappingLineWidthDesiredGeometry {
    Point shifted_a, shifted_b;
    double width_mm { 0.0 };
};

// A sampled segment whose endpoints were shifted by its own surface normal.
struct TextureMappingLineWidthSpan {
    Point source_a, source_b, shifted_a, shifted_b;
    double width_mm { 0.0 };
    size_t source_edge { 0 };
    bool protected_segment { false };
    // Protection preparation retains the independent free geometry only where
    // anchoring changes it. Generic protected inputs keep their old contract.
    std::optional<TextureMappingLineWidthDesiredGeometry> unanchored_desired;
    bool protection_prepared { false };
};

// Authoritative extrusion geometry. A new chain begins with a travel performed
// by the caller; the gap itself is never an extrusion segment.
struct TextureMappingLineWidthExtrusionSegment {
    Point start, end;
    double width_mm { 0.0 };
    size_t source_segment_index { 0 };
    bool starts_new_chain { false };
};

struct TextureMappingLineWidthJoinedPath {
    std::vector<TextureMappingLineWidthExtrusionSegment> segments;
    size_t chain_breaks { 0 };
    double trimmed_length_mm { 0.0 };
    // Compatibility view, populated only when the result has one chain.
    Points points;
    std::vector<double> widths_mm;
    std::vector<size_t> source_segment_indices;
    size_t joined_corners { 0 };
    size_t smoothed_corners { 0 };
    size_t removed_segments { 0 };
    size_t locally_restored_junctions { 0 };
    size_t joined_seams { 0 };
    const char *failure_reason { nullptr };
    size_t failure_segment { size_t(-1) };
    bool valid { false };
};

// Normalize only crossings introduced by integer subdivision of originally
// adjacent finite edges. A repaired edge retains its exact original endpoints;
// unrelated samples, source ownership and cumulative distances stay unchanged.
// valid reports that normalization completed, not that the entire source path
// is simple: genuine/unprovable crossings remain for the normal geometry check.
// Failure and cancellation leave all caller arrays unchanged.
struct TextureMappingLineWidthSourceSamplingRepair {
    bool valid { false };
    size_t collapsed_source_edges { 0 };
    const char *failure_reason { nullptr };
};

TextureMappingLineWidthSourceSamplingRepair texture_mapping_repair_line_width_source_sampling(
    const Points &original_points,
    Points &sample_points,
    std::vector<size_t> &source_edge_indices,
    std::vector<double> &distances_mm,
    const std::function<void()> &cancel = {});

// Anchor the original, unmodulated protected spans produced by GCode. Only
// neighboring free endpoints change; their width follows the mean endpoint
// modulation strength. Open path endpoints are never joined to one another.
// Invalid input is rejected before any mutation. Call once on desired spans.
bool texture_mapping_anchor_line_width_protection(
    std::vector<TextureMappingLineWidthSpan> &spans,
    double reference_width_mm,
    const std::function<void()> &cancel = {});

// Only the caller knows that an open path is a clipped complete loop.
// Preserve its original clipping length along the offset extrusion geometry;
// do not infer loop ownership or clipping length from endpoint proximity.
struct TextureMappingLineWidthSeamContext {
    bool complete_loop { false };
    double clip_length_mm { 0.0 };
};

// Join bounded offset corners, then locally crop conflicts when necessary.
// Sampled target widths are retained. The authoritative extrusion segments may
// contain multiple chains; callers travel across gaps instead of extruding them.
// Protected extrusion and independently shifted path endpoints remain fixed.
// Callers retain their existing fallback only when no safe candidate is found.
TextureMappingLineWidthJoinedPath texture_mapping_join_line_width_corners(
    const std::vector<TextureMappingLineWidthSpan> &spans,
    double reference_width_mm,
    const std::function<void()> &cancel = {});

// Opt-in seam ownership changes only the two coupled loop anchors. Ordinary
// open paths retain their independently shifted endpoints and legacy contract.
TextureMappingLineWidthJoinedPath texture_mapping_join_line_width_corners(
    const std::vector<TextureMappingLineWidthSpan> &spans,
    double reference_width_mm,
    const TextureMappingLineWidthSeamContext &seam_context,
    const std::function<void()> &cancel = {});

} // namespace Slic3r

#endif
