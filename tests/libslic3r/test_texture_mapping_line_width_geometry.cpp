#include <catch2/catch.hpp>

#include "libslic3r/Circle.hpp"
#include "libslic3r/Int128.hpp"
#include "libslic3r/Line.hpp"
#include "libslic3r/TextureMappingLineWidthGeometry.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace Slic3r;

namespace {

using Span = TextureMappingLineWidthSpan;

Span shifted_span(const Point &a, const Point &b, const Point &shift,
                  double width, size_t edge)
{
    Span span;
    span.source_a = a;
    span.source_b = b;
    span.shifted_a = a + shift;
    span.shifted_b = b + shift;
    span.width_mm = width;
    span.source_edge = edge;
    span.protected_segment = false;
    return span;
}

// The ten segments surrounding the first bad corner in TM-LW-DIAG id=2,
// recorded on 2026-09-23. These are the real integer coordinates, rather
// than a drawing rounded to 0.08 mm. Their original indices are 984..993.
std::vector<Span> logged_uniform_corner()
{
    const coord_t xs[] = {-3912536, -3920529, -3928522, -3936515, -3944508, -3952501};
    const coord_t ys[] = {702501, 694518, 686535, 678552, 670569, 662586};
    std::vector<Span> spans;
    for (size_t i = 1; i < 6; ++i)
        spans.push_back(shifted_span(Point(xs[i - 1], ys[0]), Point(xs[i], ys[0]),
                                     Point(0, -31500), 0.32, 0));
    for (size_t i = 1; i < 6; ++i)
        spans.push_back(shifted_span(Point(xs[5], ys[i - 1]), Point(xs[5], ys[i]),
                                     Point(31500, 0), 0.32, 1));
    return spans;
}

// A second recorded failure: the incoming edge changes from 0.5 to
// 0.6035 mm; the outgoing edge remains at the original 0.95 mm width.
std::vector<Span> logged_changing_width_corner()
{
    std::vector<Span> spans;
    spans.push_back(shifted_span(Point(3921511, -687501), Point(3929506, -687501),
                                 Point(0, 22500), 0.5, 0));
    spans.push_back(shifted_span(Point(3929506, -687501), Point(3937501, -687501),
                                 Point(0, 17325), 0.6035, 0));
    const coord_t ys[] = {-687501, -679530, -671559, -663588, -655617, -647646};
    for (size_t i = 1; i < 6; ++i)
        spans.push_back(shifted_span(Point(3937501, ys[i - 1]), Point(3937501, ys[i]),
                                     Point(0, 0), 0.95, 1));
    return spans;
}

// The lower-left corner in the 2026-09-24 13:40 slice. The retained
// outgoing sample has a different inset from the first sample at the corner.
std::vector<Span> logged_gradient_corner()
{
    const coord_t ys[] = {-678552, -686535, -694518, -702501};
    const coord_t xs[] = {-3952501, -3944508, -3936515, -3928522, -3920529, -3912536};
    const coord_t shifts[] = {10957, 13860, 11813, 11813, 13860};
    const double widths[] = {0.730869588, 0.672800016, 0.713750002, 0.713750002, 0.672800016};
    std::vector<Span> spans;
    for (size_t i = 1; i < 4; ++i)
        spans.push_back(shifted_span(Point(xs[0], ys[i - 1]), Point(xs[0], ys[i]),
                                     Point(31500, 0), 0.32, 0));
    for (size_t i = 0; i < 5; ++i)
        spans.push_back(shifted_span(Point(xs[i], ys[3]), Point(xs[i + 1], ys[3]),
                                     Point(0, shifts[i]), widths[i], 1));
    return spans;
}
void append_sampled_edge(std::vector<Span> &spans, const Point &a, const Point &b,
                         const Point &shift, size_t count, size_t edge)
{
    Point previous = a;
    for (size_t i = 1; i <= count; ++i) {
        const double t = double(i) / double(count);
        const Point next(coord_t(std::llround(a.x() + (b.x() - a.x()) * t)),
                         coord_t(std::llround(a.y() + (b.y() - a.y()) * t)));
        spans.push_back(shifted_span(previous, next, shift, 0.32, edge));
        previous = next;
    }
}

std::vector<Span> extended_gradient_corner()
{
    const auto measured = logged_gradient_corner();
    std::vector<Span> spans;
    // Synthetic extensions retain the endpoint widths/normals; the measured
    // eight-sample window in the middle is left completely unchanged.
    const Point first = measured.front().source_a;
    const Point last = measured.back().source_b;
    append_sampled_edge(spans, Point(first.x(), first.y() + 100000), first, Point(31500, 0), 13, 0);
    spans.insert(spans.end(), measured.begin(), measured.end());
    const size_t extension_begin = spans.size();
    const Point last_shift = measured.back().shifted_b - measured.back().source_b;
    append_sampled_edge(spans, last, Point(last.x() + 100000, last.y()), last_shift, 13, 1);
    for (size_t i = extension_begin; i < spans.size(); ++i)
        spans[i].width_mm = measured.back().width_mm;
    return spans;
}
// Diagnostic id=8 (layer=11), 2026-09-24 13:40 log, segments 1160..1169.
// The miter candidate is (-3921001, -702501), but segment 1168 ends at
// y=-675975: connecting them continuously creates a very sharp reversal.
std::vector<Span> logged_sharp_gradient_corner()
{
    const coord_t ys[] = {-662586, -670569, -678552, -686535, -694518, -702501};
    const coord_t xs[] = {-3952501, -3944508, -3936515, -3928522, -3920529, -3912536};
    const coord_t shifts[] = {0, 0, 0, 26526, 31500};
    const double narrow_width = 0.32000000476837154;
    const double widths[] = {0.95, 0.95, 0.95, 0.419473659992218, narrow_width};
    std::vector<Span> spans;
    // Synthetic extensions, not measured samples: continue the endpoint's
    // constant width/normal for 1 mm on each leg to provide room for local clipping.
    append_sampled_edge(spans, Point(-3952501, -562586), Point(-3952501, ys[0]), Point(31500, 0), 13, 0);
    for (size_t i = 1; i < 6; ++i)
        spans.push_back(shifted_span(Point(xs[0], ys[i - 1]), Point(xs[0], ys[i]),
                                     Point(31500, 0), narrow_width, 0));
    for (size_t i = 0; i < 5; ++i)
        spans.push_back(shifted_span(Point(xs[i], ys[5]), Point(xs[i + 1], ys[5]),
                                     Point(0, shifts[i]), widths[i], 1));
    append_sampled_edge(spans, Point(xs[5], ys[5]), Point(xs[5] + 100000, ys[5]), Point(0, 31500), 13, 1);
    return spans;
}
std::vector<Span> two_corner_path(coord_t middle_edge_length)
{
    std::vector<Span> spans;
    append_sampled_edge(spans, Point(200000, 0), Point(0, 0), Point(0, -31500), 25, 0);
    append_sampled_edge(spans, Point(0, 0), Point(0, -middle_edge_length),
                         Point(31500, 0), size_t(middle_edge_length / 8000), 1);
    append_sampled_edge(spans, Point(0, -middle_edge_length), Point(200000, -middle_edge_length),
                         Point(0, 31500), 25, 2);
    return spans;
}

double length_mm(const Point &a, const Point &b)
{
    return (b.cast<double>() - a.cast<double>()).norm() * SCALING_FACTOR;
}

double cross(const Vec2d &a, const Vec2d &b)
{
    return a.x() * b.y() - a.y() * b.x();
}

bool positive_collinear_overlap(const Line &a, const Line &b)
{
    const Vec2d direction = (a.b - a.a).cast<double>();
    if (cross(direction, (b.a - a.a).cast<double>()) != 0.0 ||
        cross(direction, (b.b - a.a).cast<double>()) != 0.0)
        return false;
    const Vec2d unit = direction.normalized();
    const double begin = (b.a - a.a).cast<double>().dot(unit);
    const double end = (b.b - a.a).cast<double>().dot(unit);
    return std::min(direction.norm(), std::max(begin, end)) > std::max(0.0, std::min(begin, end)) + 1e-6;
}

template <class Result>
bool has_output_endpoint(const Result &result, const Point &point)
{
    return std::any_of(result.segments.begin(), result.segments.end(), [&point](const auto &segment) {
        return segment.start == point || segment.end == point;
    });
}
template <class Result>
const TextureMappingLineWidthExtrusionSegment &output_for_source(const Result &result, size_t source)
{
    const auto found = std::find_if(result.segments.begin(), result.segments.end(), [source](const auto &segment) {
        return segment.source_segment_index == source;
    });
    REQUIRE(found != result.segments.end());
    return *found;
}

// Validate actual extrusion segments, including pairs in different chains.
// A chain break represents travel: the gap must never become an extrusion edge.
// Natural sharp source corners are allowed, while new reversals remain unsafe.
template <class Result>
void require_printable_chain(const Result &result, const std::vector<Span> &source)
{
    REQUIRE(result.valid);
    REQUIRE_FALSE(result.segments.empty());
    REQUIRE_FALSE(result.segments.front().starts_new_chain);
    REQUIRE(result.chain_breaks == size_t(std::count_if(result.segments.begin(), result.segments.end(), [](const auto &segment) {
        return segment.starts_new_chain;
    })));
    REQUIRE(std::isfinite(result.trimmed_length_mm));
    REQUIRE(result.trimmed_length_mm >= 0.0);
    if (result.chain_breaks == 0) {
        REQUIRE(result.points.size() == result.segments.size() + 1);
        REQUIRE(result.widths_mm.size() == result.segments.size());
        REQUIRE(result.source_segment_indices.size() == result.segments.size());
    } else {
        REQUIRE(result.points.empty());
        REQUIRE(result.widths_mm.empty());
        REQUIRE(result.source_segment_indices.empty());
    }
    for (size_t i = 0; i < result.segments.size(); ++i) {
        const auto &segment = result.segments[i];
        const size_t original = segment.source_segment_index;
        REQUIRE(original < source.size());
        const Vec2d before = source[original].source_b.cast<double>() - source[original].source_a.cast<double>();
        const Vec2d after = segment.end.template cast<double>() - segment.start.template cast<double>();
        INFO("output segment " << i << ", source segment " << original);
        REQUIRE(after.norm() * SCALING_FACTOR >= EPSILON);
        if (before.norm() * SCALING_FACTOR >= 0.002) {
            // New short fragments must survive the G-code writer's 0.001 mm
            // coordinate quantization. Original naturally short source legs
            // are deliberately exempt from this introduced-remnant rule.
            REQUIRE(after.norm() * SCALING_FACTOR >= 0.002 - 2.0 * SCALING_FACTOR);
            const Vec2d start_mm = segment.start.template cast<double>() * SCALING_FACTOR;
            const Vec2d end_mm = segment.end.template cast<double>() * SCALING_FACTOR;
            REQUIRE((std::llround(start_mm.x() * 1000.0) != std::llround(end_mm.x() * 1000.0) ||
                     std::llround(start_mm.y() * 1000.0) != std::llround(end_mm.y() * 1000.0)));
        }
        REQUIRE(before.dot(after) > 0.0);
        REQUIRE(std::isfinite(segment.width_mm));
        REQUIRE(segment.width_mm == Approx(source[original].width_mm));
        if (result.chain_breaks == 0) {
            REQUIRE(result.points[i] == segment.start);
            REQUIRE(result.points[i + 1] == segment.end);
            REQUIRE(result.widths_mm[i] == segment.width_mm);
            REQUIRE(result.source_segment_indices[i] == original);
        }
        if (i != 0 && !segment.starts_new_chain) {
            const auto &previous_segment = result.segments[i - 1];
            REQUIRE(previous_segment.end == segment.start);
            const size_t previous = previous_segment.source_segment_index;
            const Vec2d previous_source = source[previous].source_b.cast<double>() - source[previous].source_a.cast<double>();
            const double source_dot = before.normalized().dot(previous_source.normalized());
            if (source_dot < std::cos(5.0 * PI / 180.0)) {
                const Vec2d incoming = (previous_segment.end - previous_segment.start).template cast<double>();
                REQUIRE(incoming.normalized().dot(after.normalized()) >= std::min(-0.75, source_dot) - 1e-5);
            }
        }
        for (size_t j = i + 1; j < result.segments.size(); ++j) {
            const auto &other = result.segments[j];
            const Line first(segment.start, segment.end), second(other.start, other.end);
            REQUIRE_FALSE(positive_collinear_overlap(first, second));
            const bool adjacent = j == i + 1 && !other.starts_new_chain && segment.end == other.start;
            const bool closed_seam = i == 0 && j + 1 == result.segments.size() &&
                                     segment.start == other.end && source.front().source_a == source.back().source_b &&
                                     segment.source_segment_index == 0 && other.source_segment_index + 1 == source.size();
            if (adjacent || closed_seam)
                continue;
            Point intersection;
            REQUIRE_FALSE(first.intersection(second, &intersection));
        }
    }
}

template <class Result>
void require_protected_samples_unchanged(const Result &result, const std::vector<Span> &source)
{
    for (size_t i = 0; i < source.size(); ++i) {
        if (!source[i].protected_segment)
            continue;
        const auto &kept = output_for_source(result, i);
        const Point legacy_start = i == 0 ? source[i].shifted_a : source[i - 1].shifted_b;
        REQUIRE(kept.start == legacy_start);
        REQUIRE(kept.end == source[i].shifted_b);
        REQUIRE(kept.width_mm == Approx(source[i].width_mm));
    }
}

template <class Result>
void require_distant_ends_unchanged(const Result &result, const std::vector<Span> &source)
{
    REQUIRE(result.segments.front().source_segment_index == 0);
    REQUIRE(result.segments.back().source_segment_index + 1 == source.size());
    REQUIRE(result.segments.front().start == source.front().shifted_a);
    REQUIRE(result.segments.front().end == source.front().shifted_b);
    REQUIRE(result.segments.back().start == source[source.size() - 2].shifted_b);
    REQUIRE(result.segments.back().end == source.back().shifted_b);
    REQUIRE(result.segments.front().width_mm == Approx(source.front().width_mm));
    REQUIRE(result.segments.back().width_mm == Approx(source.back().width_mm));
}
} // namespace

TEST_CASE("Line width corners trim all crossed samples at the recorded uniform-width corner", "[texture-mapping][line-width-geometry]")
{
    const auto spans = logged_uniform_corner();
    const auto result = texture_mapping_join_line_width_corners(spans, 0.95);
    require_printable_chain(result, spans);
    REQUIRE(result.joined_corners == 1);
    REQUIRE(result.smoothed_corners == 0);
    REQUIRE(result.removed_segments == 6);
    const std::vector<size_t> expected_sources{0, 1, 8, 9};
    REQUIRE(result.source_segment_indices == expected_sources);
    REQUIRE(result.points[2] == Point(-3921001, 671001));
    REQUIRE(result.segments.front().start == spans.front().shifted_a);
    REQUIRE(result.segments.back().end == spans.back().shifted_b);

    double original_length = 0.0;
    for (const Span &span : spans)
        original_length += length_mm(span.source_a, span.source_b);
    double printed_length = 0.0;
    double swept_area = 0.0;
    for (size_t i = 0; i < result.widths_mm.size(); ++i) {
        const double length = length_mm(result.points[i], result.points[i + 1]);
        printed_length += length;
        swept_area += length * result.widths_mm[i];
    }
    // A right angle with a 0.315 mm inset removes that much length on
    // each leg. Kept extrusion is still 0.32 mm wide, not a 0.95 mm fallback.
    REQUIRE(original_length - printed_length == Approx(0.63).margin(2 * SCALING_FACTOR));
    REQUIRE(printed_length == Approx(0.1688).margin(2 * SCALING_FACTOR));
    REQUIRE(swept_area == Approx(0.1688 * 0.32).margin(2 * SCALING_FACTOR));
    REQUIRE(swept_area < original_length * 0.32);
}

TEST_CASE("Line width corners preserve unequal sampled widths across a trimmed corner", "[texture-mapping][line-width-geometry]")
{
    const auto spans = logged_changing_width_corner();
    const auto result = texture_mapping_join_line_width_corners(spans, 0.95);
    require_printable_chain(result, spans);
    REQUIRE(result.joined_corners == 1);
    REQUIRE(result.removed_segments == 2);
    const std::vector<size_t> expected_sources{0, 1, 4, 5, 6};
    REQUIRE(result.source_segment_indices == expected_sources);
    REQUIRE(result.points[2] == Point(3937501, -670176));
    REQUIRE(result.segments.front().start == spans.front().shifted_a);
    REQUIRE(result.segments.back().end == spans.back().shifted_b);
    // Adjacent samples of the same straight source edge share their midpoint.
    // The two desired inset endpoints are y=-665001 and y=-670176; rounding
    // their midpoint gives -667589. The actual corner miter above stays exact.
    REQUIRE(result.points[1] == Point(3929506, -667589));
    REQUIRE(result.points[1] != spans[0].shifted_b);
    REQUIRE(result.points[1] != spans[1].shifted_a);
    REQUIRE(result.widths_mm[0] == Approx(0.5));
    REQUIRE(result.widths_mm[1] == Approx(0.6035));
    REQUIRE(result.widths_mm[2] == Approx(0.95));
}

TEST_CASE("Line width corner repairs preserve protected sampled geometry", "[texture-mapping][line-width-geometry]")
{
    auto spans = logged_uniform_corner();
    SECTION("An intermediate sample that miter trimming would delete is protected") {
        spans[3].protected_segment = true;
    }
    SECTION("The incoming sample containing the intersection is protected") {
        spans[1].protected_segment = true;
    }
    SECTION("The outgoing sample containing the intersection is protected") {
        spans[8].protected_segment = true;
    }
    const auto result = texture_mapping_join_line_width_corners(spans, 0.95);
    // A blocked repair may conservatively decline; an accepted clip may not
    // erase, shorten or weaken the protected samples to make the corner fit.
    if (result.valid) {
        require_printable_chain(result, spans);
        require_protected_samples_unchanged(result, spans);
    } else {
        REQUIRE_FALSE(result.valid);
    }
}

TEST_CASE("Line width corner repairs distinguish unchanged paths from short corner clipping", "[texture-mapping][line-width-geometry]")
{
    SECTION("A straight sampled edge is already a valid extrusion chain") {
        std::vector<Span> spans;
        append_sampled_edge(spans, Point(0, 0), Point(80000, 0), Point(0, 31500), 10, 0);
        const auto result = texture_mapping_join_line_width_corners(spans, 0.95);
        require_printable_chain(result, spans);
        REQUIRE(result.joined_corners == 0);
        REQUIRE(result.chain_breaks == 0);
        REQUIRE(result.trimmed_length_mm == 0.0);
    }
    SECTION("Parallel reversed edges must remain forward and nonoverlapping or decline") {
        std::vector<Span> spans {
            shifted_span(Point(0, 0), Point(8000, 0), Point(0, 31500), 0.32, 0),
            shifted_span(Point(8000, 0), Point(0, 0), Point(0, -31500), 0.32, 1)
        };
        const auto result = texture_mapping_join_line_width_corners(spans, 0.95);
        if (result.valid)
            require_printable_chain(result, spans);
        else
            REQUIRE(result.failure_reason != nullptr);
    }
    SECTION("A miter beyond both short legs cannot reverse either extrusion") {
        std::vector<Span> spans {
            shifted_span(Point(8000, 0), Point(0, 0), Point(0, -31500), 0.32, 0),
            shifted_span(Point(0, 0), Point(0, -8000), Point(31500, 0), 0.32, 1)
        };
        const auto result = texture_mapping_join_line_width_corners(spans, 0.95);
        if (result.valid) {
            require_printable_chain(result, spans);
            REQUIRE(result.smoothed_corners == 0);
            REQUIRE(result.segments.front().start == spans.front().shifted_a);
            REQUIRE(result.segments.back().end == spans.back().shifted_b);
        } else {
            REQUIRE(result.failure_reason != nullptr);
        }
    }
}
TEST_CASE("Two line width corners cannot consume their shared short edge backwards", "[texture-mapping][line-width-geometry]")
{
    SECTION("A long shared edge permits both joins") {
        const auto spans = two_corner_path(120000);
        const auto result = texture_mapping_join_line_width_corners(spans, 0.95);
        require_printable_chain(result, spans);
        REQUIRE(result.joined_corners == 2);
        REQUIRE(result.smoothed_corners == 0);
        REQUIRE(has_output_endpoint(result, Point(31500, -31500)));
        REQUIRE(has_output_endpoint(result, Point(31500, -88500)));
    }
    SECTION("Overlapping short-edge clips stay printable or decline the repair") {
        const auto spans = two_corner_path(40000);
        const auto result = texture_mapping_join_line_width_corners(spans, 0.95);
        if (result.valid) {
            require_printable_chain(result, spans);
            REQUIRE(result.smoothed_corners == 0);
        } else {
            REQUIRE_FALSE(result.valid);
        }
    }
}

TEST_CASE("Line width corner joining propagates slicing cancellation", "[texture-mapping][line-width-geometry]")
{
    const auto spans = logged_uniform_corner();
    bool called = false;
    struct Canceled : std::runtime_error { Canceled() : std::runtime_error("cancel geometry") {} };
    REQUIRE_THROWS_AS(texture_mapping_join_line_width_corners(spans, 0.95, [&called]() {
        called = true;
        throw Canceled();
    }), Canceled);
    REQUIRE(called);
}

TEST_CASE("Line width corner joins retain the independently shifted seam endpoints", "[texture-mapping][line-width-geometry]")
{
    std::vector<Span> spans;
    append_sampled_edge(spans, Point(100000, 0), Point(0, 0), Point(0, -31500), 13, 0);
    append_sampled_edge(spans, Point(0, 0), Point(0, -100000), Point(31500, 0), 13, 1);
    append_sampled_edge(spans, Point(0, -100000), Point(200000, -100000), Point(0, 31500), 25, 2);
    append_sampled_edge(spans, Point(200000, -100000), Point(200000, 0), Point(-31500, 0), 13, 3);
    const size_t final_edge_begin = spans.size();
    append_sampled_edge(spans, Point(200000, 0), Point(100000, 0), Point(0, -20000), 13, 4);
    for (size_t i = final_edge_begin; i < spans.size(); ++i)
        spans[i].width_mm = 0.55;
    REQUIRE(spans.front().source_a == spans.back().source_b);
    REQUIRE(spans.front().shifted_a != spans.back().shifted_b);

    const auto result = texture_mapping_join_line_width_corners(spans, 0.95);
    require_printable_chain(result, spans);
    REQUIRE(result.joined_corners == 4);
    REQUIRE(result.segments.front().start == spans.front().shifted_a);
    REQUIRE(result.segments.back().end == spans.back().shifted_b);
    REQUIRE(result.segments.front().start != result.segments.back().end);
}
TEST_CASE("A line width corner can trim only its incoming edge", "[texture-mapping][line-width-geometry]")
{
    std::vector<Span> spans;
    append_sampled_edge(spans, Point(40000, 0), Point(0, 0), Point(0, 0), 5, 0);
    for (Span &span : spans)
        span.width_mm = 0.95;
    append_sampled_edge(spans, Point(0, 0), Point(0, -40000), Point(17325, 0), 5, 1);
    for (size_t i = 5; i < spans.size(); ++i)
        spans[i].width_mm = 0.6035;

    const auto result = texture_mapping_join_line_width_corners(spans, 0.95);
    require_printable_chain(result, spans);
    REQUIRE(result.joined_corners == 1);
    REQUIRE(result.removed_segments == 2);
    const std::vector<size_t> expected_sources{0, 1, 2, 5, 6, 7, 8, 9};
    REQUIRE(result.source_segment_indices == expected_sources);
    REQUIRE(result.points[3] == Point(17325, 0));
    REQUIRE(result.points[3] == spans[5].shifted_a);
    REQUIRE(result.widths_mm[2] == Approx(0.95));
    REQUIRE(result.widths_mm[3] == Approx(0.6035));
}

TEST_CASE("Line width corner joining preserves the protected ends of an open perimeter seam", "[texture-mapping][line-width-geometry]")
{
    // A complete rectangular perimeter ends 0.04 mm short of its start,
    // like the recorded G-code path. Four samples at each end keep the
    // original 0.95 mm width; the other samples are inset by 0.315 mm.
    std::vector<Span> spans;
    append_sampled_edge(spans, Point(200000, 120000), Point(0, 120000), Point(0, -31500), 25, 0);
    append_sampled_edge(spans, Point(0, 120000), Point(0, 0), Point(31500, 0), 15, 1);
    append_sampled_edge(spans, Point(0, 0), Point(200000, 0), Point(0, 31500), 25, 2);
    append_sampled_edge(spans, Point(200000, 0), Point(200000, 116000), Point(-31500, 0), 15, 3);
    for (size_t i = 0; i < spans.size(); ++i) {
        if (i < 4 || i + 4 >= spans.size()) {
            spans[i].protected_segment = true;
            spans[i].width_mm = 0.95;
            spans[i].shifted_a = spans[i].source_a;
            spans[i].shifted_b = spans[i].source_b;
        }
    }
    REQUIRE(length_mm(spans.front().source_a, spans.back().source_b) == Approx(0.04));

    const auto result = texture_mapping_join_line_width_corners(spans, 0.95);
    require_printable_chain(result, spans);
    REQUIRE(result.joined_corners == 3);
    REQUIRE(result.segments.front().start == spans.front().shifted_a);
    REQUIRE(result.segments.back().end == spans.back().shifted_b);
    REQUIRE(length_mm(result.segments.front().start, result.segments.back().end) == Approx(0.04));
    require_protected_samples_unchanged(result, spans);
}
TEST_CASE("Line width corner repair never emits remnants below the G-code extrusion length threshold", "[texture-mapping][line-width-geometry]")
{
    // The unmodified miter would leave a 0.00005 mm first segment, which
    // G-code drops. Local clipping must remove it safely or reject the result.
    std::vector<Span> spans;
    spans.push_back(shifted_span(Point(31505, 0), Point(0, 0), Point(0, -31500), 0.32, 0));
    spans.push_back(shifted_span(Point(0, 0), Point(0, -100000), Point(31500, 0), 0.32, 1));
    const auto result = texture_mapping_join_line_width_corners(spans, 0.95);
    if (result.valid) {
        require_printable_chain(result, spans);
        REQUIRE(result.smoothed_corners == 0);
    } else {
        REQUIRE_FALSE(result.valid);
    }
}

TEST_CASE("Line width corner clipping keeps the recorded gradient printable", "[texture-mapping][line-width-geometry]")
{
    const auto spans = extended_gradient_corner();
    const auto result = texture_mapping_join_line_width_corners(spans, 0.95);
    require_printable_chain(result, spans);
    REQUIRE(result.smoothed_corners == 0);
    require_distant_ends_unchanged(result, spans);
}

TEST_CASE("Uniform and gradient line width corners join together on the same perimeter", "[texture-mapping][line-width-geometry]")
{
    std::vector<Span> spans;
    append_sampled_edge(spans, Point(-2000000, 702501), Point(-3912536, 702501), Point(0, -31500), 20, 0);
    const auto upper_corner = logged_uniform_corner();
    spans.insert(spans.end(), upper_corner.begin(), upper_corner.begin() + 5);
    append_sampled_edge(spans, Point(-3952501, 702501), Point(-3952501, -678552), Point(31500, 0), 173, 1);
    auto lower_corner = logged_gradient_corner();
    for (Span &span : lower_corner)
        ++span.source_edge;
    spans.insert(spans.end(), lower_corner.begin(), lower_corner.end());
    append_sampled_edge(spans, Point(-3912536, -702501), Point(0, -702501), Point(0, 31500), 20, 2);
    append_sampled_edge(spans, Point(0, -702501), Point(0, 702501), Point(-31500, 0), 20, 3);
    append_sampled_edge(spans, Point(0, 702501), Point(-2000000, 702501), Point(0, -31500), 20, 4);
    REQUIRE(spans.front().source_a == spans.back().source_b);

    const auto result = texture_mapping_join_line_width_corners(spans, 0.95);
    require_printable_chain(result, spans);
    REQUIRE(result.joined_corners >= 3);
    REQUIRE(result.smoothed_corners == 0);
    REQUIRE(result.segments.front().start == result.segments.back().end);
    REQUIRE(result.segments.front().start == spans.front().shifted_a);
    REQUIRE(has_output_endpoint(result, Point(-3921001, 671001)));
    // The difficult gradient is clipped locally; the other three miters
    // and the distant seam stay intact.
}

TEST_CASE("Collinear source edge subdivisions do not stop line width corner trimming", "[texture-mapping][line-width-geometry]")
{
    auto spans = logged_uniform_corner();
    // The same straight physical edge may already contain multiple source
    // edges from upstream tessellation. Only the directions define the turn.
    for (size_t i = 0; i < spans.size(); ++i)
        spans[i].source_edge = i;
    const auto result = texture_mapping_join_line_width_corners(spans, 0.95);
    require_printable_chain(result, spans);
    REQUIRE(result.joined_corners == 1);
    REQUIRE(result.smoothed_corners == 0);
    REQUIRE(result.removed_segments == 6);
    const std::vector<size_t> expected_sources{0, 1, 8, 9};
    REQUIRE(result.source_segment_indices == expected_sources);
    REQUIRE(result.points[2] == Point(-3921001, 671001));
}
TEST_CASE("A sharp measured gradient corner is clipped without weakening sampled widths", "[texture-mapping][line-width-geometry]")
{
    const auto spans = logged_sharp_gradient_corner();
    const auto result = texture_mapping_join_line_width_corners(spans, 0.95);
    require_printable_chain(result, spans);
    REQUIRE(result.smoothed_corners == 0);
    require_distant_ends_unchanged(result, spans);
    for (const auto &segment : result.segments)
        REQUIRE(segment.width_mm == spans[segment.source_segment_index].width_mm);
}

TEST_CASE("Corner clipping respects protected barriers and slicing cancellation", "[texture-mapping][line-width-geometry]")
{
    auto spans = logged_sharp_gradient_corner();
    SECTION("The incoming corner sample is protected") {
        spans[17].protected_segment = true;
        const auto result = texture_mapping_join_line_width_corners(spans, 0.95);
        if (result.valid) {
            require_printable_chain(result, spans);
            require_protected_samples_unchanged(result, spans);
        } else {
            REQUIRE_FALSE(result.valid);
        }
    }
    SECTION("A protected sample inside the clipping window keeps its old extrusion") {
        spans[19].protected_segment = true;
        const auto result = texture_mapping_join_line_width_corners(spans, 0.95);
        if (result.valid) {
            require_printable_chain(result, spans);
            require_protected_samples_unchanged(result, spans);
        } else {
            REQUIRE_FALSE(result.valid);
        }
    }
    SECTION("A cancellation request during corner work is propagated") {
        size_t checkpoints = 0;
        struct Canceled : std::runtime_error { Canceled() : std::runtime_error("cancel smoothing") {} };
        REQUIRE_THROWS_AS(texture_mapping_join_line_width_corners(spans, 0.95, [&checkpoints]() {
            if (++checkpoints == 2)
                throw Canceled();
        }), Canceled);
        REQUIRE(checkpoints == 2);
    }
}

TEST_CASE("Clipping a gradient corner preserves the original protected perimeter seam", "[texture-mapping][line-width-geometry]")
{
    std::vector<Span> spans;
    // Open rectangular perimeter with the original 0.04 mm seam at its
    // upper-right corner. The difficult gradient is at the far lower-left corner.
    append_sampled_edge(spans, Point(0, 702501), Point(-32000, 702501), Point(0, 0), 4, 0);
    append_sampled_edge(spans, Point(-32000, 702501), Point(-3912536, 702501), Point(0, -31500), 49, 0);
    const auto upper_corner = logged_uniform_corner();
    spans.insert(spans.end(), upper_corner.begin(), upper_corner.begin() + 5);
    append_sampled_edge(spans, Point(-3952501, 702501), Point(-3952501, -562586), Point(31500, 0), 158, 1);
    auto sharp_corner = logged_sharp_gradient_corner();
    for (Span &span : sharp_corner)
        ++span.source_edge;
    spans.insert(spans.end(), sharp_corner.begin(), sharp_corner.end());
    append_sampled_edge(spans, Point(-3812536, -702501), Point(0, -702501), Point(0, 31500), 49, 2);
    append_sampled_edge(spans, Point(0, -702501), Point(0, 660101), Point(-31500, 0), 170, 3);
    append_sampled_edge(spans, Point(0, 660101), Point(0, 698501), Point(0, 0), 4, 3);
    for (size_t i = 0; i < spans.size(); ++i) {
        if (i < 4 || i + 4 >= spans.size()) {
            spans[i].protected_segment = true;
            spans[i].width_mm = 0.95;
        }
    }
    REQUIRE(length_mm(spans.front().source_a, spans.back().source_b) == Approx(0.04));

    const auto result = texture_mapping_join_line_width_corners(spans, 0.95);
    require_printable_chain(result, spans);
    REQUIRE(result.smoothed_corners == 0);
    REQUIRE(result.segments.front().start == spans.front().shifted_a);
    REQUIRE(result.segments.back().end == spans.back().shifted_b);
    REQUIRE(length_mm(result.segments.front().start, result.segments.back().end) == Approx(0.04));
    require_protected_samples_unchanged(result, spans);
}

namespace {

struct CapturedCornerSample {
    coord_t ax, ay, bx, by, shift_x, shift_y;
    double width_mm;
    size_t source_edge;
};

template <size_t N>
std::vector<Span> captured_corner(const CapturedCornerSample (&samples)[N])
{
    std::vector<Span> spans;
    for (const auto &sample : samples)
        spans.push_back(shifted_span(Point(sample.ax, sample.ay), Point(sample.bx, sample.by),
                                     Point(sample.shift_x, sample.shift_y), sample.width_mm, sample.source_edge));
    return spans;
}


} // namespace

TEST_CASE("Local clipping handles the captured variable widths at layer 29", "[texture-mapping][line-width-geometry]")
{
    // Captured from the actual 3MF export, layer 29, original samples 2125..2180.
    // All coordinates, widths and edge IDs below are measured; no synthetic extension.
    const CapturedCornerSample samples[] = {
        {3720706, -702501, 3728699, -702501, 0, 0, 0.94999999999999996, 2},
        {3728699, -702501, 3736692, -702501, 0, 0, 0.94999999999999996, 2},
        {3736692, -702501, 3744685, -702501, 0, 0, 0.94999999999999996, 2},
        {3744685, -702501, 3752678, -702501, 0, 0, 0.94999999999999996, 2},
        {3752678, -702501, 3760671, -702501, 0, 7500, 0.80000005364418025, 2},
        {3760671, -702501, 3768664, -702501, 0, 3316, 0.8836842373013496, 2},
        {3768664, -702501, 3776657, -702501, 0, 7500, 0.80000005364418025, 2},
        {3776657, -702501, 3784650, -702501, 0, 10957, 0.73086958825588222, 2},
        {3784650, -702501, 3792643, -702501, 0, 10957, 0.73086958825588222, 2},
        {3792643, -702501, 3800635, -702501, 0, 10957, 0.73086958825588222, 2},
        {3800635, -702501, 3808628, -702501, 0, 7500, 0.80000005364418025, 2},
        {3808628, -702501, 3816621, -702501, 0, 4725, 0.85550001710653301, 2},
        {3816621, -702501, 3824614, -702501, 0, 7500, 0.80000005364418025, 2},
        {3824614, -702501, 3832607, -702501, 0, 4725, 0.85550001710653301, 2},
        {3832607, -702501, 3840600, -702501, 0, 3316, 0.8836842373013496, 2},
        {3840600, -702501, 3848593, -702501, 0, 0, 0.94999999999999996, 2},
        {3848593, -702501, 3856586, -702501, 0, 0, 0.94999999999999996, 2},
        {3856586, -702501, 3864579, -702501, 0, 0, 0.94999999999999996, 2},
        {3864579, -702501, 3872572, -702501, 0, 3316, 0.8836842373013496, 2},
        {3872572, -702501, 3880565, -702501, 0, 3316, 0.8836842373013496, 2},
        {3880565, -702501, 3888558, -702501, 0, 0, 0.94999999999999996, 2},
        {3888558, -702501, 3896551, -702501, 0, 10957, 0.73086958825588222, 2},
        {3896551, -702501, 3904543, -702501, 0, 3316, 0.8836842373013496, 2},
        {3904543, -702501, 3912536, -702501, 0, 10957, 0.73086958825588222, 2},
        {3912536, -702501, 3920529, -702501, 0, 8591, 0.77818183302879329, 2},
        {3920529, -702501, 3928522, -702501, 0, 10957, 0.73086958825588222, 2},
        {3928522, -702501, 3936515, -702501, 0, 13860, 0.6728000164031982, 2},
        {3936515, -702501, 3944508, -702501, 0, 7500, 0.80000005364418025, 2},
        {3944508, -702501, 3952501, -702501, 0, 3316, 0.8836842373013496, 2},
        {3952501, -702501, 3952501, -694541, -31500, 0, 0.32000000476837154, 3},
        {3952501, -694541, 3952501, -686581, -31500, 0, 0.32000000476837154, 3},
        {3952501, -686581, 3952501, -678620, -31500, 0, 0.32000000476837154, 3},
        {3952501, -678620, 3952501, -670660, -31500, 0, 0.32000000476837154, 3},
        {3952501, -670660, 3952501, -662700, -31500, 0, 0.32000000476837154, 3},
        {3952501, -662700, 3952501, -654740, -31500, 0, 0.32000000476837154, 3},
        {3952501, -654740, 3952501, -646779, -31500, 0, 0.32000000476837154, 3},
        {3952501, -646779, 3952501, -638819, -31500, 0, 0.32000000476837154, 3},
        {3952501, -638819, 3952501, -630859, -31500, 0, 0.32000000476837154, 3},
        {3952501, -630859, 3952501, -622899, -31500, 0, 0.32000000476837154, 3},
        {3952501, -622899, 3952501, -614938, -31500, 0, 0.32000000476837154, 3},
        {3952501, -614938, 3952501, -606978, -31500, 0, 0.32000000476837154, 3},
        {3952501, -606978, 3952501, -599018, -31500, 0, 0.32000000476837154, 3},
        {3952501, -599018, 3952501, -591058, -31500, 0, 0.32000000476837154, 3},
        {3952501, -591058, 3952501, -583097, -31500, 0, 0.32000000476837154, 3},
        {3952501, -583097, 3952501, -575137, -31500, 0, 0.32000000476837154, 3},
        {3952501, -575137, 3952501, -567177, -31500, 0, 0.32000000476837154, 3},
        {3952501, -567177, 3952501, -559217, -31500, 0, 0.32000000476837154, 3},
        {3952501, -559217, 3952501, -551256, -31500, 0, 0.32000000476837154, 3},
        {3952501, -551256, 3952501, -543296, -31500, 0, 0.32000000476837154, 3},
        {3952501, -543296, 3952501, -535336, -31500, 0, 0.32000000476837154, 3},
        {3952501, -535336, 3952501, -527376, -31500, 0, 0.32000000476837154, 3},
        {3952501, -527376, 3952501, -519416, -31500, 0, 0.32000000476837154, 3},
        {3952501, -519416, 3952501, -511455, -31500, 0, 0.32000000476837154, 3},
        {3952501, -511455, 3952501, -503495, -31500, 0, 0.32000000476837154, 3},
        {3952501, -503495, 3952501, -495535, -31500, 0, 0.32000000476837154, 3},
        {3952501, -495535, 3952501, -487575, -31500, 0, 0.32000000476837154, 3},
    };
    const auto spans = captured_corner(samples);
    const auto result = texture_mapping_join_line_width_corners(spans, 0.94999998807907104);
    require_printable_chain(result, spans);
    REQUIRE(result.smoothed_corners == 0);
    REQUIRE(result.segments.front().start == spans.front().shifted_a);
    REQUIRE(result.segments.back().end == spans.back().shifted_b);
    require_distant_ends_unchanged(result, spans);
}

TEST_CASE("Local clipping handles the captured variable widths at layer 35", "[texture-mapping][line-width-geometry]")
{
    // Captured from the actual 3MF export, layer 35, original samples 1135..1195.
    // All coordinates, widths and edge IDs below are measured; no synthetic extension.
    const CapturedCornerSample samples[] = {
        {-3952501, -463012, -3952501, -470995, 31500, 0, 0.32000000476837154, 1},
        {-3952501, -470995, -3952501, -478978, 31500, 0, 0.32000000476837154, 1},
        {-3952501, -478978, -3952501, -486961, 31500, 0, 0.32000000476837154, 1},
        {-3952501, -486961, -3952501, -494944, 31500, 0, 0.32000000476837154, 1},
        {-3952501, -494944, -3952501, -502927, 31500, 0, 0.32000000476837154, 1},
        {-3952501, -502927, -3952501, -510910, 31500, 0, 0.32000000476837154, 1},
        {-3952501, -510910, -3952501, -518893, 31500, 0, 0.32000000476837154, 1},
        {-3952501, -518893, -3952501, -526876, 31500, 0, 0.32000000476837154, 1},
        {-3952501, -526876, -3952501, -534859, 31500, 0, 0.32000000476837154, 1},
        {-3952501, -534859, -3952501, -542842, 31500, 0, 0.32000000476837154, 1},
        {-3952501, -542842, -3952501, -550825, 31500, 0, 0.32000000476837154, 1},
        {-3952501, -550825, -3952501, -558808, 31500, 0, 0.32000000476837154, 1},
        {-3952501, -558808, -3952501, -566791, 31500, 0, 0.32000000476837154, 1},
        {-3952501, -566791, -3952501, -574774, 31500, 0, 0.32000000476837154, 1},
        {-3952501, -574774, -3952501, -582757, 31500, 0, 0.32000000476837154, 1},
        {-3952501, -582757, -3952501, -590739, 31500, 0, 0.32000000476837154, 1},
        {-3952501, -590739, -3952501, -598722, 31500, 0, 0.32000000476837154, 1},
        {-3952501, -598722, -3952501, -606705, 31500, 0, 0.32000000476837154, 1},
        {-3952501, -606705, -3952501, -614688, 31500, 0, 0.32000000476837154, 1},
        {-3952501, -614688, -3952501, -622671, 31500, 0, 0.32000000476837154, 1},
        {-3952501, -622671, -3952501, -630654, 31500, 0, 0.32000000476837154, 1},
        {-3952501, -630654, -3952501, -638637, 31500, 0, 0.32000000476837154, 1},
        {-3952501, -638637, -3952501, -646620, 31500, 0, 0.32000000476837154, 1},
        {-3952501, -646620, -3952501, -654603, 31500, 0, 0.32000000476837154, 1},
        {-3952501, -654603, -3952501, -662586, 31500, 0, 0.32000000476837154, 1},
        {-3952501, -662586, -3952501, -670569, 31500, 0, 0.32000000476837154, 1},
        {-3952501, -670569, -3952501, -678552, 31500, 0, 0.32000000476837154, 1},
        {-3952501, -678552, -3952501, -686535, 31500, 0, 0.32000000476837154, 1},
        {-3952501, -686535, -3952501, -694518, 31500, 0, 0.32000000476837154, 1},
        {-3952501, -694518, -3952501, -702501, 31500, 0, 0.32000000476837154, 1},
        {-3952501, -702501, -3944508, -702501, 0, 0, 0.94999999999999996, 2},
        {-3944508, -702501, -3936515, -702501, 0, 10500, 0.74000002145767207, 2},
        {-3936515, -702501, -3928522, -702501, 0, 31500, 0.32000000476837154, 2},
        {-3928522, -702501, -3920529, -702501, 0, 31500, 0.32000000476837154, 2},
        {-3920529, -702501, -3912536, -702501, 0, 31500, 0.32000000476837154, 2},
        {-3912536, -702501, -3904543, -702501, 0, 10500, 0.74000002145767207, 2},
        {-3904543, -702501, -3896551, -702501, 0, 29842, 0.35315788984298702, 2},
        {-3896551, -702501, -3888558, -702501, 0, 28184, 0.38631577491760249, 2},
        {-3888558, -702501, -3880565, -702501, 0, 4500, 0.86000004112720485, 2},
        {-3880565, -702501, -3872572, -702501, 0, 6750, 0.81500002443790431, 2},
        {-3872572, -702501, -3864579, -702501, 0, 31500, 0.32000000476837154, 2},
        {-3864579, -702501, -3856586, -702501, 0, 31500, 0.32000000476837154, 2},
        {-3856586, -702501, -3848593, -702501, 0, 31500, 0.32000000476837154, 2},
        {-3848593, -702501, -3840600, -702501, 0, 31500, 0.32000000476837154, 2},
        {-3840600, -702501, -3832607, -702501, 0, 31500, 0.32000000476837154, 2},
        {-3832607, -702501, -3824614, -702501, 0, 31500, 0.32000000476837154, 2},
        {-3824614, -702501, -3816621, -702501, 0, 31500, 0.32000000476837154, 2},
        {-3816621, -702501, -3808628, -702501, 0, 31500, 0.32000000476837154, 2},
        {-3808628, -702501, -3800635, -702501, 0, 0, 0.94999999999999996, 2},
        {-3800635, -702501, -3792643, -702501, 0, 0, 0.94999999999999996, 2},
        {-3792643, -702501, -3784650, -702501, 0, 0, 0.94999999999999996, 2},
        {-3784650, -702501, -3776657, -702501, 0, 0, 0.94999999999999996, 2},
        {-3776657, -702501, -3768664, -702501, 0, 0, 0.94999999999999996, 2},
        {-3768664, -702501, -3760671, -702501, 0, 0, 0.94999999999999996, 2},
        {-3760671, -702501, -3752678, -702501, 0, 0, 0.94999999999999996, 2},
        {-3752678, -702501, -3744685, -702501, 0, 0, 0.94999999999999996, 2},
        {-3744685, -702501, -3736692, -702501, 0, 0, 0.94999999999999996, 2},
        {-3736692, -702501, -3728699, -702501, 0, 0, 0.94999999999999996, 2},
        {-3728699, -702501, -3720706, -702501, 0, 0, 0.94999999999999996, 2},
        {-3720706, -702501, -3712713, -702501, 0, 0, 0.94999999999999996, 2},
        {-3712713, -702501, -3704720, -702501, 0, 0, 0.94999999999999996, 2},
    };
    const auto spans = captured_corner(samples);
    const auto result = texture_mapping_join_line_width_corners(spans, 0.94999998807907104);
    require_printable_chain(result, spans);
    REQUIRE(result.smoothed_corners == 0);
    REQUIRE(result.segments.front().start == spans.front().shifted_a);
    REQUIRE(result.segments.back().end == spans.back().shifted_b);
    require_distant_ends_unchanged(result, spans);
}
namespace {

Span protected_source_span(const Point &a, const Point &b, double reference_width, size_t edge)
{
    Span span = shifted_span(a, b, Point(0, 0), reference_width, edge);
    span.protected_segment = true;
    return span;
}

TextureMappingLineWidthJoinedPath caller_output_after_protection(const std::vector<Span> &spans,
                                                                double reference_width)
{
    auto result = texture_mapping_join_line_width_corners(spans, reference_width);
    REQUIRE(result.valid);
    return result;
}

void require_forward_simple_protected_output(const TextureMappingLineWidthJoinedPath &output,
                                             const std::vector<Span> &source, double reference_width)
{
    require_printable_chain(output, source);
    for (size_t original = 0; original < source.size(); ++original) {
        if (!source[original].protected_segment)
            continue;
        const auto &kept = output_for_source(output, original);
        REQUIRE(kept.start == source[original].source_a);
        REQUIRE(kept.end == source[original].source_b);
        REQUIRE(kept.width_mm == reference_width);
    }
}
void require_same_protection_input(const std::vector<Span> &actual, const std::vector<Span> &expected)
{
    REQUIRE(actual.size() == expected.size());
    for (size_t i = 0; i < actual.size(); ++i) {
        CHECK(actual[i].source_a == expected[i].source_a);
        CHECK(actual[i].source_b == expected[i].source_b);
        CHECK(actual[i].shifted_a == expected[i].shifted_a);
        CHECK(actual[i].shifted_b == expected[i].shifted_b);
        CHECK((actual[i].width_mm == expected[i].width_mm ||
               (std::isnan(actual[i].width_mm) && std::isnan(expected[i].width_mm))));
        CHECK(actual[i].source_edge == expected[i].source_edge);
        CHECK(actual[i].protected_segment == expected[i].protected_segment);
        CHECK(actual[i].protection_prepared == expected[i].protection_prepared);
        REQUIRE(actual[i].unanchored_desired.has_value() == expected[i].unanchored_desired.has_value());
        if (expected[i].unanchored_desired) {
            CHECK(actual[i].unanchored_desired->shifted_a == expected[i].unanchored_desired->shifted_a);
            CHECK(actual[i].unanchored_desired->shifted_b == expected[i].unanchored_desired->shifted_b);
            CHECK((actual[i].unanchored_desired->width_mm == expected[i].unanchored_desired->width_mm ||
                (std::isnan(actual[i].unanchored_desired->width_mm) &&
                 std::isnan(expected[i].unanchored_desired->width_mm))));
        }
    }
}

} // namespace

TEST_CASE("Protection anchoring and local clipping fix the recorded cat protected boundary",
          "[texture-mapping][line-width-geometry][line-width-protection]")
{
    const double reference_width = 0.949999988079;
    // Real layer 9 / segment 432 values from the 2026-10-16 geometry log.
    const Point protected_a = Point::new_scale(Vec2d(25.94011, -18.80304));
    const Point protected_b = Point::new_scale(Vec2d(25.98526, -18.74824));
    const Point inherited_start = Point::new_scale(Vec2d(26.10247, -18.53311));
    const Point shift = inherited_start - protected_a;
    const Vec2d source_direction = (protected_b - protected_a).cast<double>();
    REQUIRE(source_direction.dot((protected_b - inherited_start).cast<double>()) < 0.0);

    // The incoming leg is a synthetic extension perpendicular to the measured
    // shift; the protected segment and its bad inherited start stay measured.
    const Point step = Point::new_scale(Vec2d(0.06855, -0.04123));
    const Point incoming_start(protected_a.x() - 20 * step.x(), protected_a.y() - 20 * step.y());
    std::vector<Span> spans;
    append_sampled_edge(spans, incoming_start, protected_a, shift, 20, 24);
    spans.push_back(protected_source_span(protected_a, protected_b, reference_width, 25));
    REQUIRE(spans[19].shifted_b == inherited_start);
    bool reversed = false;
    SECTION("The measured protected leg follows the synthetic free leg") {}
    SECTION("Synthetic reverse traversal has protection before the free leg") {
        reversed = true;
        std::reverse(spans.begin(), spans.end());
        for (Span &span : spans) {
            std::swap(span.source_a, span.source_b);
            std::swap(span.shifted_a, span.shifted_b);
        }
    }
    const auto original = spans;
    const size_t adjacent_free = reversed ? 1 : 19;
    const size_t far_free = reversed ? spans.size() - 1 : 0;
    REQUIRE(texture_mapping_anchor_line_width_protection(spans, reference_width));
    if (reversed) {
        CHECK(spans[adjacent_free].shifted_a == protected_a);
        CHECK(spans[adjacent_free].shifted_b == original[adjacent_free].shifted_b);
    } else {
        CHECK(spans[adjacent_free].shifted_a == original[adjacent_free].shifted_a);
        CHECK(spans[adjacent_free].shifted_b == protected_a);
    }
    CHECK(spans[adjacent_free].width_mm == Approx(reference_width + 0.5 * (0.32 - reference_width)));
    const auto joined = texture_mapping_join_line_width_corners(spans, reference_width);
    // Anchoring removes the protected reverse segment. Any remaining unsafe
    // free geometry must be clipped locally; a taper must not dilute its width.
    require_printable_chain(joined, spans);
    REQUIRE(joined.smoothed_corners == 0);
    require_forward_simple_protected_output(joined, spans, reference_width);
    const auto &far = output_for_source(joined, far_free);
    CHECK(far.start == original[far_free].shifted_a);
    CHECK(far.end == original[far_free].shifted_b);
    CHECK(far.width_mm == original[far_free].width_mm);
}

TEST_CASE("Protection anchoring treats incoming and outgoing free endpoints symmetrically",
          "[texture-mapping][line-width-geometry][line-width-protection]")
{
    const double reference_width = 0.95;
    const Point a(0, 0), b(100000, 0), c(200000, 0), shift(0, 31500);
    std::vector<Span> spans;
    size_t free_index = 0;
    SECTION("A free segment ends at a protected segment") {
        spans = {shifted_span(a, b, shift, 0.32, 0), protected_source_span(b, c, reference_width, 1)};
    }
    SECTION("A free segment starts after a protected segment") {
        spans = {protected_source_span(a, b, reference_width, 0), shifted_span(b, c, shift, 0.32, 1)};
        free_index = 1;
    }
    const auto original = spans;
    REQUIRE(texture_mapping_anchor_line_width_protection(spans, reference_width));
    CHECK(spans[free_index].width_mm == Approx(0.635));
    if (free_index == 0) {
        CHECK(spans[0].shifted_a == original[0].shifted_a);
        CHECK(spans[0].shifted_b == spans[0].source_b);
    } else {
        CHECK(spans[1].shifted_a == spans[1].source_a);
        CHECK(spans[1].shifted_b == original[1].shifted_b);
    }
    require_forward_simple_protected_output(caller_output_after_protection(spans, reference_width), spans, reference_width);
}

TEST_CASE("One free span between protected spans restores both endpoints and the reference width",
          "[texture-mapping][line-width-geometry][line-width-protection]")
{
    const double reference_width = 0.95;
    std::vector<Span> spans {
        protected_source_span(Point(0, 0), Point(100000, 0), reference_width, 0),
        shifted_span(Point(100000, 0), Point(102000, 0), Point(0, 31500), 0.32, 1),
        protected_source_span(Point(102000, 0), Point(202000, 0), reference_width, 2)
    };
    REQUIRE(texture_mapping_anchor_line_width_protection(spans, reference_width));
    CHECK_FALSE(spans[1].protected_segment);
    CHECK(spans[1].shifted_a == spans[1].source_a);
    CHECK(spans[1].shifted_b == spans[1].source_b);
    CHECK(spans[1].width_mm == reference_width);
    require_forward_simple_protected_output(caller_output_after_protection(spans, reference_width), spans, reference_width);
}

TEST_CASE("Protection anchoring keeps a short free island continuous without erasing its interior target",
          "[texture-mapping][line-width-geometry][line-width-protection]")
{
    const double reference_width = 0.95;
    std::vector<Span> spans {protected_source_span(Point(0, 0), Point(100000, 0), reference_width, 0)};
    append_sampled_edge(spans, Point(100000, 0), Point(106000, 0), Point(0, 31500), 3, 1);
    spans.push_back(protected_source_span(Point(106000, 0), Point(206000, 0), reference_width, 2));
    const auto original = spans;
    REQUIRE(texture_mapping_anchor_line_width_protection(spans, reference_width));
    CHECK(spans[1].shifted_a == spans[1].source_a);
    CHECK(spans[3].shifted_b == spans[3].source_b);
    CHECK(spans[1].width_mm == Approx(0.635));
    CHECK(spans[3].width_mm == Approx(0.635));
    CHECK(spans[2].shifted_a == original[2].shifted_a);
    CHECK(spans[2].shifted_b == original[2].shifted_b);
    CHECK(spans[2].width_mm == original[2].width_mm);
    require_forward_simple_protected_output(caller_output_after_protection(spans, reference_width), spans, reference_width);
}

TEST_CASE("Protection anchoring preserves an open perimeter seam and actual protected extrusion endpoints",
          "[texture-mapping][line-width-geometry][line-width-protection]")
{
    const double reference_width = 0.95;
    std::vector<Span> spans {
        protected_source_span(Point(0, 0), Point(100000, 0), reference_width, 0),
        shifted_span(Point(100000, 0), Point(200000, 0), Point(0, 31500), 0.32, 0),
        shifted_span(Point(200000, 0), Point(300000, 0), Point(0, 31500), 0.32, 0),
        protected_source_span(Point(300000, 0), Point(400000, 0), reference_width, 0),
        protected_source_span(Point(400000, 0), Point(400000, 100000), reference_width, 1),
        protected_source_span(Point(400000, 100000), Point(0, 100000), reference_width, 2),
        protected_source_span(Point(0, 100000), Point(0, 4000), reference_width, 3)
    };
    const Point original_start = spans.front().source_a, original_end = spans.back().source_b;
    REQUIRE(length_mm(original_start, original_end) == Approx(0.04));
    REQUIRE(texture_mapping_anchor_line_width_protection(spans, reference_width));
    const auto output = caller_output_after_protection(spans, reference_width);
    require_forward_simple_protected_output(output, spans, reference_width);
    CHECK(output.segments.front().start == original_start);
    CHECK(output.segments.back().end == original_end);
    CHECK(length_mm(output.segments.front().start, output.segments.back().end) == Approx(0.04));
}

TEST_CASE("Protection anchoring leaves unrelated desired widths and open endpoints unchanged",
          "[texture-mapping][line-width-geometry][line-width-protection]")
{
    const double reference_width = 0.95;
    std::vector<Span> spans;
    SECTION("No protected spans") {
        append_sampled_edge(spans, Point(0, 0), Point(400000, 0), Point(0, 31500), 40, 0);
    }
    SECTION("One protected prefix") {
        spans.push_back(protected_source_span(Point(0, 0), Point(100000, 0), reference_width, 0));
        append_sampled_edge(spans, Point(100000, 0), Point(500000, 0), Point(0, 31500), 40, 0);
    }
    const auto original = spans;
    REQUIRE(texture_mapping_anchor_line_width_protection(spans, reference_width));
    const size_t unchanged_begin = spans.front().protected_segment ? 2 : 0;
    for (size_t i = unchanged_begin; i < spans.size(); ++i) {
        CHECK(spans[i].shifted_a == original[i].shifted_a);
        CHECK(spans[i].shifted_b == original[i].shifted_b);
        CHECK(spans[i].width_mm == original[i].width_mm);
        CHECK(spans[i].source_edge == original[i].source_edge);
    }
    CHECK(spans.back().shifted_b == original.back().shifted_b);
    require_forward_simple_protected_output(caller_output_after_protection(spans, reference_width), spans, reference_width);
}

TEST_CASE("Protection anchoring rejects invalid source or generic protected geometry without mutation",
          "[texture-mapping][line-width-geometry][line-width-protection]")
{
    double reference_width = 0.95;
    std::vector<Span> spans {
        shifted_span(Point(0, 0), Point(100000, 0), Point(0, 31500), 0.32, 0),
        protected_source_span(Point(100000, 0), Point(200000, 0), reference_width, 1),
        shifted_span(Point(200000, 0), Point(300000, 0), Point(0, 31500), 0.32, 2)
    };
    SECTION("Protected start is an arbitrary shifted anchor") { spans[1].shifted_a.x() += 1; }
    SECTION("Protected end is an arbitrary shifted anchor") { spans[1].shifted_b.y() += 1; }
    SECTION("Protected width differs from reference") { spans[1].width_mm = 0.7; }
    SECTION("Source chain is disconnected") { spans.back().source_a.x() += 1; }
    SECTION("Source span has zero length") { spans.back().source_b = spans.back().source_a; }
    SECTION("Free width is zero") { spans.back().width_mm = 0.0; }
    SECTION("Free width is not finite") { spans.back().width_mm = std::numeric_limits<double>::quiet_NaN(); }
    SECTION("Reference width is invalid") { reference_width = 0.0; }
    const auto original = spans;
    REQUIRE_FALSE(texture_mapping_anchor_line_width_protection(spans, reference_width));
    require_same_protection_input(spans, original);
}

TEST_CASE("Protection anchoring propagates slicing cancellation",
          "[texture-mapping][line-width-geometry][line-width-protection]")
{
    std::vector<Span> spans {
        protected_source_span(Point(0, 0), Point(100000, 0), 0.95, 0),
        shifted_span(Point(100000, 0), Point(200000, 0), Point(0, 31500), 0.32, 1)
    };
    REQUIRE_THROWS_AS(texture_mapping_anchor_line_width_protection(spans, 0.95, [] {
        throw std::runtime_error("cancel protection anchoring");
    }), std::runtime_error);
}

TEST_CASE("Natural sharp source corners are not newly introduced line width folds",
          "[texture-mapping][line-width-geometry][line-width-chains]")
{
    // Actual source coordinates at layer 85, samples 1077/1078. The source
    // turn is 139.83872 degrees: the old absolute -0.75 dot gate rejected it
    // even after every emitted coordinate had returned exactly to its source.
    // Preserve the logged integer geometry; conversion through new_scale
    // truncates some binary floating-point coordinates by one scaled unit.
    const Point a(1652169, 1021298);
    const Point b(1656048, 1014929);
    const Point c(1657005, 1021098);
    std::vector<Span> spans {
        shifted_span(a, b, Point(0, 0), 0.95, 0),
        shifted_span(b, c, Point(0, 0), 0.95, 1)
    };
    SECTION("Measured traversal") {}
    SECTION("Reversing the source preserves the same natural corner") {
        std::reverse(spans.begin(), spans.end());
        for (auto &span : spans) {
            std::swap(span.source_a, span.source_b);
            std::swap(span.shifted_a, span.shifted_b);
        }
    }
    const Vec2d incoming = (spans[0].source_b - spans[0].source_a).cast<double>().normalized();
    const Vec2d outgoing = (spans[1].source_b - spans[1].source_a).cast<double>().normalized();
    REQUIRE(incoming.dot(outgoing) < -0.75);
    REQUIRE(std::acos(incoming.dot(outgoing)) * 180.0 / PI == Approx(139.838720386).margin(1e-7));
    const auto result = texture_mapping_join_line_width_corners(spans, 0.95);
    require_printable_chain(result, spans);
    REQUIRE(result.segments.size() == 2);
    REQUIRE(result.chain_breaks == 0);
    REQUIRE(result.trimmed_length_mm == 0.0);
    for (size_t i = 0; i < spans.size(); ++i) {
        CHECK(result.segments[i].start == spans[i].source_a);
        CHECK(result.segments[i].end == spans[i].source_b);
        CHECK(result.segments[i].width_mm == 0.95);
    }
}

TEST_CASE("A bounded tangent keeps a sharp modulation corner continuous without fading its colors",
          "[texture-mapping][line-width-geometry][line-width-chains]")
{
    const auto spans = logged_sharp_gradient_corner();
    const auto result = texture_mapping_join_line_width_corners(spans, 0.95);
    require_printable_chain(result, spans);
    require_distant_ends_unchanged(result, spans);
    REQUIRE(result.smoothed_corners == 0);
    // Finite-only clipping missed this safe tangent crossing and left travel.
    // The measured extension is less than .005 mm; it joins the original
    // ninety-degree source corner without a new fold or a changed target width.
    REQUIRE(result.chain_breaks == 0);
    REQUIRE(result.trimmed_length_mm > 0.0);
    const auto &outgoing = output_for_source(result, 22);
    const Vec2d shared = 0.5 * (spans[21].shifted_b.cast<double>() + spans[22].shifted_a.cast<double>());
    const Point shared_start(coord_t(std::llround(shared.x())), coord_t(std::llround(shared.y())));
    CHECK(outgoing.start == Point(-3921001, -673635));
    CHECK(output_for_source(result, 14).end == outgoing.start);
    CHECK(length_mm(shared_start, outgoing.start) > 0.0);
    CHECK(length_mm(shared_start, outgoing.start) < 0.005);
    for (const auto &segment : result.segments)
        CHECK(segment.width_mm == spans[segment.source_segment_index].width_mm);
    for (size_t i = 1; i < result.segments.size(); ++i)
        CHECK(result.segments[i - 1].source_segment_index < result.segments[i].source_segment_index);
}

TEST_CASE("A free extrusion crossing protected geometry is split locally and its gap is travel",
          "[texture-mapping][line-width-geometry][line-width-chains][line-width-protection]")
{
    const auto p = [](double x, double y) { return Point::new_scale(Vec2d(x, y)); };
    const double reference_width = 0.95;
    std::vector<Span> spans {
        protected_source_span(p(-4, 0), p(4, 0), reference_width, 0),
        shifted_span(p(4, 0), p(4, 4), Point(0, 0), 0.32, 1),
        shifted_span(p(4, 4), p(-5, 4), Point(0, 0), 0.32, 2),
        shifted_span(p(-5, 4), p(-5, -2), p(5, 0), 0.32, 3),
        shifted_span(p(-5, -2), p(4, -2), Point(0, 0), 0.32, 4),
        protected_source_span(p(4, -2), p(4, -4), reference_width, 5)
    };
    Point crossing;
    REQUIRE(Line(spans[0].shifted_a, spans[0].shifted_b).intersection(
        Line(spans[3].shifted_a, spans[3].shifted_b), &crossing));
    const auto original = spans;
    const auto result = texture_mapping_join_line_width_corners(spans, reference_width);
    require_printable_chain(result, spans);
    require_protected_samples_unchanged(result, spans);
    REQUIRE(result.chain_breaks > 0);
    REQUIRE(result.trimmed_length_mm > 0.0);
    REQUIRE(result.smoothed_corners == 0);
    REQUIRE(size_t(std::count_if(result.segments.begin(), result.segments.end(), [](const auto &segment) {
        return segment.source_segment_index == 3;
    })) >= 2);
    bool crossing_is_travel = false;
    double extrusion_length = 0.0, travel_length = 0.0;
    const Line protected_line(spans[0].shifted_a, spans[0].shifted_b);
    for (size_t i = 0; i < result.segments.size(); ++i) {
        const auto &segment = result.segments[i];
        extrusion_length += length_mm(segment.start, segment.end);
        if (i != 0 && segment.starts_new_chain) {
            const Line travel(result.segments[i - 1].end, segment.start);
            travel_length += length_mm(travel.a, travel.b);
            crossing_is_travel |= travel.intersection(protected_line, &crossing);
        }
    }
    REQUIRE(crossing_is_travel);
    REQUIRE(travel_length > 0.0);
    REQUIRE(extrusion_length + travel_length > extrusion_length);
    REQUIRE(result.points.empty());
    REQUIRE(result.widths_mm.empty());
    REQUIRE(result.source_segment_indices.empty());
    require_same_protection_input(spans, original);
}

TEST_CASE("Chain splitting cannot legitimize immutable self-intersections or collinear overlap",
          "[texture-mapping][line-width-geometry][line-width-chains][line-width-protection]")
{
    const auto p = [](double x, double y) { return Point::new_scale(Vec2d(x, y)); };
    std::vector<Span> spans;
    SECTION("Nonadjacent protected extrusions actually cross") {
        spans = {
            protected_source_span(p(0, 0), p(4, 4), 0.95, 0),
            protected_source_span(p(4, 4), p(0, 4), 0.95, 1),
            protected_source_span(p(0, 4), p(4, 0), 0.95, 2)
        };
        Point intersection;
        REQUIRE(Line(spans[0].source_a, spans[0].source_b).intersection(
            Line(spans[2].source_a, spans[2].source_b), &intersection));
    }
    SECTION("Nonadjacent protected extrusions overlap on the same line") {
        const Point vertices[] = {p(0, 0), p(4, 0), p(4, 2), p(1, 2), p(1, 0), p(3, 0)};
        for (size_t i = 1; i < 6; ++i)
            spans.push_back(protected_source_span(vertices[i - 1], vertices[i], 0.95, i - 1));
        REQUIRE(positive_collinear_overlap(Line(spans[0].source_a, spans[0].source_b),
                                          Line(spans[4].source_a, spans[4].source_b)));
    }
    const auto original = spans;
    const auto result = texture_mapping_join_line_width_corners(spans, 0.95);
    REQUIRE_FALSE(result.valid);
    REQUIRE(result.failure_reason != nullptr);
    require_same_protection_input(spans, original);
}

TEST_CASE("A naturally short source leg keeps both open endpoints without an artificial join",
          "[texture-mapping][line-width-geometry][line-width-chains]")
{
    std::vector<Span> spans {
        shifted_span(Point(0, 0), Point(100, 0), Point(0, 0), 0.95, 0),
        shifted_span(Point(100, 0), Point(120, 10000), Point(0, 0), 0.95, 1)
    };
    const auto result = texture_mapping_join_line_width_corners(spans, 0.95);
    require_printable_chain(result, spans);
    REQUIRE(result.segments.size() == 2);
    REQUIRE(result.segments.front().start == spans.front().source_a);
    REQUIRE(result.segments.front().end == spans.front().source_b);
    REQUIRE(result.segments.back().start == spans.back().source_a);
    REQUIRE(result.segments.back().end == spans.back().source_b);
    REQUIRE(result.chain_breaks == 0);
    REQUIRE(result.trimmed_length_mm == 0.0);
}

TEST_CASE("Line width chain construction rejects the input resource limit before publishing geometry",
          "[texture-mapping][line-width-geometry][line-width-chains]")
{
    const std::vector<Span> spans((size_t(1) << 20) + 1);
    const auto result = texture_mapping_join_line_width_corners(spans, 0.95);
    REQUIRE_FALSE(result.valid);
    REQUIRE(result.failure_reason != nullptr);
    REQUIRE(result.segments.empty());
    REQUIRE(result.points.empty());
    REQUIRE(result.widths_mm.empty());
    REQUIRE(result.source_segment_indices.empty());
}

TEST_CASE("Cancellation during chain construction leaves the caller's prepared samples unchanged",
          "[texture-mapping][line-width-geometry][line-width-chains]")
{
    std::vector<Span> spans;
    append_sampled_edge(spans, Point(0, 0), Point(20000000, 0), Point(0, 31500), 2000, 0);
    const auto original = spans;
    size_t checkpoints = 0;
    REQUIRE_THROWS_AS(texture_mapping_join_line_width_corners(spans, 0.95, [&checkpoints] {
        if (++checkpoints == 5)
            throw std::runtime_error("cancel chain construction");
    }), std::runtime_error);
    REQUIRE(checkpoints == 5);
    require_same_protection_input(spans, original);
}
TEST_CASE("An original closed seam remains adjacent when a distant free crossing creates extra chains",
          "[texture-mapping][line-width-geometry][line-width-chains][line-width-protection]")
{
    const auto p = [](double x, double y) { return Point::new_scale(Vec2d(x, y)); };
    std::vector<Span> spans {
        protected_source_span(p(-4, 0), p(4, 0), 0.95, 0),
        shifted_span(p(4, 0), p(4, 4), Point(0, 0), 0.32, 1),
        shifted_span(p(4, 4), p(-5, 4), Point(0, 0), 0.32, 2),
        shifted_span(p(-5, 4), p(-5, -2), p(5, 0), 0.32, 3),
        shifted_span(p(-5, -2), p(4, -2), Point(0, 0), 0.32, 4),
        protected_source_span(p(4, -2), p(4, -4), 0.95, 5),
        protected_source_span(p(4, -4), p(-6, -4), 0.95, 6),
        protected_source_span(p(-6, -4), p(-6, 0), 0.95, 7),
        protected_source_span(p(-6, 0), p(-4, 0), 0.95, 8)
    };
    REQUIRE(spans.front().source_a == spans.back().source_b);
    const auto result = texture_mapping_join_line_width_corners(spans, 0.95);
    require_printable_chain(result, spans);
    require_protected_samples_unchanged(result, spans);
    REQUIRE(result.chain_breaks > 0);
    REQUIRE(result.trimmed_length_mm > 0.0);
    REQUIRE(result.segments.front().source_segment_index == 0);
    REQUIRE(result.segments.back().source_segment_index + 1 == spans.size());
    REQUIRE(result.segments.front().start == result.segments.back().end);
    REQUIRE(result.segments.front().start == spans.front().source_a);
}
namespace {

std::vector<Span> captured_layer_950_junction(bool include_previous_sample = false)
{
    // Real integer source geometry and desired offsets from layer 950/path 1,
    // samples 26..29. A miter at 27/28 is locally safe until the later 28/29
    // shared midpoint changes its outgoing leg and creates a new reversal.
    const CapturedCornerSample samples[] = {
        {1877583, -4947893, 1885426, -4947452, -505, 8986, 0.770000007749, 3},
        {1885426, -4947452, 1893269, -4947010, 0, 0, 0.95, 3},
        {1893269, -4947010, 1890729, -4941527, 28582, 13241, 0.320000004768, 4},
        {1890729, -4941527, 1888189, -4936043, -28583, -13239, 0.320000004768, 4}
    };
    auto spans = captured_corner(samples);
    if (!include_previous_sample)
        spans.erase(spans.begin());
    return spans;
}

} // namespace

TEST_CASE("A later color joint can undo only its unsafe free corner and retain the captured desired colors",
          "[texture-mapping][line-width-geometry][line-width-chains]")
{
    bool include_previous_sample = false;
    SECTION("Three measured samples isolate rollback after a later shared midpoint") {}
    SECTION("The preceding measured sample requires genuine intersection validation after rollback") {
        include_previous_sample = true;
    }
    const auto spans = captured_layer_950_junction(include_previous_sample);
    const auto original = spans;
    const auto result = texture_mapping_join_line_width_corners(spans, 0.94999998807907104);
    require_printable_chain(result, spans);
    REQUIRE(result.chain_breaks > 0);
    REQUIRE(result.smoothed_corners == 0);
    REQUIRE(result.segments.front().start == spans.front().shifted_a);
    REQUIRE(result.segments.back().end == spans.back().shifted_b);
    if (!include_previous_sample) {
        REQUIRE(result.segments.size() == 3);
        const auto &before = output_for_source(result, 0);
        const auto &corner = output_for_source(result, 1);
        const auto &after = output_for_source(result, 2);
        REQUIRE(before.start == spans[0].shifted_a);
        REQUIRE(before.end == spans[0].shifted_b);
        REQUIRE(corner.start == spans[1].shifted_a);
        REQUIRE(corner.end == spans[1].shifted_b);
        REQUIRE(corner.starts_new_chain);
        REQUIRE(after.starts_new_chain);
        REQUIRE(after.start == Point(1890729, -4941526));
        REQUIRE(after.end == spans[2].shifted_b);
        REQUIRE(before.width_mm == spans[0].width_mm);
        REQUIRE(corner.width_mm == spans[1].width_mm);
        REQUIRE(after.width_mm == spans[2].width_mm);
    }
    require_same_protection_input(spans, original);
}

TEST_CASE("Rolling back one free junction preserves a distant measured miter and never revives its deleted samples",
          "[texture-mapping][line-width-geometry][line-width-chains]")
{
    auto spans = captured_layer_950_junction();
    // Route the immutable connector around both fixtures, approaching the
    // distant measured corner along its incoming source direction.
    const Point connector[] = {
        spans.back().source_b, Point(1700000, -4800000), Point(1700000, -4400000),
        Point(2100000, -4400000), Point(2100000, -4500000), Point(1888189, -4500000)
    };
    for (size_t i = 1; i < 6; ++i)
        spans.push_back(protected_source_span(connector[i - 1], connector[i], 0.95, 100 + i));
    auto distant = logged_uniform_corner();
    const Point translation = connector[5] - distant.front().source_a;
    const size_t distant_begin = spans.size();
    for (auto &span : distant) {
        span.source_a += translation;
        span.source_b += translation;
        span.shifted_a += translation;
        span.shifted_b += translation;
        span.source_edge += 200;
        spans.push_back(span);
    }
    const auto result = texture_mapping_join_line_width_corners(spans, 0.95);
    require_printable_chain(result, spans);
    require_protected_samples_unchanged(result, spans);
    REQUIRE(result.chain_breaks > 0);
    const Point measured_miter = Point(-3921001, 671001) + translation;
    REQUIRE(output_for_source(result, distant_begin + 1).end == measured_miter);
    REQUIRE(output_for_source(result, distant_begin + 8).start == measured_miter);
    for (size_t removed = distant_begin + 2; removed < distant_begin + 8; ++removed)
        REQUIRE(std::none_of(result.segments.begin(), result.segments.end(), [removed](const auto &segment) {
            return segment.source_segment_index == removed;
        }));
    REQUIRE(output_for_source(result, 0).end == spans[0].shifted_b);
    REQUIRE(output_for_source(result, 1).start == spans[1].shifted_a);
    REQUIRE(output_for_source(result, 1).end == spans[1].shifted_b);
    REQUIRE(result.segments.front().start == spans.front().shifted_a);
    REQUIRE(result.segments.back().end == spans.back().shifted_b);
}

TEST_CASE("An introduced 0.0015 mm miter remnant is rejected while its open source endpoints survive",
          "[texture-mapping][line-width-geometry][line-width-chains]")
{
    const std::vector<Span> spans {
        shifted_span(Point(31650, 0), Point(0, 0), Point(0, -31500), 0.32, 0),
        shifted_span(Point(0, 0), Point(0, -100000), Point(31500, 0), 0.32, 1)
    };
    const Point unsafe_miter(31500, -31500);
    REQUIRE(length_mm(spans[0].shifted_a, unsafe_miter) == Approx(0.0015));
    REQUIRE(length_mm(spans[0].source_a, spans[0].source_b) > 0.002);
    const auto result = texture_mapping_join_line_width_corners(spans, 0.95);
    require_printable_chain(result, spans);
    REQUIRE(result.segments.front().start == spans.front().shifted_a);
    REQUIRE(result.segments.back().end == spans.back().shifted_b);
    REQUIRE_FALSE(has_output_endpoint(result, unsafe_miter));
}

TEST_CASE("Global clipping absorbs a new 0.0015 mm fragment instead of exporting a vanishing extrusion",
          "[texture-mapping][line-width-geometry][line-width-chains][line-width-protection]")
{
    const std::vector<Span> spans {
        protected_source_span(Point(-400000, 0), Point(400000, 0), 0.95, 0),
        shifted_span(Point(400000, 0), Point(400000, 400000), Point(0, 0), 0.32, 1),
        protected_source_span(Point(400000, 400000), Point(-500000, 63750), 0.95, 2),
        shifted_span(Point(-500000, 63750), Point(-500000, -200000), Point(500000, 0), 0.32, 3),
        shifted_span(Point(-500000, -200000), Point(400000, -200000), Point(0, -200000), 0.32, 4)
    };
    // The existing clipping clearance is half the two widths plus 0.001 mm:
    // 0.636 mm. Starting at y=0.6375 would leave a 0.0015 mm upper fragment.
    REQUIRE(0.6375 - (0.5 * (0.95 + 0.32) + 0.001) == Approx(0.0015));
    const auto result = texture_mapping_join_line_width_corners(spans, 0.95);
    require_printable_chain(result, spans);
    require_protected_samples_unchanged(result, spans);
    REQUIRE(result.chain_breaks > 0);
    REQUIRE(result.trimmed_length_mm > 1.272);
    REQUIRE(std::count_if(result.segments.begin(), result.segments.end(), [](const auto &segment) {
        return segment.source_segment_index == 3;
    }) == 1);
    const auto &remaining = output_for_source(result, 3);
    REQUIRE(remaining.start.y() < 0);
    REQUIRE(remaining.end == spans[3].shifted_b);
    REQUIRE(remaining.width_mm == spans[3].width_mm);
    REQUIRE(result.segments.front().start == spans.front().shifted_a);
    REQUIRE(result.segments.back().end == spans.back().shifted_b);
}

namespace {

void reverse_protection_fixture(std::vector<Span> &spans)
{
    std::reverse(spans.begin(), spans.end());
    for (Span &span : spans) {
        std::swap(span.source_a, span.source_b);
        std::swap(span.shifted_a, span.shifted_b);
    }
}

std::vector<Span> without_protection_recovery_metadata(std::vector<Span> spans)
{
    for (Span &span : spans) {
        span.protection_prepared = false;
        span.unanchored_desired.reset();
    }
    return spans;
}

std::vector<Span> failed_protection_joint(bool with_owned_miter)
{
    const auto p = [](double x, double y) { return Point::new_scale(Vec2d(x, y)); };
    std::vector<Span> spans {
        protected_source_span(p(-1., -.1), p(0., 0.), .95, 0),
        shifted_span(p(0., 0.), p(0., .08), p(-.3, 0.), .35, 1)
    };
    if (with_owned_miter)
        spans.push_back(shifted_span(p(0., .08), p(-.4, .08), p(0., .02), .91, 2));
    return spans;
}

void require_same_joined_geometry(const TextureMappingLineWidthJoinedPath &actual,
                                  const TextureMappingLineWidthJoinedPath &expected)
{
    REQUIRE(actual.valid == expected.valid);
    REQUIRE(actual.segments.size() == expected.segments.size());
    REQUIRE(actual.chain_breaks == expected.chain_breaks);
    REQUIRE(actual.trimmed_length_mm == expected.trimmed_length_mm);
    REQUIRE(actual.joined_corners == expected.joined_corners);
    REQUIRE(actual.removed_segments == expected.removed_segments);
    for (size_t i = 0; i < actual.segments.size(); ++i) {
        CHECK(actual.segments[i].start == expected.segments[i].start);
        CHECK(actual.segments[i].end == expected.segments[i].end);
        CHECK(actual.segments[i].width_mm == expected.segments[i].width_mm);
        CHECK(actual.segments[i].source_segment_index == expected.segments[i].source_segment_index);
        CHECK(actual.segments[i].starts_new_chain == expected.segments[i].starts_new_chain);
    }
}

} // namespace

TEST_CASE("A failed prepared protection joint restores only its independent free endpoint and width",
          "[texture-mapping][line-width-geometry][line-width-protection][local-recovery]")
{
    const bool reversed = GENERATE(false, true);
    auto spans = failed_protection_joint(false);
    if (reversed)
        reverse_protection_fixture(spans);
    const auto raw = spans;
    const size_t free_index = reversed ? 0 : 1;
    const size_t protected_index = reversed ? 1 : 0;
    REQUIRE(texture_mapping_anchor_line_width_protection(spans, .95));
    REQUIRE(spans[free_index].unanchored_desired);
    CHECK(spans[free_index].unanchored_desired->shifted_a == raw[free_index].shifted_a);
    CHECK(spans[free_index].unanchored_desired->shifted_b == raw[free_index].shifted_b);
    CHECK(spans[free_index].unanchored_desired->width_mm == raw[free_index].width_mm);
    CHECK(spans[free_index].width_mm == Approx(.65));
    const auto prepared = spans;
    const auto old_result = texture_mapping_join_line_width_corners(
        without_protection_recovery_metadata(spans), .95);
    REQUIRE_FALSE(old_result.valid);
    REQUIRE(std::string(old_result.failure_reason) == "local_trim_limit");

    const auto result = texture_mapping_join_line_width_corners(spans, .95);
    auto expected_widths = spans;
    expected_widths[free_index].width_mm = raw[free_index].width_mm;
    require_printable_chain(result, expected_widths);
    REQUIRE(result.locally_restored_junctions == 1);
    REQUIRE(result.chain_breaks == 1);
    REQUIRE(result.trimmed_length_mm == 0.0);
    const auto &free = output_for_source(result, free_index);
    const auto &protected_segment = output_for_source(result, protected_index);
    CHECK(free.start == raw[free_index].shifted_a);
    CHECK(free.end == raw[free_index].shifted_b);
    CHECK(free.width_mm == raw[free_index].width_mm);
    CHECK(protected_segment.start == raw[protected_index].source_a);
    CHECK(protected_segment.end == raw[protected_index].source_b);
    CHECK(protected_segment.width_mm == .95);
    CHECK((reversed ? protected_segment : free).starts_new_chain);
    require_same_protection_input(spans, prepared);
}

TEST_CASE("Releasing a failed protection boundary preserves the free leg's opposite miter owner",
          "[texture-mapping][line-width-geometry][line-width-protection][local-recovery]")
{
    const bool reversed = GENERATE(false, true);
    auto spans = failed_protection_joint(true);
    if (reversed)
        reverse_protection_fixture(spans);
    const auto raw = spans;
    const size_t free_index = 1;
    const size_t joined_neighbor = reversed ? 0 : 2;
    const size_t protected_index = reversed ? 2 : 0;
    REQUIRE(texture_mapping_anchor_line_width_protection(spans, .95));
    const auto prepared = spans;
    const auto old_result = texture_mapping_join_line_width_corners(
        without_protection_recovery_metadata(spans), .95);
    REQUIRE_FALSE(old_result.valid);
    REQUIRE(std::string(old_result.failure_reason) == "local_trim_limit");
    REQUIRE(old_result.joined_corners > 0);

    const auto result = texture_mapping_join_line_width_corners(spans, .95);
    auto expected_widths = spans;
    expected_widths[free_index].width_mm = raw[free_index].width_mm;
    require_printable_chain(result, expected_widths);
    REQUIRE(result.locally_restored_junctions == 1);
    REQUIRE(result.joined_corners == old_result.joined_corners);
    REQUIRE(result.chain_breaks == 1);
    // This miter was completed before recovery, using the prepared diagonal
    // next to protection, not the later restored parallel independent leg.
    const Vec2d a = spans[free_index].shifted_a.cast<double>();
    const Vec2d u = (spans[free_index].shifted_b - spans[free_index].shifted_a).cast<double>();
    const Vec2d c = spans[joined_neighbor].shifted_a.cast<double>();
    const Vec2d v = (spans[joined_neighbor].shifted_b - spans[joined_neighbor].shifted_a).cast<double>();
    const auto cross2 = [](const Vec2d &x, const Vec2d &y) { return x.x() * y.y() - x.y() * y.x(); };
    REQUIRE(std::abs(cross2(u, v)) > 0.0);
    const Vec2d intersection = a + cross2(c - a, v) / cross2(u, v) * u;
    const Point owned_miter(coord_t(std::llround(intersection.x())), coord_t(std::llround(intersection.y())));
    const auto &free = output_for_source(result, free_index);
    const auto &neighbor = output_for_source(result, joined_neighbor);
    CHECK((reversed ? free.start : free.end) == owned_miter);
    CHECK((reversed ? neighbor.end : neighbor.start) == owned_miter);
    CHECK((reversed ? free.end : free.start) ==
          (reversed ? raw[free_index].shifted_b : raw[free_index].shifted_a));
    CHECK(owned_miter != (reversed ? raw[free_index].shifted_a : raw[free_index].shifted_b));
    CHECK(free.width_mm == raw[free_index].width_mm);
    CHECK(neighbor.width_mm == raw[joined_neighbor].width_mm);
    const auto &protected_segment = output_for_source(result, protected_index);
    CHECK(protected_segment.start == raw[protected_index].source_a);
    CHECK(protected_segment.end == raw[protected_index].source_b);
    CHECK(protected_segment.width_mm == .95);
    require_same_protection_input(spans, prepared);
}

TEST_CASE("A protection joint recovery retains a distant completed miter and its deleted sample window",
          "[texture-mapping][line-width-geometry][line-width-protection][local-recovery]")
{
    const bool reversed = GENERATE(false, true);
    const auto p = [](double x, double y) { return Point::new_scale(Vec2d(x, y)); };
    auto spans = failed_protection_joint(false);
    spans.push_back(shifted_span(p(0., .08), p(0., .16), p(-.3, 0.), .35, 1));
    const Point connector[] {p(0., .16), p(4., .16), p(4., 12.), p(12., 12.), p(12., 10.), p(10., 10.)};
    for (size_t i = 1; i < 6; ++i)
        spans.push_back(protected_source_span(connector[i - 1], connector[i], .95, 10 + i));
    auto distant = logged_uniform_corner();
    const Point translation = connector[5] - distant.front().source_a;
    const size_t distant_begin = spans.size();
    for (auto &span : distant) {
        span.source_a += translation;
        span.source_b += translation;
        span.shifted_a += translation;
        span.shifted_b += translation;
        span.source_edge += 100;
        spans.push_back(span);
    }
    const size_t count = spans.size();
    const auto source_index = [count, reversed](size_t original) { return reversed ? count - 1 - original : original; };
    if (reversed)
        reverse_protection_fixture(spans);
    const auto raw = spans;
    REQUIRE(texture_mapping_anchor_line_width_protection(spans, .95));
    const auto prepared = spans;
    const auto old_result = texture_mapping_join_line_width_corners(
        without_protection_recovery_metadata(spans), .95);
    REQUIRE_FALSE(old_result.valid);
    REQUIRE(std::string(old_result.failure_reason) == "local_trim_limit");
    REQUIRE(old_result.joined_corners > 0);

    const auto result = texture_mapping_join_line_width_corners(spans, .95);
    auto expected_widths = spans;
    expected_widths[source_index(1)].width_mm = raw[source_index(1)].width_mm;
    require_printable_chain(result, expected_widths);
    require_protected_samples_unchanged(result, spans);
    REQUIRE(result.locally_restored_junctions == 1);
    REQUIRE(result.joined_corners == old_result.joined_corners);
    const Point measured_miter = Point(-3921001, 671001) + translation;
    const auto &before = output_for_source(result, source_index(distant_begin + 1));
    const auto &after = output_for_source(result, source_index(distant_begin + 8));
    CHECK((reversed ? before.start : before.end) == measured_miter);
    CHECK((reversed ? after.end : after.start) == measured_miter);
    for (size_t removed = distant_begin + 2; removed < distant_begin + 8; ++removed)
        CHECK(std::none_of(result.segments.begin(), result.segments.end(), [&](const auto &segment) {
            return segment.source_segment_index == source_index(removed);
        }));
    const auto &released = output_for_source(result, source_index(1));
    CHECK(released.width_mm == raw[source_index(1)].width_mm);
    CHECK((reversed ? released.end : released.start) ==
          (reversed ? raw[source_index(1)].shifted_b : raw[source_index(1)].shifted_a));
    require_same_protection_input(spans, prepared);
}

TEST_CASE("Released protection geometry still crops a nonadjacent crossing and preserves its open endpoint",
          "[texture-mapping][line-width-geometry][line-width-protection][local-recovery]")
{
    const bool reversed = GENERATE(false, true);
    const auto p = [](double x, double y) { return Point::new_scale(Vec2d(x, y)); };
    const Point protected_route[] {p(-.5, .04), p(-.1, .04), p(-.1, .5), p(-1., .5), p(-1., -.1), p(0., 0.)};
    std::vector<Span> spans;
    for (size_t i = 1; i < 6; ++i)
        spans.push_back(protected_source_span(protected_route[i - 1], protected_route[i], .95, i - 1));
    spans.push_back(shifted_span(p(0., 0.), p(0., .08), p(-.3, 0.), .35, 6));
    if (reversed)
        reverse_protection_fixture(spans);
    const auto raw = spans;
    const size_t free_index = reversed ? 0 : spans.size() - 1;
    const size_t crossing_protected = reversed ? spans.size() - 1 : 0;
    const Line raw_free(raw[free_index].shifted_a, raw[free_index].shifted_b);
    const Line immutable(raw[crossing_protected].shifted_a, raw[crossing_protected].shifted_b);
    Point raw_intersection;
    REQUIRE(raw_free.intersection(immutable, &raw_intersection));
    REQUIRE(texture_mapping_anchor_line_width_protection(spans, .95));
    const auto prepared = spans;
    const auto result = texture_mapping_join_line_width_corners(spans, .95);
    auto expected_widths = spans;
    expected_widths[free_index].width_mm = raw[free_index].width_mm;
    require_printable_chain(result, expected_widths);
    require_protected_samples_unchanged(result, spans);
    REQUIRE(result.locally_restored_junctions == 1);
    REQUIRE(result.trimmed_length_mm > 0.0);
    const auto &kept = output_for_source(result, free_index);
    const Line kept_free(kept.start, kept.end);
    CHECK(kept_free.length() < raw_free.length());
    CHECK(kept_free.length() * SCALING_FACTOR >= .002 - 2.0 * SCALING_FACTOR);
    CHECK((reversed ? kept.start : kept.end) ==
          (reversed ? raw[free_index].shifted_a : raw[free_index].shifted_b));
    CHECK(kept.width_mm == raw[free_index].width_mm);
    Point remaining_intersection;
    CHECK_FALSE(kept_free.intersection(immutable, &remaining_intersection));
    require_same_protection_input(spans, prepared);
}

TEST_CASE("A protection crop that already succeeds never releases or changes its prepared output",
          "[texture-mapping][line-width-geometry][line-width-protection][local-recovery]")
{
    const bool reversed = GENERATE(false, true);
    const auto p = [](double x, double y) { return Point::new_scale(Vec2d(x, y)); };
    std::vector<Span> spans {protected_source_span(p(-1., -.1), p(0., 0.), .95, 0)};
    for (size_t i = 0; i < 20; ++i)
        spans.push_back(shifted_span(p(0., double(i) * .08), p(0., double(i + 1) * .08), p(-.3, 0.), .35, 1));
    if (reversed)
        reverse_protection_fixture(spans);
    REQUIRE(texture_mapping_anchor_line_width_protection(spans, .95));
    const auto old_result = texture_mapping_join_line_width_corners(
        without_protection_recovery_metadata(spans), .95);
    const auto result = texture_mapping_join_line_width_corners(spans, .95);
    require_printable_chain(result, spans);
    require_protected_samples_unchanged(result, spans);
    REQUIRE(result.trimmed_length_mm > 0.0);
    REQUIRE(result.locally_restored_junctions == 0);
    require_same_joined_geometry(result, old_result);
}

TEST_CASE("Protection recovery rejects invalid saved independent widths before publishing geometry",
          "[texture-mapping][line-width-geometry][line-width-protection][local-recovery]")
{
    auto spans = failed_protection_joint(false);
    REQUIRE(texture_mapping_anchor_line_width_protection(spans, .95));
    REQUIRE(spans[1].unanchored_desired);
    spans[1].unanchored_desired->width_mm = std::numeric_limits<double>::quiet_NaN();
    const auto original = spans;
    const auto result = texture_mapping_join_line_width_corners(spans, .95);
    REQUIRE_FALSE(result.valid);
    REQUIRE(result.segments.empty());
    REQUIRE(result.locally_restored_junctions == 0);
    CHECK(std::string(result.failure_reason) == "invalid_protection_preparation");
    require_same_protection_input(spans, original);
}

namespace {
struct SourceSamplingFixture {
    Points points;
    std::vector<size_t> edges;
    std::vector<double> distances;
};

SourceSamplingFixture sampled_source_fixture(const Points &original, double pitch = .08, double start = 2.5)
{
    SourceSamplingFixture output;
    output.points.push_back(original.front());
    output.distances.push_back(start);
    double distance = start;
    for (size_t edge = 0; edge + 1 < original.size(); ++edge) {
        const Point &a = original[edge], &b = original[edge + 1];
        const double length = length_mm(a, b);
        if (length <= EPSILON)
            continue;
        const size_t steps = size_t(std::ceil(length / pitch));
        for (size_t step = 1; step <= steps; ++step) {
            const double t = double(step) / double(steps);
            const Point point(coord_t(std::llround(double(a.x()) + t * (double(b.x()) - a.x()))),
                              coord_t(std::llround(double(a.y()) + t * (double(b.y()) - a.y()))));
            if (output.points.back() == point)
                output.distances.back() = distance + t * length;
            else {
                output.points.push_back(point);
                output.edges.push_back(edge);
                output.distances.push_back(distance + t * length);
            }
        }
        distance += length;
    }
    return output;
}

size_t sampled_source_crossings(const Points &points)
{
    size_t count = 0;
    for (size_t i = 1; i < points.size(); ++i) {
        const Line first(points[i - 1], points[i]);
        for (size_t j = i + 2; j < points.size(); ++j) {
            if (i == 1 && j + 1 == points.size() && points.front() == points.back())
                continue;
            const Line second(points[j - 1], points[j]);
            Point hit;
            count += first.intersection(second, &hit) || positive_collinear_overlap(first, second);
        }
    }
    return count;
}

std::vector<Span> sampling_spans(const SourceSamplingFixture &sampling, const Point &shift = Point(0, 0),
                               bool protect = true)
{
    std::vector<Span> spans;
    for (size_t i = 0; i < sampling.edges.size(); ++i) {
        auto span = shifted_span(sampling.points[i], sampling.points[i + 1], shift, .95, sampling.edges[i]);
        span.protected_segment = protect;
        span.protection_prepared = protect;
        spans.push_back(span);
    }
    return spans;
}

void require_same_sampling(const SourceSamplingFixture &actual, const SourceSamplingFixture &expected)
{
    CHECK(actual.points == expected.points);
    CHECK(actual.edges == expected.edges);
    CHECK(actual.distances == expected.distances);
}

Points recorded_cylinder_source()
{
    // Real 153.35-mm cylinder, layer611: the original last two finite edges
    // are legal neighbors. Independent llround subdivision introduces two
    // non-neighbor intersections; the 0.475/0.435-mm return must survive.
    return {Point(-3263667, -6885403), Point(-3284116, -6928275), Point(-3265389, -6889012)};
}
}

TEST_CASE("Source normalization retains the recorded cylinder return without quantization crossings",
          "[texture-mapping][line-width-geometry][source-sampling]")
{
    const bool reversed = GENERATE(false, true);
    Points original = recorded_cylinder_source();
    if (reversed)
        std::reverse(original.begin(), original.end());
    auto sampling = sampled_source_fixture(original);
    REQUIRE(sampling.edges.size() == 12);
    REQUIRE(sampled_source_crossings(sampling.points) > 0);
    const auto before = sampling;
    const auto broken = texture_mapping_join_line_width_corners(sampling_spans(sampling), .95);
    REQUIRE_FALSE(broken.valid);
    const auto repair = texture_mapping_repair_line_width_source_sampling(
        original, sampling.points, sampling.edges, sampling.distances);
    REQUIRE(repair.valid);
    REQUIRE(repair.collapsed_source_edges == 2);
    CHECK(repair.failure_reason == nullptr);
    REQUIRE(sampling.points == original);
    CHECK(sampling.edges == (std::vector<size_t>{0, 1}));
    CHECK(sampling.distances.front() == before.distances.front());
    CHECK(sampling.distances[1] == before.distances[6]);
    CHECK(sampling.distances.back() == before.distances.back());
    REQUIRE(sampled_source_crossings(sampling.points) == 0);

    Point shift(0, 0);
    bool protect = true;
    SECTION("Unmodulated protected extrusion retains both complete original legs") {}
    SECTION("Ordinary shifted extrusion consumes the repaired source with the same mapping") {
        shift = Point(12000, -23000);
        protect = false;
    }
    const auto spans = sampling_spans(sampling, shift, protect);
    const auto joined = texture_mapping_join_line_width_corners(spans, .95);
    require_printable_chain(joined, spans);
    REQUIRE(joined.segments.size() == 2);
    CHECK(joined.chain_breaks == 0);
    CHECK(joined.trimmed_length_mm == Approx(0.0));
    for (size_t i = 0; i < 2; ++i) {
        CHECK(joined.segments[i].start == original[i] + shift);
        CHECK(joined.segments[i].end == original[i + 1] + shift);
        CHECK(joined.segments[i].width_mm == .95);
        CHECK(joined.segments[i].source_segment_index == i);
    }
}

TEST_CASE("Source normalization preserves every unrelated sample and cumulative distance",
          "[texture-mapping][line-width-geometry][source-sampling]")
{
    const Points measured = recorded_cylinder_source();
    Points original {measured[0] + Point(100000, 200000), measured[0], measured[1], measured[2],
                     measured[2] + Point(0, 200000)};
    auto sampling = sampled_source_fixture(original);
    const auto before = sampling;
    REQUIRE(sampled_source_crossings(sampling.points) > 0);
    const auto result = texture_mapping_repair_line_width_source_sampling(
        original, sampling.points, sampling.edges, sampling.distances);
    REQUIRE(result.valid);
    REQUIRE(result.collapsed_source_edges == 2);
    REQUIRE(sampled_source_crossings(sampling.points) == 0);
    for (size_t edge : {size_t(0), size_t(3)}) {
        size_t old_index = 0;
        for (size_t i = 0; i < sampling.edges.size(); ++i) {
            if (sampling.edges[i] != edge)
                continue;
            while (before.edges[old_index] != edge)
                ++old_index;
            CHECK(sampling.points[i] == before.points[old_index]);
            CHECK(sampling.points[i + 1] == before.points[old_index + 1]);
            CHECK(sampling.distances[i] == before.distances[old_index]);
            CHECK(sampling.distances[i + 1] == before.distances[old_index + 1]);
            ++old_index;
        }
    }
    const auto spans = sampling_spans(sampling);
    require_printable_chain(texture_mapping_join_line_width_corners(spans, .95), spans);
}

TEST_CASE("Only exactly closed source paths treat first and last original edges as neighbors",
          "[texture-mapping][line-width-geometry][source-sampling]")
{
    const auto measured = recorded_cylinder_source();
    // The return lies across the seam of a simple closed polygon. The long
    // route is synthetic; A/B/C use the real integer coordinates.
    Points original {measured[1], measured[2], Point(-4000000, -5000000),
                     Point(-2000000, -5000000), measured[0], measured[1]};
    bool closed = true;
    SECTION("A strict shared seam endpoint permits local source restoration") {}
    SECTION("A one-grid seam gap does not make the first and last edges adjacent") {
        original.back() += Point(0, 1);
        closed = false;
    }
    auto sampling = sampled_source_fixture(original);
    const auto before = sampling;
    REQUIRE(sampled_source_crossings(sampling.points) > 0);
    const auto result = texture_mapping_repair_line_width_source_sampling(
        original, sampling.points, sampling.edges, sampling.distances);
    REQUIRE(result.valid);
    if (closed) {
        REQUIRE(result.collapsed_source_edges == 2);
        CHECK(sampling.points.front() == original.front());
        CHECK(sampling.points.back() == original.back());
        REQUIRE(sampled_source_crossings(sampling.points) == 0);
        const auto spans = sampling_spans(sampling);
        require_printable_chain(texture_mapping_join_line_width_corners(spans, .95), spans);
    } else {
        CHECK(result.collapsed_source_edges == 0);
        require_same_sampling(sampling, before);
    }
}

TEST_CASE("Source normalization leaves genuine crossings and original overlaps to full validation",
          "[texture-mapping][line-width-geometry][source-sampling]")
{
    Points original;
    SECTION("A nonadjacent original crossing is not excused by source ownership") {
        original = {Point(-100000, -100000), Point(100000, 100000),
                    Point(-100000, 100000), Point(100000, -100000)};
    }
    SECTION("Positive-length overlap of adjacent original edges is not excused") {
        original = {Point(0, 0), Point(100000, 0), Point(30000, 0)};
    }
    auto sampling = sampled_source_fixture(original);
    const auto before = sampling;
    REQUIRE(sampled_source_crossings(sampling.points) > 0);
    const auto result = texture_mapping_repair_line_width_source_sampling(
        original, sampling.points, sampling.edges, sampling.distances);
    REQUIRE(result.valid);
    CHECK(result.collapsed_source_edges == 0);
    require_same_sampling(sampling, before);
    CHECK_FALSE(texture_mapping_join_line_width_corners(sampling_spans(sampling), .95).valid);
}

TEST_CASE("Source normalization requires proof that the entire merged group came from integer rounding",
          "[texture-mapping][line-width-geometry][source-sampling]")
{
    const Points original = recorded_cylinder_source();
    auto sampling = sampled_source_fixture(original);
    sampling.points[1] += Point(20, 0); // Outside the one-rounding footprint; measured crossings remain elsewhere.
    const auto before = sampling;
    REQUIRE(sampled_source_crossings(sampling.points) > 0);
    const auto result = texture_mapping_repair_line_width_source_sampling(
        original, sampling.points, sampling.edges, sampling.distances);
    REQUIRE(result.valid);
    CHECK(result.collapsed_source_edges == 0);
    require_same_sampling(sampling, before);
}

TEST_CASE("Source normalization preserves harmless samples and skipped short-edge ownership",
          "[texture-mapping][line-width-geometry][source-sampling]")
{
    // The production caller skips original edges <= EPSILON. Their absence
    // does not invalidate unrelated normal sampling or require new endpoints.
    const Points original {Point(0, 0), Point(1, 0), Point(100000, 0), Point(100000, 100000)};
    auto sampling = sampled_source_fixture(original);
    const auto before = sampling;
    REQUIRE(sampling.edges.front() == 1);
    const auto result = texture_mapping_repair_line_width_source_sampling(
        original, sampling.points, sampling.edges, sampling.distances);
    REQUIRE(result.valid);
    CHECK(result.collapsed_source_edges == 0);
    require_same_sampling(sampling, before);
}

TEST_CASE("Source normalization rejects malformed metadata without changing caller arrays",
          "[texture-mapping][line-width-geometry][source-sampling]")
{
    const auto original = recorded_cylinder_source();
    auto sampling = sampled_source_fixture(original);
    SECTION("Edge ownership has the wrong length") { sampling.edges.pop_back(); }
    SECTION("An original edge index is unavailable") { sampling.edges.back() = original.size(); }
    SECTION("Edge ownership moves backward") { std::swap(sampling.edges[1], sampling.edges.back()); }
    SECTION("Cumulative distance is nonfinite") { sampling.distances[1] = std::numeric_limits<double>::infinity(); }
    SECTION("Cumulative distance decreases") { sampling.distances[1] = 0.0; }
    const auto before = sampling;
    const auto result = texture_mapping_repair_line_width_source_sampling(
        original, sampling.points, sampling.edges, sampling.distances);
    CHECK_FALSE(result.valid);
    CHECK(result.collapsed_source_edges == 0);
    REQUIRE(result.failure_reason != nullptr);
    CHECK(std::string(result.failure_reason) == "invalid_source_sampling");
    require_same_sampling(sampling, before);
}

TEST_CASE("Source normalization cancellation propagates without publishing partial recovery",
          "[texture-mapping][line-width-geometry][source-sampling]")
{
    Points original;
    for (size_t i = 0; i < 1000; ++i)
        original.emplace_back(coord_t(i * 10000), 0);
    auto sampling = sampled_source_fixture(original);
    const auto before = sampling;
    size_t callbacks = 0;
    CHECK_THROWS_AS(texture_mapping_repair_line_width_source_sampling(
        original, sampling.points, sampling.edges, sampling.distances, [&] {
            if (++callbacks == 3)
                throw std::runtime_error("source sampling canceled");
        }), std::runtime_error);
    CHECK(callbacks == 3);
    require_same_sampling(sampling, before);
}

namespace {

// Layer 361/path 8 of the imported tinker.obj regression (2026-10-20).
// Keep its 36 original edges and the measured first/last 0.08 mm samples.
// Other samples are unnecessary here: every leg has the same 0.32 mm target
// width, isolating the seam overlap from the separate interior color change.
std::vector<Span> recorded_obj_offset_seam()
{
    const Points original {
        Point(6642228, -1570967),
        Point(6631379, -1706498),
        Point(6641908, -1843138),
        Point(6673391, -1973954),
        Point(6724555, -2093399),
        Point(6792906, -2196599),
        Point(6875361, -2279653),
        Point(6968303, -2339846),
        Point(7067881, -2375171),
        Point(7171826, -2385153),
        Point(7272982, -2368588),
        Point(7371920, -2326639),
        Point(7463465, -2260669),
        Point(7543706, -2173123),
        Point(7609779, -2067264),
        Point(7662311, -1937454),
        Point(7686217, -1903834),
        Point(7736096, -1793142),
        Point(7765089, -1676809),
        Point(7774267, -1562610),
        Point(7765090, -1448669),
        Point(7736092, -1332350),
        Point(7686213, -1221392),
        Point(7617050, -1124276),
        Point(7533422, -1046965),
        Point(7441561, -993767),
        Point(7347447, -964788),
        Point(7256934, -957784),
        Point(7167324, -970719),
        Point(7076115, -1005126),
        Point(7000874, -1054073),
        Point(6971415, -1065164),
        Point(6878067, -1127007),
        Point(6794782, -1211542),
        Point(6726187, -1316166),
        Point(6674518, -1437510),
        Point(6642924, -1567040)
    };
    std::vector<Span> spans;
    for (size_t edge = 0; edge + 1 < original.size(); ++edge) {
        const Point a = original[edge], b = original[edge + 1];
        const Vec2d direction = (b - a).cast<double>();
        const Vec2d normal(-direction.y(), direction.x());
        const Vec2d displacement = normal.normalized() * (0.315 / SCALING_FACTOR);
        Point shift(coord_t(std::llround(displacement.x())), coord_t(std::llround(displacement.y())));
        if (edge == 0) {
            // Exact measured normal/quantization at the first sample.
            shift = Point(31400, -2513);
            const Point sample(6641590, -1578939);
            spans.push_back(shifted_span(a, sample, shift, 0.32, edge));
            spans.push_back(shifted_span(sample, b, shift, 0.32, edge));
        } else if (edge + 2 == original.size()) {
            // Exact measured final sample and its independent normal.
            shift = Point(30603, -7463);
            const Point sample(6644782, -1559421);
            spans.push_back(shifted_span(a, sample, shift, 0.32, edge));
            spans.push_back(shifted_span(sample, b, shift, 0.32, edge));
        } else {
            spans.push_back(shifted_span(a, b, shift, 0.32, edge));
        }
    }
    return spans;
}

// Exact free samples 622..635 from the cube reproduction, internal layers
// 13, 110, 112 and 143. The first/last anchors are independent open endpoints;
// this isolates ordinary corner repair from the separate complete-loop seam.
std::vector<Span> recorded_cube_gradient_corner(unsigned layer)
{
    switch (layer) {
    case 13: {
        const CapturedCornerSample samples[] = {
            {-1252501, -1204635, -1252501, -1212612, 28721, 0, 0.3755882501602173, 1},
            {-1252501, -1212612, -1252501, -1220590, 27562, 0, 0.39875001907348628, 1},
            {-1252501, -1220590, -1252501, -1228568, 20543, 0, 0.53913046121597286, 1},
            {-1252501, -1228568, -1252501, -1236546, 22313, 0, 0.50374997854232784, 1},
            {-1252501, -1236546, -1252501, -1244523, 26069, 0, 0.42862064838409419, 1},
            {-1252501, -1244523, -1252501, -1252501, 27300, 0, 0.40399999618530269, 1},
            {-1252501, -1252501, -1244523, -1252501, 0, 31500, 0.32000000476837154, 2},
            {-1244523, -1252501, -1236546, -1252501, 0, 31500, 0.32000000476837154, 2},
            {-1236546, -1252501, -1228568, -1252501, 0, 31500, 0.32000000476837154, 2},
            {-1228568, -1252501, -1220590, -1252501, 0, 31500, 0.32000000476837154, 2},
            {-1220590, -1252501, -1212612, -1252501, 0, 31500, 0.32000000476837154, 2},
            {-1212612, -1252501, -1204635, -1252501, 0, 31500, 0.32000000476837154, 2},
            {-1204635, -1252501, -1196657, -1252501, 0, 31500, 0.32000000476837154, 2},
            {-1196657, -1252501, -1188679, -1252501, 0, 31500, 0.32000000476837154, 2},
        };
        auto spans = captured_corner(samples);
        for (Span &span : spans)
            span.protection_prepared = true;
        return spans;
    }
    case 110: {
        const CapturedCornerSample samples[] = {
            {-1252501, -1204635, -1252501, -1212612, 30188, 0, 0.34625000953674312, 1},
            {-1252501, -1212612, -1252501, -1220590, 31500, 0, 0.32000000476837154, 1},
            {-1252501, -1220590, -1252501, -1228568, 31500, 0, 0.32000000476837154, 1},
            {-1252501, -1228568, -1252501, -1236546, 27205, 0, 0.40590907335281368, 1},
            {-1252501, -1236546, -1252501, -1244523, 7875, 0, 0.79250000119209285, 1},
            {-1252501, -1244523, -1252501, -1252501, 15750, 0, 0.63500000238418575, 1},
            {-1252501, -1252501, -1244523, -1252501, 0, 11118, 0.72764707803726192, 2},
            {-1244523, -1252501, -1236546, -1252501, 0, 5906, 0.83187496364116664, 2},
            {-1236546, -1252501, -1228568, -1252501, 0, 7875, 0.79250000119209285, 2},
            {-1228568, -1252501, -1220590, -1252501, 0, 4200, 0.86599997133016582, 2},
            {-1220590, -1252501, -1212612, -1252501, 0, 0, 0.94999999999999996, 2},
            {-1212612, -1252501, -1204635, -1252501, 0, 0, 0.94999999999999996, 2},
            {-1204635, -1252501, -1196657, -1252501, 0, 0, 0.94999999999999996, 2},
            {-1196657, -1252501, -1188679, -1252501, 0, 0, 0.94999999999999996, 2},
        };
        auto spans = captured_corner(samples);
        for (Span &span : spans)
            span.protection_prepared = true;
        return spans;
    }
    case 112: {
        const CapturedCornerSample samples[] = {
            {-1252501, -1204635, -1252501, -1212612, 17804, 0, 0.59391306042671199, 1},
            {-1252501, -1212612, -1252501, -1220590, 17182, 0, 0.60636363625526424, 1},
            {-1252501, -1220590, -1252501, -1228568, 17182, 0, 0.60636363625526424, 1},
            {-1252501, -1228568, -1252501, -1236546, 17640, 0, 0.5971999883651733, 1},
            {-1252501, -1236546, -1252501, -1244523, 20596, 0, 0.53807691931724544, 1},
            {-1252501, -1244523, -1252501, -1252501, 15750, 0, 0.63500000238418575, 1},
            {-1252501, -1252501, -1244523, -1252501, 0, 14921, 0.65157897472381587, 2},
            {-1244523, -1252501, -1236546, -1252501, 0, 15750, 0.63500000238418575, 2},
            {-1236546, -1252501, -1228568, -1252501, 0, 15750, 0.63500000238418575, 2},
            {-1228568, -1252501, -1220590, -1252501, 0, 15750, 0.63500000238418575, 2},
            {-1220590, -1252501, -1212612, -1252501, 0, 14175, 0.66650001406669612, 2},
            {-1212612, -1252501, -1204635, -1252501, 0, 15000, 0.65000001788139339, 2},
            {-1204635, -1252501, -1196657, -1252501, 0, 12600, 0.69799996614456172, 2},
            {-1196657, -1252501, -1188679, -1252501, 0, 19250, 0.56500000953674312, 2},
        };
        auto spans = captured_corner(samples);
        for (Span &span : spans)
            span.protection_prepared = true;
        return spans;
    }
    case 143: {
        const CapturedCornerSample samples[] = {
            {-1252501, -1204635, -1252501, -1212612, 29842, 0, 0.35315788984298702, 1},
            {-1252501, -1212612, -1252501, -1220590, 29842, 0, 0.35315788984298702, 1},
            {-1252501, -1220590, -1252501, -1228568, 29842, 0, 0.35315788984298702, 1},
            {-1252501, -1228568, -1252501, -1236546, 29842, 0, 0.35315788984298702, 1},
            {-1252501, -1236546, -1252501, -1244523, 30692, 0, 0.33615387678146358, 1},
            {-1252501, -1244523, -1252501, -1252501, 30692, 0, 0.33615387678146358, 1},
            {-1252501, -1252501, -1244523, -1252501, 0, 29077, 0.36846156120300289, 2},
            {-1244523, -1252501, -1236546, -1252501, 0, 28875, 0.3725000143051147, 2},
            {-1236546, -1252501, -1228568, -1252501, 0, 25941, 0.43117649555206294, 2},
            {-1228568, -1252501, -1220590, -1252501, 0, 23625, 0.47750000357627864, 2},
            {-1220590, -1252501, -1212612, -1252501, 0, 23625, 0.47750000357627864, 2},
            {-1212612, -1252501, -1204635, -1252501, 0, 25594, 0.43812502622604366, 2},
            {-1204635, -1252501, -1196657, -1252501, 0, 28184, 0.38631577491760249, 2},
            {-1196657, -1252501, -1188679, -1252501, 0, 28350, 0.38300002813339229, 2},
        };
        auto spans = captured_corner(samples);
        for (Span &span : spans)
            span.protection_prepared = true;
        return spans;
    }
    default:
        throw std::invalid_argument("Unexpected captured cube layer");
    }
}

// Exact reference-project layers 44, 60, 70, 74, 82 and 108, samples 622..635.
// These exercise a paired owned miter after a later pixel changes its final
// legs, including UI layer 61 whose formerly disconnected legs overlap even
// though their finite centerlines do not strictly intersect.
std::vector<Span> recorded_reference_owned_miter_corner(unsigned layer)
{
    switch (layer) {
    case 44: {
        const CapturedCornerSample samples[] = {
            {-1252501, -1204635, -1252501, -1212612, 31500, 0, 0.32000000476837154, 1},
            {-1252501, -1212612, -1252501, -1220590, 31500, 0, 0.32000000476837154, 1},
            {-1252501, -1220590, -1252501, -1228568, 31500, 0, 0.32000000476837154, 1},
            {-1252501, -1228568, -1252501, -1236546, 18900, 0, 0.57199997901916499, 1},
            {-1252501, -1236546, -1252501, -1244523, 0, 0, 0.94999999999999996, 1},
            {-1252501, -1244523, -1252501, -1252501, 0, 0, 0.94999999999999996, 1},
            {-1252501, -1252501, -1244523, -1252501, 0, 0, 0.94999999999999996, 2},
            {-1244523, -1252501, -1236546, -1252501, 0, 21808, 0.51384614109992977, 2},
            {-1236546, -1252501, -1228568, -1252501, 0, 31500, 0.32000000476837154, 2},
            {-1228568, -1252501, -1220590, -1252501, 0, 31500, 0.32000000476837154, 2},
            {-1220590, -1252501, -1212612, -1252501, 0, 31500, 0.32000000476837154, 2},
            {-1212612, -1252501, -1204635, -1252501, 0, 31500, 0.32000000476837154, 2},
            {-1204635, -1252501, -1196657, -1252501, 0, 31500, 0.32000000476837154, 2},
            {-1196657, -1252501, -1188679, -1252501, 0, 31500, 0.32000000476837154, 2},
        };
        auto spans = captured_corner(samples);
        for (Span &span : spans)
            span.protection_prepared = true;
        return spans;
    }
    case 82: {
        const CapturedCornerSample samples[] = {
            {-1252501, -1204635, -1252501, -1212612, 31500, 0, 0.32000000476837154, 1},
            {-1252501, -1212612, -1252501, -1220590, 31500, 0, 0.32000000476837154, 1},
            {-1252501, -1220590, -1252501, -1228568, 30692, 0, 0.33615387678146358, 1},
            {-1252501, -1228568, -1252501, -1236546, 31500, 0, 0.32000000476837154, 1},
            {-1252501, -1236546, -1252501, -1244523, 30671, 0, 0.33657897710800166, 1},
            {-1252501, -1244523, -1252501, -1252501, 29842, 0, 0.35315788984298702, 1},
            {-1252501, -1252501, -1244523, -1252501, 0, 0, 0.94999999999999996, 2},
            {-1244523, -1252501, -1236546, -1252501, 0, 0, 0.94999999999999996, 2},
            {-1236546, -1252501, -1228568, -1252501, 0, 0, 0.94999999999999996, 2},
            {-1228568, -1252501, -1220590, -1252501, 0, 0, 0.94999999999999996, 2},
            {-1220590, -1252501, -1212612, -1252501, 0, 14538, 0.65923078060150142, 2},
            {-1212612, -1252501, -1204635, -1252501, 0, 13125, 0.68749998211860652, 2},
            {-1204635, -1252501, -1196657, -1252501, 0, 6300, 0.82400001287460323, 2},
            {-1196657, -1252501, -1188679, -1252501, 0, 0, 0.94999999999999996, 2},
        };
        auto spans = captured_corner(samples);
        for (Span &span : spans)
            span.protection_prepared = true;
        return spans;
    }
    case 108: {
        const CapturedCornerSample samples[] = {
            {-1252501, -1204635, -1252501, -1212612, 31500, 0, 0.32000000476837154, 1},
            {-1252501, -1212612, -1252501, -1220590, 31500, 0, 0.32000000476837154, 1},
            {-1252501, -1220590, -1252501, -1228568, 31500, 0, 0.32000000476837154, 1},
            {-1252501, -1228568, -1252501, -1236546, 31500, 0, 0.32000000476837154, 1},
            {-1252501, -1236546, -1252501, -1244523, 13696, 0, 0.6760869443416595, 1},
            {-1252501, -1244523, -1252501, -1252501, 6300, 0, 0.82400001287460323, 1},
            {-1252501, -1252501, -1244523, -1252501, 0, 6300, 0.82400001287460323, 2},
            {-1244523, -1252501, -1236546, -1252501, 0, 20160, 0.54679999947547908, 2},
            {-1236546, -1252501, -1228568, -1252501, 0, 31500, 0.32000000476837154, 2},
            {-1228568, -1252501, -1220590, -1252501, 0, 28241, 0.38517243862152095, 2},
            {-1220590, -1252501, -1212612, -1252501, 0, 16435, 0.62130434513092037, 2},
            {-1212612, -1252501, -1204635, -1252501, 0, 12886, 0.69227270483970638, 2},
            {-1204635, -1252501, -1196657, -1252501, 0, 20160, 0.54679999947547908, 2},
            {-1196657, -1252501, -1188679, -1252501, 0, 31500, 0.32000000476837154, 2},
        };
        auto spans = captured_corner(samples);
        for (Span &span : spans)
            span.protection_prepared = true;
        return spans;
    }
    case 60: {
        const CapturedCornerSample samples[] = {
            {-1252501, -1204635, -1252501, -1212612, 31500, 0, 0.32000000476837154, 1},
            {-1252501, -1212612, -1252501, -1220590, 31500, 0, 0.32000000476837154, 1},
            {-1252501, -1220590, -1252501, -1228568, 22167, 0, 0.5066666722297668, 1},
            {-1252501, -1228568, -1252501, -1236546, 0, 0, 0.95, 1},
            {-1252501, -1236546, -1252501, -1244523, 0, 0, 0.95, 1},
            {-1252501, -1244523, -1252501, -1252501, 0, 0, 0.95, 1},
            {-1252501, -1252501, -1244523, -1252501, 0, 31500, 0.32000000476837154, 2},
            {-1244523, -1252501, -1236546, -1252501, 0, 31500, 0.32000000476837154, 2},
            {-1236546, -1252501, -1228568, -1252501, 0, 31500, 0.32000000476837154, 2},
            {-1228568, -1252501, -1220590, -1252501, 0, 31500, 0.32000000476837154, 2},
            {-1220590, -1252501, -1212612, -1252501, 0, 31500, 0.32000000476837154, 2},
            {-1212612, -1252501, -1204635, -1252501, 0, 31500, 0.32000000476837154, 2},
            {-1204635, -1252501, -1196657, -1252501, 0, 31500, 0.32000000476837154, 2},
            {-1196657, -1252501, -1188679, -1252501, 0, 31500, 0.32000000476837154, 2},
        };
        auto spans = captured_corner(samples);
        for (Span &span : spans)
            span.protection_prepared = true;
        return spans;
    }
    case 70: {
        const CapturedCornerSample samples[] = {
            {-1252501, -1204635, -1252501, -1212612, 0, 0, 0.95, 1},
            {-1252501, -1212612, -1252501, -1220590, 0, 0, 0.95, 1},
            {-1252501, -1220590, -1252501, -1228568, 0, 0, 0.95, 1},
            {-1252501, -1228568, -1252501, -1236546, 0, 0, 0.95, 1},
            {-1252501, -1236546, -1252501, -1244523, 0, 0, 0.95, 1},
            {-1252501, -1244523, -1252501, -1252501, 0, 0, 0.95, 1},
            {-1252501, -1252501, -1244523, -1252501, 0, 0, 0.95, 2},
            {-1244523, -1252501, -1236546, -1252501, 0, 18173, 0.5865385055541992, 2},
            {-1236546, -1252501, -1228568, -1252501, 0, 13696, 0.6760869443416595, 2},
            {-1228568, -1252501, -1220590, -1252501, 0, 0, 0.95, 2},
            {-1220590, -1252501, -1212612, -1252501, 0, 0, 0.95, 2},
            {-1212612, -1252501, -1204635, -1252501, 0, 0, 0.95, 2},
            {-1204635, -1252501, -1196657, -1252501, 0, 0, 0.95, 2},
            {-1196657, -1252501, -1188679, -1252501, 0, 0, 0.95, 2},
        };
        auto spans = captured_corner(samples);
        for (Span &span : spans)
            span.protection_prepared = true;
        return spans;
    }
    case 74: {
        const CapturedCornerSample samples[] = {
            {-1252501, -1204635, -1252501, -1212612, 0, 0, 0.95, 1},
            {-1252501, -1212612, -1252501, -1220590, 0, 0, 0.95, 1},
            {-1252501, -1220590, -1252501, -1228568, 0, 0, 0.95, 1},
            {-1252501, -1228568, -1252501, -1236546, 0, 0, 0.95, 1},
            {-1252501, -1236546, -1252501, -1244523, 0, 0, 0.95, 1},
            {-1252501, -1244523, -1252501, -1252501, 0, 0, 0.95, 1},
            {-1252501, -1252501, -1244523, -1252501, 0, 0, 0.95, 2},
            {-1244523, -1252501, -1236546, -1252501, 0, 26578, 0.4184374928474426, 2},
            {-1236546, -1252501, -1228568, -1252501, 0, 0, 0.95, 2},
            {-1228568, -1252501, -1220590, -1252501, 0, 0, 0.95, 2},
            {-1220590, -1252501, -1212612, -1252501, 0, 0, 0.95, 2},
            {-1212612, -1252501, -1204635, -1252501, 0, 0, 0.95, 2},
            {-1204635, -1252501, -1196657, -1252501, 0, 8289, 0.7842105150222778, 2},
            {-1196657, -1252501, -1188679, -1252501, 0, 23897, 0.472068977355957, 2},
        };
        auto spans = captured_corner(samples);
        for (Span &span : spans)
            span.protection_prepared = true;
        return spans;
    }
    default:
        throw std::invalid_argument("Unexpected captured reference layer");
    }
}

// Actual 0.08-mm reference-project UI layers 117, 163, 193, 217 and 253,
// original samples 622..635. A shared pixel midpoint can bend a retained
// leg toward a neighboring sample that the corner repair needs to remove.
std::vector<Span> recorded_thin_reference_corner(unsigned ui_layer)
{
    switch (ui_layer) {
    case 117: {
        const CapturedCornerSample samples[] = {
            {-1252501, -1204635, -1252501, -1212612, 31500, 0, 0.32000000476837154, 1},
            {-1252501, -1212612, -1252501, -1220590, 31500, 0, 0.32000000476837154, 1},
            {-1252501, -1220590, -1252501, -1228568, 0, 0, 0.95, 1},
            {-1252501, -1228568, -1252501, -1236546, 0, 0, 0.95, 1},
            {-1252501, -1236546, -1252501, -1244523, 0, 0, 0.95, 1},
            {-1252501, -1244523, -1252501, -1252501, 20543, 0, 0.53913046121597286, 1},
            {-1252501, -1252501, -1244523, -1252501, 0, 31500, 0.32000000476837154, 2},
            {-1244523, -1252501, -1236546, -1252501, 0, 31500, 0.32000000476837154, 2},
            {-1236546, -1252501, -1228568, -1252501, 0, 31500, 0.32000000476837154, 2},
            {-1228568, -1252501, -1220590, -1252501, 0, 31500, 0.32000000476837154, 2},
            {-1220590, -1252501, -1212612, -1252501, 0, 31500, 0.32000000476837154, 2},
            {-1212612, -1252501, -1204635, -1252501, 0, 31500, 0.32000000476837154, 2},
            {-1204635, -1252501, -1196657, -1252501, 0, 31500, 0.32000000476837154, 2},
            {-1196657, -1252501, -1188679, -1252501, 0, 31500, 0.32000000476837154, 2},
        };
        auto spans = captured_corner(samples);
        for (Span &span : spans)
            span.protection_prepared = true;
        return spans;
    }
    case 163: {
        const CapturedCornerSample samples[] = {
            {-1252501, -1204635, -1252501, -1212612, 0, 0, 0.95, 1},
            {-1252501, -1212612, -1252501, -1220590, 0, 0, 0.95, 1},
            {-1252501, -1220590, -1252501, -1228568, 0, 0, 0.95, 1},
            {-1252501, -1228568, -1252501, -1236546, 1658, 0, 0.91684208139777179, 1},
            {-1252501, -1236546, -1252501, -1244523, 8591, 0, 0.77818183302879329, 1},
            {-1252501, -1244523, -1252501, -1252501, 14538, 0, 0.65923078060150142, 1},
            {-1252501, -1252501, -1244523, -1252501, 0, 14538, 0.65923078060150142, 2},
            {-1244523, -1252501, -1236546, -1252501, 0, 0, 0.95, 2},
            {-1236546, -1252501, -1228568, -1252501, 0, 0, 0.95, 2},
            {-1228568, -1252501, -1220590, -1252501, 0, 3150, 0.8869999840855598, 2},
            {-1220590, -1252501, -1212612, -1252501, 0, 14538, 0.65923078060150142, 2},
            {-1212612, -1252501, -1204635, -1252501, 0, 10957, 0.73086958825588222, 2},
            {-1204635, -1252501, -1196657, -1252501, 0, 0, 0.95, 2},
            {-1196657, -1252501, -1188679, -1252501, 0, 0, 0.95, 2},
        };
        auto spans = captured_corner(samples);
        for (Span &span : spans)
            span.protection_prepared = true;
        return spans;
    }
    case 193: {
        const CapturedCornerSample samples[] = {
            {-1252501, -1204635, -1252501, -1212612, 0, 0, 0.95, 1},
            {-1252501, -1212612, -1252501, -1220590, 0, 0, 0.95, 1},
            {-1252501, -1220590, -1252501, -1228568, 0, 0, 0.95, 1},
            {-1252501, -1228568, -1252501, -1236546, 0, 0, 0.95, 1},
            {-1252501, -1236546, -1252501, -1244523, 0, 0, 0.95, 1},
            {-1252501, -1244523, -1252501, -1252501, 0, 0, 0.95, 1},
            {-1252501, -1252501, -1244523, -1252501, 0, 0, 0.95, 2},
            {-1244523, -1252501, -1236546, -1252501, 0, 31500, 0.32000000476837154, 2},
            {-1236546, -1252501, -1228568, -1252501, 0, 31500, 0.32000000476837154, 2},
            {-1228568, -1252501, -1220590, -1252501, 0, 31500, 0.32000000476837154, 2},
            {-1220590, -1252501, -1212612, -1252501, 0, 31500, 0.32000000476837154, 2},
            {-1212612, -1252501, -1204635, -1252501, 0, 31500, 0.32000000476837154, 2},
            {-1204635, -1252501, -1196657, -1252501, 0, 31500, 0.32000000476837154, 2},
            {-1196657, -1252501, -1188679, -1252501, 0, 31500, 0.32000000476837154, 2},
        };
        auto spans = captured_corner(samples);
        for (Span &span : spans)
            span.protection_prepared = true;
        return spans;
    }
    case 217: {
        const CapturedCornerSample samples[] = {
            {-1252501, -1204635, -1252501, -1212612, 0, 0, 0.95, 1},
            {-1252501, -1212612, -1252501, -1220590, 0, 0, 0.95, 1},
            {-1252501, -1220590, -1252501, -1228568, 0, 0, 0.95, 1},
            {-1252501, -1228568, -1252501, -1236546, 0, 0, 0.95, 1},
            {-1252501, -1236546, -1252501, -1244523, 0, 0, 0.95, 1},
            {-1252501, -1244523, -1252501, -1252501, 0, 0, 0.95, 1},
            {-1252501, -1252501, -1244523, -1252501, 0, 0, 0.95, 2},
            {-1244523, -1252501, -1236546, -1252501, 0, 31500, 0.32000000476837154, 2},
            {-1236546, -1252501, -1228568, -1252501, 0, 30484, 0.3403226256370544, 2},
            {-1228568, -1252501, -1220590, -1252501, 0, 0, 0.95, 2},
            {-1220590, -1252501, -1212612, -1252501, 0, 0, 0.95, 2},
            {-1212612, -1252501, -1204635, -1252501, 0, 0, 0.95, 2},
            {-1204635, -1252501, -1196657, -1252501, 0, 31500, 0.32000000476837154, 2},
            {-1196657, -1252501, -1188679, -1252501, 0, 31500, 0.32000000476837154, 2},
        };
        auto spans = captured_corner(samples);
        for (Span &span : spans)
            span.protection_prepared = true;
        return spans;
    }
    case 253: {
        const CapturedCornerSample samples[] = {
            {-1252501, -1204635, -1252501, -1212612, 0, 0, 0.95, 1},
            {-1252501, -1212612, -1252501, -1220590, 0, 0, 0.95, 1},
            {-1252501, -1220590, -1252501, -1228568, 0, 0, 0.95, 1},
            {-1252501, -1228568, -1252501, -1236546, 0, 0, 0.95, 1},
            {-1252501, -1236546, -1252501, -1244523, 0, 0, 0.95, 1},
            {-1252501, -1244523, -1252501, -1252501, 0, 0, 0.95, 1},
            {-1252501, -1252501, -1244523, -1252501, 0, 0, 0.95, 2},
            {-1244523, -1252501, -1236546, -1252501, 0, 31500, 0.32000000476837154, 2},
            {-1236546, -1252501, -1228568, -1252501, 0, 31500, 0.32000000476837154, 2},
            {-1228568, -1252501, -1220590, -1252501, 0, 31500, 0.32000000476837154, 2},
            {-1220590, -1252501, -1212612, -1252501, 0, 17640, 0.5971999883651733, 2},
            {-1212612, -1252501, -1204635, -1252501, 0, 0, 0.95, 2},
            {-1204635, -1252501, -1196657, -1252501, 0, 0, 0.95, 2},
            {-1196657, -1252501, -1188679, -1252501, 0, 0, 0.95, 2},
        };
        auto spans = captured_corner(samples);
        for (Span &span : spans)
            span.protection_prepared = true;
        return spans;
    }
    default:
        throw std::invalid_argument("Unexpected captured thin reference layer");
    }
}

// Captured seam-cube failures: UI 219/225 at 0.08 mm, UI 147 at 0.12 mm,
// and UI 69 at 0.28 mm. Original samples 622..635 exercise short-sample
// boundary recovery and local crossings without an adjacent corner fold.
std::vector<Span> recorded_cube_height_corner(unsigned ui_layer)
{
    switch (ui_layer) {
    case 219: {
        const CapturedCornerSample samples[] = {
            {-1252501, -1204635, -1252501, -1212612, 31500, 0, 0.32000000476837154, 1},
            {-1252501, -1212612, -1252501, -1220590, 31500, 0, 0.32000000476837154, 1},
            {-1252501, -1220590, -1252501, -1228568, 31500, 0, 0.32000000476837154, 1},
            {-1252501, -1228568, -1252501, -1236546, 25500, 0, 0.44000000953674312, 1},
            {-1252501, -1236546, -1252501, -1244523, 11118, 0, 0.72764707803726192, 1},
            {-1252501, -1244523, -1252501, -1252501, 15750, 0, 0.63500000238418575, 1},
            {-1252501, -1252501, -1244523, -1252501, 0, 7875, 0.79250000119209285, 2},
            {-1244523, -1252501, -1236546, -1252501, 0, 0, 0.95, 2},
            {-1236546, -1252501, -1228568, -1252501, 0, 0, 0.95, 2},
            {-1228568, -1252501, -1220590, -1252501, 0, 0, 0.95, 2},
            {-1220590, -1252501, -1212612, -1252501, 0, 0, 0.95, 2},
            {-1212612, -1252501, -1204635, -1252501, 0, 0, 0.95, 2},
            {-1204635, -1252501, -1196657, -1252501, 0, 0, 0.95, 2},
            {-1196657, -1252501, -1188679, -1252501, 0, 0, 0.95, 2},
        };
        auto spans = captured_corner(samples);
        for (Span &span : spans)
            span.protection_prepared = true;
        return spans;
    }
    case 225: {
        const CapturedCornerSample samples[] = {
            {-1252501, -1204635, -1252501, -1212612, 18614, 0, 0.57772724032402034, 1},
            {-1252501, -1212612, -1252501, -1220590, 16500, 0, 0.62000001668930049, 1},
            {-1252501, -1220590, -1252501, -1228568, 16500, 0, 0.62000001668930049, 1},
            {-1252501, -1228568, -1252501, -1236546, 16435, 0, 0.62130434513092037, 1},
            {-1252501, -1236546, -1252501, -1244523, 18900, 0, 0.571999979019165, 1},
            {-1252501, -1244523, -1252501, -1252501, 15750, 0, 0.63500000238418575, 1},
            {-1252501, -1252501, -1244523, -1252501, 0, 14000, 0.67000002861022945, 2},
            {-1244523, -1252501, -1236546, -1252501, 0, 15000, 0.65000001788139339, 2},
            {-1236546, -1252501, -1228568, -1252501, 0, 16500, 0.62000001668930049, 2},
            {-1228568, -1252501, -1220590, -1252501, 0, 15750, 0.63500000238418575, 2},
            {-1220590, -1252501, -1212612, -1252501, 0, 15000, 0.65000001788139339, 2},
            {-1212612, -1252501, -1204635, -1252501, 0, 14175, 0.66650001406669612, 2},
            {-1204635, -1252501, -1196657, -1252501, 0, 12600, 0.69799996614456172, 2},
            {-1196657, -1252501, -1188679, -1252501, 0, 19250, 0.56500000953674312, 2},
        };
        auto spans = captured_corner(samples);
        for (Span &span : spans)
            span.protection_prepared = true;
        return spans;
    }
    case 147: {
        const CapturedCornerSample samples[] = {
            {-1252501, -1204635, -1252501, -1212612, 31500, 0, 0.32000000476837154, 1},
            {-1252501, -1212612, -1252501, -1220590, 31500, 0, 0.32000000476837154, 1},
            {-1252501, -1220590, -1252501, -1228568, 31500, 0, 0.32000000476837154, 1},
            {-1252501, -1228568, -1252501, -1236546, 27205, 0, 0.40590907335281368, 1},
            {-1252501, -1236546, -1252501, -1244523, 11118, 0, 0.72764707803726192, 1},
            {-1252501, -1244523, -1252501, -1252501, 15750, 0, 0.63500000238418575, 1},
            {-1252501, -1252501, -1244523, -1252501, 0, 11118, 0.72764707803726192, 2},
            {-1244523, -1252501, -1236546, -1252501, 0, 0, 0.95, 2},
            {-1236546, -1252501, -1228568, -1252501, 0, 0, 0.95, 2},
            {-1228568, -1252501, -1220590, -1252501, 0, 0, 0.95, 2},
            {-1220590, -1252501, -1212612, -1252501, 0, 0, 0.95, 2},
            {-1212612, -1252501, -1204635, -1252501, 0, 0, 0.95, 2},
            {-1204635, -1252501, -1196657, -1252501, 0, 0, 0.95, 2},
            {-1196657, -1252501, -1188679, -1252501, 0, 0, 0.95, 2},
        };
        auto spans = captured_corner(samples);
        for (Span &span : spans)
            span.protection_prepared = true;
        return spans;
    }
    case 69: {
        const CapturedCornerSample samples[] = {
            {-1252501, -1204635, -1252501, -1212612, 29531, 0, 0.35937501192092891, 1},
            {-1252501, -1212612, -1252501, -1220590, 29591, 0, 0.35818184614181514, 1},
            {-1252501, -1220590, -1252501, -1228568, 25442, 0, 0.44115383625030513, 1},
            {-1252501, -1228568, -1252501, -1236546, 16676, 0, 0.61647058725357051, 1},
            {-1252501, -1236546, -1252501, -1244523, 9000, 0, 0.77000000774860378, 1},
            {-1252501, -1244523, -1252501, -1252501, 14824, 0, 0.65352938771247859, 1},
            {-1252501, -1252501, -1244523, -1252501, 0, 15750, 0.63500000238418575, 2},
            {-1244523, -1252501, -1236546, -1252501, 0, 15750, 0.63500000238418575, 2},
            {-1236546, -1252501, -1228568, -1252501, 0, 18529, 0.57941175699234, 2},
            {-1228568, -1252501, -1220590, -1252501, 0, 14824, 0.65352938771247859, 2},
            {-1220590, -1252501, -1212612, -1252501, 0, 14921, 0.65157897472381587, 2},
            {-1212612, -1252501, -1204635, -1252501, 0, 14921, 0.65157897472381587, 2},
            {-1204635, -1252501, -1196657, -1252501, 0, 12971, 0.69058821797370906, 2},
            {-1196657, -1252501, -1188679, -1252501, 0, 12600, 0.69799996614456172, 2},
        };
        auto spans = captured_corner(samples);
        for (Span &span : spans)
            span.protection_prepared = true;
        return spans;
    }
    default:
        throw std::invalid_argument("Unexpected captured cube height layer");
    }
}

// Dense Classic-wall samples around the clipped upper-right corner of a cube.
// The .315 mm inset moves the real seam intersection across several .08 mm
// samples on both legs, although the original source seam is only .04 mm.
std::vector<Span> sampled_cube_offset_seam()
{
    std::vector<Span> spans;
    append_sampled_edge(spans, Point(200000, 120000), Point(0, 120000), Point(0, -31500), 25, 0);
    append_sampled_edge(spans, Point(0, 120000), Point(0, 0), Point(31500, 0), 15, 1);
    append_sampled_edge(spans, Point(0, 0), Point(200000, 0), Point(0, 31500), 25, 2);
    append_sampled_edge(spans, Point(200000, 0), Point(200000, 116000), Point(-31500, 0), 15, 3);
    return spans;
}

void require_same_seam_control_output(const TextureMappingLineWidthJoinedPath &actual,
                                      const TextureMappingLineWidthJoinedPath &expected)
{
    REQUIRE(actual.valid == expected.valid);
    CHECK(actual.joined_seams == 0);
    REQUIRE(actual.segments.size() == expected.segments.size());
    CHECK(actual.chain_breaks == expected.chain_breaks);
    for (size_t i = 0; i < actual.segments.size(); ++i) {
        CHECK(actual.segments[i].start == expected.segments[i].start);
        CHECK(actual.segments[i].end == expected.segments[i].end);
        CHECK(actual.segments[i].width_mm == expected.segments[i].width_mm);
        CHECK(actual.segments[i].source_segment_index == expected.segments[i].source_segment_index);
        CHECK(actual.segments[i].starts_new_chain == expected.segments[i].starts_new_chain);
    }
}

} // namespace

TEST_CASE("Thin-layer reference corners recover independent target legs without internal travel",
          "[texture-mapping][line-width-geometry][line-width-cube][line-width-thin-captured]")
{
    const unsigned ui_layer = GENERATE(117u, 163u, 193u, 217u, 253u);
    INFO("Captured 0.08-mm reference UI layer " << ui_layer << ", original samples 622..635");
    const auto spans = recorded_thin_reference_corner(ui_layer);
    const auto result = texture_mapping_join_line_width_corners(spans, 0.949999988079071);
    require_printable_chain(result, spans);
    CHECK(result.chain_breaks == 0);
    CHECK(result.segments.front().start == spans.front().shifted_a);
    CHECK(result.segments.back().end == spans.back().shifted_b);
    for (const auto &segment : result.segments)
        CHECK(segment.width_mm == spans[segment.source_segment_index].width_mm);
    for (size_t i = 1; i < result.segments.size(); ++i)
        CHECK(result.segments[i - 1].source_segment_index < result.segments[i].source_segment_index);
}

TEST_CASE("Independent target-leg recovery cannot consume a protected thin-layer corner sample",
          "[texture-mapping][line-width-geometry][line-width-thin-captured][line-width-protection]")
{
    const unsigned ui_layer = GENERATE(117u, 163u, 193u, 217u, 253u);
    INFO("Captured 0.08-mm reference UI layer " << ui_layer << ", protected sample 626");
    auto spans = recorded_thin_reference_corner(ui_layer);
    constexpr size_t barrier = 4;
    spans[barrier].protection_prepared = false;
    spans[barrier].protected_segment = true;
    const auto result = texture_mapping_join_line_width_corners(spans, 0.949999988079071);
    if (result.valid) {
        require_printable_chain(result, spans);
        require_protected_samples_unchanged(result, spans);
        const auto &kept = output_for_source(result, barrier);
        CHECK(kept.start == spans[barrier - 1].shifted_b);
        CHECK(kept.end == spans[barrier].shifted_b);
        CHECK(kept.width_mm == spans[barrier].width_mm);
    } else {
        REQUIRE(result.failure_reason != nullptr);
        CHECK(std::string(result.failure_reason) != "invalid_protection_preparation");
    }
}

TEST_CASE("Sampled cube corners recover rejected sample joins and nonfolded local crossings",
          "[texture-mapping][line-width-geometry][line-width-cube][line-width-cube008-captured]")
{
    const unsigned ui_layer = GENERATE(69u, 147u, 219u, 225u);
    INFO("Captured seam cube UI layer " << ui_layer << ", original samples 622..635");
    const auto spans = recorded_cube_height_corner(ui_layer);
    const auto result = texture_mapping_join_line_width_corners(spans, 0.949999988079071);
    require_printable_chain(result, spans);
    CHECK(result.chain_breaks == 0);
    CHECK(result.segments.front().start == spans.front().shifted_a);
    CHECK(result.segments.back().end == spans.back().shifted_b);
    for (const auto &segment : result.segments)
        CHECK(segment.width_mm == spans[segment.source_segment_index].width_mm);
    for (size_t i = 1; i < result.segments.size(); ++i)
        CHECK(result.segments[i - 1].source_segment_index < result.segments[i].source_segment_index);
}

TEST_CASE("Sampled cube recovery respects an intervening protected sample",
          "[texture-mapping][line-width-geometry][line-width-cube008-captured][line-width-protection]")
{
    const unsigned ui_layer = GENERATE(69u, 147u, 219u, 225u);
    INFO("Captured seam cube UI layer " << ui_layer << ", protected sample 628");
    auto spans = recorded_cube_height_corner(ui_layer);
    constexpr size_t barrier = 6;
    spans[barrier].protection_prepared = false;
    spans[barrier].protected_segment = true;
    const auto result = texture_mapping_join_line_width_corners(spans, 0.949999988079071);
    if (result.valid) {
        require_printable_chain(result, spans);
        require_protected_samples_unchanged(result, spans);
        const auto &kept = output_for_source(result, barrier);
        CHECK(kept.start == spans[barrier - 1].shifted_b);
        CHECK(kept.end == spans[barrier].shifted_b);
        CHECK(kept.width_mm == spans[barrier].width_mm);
    } else {
        REQUIRE(result.failure_reason != nullptr);
        CHECK(std::string(result.failure_reason) != "invalid_protection_preparation");
    }
}

TEST_CASE("The captured reference miter can reintersect its final legs after a later color change",
          "[texture-mapping][line-width-geometry][line-width-cube][line-width-cube-captured]")
{
    const unsigned layer = GENERATE(44u, 60u, 70u, 74u, 82u, 108u);
    INFO("Captured internal reference layer " << layer << ", original samples 622..635");
    const auto spans = recorded_reference_owned_miter_corner(layer);
    const auto result = texture_mapping_join_line_width_corners(spans, 0.949999988079071);
    require_printable_chain(result, spans);
    // Centerline nonintersection alone allowed UI layer 61 to retain three
    // chains, a dangling wide fragment and overlapping deposited beads. This
    // corner must be one continuous printable extrusion with no internal travel.
    CHECK(result.chain_breaks == 0);
    CHECK(result.joined_corners >= 1);
    CHECK(result.segments.front().start == spans.front().shifted_a);
    CHECK(result.segments.back().end == spans.back().shifted_b);
    if (layer == 82) {
        CHECK(output_for_source(result, 5).width_mm == spans[5].width_mm);
        CHECK(output_for_source(result, 9).width_mm == spans[9].width_mm);
    }
    for (const auto &segment : result.segments)
        CHECK(segment.width_mm == spans[segment.source_segment_index].width_mm);
    require_protected_samples_unchanged(result, spans);
    for (size_t i = 1; i < result.segments.size(); ++i)
        CHECK(result.segments[i - 1].source_segment_index < result.segments[i].source_segment_index);
}
TEST_CASE("Captured reference corner recovery leaves a generic protected endpoint unchanged",
          "[texture-mapping][line-width-geometry][line-width-cube][line-width-cube-captured]")
{
    const unsigned layer = GENERATE(60u, 70u, 74u);
    INFO("Captured internal reference layer " << layer << ", protected first sample");
    auto spans = recorded_reference_owned_miter_corner(layer);
    spans.front().protection_prepared = false;
    spans.front().protected_segment = true;
    const auto result = texture_mapping_join_line_width_corners(spans, 0.949999988079071);
    require_printable_chain(result, spans);
    CHECK(result.chain_breaks == 0);
    CHECK(result.segments.front().start == spans.front().shifted_a);
    CHECK(result.segments.back().end == spans.back().shifted_b);
    require_protected_samples_unchanged(result, spans);
    for (const auto &segment : result.segments)
        CHECK(segment.width_mm == spans[segment.source_segment_index].width_mm);
    for (size_t i = 1; i < result.segments.size(); ++i)
        CHECK(result.segments[i - 1].source_segment_index < result.segments[i].source_segment_index);
}

TEST_CASE("Captured reference corner extension cannot consume an intervening protected sample",
          "[texture-mapping][line-width-geometry][line-width-cube][line-width-cube-captured][line-width-protection]")
{
    const unsigned layer = GENERATE(60u, 70u, 74u);
    INFO("Captured internal reference layer " << layer << ", protected sample 626");
    auto spans = recorded_reference_owned_miter_corner(layer);
    // The UI layer 61 recovery removes this source sample between its retained
    // tangents. Turning it into an immutable barrier must block that candidate.
    constexpr size_t barrier = 4;
    spans[barrier].protection_prepared = false;
    spans[barrier].protected_segment = true;
    const auto result = texture_mapping_join_line_width_corners(spans, 0.949999988079071);
    if (result.valid) {
        require_printable_chain(result, spans);
        require_protected_samples_unchanged(result, spans);
        const auto &kept = output_for_source(result, barrier);
        CHECK(kept.start == spans[barrier - 1].shifted_b);
        CHECK(kept.end == spans[barrier].shifted_b);
        CHECK(kept.width_mm == spans[barrier].width_mm);
        for (size_t i = 1; i < result.segments.size(); ++i)
            CHECK(result.segments[i - 1].source_segment_index < result.segments[i].source_segment_index);
    } else {
        REQUIRE(result.failure_reason != nullptr);
        CHECK(std::string(result.failure_reason) != "invalid_protection_preparation");
    }
}

TEST_CASE("Captured cube gradient corners retain one printable extrusion chain",
          "[texture-mapping][line-width-geometry][line-width-cube][line-width-cube-captured]")
{
    const unsigned layer = GENERATE(13u, 110u, 112u, 143u);
    INFO("Captured internal cube layer " << layer << ", original samples 622..635");
    const auto spans = recorded_cube_gradient_corner(layer);
    const auto result = texture_mapping_join_line_width_corners(spans, 0.949999988079071);
    require_printable_chain(result, spans);
    CHECK(result.chain_breaks == 0);
    CHECK(result.joined_seams == 0);
    CHECK(result.segments.front().start == spans.front().shifted_a);
    CHECK(result.segments.back().end == spans.back().shifted_b);
    for (size_t i = 1; i < result.segments.size(); ++i)
        CHECK(result.segments[i - 1].source_segment_index < result.segments[i].source_segment_index);
}

TEST_CASE("Captured cube short-remnant absorption respects protection and exact color boundaries",
          "[texture-mapping][line-width-geometry][line-width-cube][line-width-cube-captured]")
{
    const unsigned layer = GENERATE(13u, 143u);
    auto spans = recorded_cube_gradient_corner(layer);
    // Layer 13 would absorb outgoing sample 630 into 631 (local index 9).
    // Layer 143 would absorb incoming sample 625 into 624 (local index 2).
    const size_t neighbor = layer == 13 ? 9 : 2;
    INFO("Captured internal cube layer " << layer << ", retained neighbor " << neighbor);
    SECTION("A protected neighbor retains its supplied extrusion geometry") {
        spans[neighbor].protection_prepared = false;
        spans[neighbor].protected_segment = true;
    }
    SECTION("A distinct target color cannot inherit the discarded sample's arc") {
        spans[neighbor].width_mm += 0.000002;
    }
    const auto result = texture_mapping_join_line_width_corners(spans, 0.949999988079071);
    if (result.valid) {
        require_printable_chain(result, spans);
        require_protected_samples_unchanged(result, spans);
        const auto &kept = output_for_source(result, neighbor);
        const Vec2d direction = (spans[neighbor].source_b - spans[neighbor].source_a).cast<double>();
        // A different safe finite crossing may trim this neighbor. Extending it
        // through the differently owned short remnant would change its color.
        if (layer == 13)
            CHECK((kept.start - spans[neighbor].shifted_a).cast<double>().dot(direction) >= 0.0);
        else
            CHECK((kept.end - spans[neighbor].shifted_b).cast<double>().dot(direction) <= 0.0);
    } else
        CHECK(result.failure_reason != nullptr);
}
TEST_CASE("A densely sampled cube seam consumes all crossed offset samples without internal travels",
          "[texture-mapping][line-width-geometry][line-width-seam][line-width-cube]")
{
    auto spans = sampled_cube_offset_seam();
    SECTION("Uniform narrow pixels keep one extrusion chain") {}
    SECTION("Distant pixel colors retain their independent target widths") {
        // Color changes on a straight edge stay outside the seam/corner windows.
        // All source geometry and endpoint normals at the seam are unchanged.
        for (size_t i = 48; i <= 52; ++i) {
            const double width = i == 50 ? 0.95 : 0.55;
            const Point shift(0, coord_t(std::llround((0.95 - width) * 0.5 / SCALING_FACTOR)));
            spans[i].shifted_a = spans[i].source_a + shift;
            spans[i].shifted_b = spans[i].source_b + shift;
            spans[i].width_mm = width;
        }
    }
    CHECK(length_mm(spans.front().source_a, spans.back().source_b) == Approx(0.04));
    Point crossing;
    // Looking only at the first and last finite samples misses this corner.
    REQUIRE_FALSE(Line(spans.front().shifted_a, spans.front().shifted_b).intersection(
        Line(spans.back().shifted_a, spans.back().shifted_b), &crossing));

    TextureMappingLineWidthSeamContext seam;
    seam.complete_loop = true;
    seam.clip_length_mm = 0.04;
    const auto result = texture_mapping_join_line_width_corners(spans, 0.95, seam);
    require_printable_chain(result, spans);
    CHECK(result.joined_corners == 3);
    CHECK(result.joined_seams == 1);
    CHECK(result.chain_breaks == 0);
    REQUIRE(result.segments.front().source_segment_index == 3);
    REQUIRE(result.segments.back().source_segment_index == 75);
    CHECK(result.segments.front().start == Point(168500, 88500));
    CHECK(result.segments.back().end == Point(168500, 84500));
    CHECK(length_mm(result.segments.front().start, result.segments.back().end) == Approx(0.04));
    CHECK(has_output_endpoint(result, Point(31500, 88500)));
    CHECK(has_output_endpoint(result, Point(31500, 31500)));
    CHECK(has_output_endpoint(result, Point(168500, 31500)));
    for (size_t i = 1; i < result.segments.size(); ++i)
        CHECK(result.segments[i - 1].source_segment_index < result.segments[i].source_segment_index);
    for (size_t i = 48; i <= 52; ++i)
        CHECK(output_for_source(result, i).width_mm == spans[i].width_mm);
}

TEST_CASE("Multi-sample cube seam trimming stops at protection color and ownership boundaries",
          "[texture-mapping][line-width-geometry][line-width-seam][line-width-cube]")
{
    auto spans = sampled_cube_offset_seam();
    TextureMappingLineWidthSeamContext seam;
    seam.complete_loop = true;
    seam.clip_length_mm = 0.04;
    SECTION("A consumed prefix sample is protected") {
        spans[1].protected_segment = true;
    }
    SECTION("A consumed tail sample is protected") {
        spans[78].protected_segment = true;
    }
    SECTION("A consumed prefix sample has a different target color") {
        spans[1].width_mm = 0.55;
    }
    SECTION("A consumed tail sample has a different target color") {
        spans[78].width_mm = 0.55;
    }
    SECTION("An ordinary open perimeter has no complete-loop ownership") {
        seam.complete_loop = false;
    }
    const auto legacy = texture_mapping_join_line_width_corners(spans, 0.95);
    const auto result = texture_mapping_join_line_width_corners(spans, 0.95, seam);
    require_same_seam_control_output(result, legacy);
    if (result.valid) {
        require_printable_chain(result, spans);
        CHECK(result.segments.front().start == spans.front().shifted_a);
        CHECK(result.segments.back().end == spans.back().shifted_b);
        require_protected_samples_unchanged(result, spans);
    }
}

TEST_CASE("A dense gradient corner uses its actual finite crossing without internal travel",
          "[texture-mapping][line-width-geometry][line-width-cube]")
{
    std::vector<Span> spans;
    append_sampled_edge(spans, Point(-200000, 0), Point(0, 0), Point(0, -28000), 25, 0);
    for (Span &span : spans)
        span.width_mm = 0.39;
    const coord_t insets[] = {28000, 29000, 30000, 31500};
    const double widths[] = {0.39, 0.37, 0.35, 0.32};
    for (size_t i = 0; i < 4; ++i) {
        const size_t index = 21 + i;
        spans[index].shifted_a = spans[index].source_a + Point(0, -insets[i]);
        spans[index].shifted_b = spans[index].source_b + Point(0, -insets[i]);
        spans[index].width_mm = widths[i];
    }
    append_sampled_edge(spans, Point(0, 0), Point(0, -200000), Point(-31500, 0), 25, 1);
    Point crossing;
    REQUIRE(Line(spans[21].shifted_a, spans[21].shifted_b).intersection(
        Line(spans[28].shifted_a, spans[28].shifted_b), &crossing));
    REQUIRE(crossing == Point(-31500, -28000));

    const auto result = texture_mapping_join_line_width_corners(spans, 0.95);
    require_printable_chain(result, spans);
    CHECK(result.chain_breaks == 0);
    // Preserve ordinary sample sharing: source 21's outgoing endpoint is
    // the midpoint (-24000, -28500), so its actual finite crossing rounds here.
    CHECK(has_output_endpoint(result, Point(-31500, -28031)));
    require_distant_ends_unchanged(result, spans);
    CHECK(output_for_source(result, 21).width_mm == Approx(0.39));
    CHECK(output_for_source(result, 28).width_mm == Approx(0.32));
}

TEST_CASE("An explicit loop seam trims the recorded nine degree offset overlap without weakening color",
          "[texture-mapping][line-width-geometry][line-width-seam]")
{
    const auto spans = recorded_obj_offset_seam();
    REQUIRE(spans.size() == 38);
    const Span &first = spans.front(), &last = spans.back();
    const Vec2d first_direction = (first.source_b - first.source_a).cast<double>();
    const Vec2d last_direction = (last.source_b - last.source_a).cast<double>();
    const double turn_degrees = std::acos(first_direction.normalized().dot(last_direction.normalized())) * 180.0 / PI;
    CHECK(turn_degrees == Approx(9.1292483612).margin(1e-8));
    CHECK(length_mm(first.source_a, last.source_b) == Approx(0.0398820072).margin(1e-10));
    CHECK(length_mm(first.source_a, first.shifted_a) == Approx(0.315).margin(2.0 * SCALING_FACTOR));
    CHECK(length_mm(last.source_b, last.shifted_b) == Approx(0.315).margin(2.0 * SCALING_FACTOR));
    Point crossing;
    REQUIRE(Line(first.shifted_a, first.shifted_b).intersection(Line(last.shifted_a, last.shifted_b), &crossing));
    CHECK(length_mm(crossing, Point(6673555, -1574386)) <= 2.0 * SCALING_FACTOR);

    TextureMappingLineWidthSeamContext seam;
    seam.complete_loop = true;
    seam.clip_length_mm = 0.04; // Saved 10% of the 0.4 mm nozzle, not the rounded source chord.
    const auto result = texture_mapping_join_line_width_corners(spans, 0.95, seam);
    require_printable_chain(result, spans);
    CHECK(result.joined_seams == 1);
    CHECK(result.chain_breaks == 0);
    CHECK(result.smoothed_corners == 0);
    REQUIRE(result.segments.front().source_segment_index == 0);
    REQUIRE(result.segments.back().source_segment_index + 1 == spans.size());
    const Point start = result.segments.front().start;
    const Point end = result.segments.back().end;
    CHECK(length_mm(start, Point(6673555, -1574386)) <= 2.0 * SCALING_FACTOR);
    CHECK(length_mm(first.shifted_a, start) == Approx(0.0090913780).margin(3.0 * SCALING_FACTOR));
    CHECK(length_mm(last.shifted_b, end) == Approx(0.0412018141).margin(3.0 * SCALING_FACTOR));
    CHECK(length_mm(start, end) == Approx(0.04).margin(3.0 * SCALING_FACTOR));
    CHECK(start != end);
    // Both ends are shortened along their own desired offset legs. They are
    // neither pulled back to the wide reference path nor bridged by extrusion.
    CHECK((start - first.shifted_a).cast<double>().dot(first_direction) > 0.0);
    CHECK((last.shifted_b - end).cast<double>().dot(last_direction) > 0.0);
    for (const auto &segment : result.segments)
        CHECK(segment.width_mm == Approx(0.32));
}

TEST_CASE("Ordinary open paths do not acquire implicit loop seam trimming",
          "[texture-mapping][line-width-geometry][line-width-seam]")
{
    SECTION("The recorded crossing can use ordinary cropping without implicit seam trimming") {
        const auto spans = recorded_obj_offset_seam();
        const auto legacy = texture_mapping_join_line_width_corners(spans, 0.95);
        require_printable_chain(legacy, spans);
        CHECK(legacy.joined_seams == 0);
        CHECK(legacy.chain_breaks > 0);
        CHECK(legacy.segments.front().start == spans.front().shifted_a);
        CHECK(legacy.segments.back().end == spans.back().shifted_b);
        for (const auto &segment : legacy.segments)
            CHECK(segment.width_mm == spans[segment.source_segment_index].width_mm);
        TextureMappingLineWidthSeamContext open;
        open.clip_length_mm = 0.04;
        const auto result = texture_mapping_join_line_width_corners(spans, 0.95, open);
        require_printable_chain(result, spans);
        require_same_seam_control_output(result, legacy);
    }
    SECTION("A printable open corner keeps both independent endpoints") {
        const auto spans = logged_uniform_corner();
        const auto legacy = texture_mapping_join_line_width_corners(spans, 0.95);
        require_printable_chain(legacy, spans);
        TextureMappingLineWidthSeamContext open;
        open.clip_length_mm = 0.04;
        const auto result = texture_mapping_join_line_width_corners(spans, 0.95, open);
        require_printable_chain(result, spans);
        require_same_seam_control_output(result, legacy);
        CHECK(result.segments.front().start == spans.front().shifted_a);
        CHECK(result.segments.back().end == spans.back().shifted_b);
    }
}

TEST_CASE("Explicit loop context leaves protected perimeter seam endpoints unchanged",
          "[texture-mapping][line-width-geometry][line-width-seam]")
{
    // The existing protected rectangular seam remains printable without seam
    // surgery. Supplying loop provenance must not shorten its protected legs.
    std::vector<Span> spans;
    append_sampled_edge(spans, Point(200000, 120000), Point(0, 120000), Point(0, -31500), 25, 0);
    append_sampled_edge(spans, Point(0, 120000), Point(0, 0), Point(31500, 0), 15, 1);
    append_sampled_edge(spans, Point(0, 0), Point(200000, 0), Point(0, 31500), 25, 2);
    append_sampled_edge(spans, Point(200000, 0), Point(200000, 116000), Point(-31500, 0), 15, 3);
    for (size_t i = 0; i < spans.size(); ++i) {
        if (i < 4 || i + 4 >= spans.size()) {
            spans[i].protected_segment = true;
            spans[i].width_mm = 0.95;
            spans[i].shifted_a = spans[i].source_a;
            spans[i].shifted_b = spans[i].source_b;
        }
    }
    const auto legacy = texture_mapping_join_line_width_corners(spans, 0.95);
    require_printable_chain(legacy, spans);
    TextureMappingLineWidthSeamContext seam;
    seam.complete_loop = true;
    seam.clip_length_mm = 0.04;
    const auto result = texture_mapping_join_line_width_corners(spans, 0.95, seam);
    require_printable_chain(result, spans);
    require_same_seam_control_output(result, legacy);
    require_protected_samples_unchanged(result, spans);
    CHECK(result.segments.front().start == spans.front().source_a);
    CHECK(result.segments.back().end == spans.back().source_b);
    CHECK(length_mm(result.segments.front().start, result.segments.back().end) == Approx(0.04));
}

TEST_CASE("Explicit seam repair propagates cancellation without changing desired spans",
          "[texture-mapping][line-width-geometry][line-width-seam]")
{
    const auto spans = recorded_obj_offset_seam();
    const auto before = spans;
    TextureMappingLineWidthSeamContext seam;
    seam.complete_loop = true;
    seam.clip_length_mm = 0.04;
    size_t calls = 0;
    struct Canceled : std::runtime_error { Canceled() : std::runtime_error("seam repair canceled") {} };
    CHECK_THROWS_AS(texture_mapping_join_line_width_corners(spans, 0.95, seam, [&] {
        if (++calls == 3) throw Canceled();
    }), Canceled);
    CHECK(calls == 3);
    REQUIRE(spans.size() == before.size());
    for (size_t i = 0; i < spans.size(); ++i) {
        CHECK(spans[i].source_a == before[i].source_a);
        CHECK(spans[i].source_b == before[i].source_b);
        CHECK(spans[i].shifted_a == before[i].shifted_a);
        CHECK(spans[i].shifted_b == before[i].shifted_b);
        CHECK(spans[i].width_mm == before[i].width_mm);
    }
}


TEST_CASE("Clipping the recorded seam tail can consume several same-edge samples",
          "[texture-mapping][line-width-geometry][line-width-seam]")
{
    auto spans = recorded_obj_offset_seam();
    const Span tail = spans.back();
    spans.pop_back();
    // Preserve the independent translation, source-edge ownership and width.
    // The 0.04 mm clip must pass over at least one complete 0.02 mm sample.
    Point previous = tail.source_a;
    for (size_t i = 1; i <= 4; ++i) {
        const double t = double(i) / 4.0;
        const Point next(
            coord_t(std::llround(tail.source_a.x() + (tail.source_b.x() - tail.source_a.x()) * t)),
            coord_t(std::llround(tail.source_a.y() + (tail.source_b.y() - tail.source_a.y()) * t)));
        spans.push_back(shifted_span(previous, next, tail.shifted_a - tail.source_a,
                                     tail.width_mm, tail.source_edge));
        previous = next;
    }
    REQUIRE(spans.back().source_b == tail.source_b);
    REQUIRE(spans.back().shifted_b == tail.shifted_b);
    REQUIRE(length_mm(spans.back().shifted_a, spans.back().shifted_b) < 0.04);
    TextureMappingLineWidthSeamContext seam;
    seam.complete_loop = true;
    seam.clip_length_mm = 0.04;
    const auto result = texture_mapping_join_line_width_corners(spans, 0.95, seam);
    require_printable_chain(result, spans);
    CHECK(result.joined_seams == 1);
    REQUIRE(result.segments.back().source_segment_index + 1 < spans.size());
    CHECK(result.removed_segments >= 1);
    CHECK(spans[result.segments.back().source_segment_index].source_edge == tail.source_edge);
    CHECK(length_mm(result.segments.front().start, result.segments.back().end) ==
          Approx(0.04).margin(3.0 * SCALING_FACTOR));
    CHECK(length_mm(result.segments.front().start, Point(6673555, -1574386)) <=
          3.0 * SCALING_FACTOR);
    for (const auto &segment : result.segments)
        CHECK(segment.width_mm == Approx(0.32));
}

TEST_CASE("Explicit seam clipping preserves unequal-width and protected endpoint contracts",
          "[texture-mapping][line-width-geometry][line-width-seam]")
{
    auto spans = recorded_obj_offset_seam();
    TextureMappingLineWidthSeamContext seam;
    seam.complete_loop = true;
    seam.clip_length_mm = 0.04;
    SECTION("Different endpoint widths do not opt into a common seam") {
        spans.back().width_mm = 0.55;
    }
    SECTION("A protected desired endpoint cannot be shortened by seam provenance") {
        // Generic protected geometry is frozen as supplied. Do not invoke the
        // production source/ref-width preparation or reinterpret its start.
        spans.back().protected_segment = true;
    }
    SECTION("A zero clip length retains the original open-path contract") {
        seam.clip_length_mm = 0.0;
    }
    const auto legacy = texture_mapping_join_line_width_corners(spans, 0.95);
    const auto result = texture_mapping_join_line_width_corners(spans, 0.95, seam);
    require_same_seam_control_output(result, legacy);
    CHECK(result.joined_seams == 0);
    if (result.valid) {
        require_printable_chain(result, spans);
        CHECK(result.segments.front().start == legacy.segments.front().start);
        CHECK(result.segments.back().end == legacy.segments.back().end);
        if (spans.back().protected_segment)
            require_protected_samples_unchanged(result, spans);
    }
}


namespace {

// Full production capture: imported tinker.obj, internal layer 834/path 3.
// Every source coordinate, independent integer displacement and source-edge
// mapping is measured. Retaining all 214 samples reproduces the 35 accepted
// miters and the 0.000878 mm seam remnant, without re-estimating any normal.
std::vector<Span> recorded_obj_short_seam_fragment()
{
    const CapturedCornerSample samples[] = {
        {7381985, -2092058, 7382237, -2093939, 31221, 4183, 0.32000000476837154, 0},
        {7382237, -2093939, 7381703, -2100946, 31409, -2394, 0.32000000476837154, 1},
        {7381703, -2100946, 7381169, -2107952, 31409, -2394, 0.32000000476837154, 1},
        {7381169, -2107952, 7380634, -2114959, 31409, -2398, 0.32000000476837154, 1},
        {7380634, -2114959, 7380100, -2121965, 31409, -2394, 0.32000000476837154, 1},
        {7380100, -2121965, 7380877, -2128192, 31258, 3900, 0.32000000476837154, 2},
        {7380877, -2128192, 7381654, -2134419, 31258, 3900, 0.32000000476837154, 2},
        {7381654, -2134419, 7382431, -2140646, 31258, 3900, 0.32000000476837154, 2},
        {7382431, -2140646, 7383208, -2146873, 31258, 3900, 0.32000000476837154, 2},
        {7383208, -2146873, 7384725, -2152995, 30575, 7576, 0.32000000476837154, 3},
        {7384725, -2152995, 7386242, -2159118, 30576, 7575, 0.32000000476837154, 3},
        {7386242, -2159118, 7387758, -2165240, 30576, 7572, 0.32000000476837154, 3},
        {7387758, -2165240, 7389275, -2171362, 30575, 7576, 0.32000000476837154, 3},
        {7389275, -2171362, 7391496, -2177493, 29617, 10729, 0.32000000476837154, 4},
        {7391496, -2177493, 7393716, -2183623, 29618, 10726, 0.32000000476837154, 4},
        {7393716, -2183623, 7395937, -2189754, 29617, 10729, 0.32000000476837154, 4},
        {7395937, -2189754, 7398157, -2195884, 29618, 10726, 0.32000000476837154, 4},
        {7398157, -2195884, 7401066, -2201362, 27821, 14774, 0.32000000476837154, 5},
        {7401066, -2201362, 7403975, -2206839, 27820, 14776, 0.32000000476837154, 5},
        {7403975, -2206839, 7406883, -2212317, 27823, 14770, 0.32000000476837154, 5},
        {7406883, -2212317, 7409792, -2217794, 27820, 14776, 0.32000000476837154, 5},
        {7409792, -2217794, 7414552, -2224140, 25199, 18901, 0.32000000476837154, 6},
        {7414552, -2224140, 7419311, -2230486, 25201, 18899, 0.32000000476837154, 6},
        {7419311, -2230486, 7424071, -2236831, 25198, 18903, 0.32000000476837154, 6},
        {7424071, -2236831, 7428830, -2243177, 25201, 18899, 0.32000000476837154, 6},
        {7428830, -2243177, 7433502, -2248041, 22718, 21821, 0.32000000476837154, 7},
        {7433502, -2248041, 7438173, -2252905, 22720, 21819, 0.32000000476837154, 7},
        {7438173, -2252905, 7442845, -2257769, 22718, 21821, 0.32000000476837154, 7},
        {7442845, -2257769, 7447517, -2262633, 22718, 21821, 0.32000000476837154, 7},
        {7447517, -2262633, 7452188, -2267497, 22720, 21819, 0.32000000476837154, 7},
        {7452188, -2267497, 7456860, -2272361, 22718, 21821, 0.32000000476837154, 7},
        {7456860, -2272361, 7461683, -2276428, 20306, 24081, 0.32000000476837154, 8},
        {7461683, -2276428, 7466506, -2280494, 20303, 24084, 0.32000000476837154, 8},
        {7466506, -2280494, 7471329, -2284561, 20306, 24081, 0.32000000476837154, 8},
        {7471329, -2284561, 7477111, -2288169, 16676, 26724, 0.32000000476837154, 9},
        {7477111, -2288169, 7482893, -2291778, 16679, 26722, 0.32000000476837154, 9},
        {7482893, -2291778, 7488675, -2295386, 16676, 26724, 0.32000000476837154, 9},
        {7488675, -2295386, 7494457, -2298994, 16676, 26724, 0.32000000476837154, 9},
        {7494457, -2298994, 7501285, -2302273, 13636, 28395, 0.32000000476837154, 10},
        {7501285, -2302273, 7508113, -2305552, 13636, 28395, 0.32000000476837154, 10},
        {7508113, -2305552, 7514941, -2308831, 13636, 28395, 0.32000000476837154, 10},
        {7514941, -2308831, 7521770, -2312111, 13638, 28395, 0.32000000476837154, 10},
        {7521770, -2312111, 7528598, -2315390, 13636, 28395, 0.32000000476837154, 10},
        {7528598, -2315390, 7535426, -2318669, 13636, 28395, 0.32000000476837154, 10},
        {7535426, -2318669, 7542254, -2321948, 13636, 28395, 0.32000000476837154, 10},
        {7542254, -2321948, 7549442, -2323540, 6812, 30755, 0.32000000476837154, 11},
        {7549442, -2323540, 7556630, -2325132, 6812, 30755, 0.32000000476837154, 11},
        {7556630, -2325132, 7563818, -2326724, 6812, 30755, 0.32000000476837154, 11},
        {7563818, -2326724, 7571006, -2328316, 6812, 30755, 0.32000000476837154, 11},
        {7571006, -2328316, 7578195, -2329908, 6811, 30755, 0.32000000476837154, 11},
        {7578195, -2329908, 7585383, -2331499, 6807, 30756, 0.32000000476837154, 11},
        {7585383, -2331499, 7592571, -2333091, 6812, 30755, 0.32000000476837154, 11},
        {7592571, -2333091, 7599759, -2334683, 6812, 30755, 0.32000000476837154, 11},
        {7599759, -2334683, 7606947, -2336275, 6812, 30755, 0.32000000476837154, 11},
        {7606947, -2336275, 7614135, -2337867, 6812, 30755, 0.32000000476837154, 11},
        {7614135, -2337867, 7620692, -2338265, 1908, 31442, 0.32000000476837154, 12},
        {7620692, -2338265, 7627249, -2338663, 1908, 31442, 0.32000000476837154, 12},
        {7627249, -2338663, 7633806, -2339060, 1904, 31442, 0.32000000476837154, 12},
        {7633806, -2339060, 7640363, -2339458, 1908, 31442, 0.32000000476837154, 12},
        {7640363, -2339458, 7647626, -2339206, -1092, 31481, 0.32000000476837154, 13},
        {7647626, -2339206, 7654889, -2338954, -1092, 31481, 0.32000000476837154, 13},
        {7654889, -2338954, 7662152, -2338702, -1092, 31481, 0.32000000476837154, 13},
        {7662152, -2338702, 7669415, -2338449, -1097, 31481, 0.32000000476837154, 13},
        {7669415, -2338449, 7676678, -2338197, -1092, 31481, 0.32000000476837154, 13},
        {7676678, -2338197, 7683941, -2337945, -1092, 31481, 0.32000000476837154, 13},
        {7683941, -2337945, 7691070, -2336703, -5406, 31033, 0.32000000476837154, 14},
        {7691070, -2336703, 7698200, -2335461, -5406, 31033, 0.32000000476837154, 14},
        {7698200, -2335461, 7705329, -2334219, -5406, 31033, 0.32000000476837154, 14},
        {7705329, -2334219, 7712458, -2332977, -5406, 31033, 0.32000000476837154, 14},
        {7712458, -2332977, 7719588, -2331735, -5406, 31033, 0.32000000476837154, 14},
        {7719588, -2331735, 7726717, -2330493, -5406, 31033, 0.32000000476837154, 14},
        {7726717, -2330493, 7733846, -2329251, -5406, 31033, 0.32000000476837154, 14},
        {7733846, -2329251, 7740976, -2328009, -5406, 31033, 0.32000000476837154, 14},
        {7740976, -2328009, 7748105, -2326767, -5406, 31033, 0.32000000476837154, 14},
        {7748105, -2326767, 7754826, -2323634, -13309, 28550, 0.32000000476837154, 15},
        {7754826, -2323634, 7761546, -2320501, -13310, 28550, 0.32000000476837154, 15},
        {7761546, -2320501, 7768267, -2317367, -13312, 28549, 0.32000000476837154, 15},
        {7768267, -2317367, 7774987, -2314234, -13310, 28550, 0.32000000476837154, 15},
        {7774987, -2314234, 7781708, -2311101, -13309, 28550, 0.32000000476837154, 15},
        {7781708, -2311101, 7787072, -2307030, -19043, 25092, 0.32000000476837154, 16},
        {7787072, -2307030, 7792435, -2302959, -19046, 25090, 0.32000000476837154, 16},
        {7792435, -2302959, 7797799, -2298888, -19043, 25092, 0.32000000476837154, 16},
        {7797799, -2298888, 7803163, -2294816, -19046, 25090, 0.32000000476837154, 16},
        {7803163, -2294816, 7808526, -2290745, -19046, 25090, 0.32000000476837154, 16},
        {7808526, -2290745, 7813890, -2286674, -19043, 25092, 0.32000000476837154, 16},
        {7813890, -2286674, 7818176, -2280761, -25505, 18487, 0.32000000476837154, 17},
        {7818176, -2280761, 7822463, -2274849, -25501, 18492, 0.32000000476837154, 17},
        {7822463, -2274849, 7826749, -2268936, -25505, 18487, 0.32000000476837154, 17},
        {7826749, -2268936, 7831035, -2263023, -25505, 18487, 0.32000000476837154, 17},
        {7831035, -2263023, 7835322, -2257111, -25501, 18492, 0.32000000476837154, 17},
        {7835322, -2257111, 7839608, -2251198, -25505, 18487, 0.32000000476837154, 17},
        {7839608, -2251198, 7842584, -2244275, -28939, 12440, 0.32000000476837154, 18},
        {7842584, -2244275, 7845561, -2237351, -28939, 12442, 0.32000000476837154, 18},
        {7845561, -2237351, 7848537, -2230428, -28939, 12440, 0.32000000476837154, 18},
        {7848537, -2230428, 7851513, -2223504, -28940, 12439, 0.32000000476837154, 18},
        {7851513, -2223504, 7854489, -2216581, -28939, 12440, 0.32000000476837154, 18},
        {7854489, -2216581, 7857466, -2209657, -28939, 12442, 0.32000000476837154, 18},
        {7857466, -2209657, 7860442, -2202734, -28939, 12440, 0.32000000476837154, 18},
        {7860442, -2202734, 7861892, -2195810, -30831, 6457, 0.32000000476837154, 19},
        {7861892, -2195810, 7863343, -2188885, -30830, 6460, 0.32000000476837154, 19},
        {7863343, -2188885, 7864793, -2181961, -30831, 6457, 0.32000000476837154, 19},
        {7864793, -2181961, 7866243, -2175036, -30831, 6456, 0.32000000476837154, 19},
        {7866243, -2175036, 7867243, -2167391, -31234, 4086, 0.32000000476837154, 20},
        {7867243, -2167391, 7868242, -2159745, -31235, 4081, 0.32000000476837154, 20},
        {7868242, -2159745, 7869242, -2152100, -31234, 4086, 0.32000000476837154, 20},
        {7869242, -2152100, 7870241, -2144454, -31235, 4081, 0.32000000476837154, 20},
        {7870241, -2144454, 7871241, -2136809, -31234, 4086, 0.32000000476837154, 20},
        {7871241, -2136809, 7870751, -2129810, -31423, -2200, 0.32000000476837154, 21},
        {7870751, -2129810, 7870261, -2122811, -31423, -2200, 0.32000000476837154, 21},
        {7870261, -2122811, 7869771, -2115812, -31423, -2200, 0.32000000476837154, 21},
        {7869771, -2115812, 7869281, -2108813, -31423, -2200, 0.32000000476837154, 21},
        {7869281, -2108813, 7868790, -2101814, -31423, -2204, 0.32000000476837154, 21},
        {7868790, -2101814, 7868300, -2094815, -31423, -2200, 0.32000000476837154, 21},
        {7868300, -2094815, 7867810, -2087816, -31423, -2200, 0.32000000476837154, 21},
        {7867810, -2087816, 7867320, -2080817, -31423, -2200, 0.32000000476837154, 21},
        {7867320, -2080817, 7865754, -2073522, -30798, -6611, 0.32000000476837154, 22},
        {7865754, -2073522, 7864188, -2066227, -30798, -6611, 0.32000000476837154, 22},
        {7864188, -2066227, 7862622, -2058932, -30798, -6611, 0.32000000476837154, 22},
        {7862622, -2058932, 7861056, -2051636, -30799, -6611, 0.32000000476837154, 22},
        {7861056, -2051636, 7859490, -2044341, -30798, -6611, 0.32000000476837154, 22},
        {7859490, -2044341, 7857924, -2037046, -30798, -6611, 0.32000000476837154, 22},
        {7857924, -2037046, 7855250, -2029909, -29498, -11052, 0.32000000476837154, 23},
        {7855250, -2029909, 7852576, -2022771, -29498, -11050, 0.32000000476837154, 23},
        {7852576, -2022771, 7849902, -2015634, -29498, -11052, 0.32000000476837154, 23},
        {7849902, -2015634, 7847228, -2008497, -29498, -11052, 0.32000000476837154, 23},
        {7847228, -2008497, 7844554, -2001359, -29498, -11050, 0.32000000476837154, 23},
        {7844554, -2001359, 7841880, -1994222, -29498, -11052, 0.32000000476837154, 23},
        {7841880, -1994222, 7838722, -1987787, -28278, -13878, 0.32000000476837154, 24},
        {7838722, -1987787, 7835564, -1981351, -28279, -13876, 0.32000000476837154, 24},
        {7835564, -1981351, 7832405, -1974916, -28277, -13881, 0.32000000476837154, 24},
        {7832405, -1974916, 7829247, -1968480, -28279, -13876, 0.32000000476837154, 24},
        {7829247, -1968480, 7825144, -1961950, -26672, -16759, 0.32000000476837154, 25},
        {7825144, -1961950, 7821040, -1955421, -26669, -16764, 0.32000000476837154, 25},
        {7821040, -1955421, 7816937, -1948891, -26672, -16759, 0.32000000476837154, 25},
        {7816937, -1948891, 7812833, -1942361, -26670, -16762, 0.32000000476837154, 25},
        {7812833, -1942361, 7807976, -1936650, -23996, -20407, 0.32000000476837154, 26},
        {7807976, -1936650, 7803119, -1930940, -23994, -20409, 0.32000000476837154, 26},
        {7803119, -1930940, 7798262, -1925229, -23996, -20407, 0.32000000476837154, 26},
        {7798262, -1925229, 7793404, -1919518, -23994, -20410, 0.32000000476837154, 26},
        {7793404, -1919518, 7788547, -1913807, -23996, -20407, 0.32000000476837154, 26},
        {7788547, -1913807, 7783690, -1908097, -23994, -20409, 0.32000000476837154, 26},
        {7783690, -1908097, 7778833, -1902386, -23996, -20407, 0.32000000476837154, 26},
        {7778833, -1902386, 7772461, -1897646, -18801, -25274, 0.32000000476837154, 27},
        {7772461, -1897646, 7766088, -1892907, -18796, -25277, 0.32000000476837154, 27},
        {7766088, -1892907, 7759716, -1888167, -18801, -25274, 0.32000000476837154, 27},
        {7759716, -1888167, 7753344, -1883428, -18798, -25276, 0.32000000476837154, 27},
        {7753344, -1883428, 7746972, -1878688, -18801, -25274, 0.32000000476837154, 27},
        {7746972, -1878688, 7740599, -1873949, -18796, -25277, 0.32000000476837154, 27},
        {7740599, -1873949, 7734227, -1869209, -18801, -25274, 0.32000000476837154, 27},
        {7734227, -1869209, 7727188, -1866394, -11697, -29248, 0.32000000476837154, 28},
        {7727188, -1866394, 7720148, -1863578, -11699, -29247, 0.32000000476837154, 28},
        {7720148, -1863578, 7713109, -1860763, -11697, -29248, 0.32000000476837154, 28},
        {7713109, -1860763, 7706069, -1857947, -11699, -29247, 0.32000000476837154, 28},
        {7706069, -1857947, 7699030, -1855132, -11697, -29248, 0.32000000476837154, 28},
        {7699030, -1855132, 7691990, -1852316, -11699, -29247, 0.32000000476837154, 28},
        {7691990, -1852316, 7684612, -1851022, -5442, -31026, 0.32000000476837154, 29},
        {7684612, -1851022, 7677234, -1849728, -5442, -31026, 0.32000000476837154, 29},
        {7677234, -1849728, 7669857, -1848435, -5438, -31027, 0.32000000476837154, 29},
        {7669857, -1848435, 7662479, -1847141, -5442, -31026, 0.32000000476837154, 29},
        {7662479, -1847141, 7655101, -1845847, -5442, -31026, 0.32000000476837154, 29},
        {7655101, -1845847, 7647743, -1846784, 3979, -31248, 0.32000000476837154, 30},
        {7647743, -1846784, 7640385, -1847722, 3983, -31247, 0.32000000476837154, 30},
        {7640385, -1847722, 7633027, -1848659, 3979, -31248, 0.32000000476837154, 30},
        {7633027, -1848659, 7625669, -1849597, 3983, -31247, 0.32000000476837154, 30},
        {7625669, -1849597, 7618311, -1850534, 3979, -31248, 0.32000000476837154, 30},
        {7618311, -1850534, 7611492, -1852731, 9660, -29982, 0.32000000476837154, 31},
        {7611492, -1852731, 7604674, -1854928, 9661, -29982, 0.32000000476837154, 31},
        {7604674, -1854928, 7597855, -1857125, 9660, -29982, 0.32000000476837154, 31},
        {7597855, -1857125, 7591036, -1859322, 9660, -29982, 0.32000000476837154, 31},
        {7591036, -1859322, 7584218, -1861518, 9657, -29983, 0.32000000476837154, 31},
        {7584218, -1861518, 7577399, -1863715, 9660, -29982, 0.32000000476837154, 31},
        {7577399, -1863715, 7570580, -1865912, 9660, -29982, 0.32000000476837154, 31},
        {7570580, -1865912, 7563762, -1868109, 9661, -29982, 0.32000000476837154, 31},
        {7563762, -1868109, 7556943, -1870306, 9660, -29982, 0.32000000476837154, 31},
        {7556943, -1870306, 7550484, -1874181, 16205, -27012, 0.32000000476837154, 32},
        {7550484, -1874181, 7544024, -1878057, 16207, -27011, 0.32000000476837154, 32},
        {7544024, -1878057, 7537565, -1881932, 16205, -27012, 0.32000000476837154, 32},
        {7537565, -1881932, 7531106, -1885807, 16205, -27012, 0.32000000476837154, 32},
        {7531106, -1885807, 7524647, -1889682, 16205, -27012, 0.32000000476837154, 32},
        {7524647, -1889682, 7518187, -1893558, 16207, -27011, 0.32000000476837154, 32},
        {7518187, -1893558, 7511728, -1897433, 16205, -27012, 0.32000000476837154, 32},
        {7511728, -1897433, 7505269, -1901308, 16205, -27012, 0.32000000476837154, 32},
        {7505269, -1901308, 7498810, -1905183, 16205, -27012, 0.32000000476837154, 32},
        {7498810, -1905183, 7492350, -1909059, 16207, -27011, 0.32000000476837154, 32},
        {7492350, -1909059, 7485891, -1912934, 16205, -27012, 0.32000000476837154, 32},
        {7485891, -1912934, 7480744, -1917924, 21926, -22616, 0.32000000476837154, 33},
        {7480744, -1917924, 7475597, -1922913, 21924, -22618, 0.32000000476837154, 33},
        {7475597, -1922913, 7470450, -1927903, 21926, -22616, 0.32000000476837154, 33},
        {7470450, -1927903, 7465303, -1932892, 21924, -22618, 0.32000000476837154, 33},
        {7465303, -1932892, 7460156, -1937882, 21926, -22616, 0.32000000476837154, 33},
        {7460156, -1937882, 7455009, -1942871, 21924, -22618, 0.32000000476837154, 33},
        {7455009, -1942871, 7449862, -1947861, 21926, -22616, 0.32000000476837154, 33},
        {7449862, -1947861, 7444715, -1952850, 21924, -22618, 0.32000000476837154, 33},
        {7444715, -1952850, 7439568, -1957840, 21926, -22616, 0.32000000476837154, 33},
        {7439568, -1957840, 7435596, -1964101, 26599, -16874, 0.32000000476837154, 34},
        {7435596, -1964101, 7431625, -1970361, 26600, -16873, 0.32000000476837154, 34},
        {7431625, -1970361, 7427653, -1976622, 26599, -16874, 0.32000000476837154, 34},
        {7427653, -1976622, 7423682, -1982882, 26600, -16873, 0.32000000476837154, 34},
        {7423682, -1982882, 7419710, -1989143, 26599, -16874, 0.32000000476837154, 34},
        {7419710, -1989143, 7415738, -1995403, 26598, -16876, 0.32000000476837154, 34},
        {7415738, -1995403, 7411767, -2001664, 26601, -16871, 0.32000000476837154, 34},
        {7411767, -2001664, 7407795, -2007924, 26598, -16876, 0.32000000476837154, 34},
        {7407795, -2007924, 7403824, -2014185, 26601, -16871, 0.32000000476837154, 34},
        {7403824, -2014185, 7399852, -2020445, 26598, -16876, 0.32000000476837154, 34},
        {7399852, -2020445, 7397885, -2027098, 30207, -8931, 0.32000000476837154, 35},
        {7397885, -2027098, 7395918, -2033750, 30207, -8932, 0.32000000476837154, 35},
        {7395918, -2033750, 7393951, -2040403, 30207, -8931, 0.32000000476837154, 35},
        {7393951, -2040403, 7391984, -2047056, 30207, -8931, 0.32000000476837154, 35},
        {7391984, -2047056, 7390017, -2053708, 30207, -8932, 0.32000000476837154, 35},
        {7390017, -2053708, 7388050, -2060361, 30207, -8931, 0.32000000476837154, 35},
        {7388050, -2060361, 7386722, -2067303, 30939, -5919, 0.32000000476837154, 36},
        {7386722, -2067303, 7385393, -2074245, 30938, -5923, 0.32000000476837154, 36},
        {7385393, -2074245, 7384065, -2081187, 30939, -5919, 0.32000000476837154, 36},
        {7384065, -2081187, 7382736, -2088129, 30938, -5923, 0.32000000476837154, 36},
    };
    auto spans = captured_corner(samples);
    for (auto &span : spans)
        span.protection_prepared = true;
    return spans;
}

} // namespace

TEST_CASE("A sub-resolution seam remnant can be consumed without losing the recorded target miters",
          "[texture-mapping][line-width-geometry][line-width-seam][line-width-short-seam]")
{
    const auto spans = recorded_obj_short_seam_fragment();
    REQUIRE(spans.size() == 214);
    const double reference_width = 0.949999988079071;
    const Point intersection(7413885, -2092948);
    const Point retained_corner(7413897, -2093035);
    const Point clipped_tail(7414621, -2089106);
    REQUIRE(length_mm(spans.front().source_a, spans.front().source_b) > 0.002);
    REQUIRE(length_mm(intersection, retained_corner) < 0.002);
    CHECK(length_mm(intersection, retained_corner) == Approx(0.0008782369).margin(1e-10));

    TextureMappingLineWidthSeamContext seam;
    seam.complete_loop = true;
    seam.clip_length_mm = 0.04;
    const auto result = texture_mapping_join_line_width_corners(spans, reference_width, seam);
    require_printable_chain(result, spans);
    CHECK(result.joined_seams == 1);
    CHECK(result.chain_breaks == 0);
    CHECK(result.smoothed_corners == 0);
    CHECK(result.joined_corners == 35);
    CHECK(result.removed_segments == 1);
    REQUIRE(result.segments.size() + 1 == spans.size());
    CHECK(std::none_of(result.segments.begin(), result.segments.end(), [](const auto &segment) {
        return segment.source_segment_index == 0;
    }));
    REQUIRE(result.segments.front().source_segment_index == 1);
    REQUIRE(result.segments.back().source_segment_index == 213);
    CHECK(result.segments.front().start == retained_corner);
    CHECK(result.segments.front().end == Point(7413112, -2103340));
    CHECK(result.segments.back().start == Point(7415004, -2087108));
    CHECK(result.segments.back().end == clipped_tail);
    CHECK(length_mm(result.segments.front().start, result.segments.front().end) ==
          Approx(0.1033485607).margin(2.0 * SCALING_FACTOR));
    CHECK(length_mm(result.segments.back().start, result.segments.back().end) ==
          Approx(0.0203437779).margin(2.0 * SCALING_FACTOR));
    // The deliberate gap follows the two legs through their intersection.
    // Its chord is slightly shorter; do not mistake that for a missing clip.
    CHECK(length_mm(retained_corner, intersection) + length_mm(intersection, clipped_tail) ==
          Approx(0.04).margin(2.0 * SCALING_FACTOR));
    CHECK(length_mm(retained_corner, clipped_tail) == Approx(0.0399514918).margin(2.0 * SCALING_FACTOR));
    for (const auto &segment : result.segments)
        CHECK(segment.width_mm == Approx(0.32000000476837154));

    // These five interior corners were already correct in the failed helper
    // candidate. Seam recovery must retain those real miter coordinates and
    // widths instead of falling back to the reference-width caller chain.
    struct GoldenMiter { size_t source; Point start, end; };
    const GoldenMiter golden[] = {
        {74, Point(7738585, -2296451), Point(7741517, -2295084)},
        {85, Point(7791125, -2264407), Point(7792673, -2262271)},
        {149, Point(7718720, -1896933), Point(7715490, -1895641)},
        {160, Point(7654355, -1877697), Point(7651724, -1878032)},
        {204, Point(7428809, -2033602), Point(7428092, -2036030)},
    };
    for (const auto &expected : golden) {
        const auto &actual = output_for_source(result, expected.source);
        CHECK(actual.start == expected.start);
        CHECK(actual.end == expected.end);
        CHECK(actual.width_mm == Approx(0.32000000476837154));
        CHECK_FALSE(actual.starts_new_chain);
    }
}

TEST_CASE("Short seam consumption respects protected geometry colors and the remaining clip budget",
          "[texture-mapping][line-width-geometry][line-width-seam][line-width-short-seam]")
{
    auto spans = recorded_obj_short_seam_fragment();
    TextureMappingLineWidthSeamContext seam;
    seam.complete_loop = true;
    seam.clip_length_mm = 0.04;
    SECTION("A protected first sample retains its generic desired geometry") {
        spans.front().protected_segment = true;
        spans.front().protection_prepared = false;
    }
    SECTION("A protected retained neighbor is not consumed or reinterpreted") {
        spans[1].protected_segment = true;
        spans[1].protection_prepared = false;
    }
    SECTION("Consuming the first fragment cannot cross into another target width") {
        // Both seam ends still have the original .32 width. The proposed new
        // first sample has a different color width, so it is outside the window.
        spans[1].width_mm = 0.55;
    }
    SECTION("The consumed forward arc cannot exhaust the deliberate gap") {
        seam.clip_length_mm = 0.0005; // Less than the captured 0.000878 mm remnant.
    }
    const auto legacy = texture_mapping_join_line_width_corners(spans, 0.949999988079071);
    const auto result = texture_mapping_join_line_width_corners(spans, 0.949999988079071, seam);
    require_same_seam_control_output(result, legacy);
    CHECK(result.joined_seams == 0);
    if (result.valid) {
        require_printable_chain(result, spans);
        require_protected_samples_unchanged(result, spans);
        CHECK(result.segments.front().source_segment_index == 0);
        CHECK(result.segments.front().start == spans.front().shifted_a);
        CHECK(result.segments.back().end == spans.back().shifted_b);
    }
}


namespace {

// Full layer 1193/path 2 capture from tinker.obj. The source is simple and
// every target width is .32 mm. At phase zero, consuming the short first
// remnant leaves a new .000141 mm tail: both seam ends must be solved together.
std::vector<Span> recorded_obj_joint_phase_seam()
{
    const CapturedCornerSample samples[] = {
        {4703178, -2726063, 4696208, -2728053, 8648, -30290, 0.32000000476837154, 0},
        {4696208, -2728053, 4689239, -2730042, 8645, -30290, 0.32000000476837154, 0},
        {4689239, -2730042, 4682269, -2732032, 8648, -30290, 0.32000000476837154, 0},
        {4682269, -2732032, 4675299, -2734021, 8644, -30291, 0.32000000476837154, 0},
        {4675299, -2734021, 4668330, -2736011, 8649, -30289, 0.32000000476837154, 0},
        {4668330, -2736011, 4661360, -2738000, 8644, -30291, 0.32000000476837154, 0},
        {4661360, -2738000, 4654390, -2739990, 8648, -30290, 0.32000000476837154, 0},
        {4654390, -2739990, 4647421, -2741979, 8645, -30290, 0.32000000476837154, 0},
        {4647421, -2741979, 4640451, -2743969, 8648, -30290, 0.32000000476837154, 0},
        {4640451, -2743969, 4634608, -2748498, 19298, -24897, 0.32000000476837154, 1},
        {4634608, -2748498, 4628765, -2753027, 19298, -24897, 0.32000000476837154, 1},
        {4628765, -2753027, 4622922, -2757555, 19295, -24899, 0.32000000476837154, 1},
        {4622922, -2757555, 4617079, -2762084, 19298, -24897, 0.32000000476837154, 1},
        {4617079, -2762084, 4611236, -2766613, 19298, -24897, 0.32000000476837154, 1},
        {4611236, -2766613, 4605392, -2771142, 19296, -24898, 0.32000000476837154, 1},
        {4605392, -2771142, 4599549, -2775671, 19298, -24897, 0.32000000476837154, 1},
        {4599549, -2775671, 4593706, -2780200, 19298, -24897, 0.32000000476837154, 1},
        {4593706, -2780200, 4587863, -2784728, 19295, -24899, 0.32000000476837154, 1},
        {4587863, -2784728, 4582020, -2789257, 19298, -24897, 0.32000000476837154, 1},
        {4582020, -2789257, 4576177, -2793786, 19298, -24897, 0.32000000476837154, 1},
        {4576177, -2793786, 4572020, -2799477, 25437, -18580, 0.32000000476837154, 2},
        {4572020, -2799477, 4567863, -2805169, 25438, -18578, 0.32000000476837154, 2},
        {4567863, -2805169, 4563706, -2810860, 25437, -18580, 0.32000000476837154, 2},
        {4563706, -2810860, 4559550, -2816551, 25439, -18577, 0.32000000476837154, 2},
        {4559550, -2816551, 4555393, -2822242, 25437, -18580, 0.32000000476837154, 2},
        {4555393, -2822242, 4551236, -2827934, 25438, -18578, 0.32000000476837154, 2},
        {4551236, -2827934, 4547079, -2833625, 25437, -18580, 0.32000000476837154, 2},
        {4547079, -2833625, 4540167, -2837585, 15659, -27332, 0.32000000476837154, 3},
        {4540167, -2837585, 4533255, -2841545, 15659, -27332, 0.32000000476837154, 3},
        {4533255, -2841545, 4526344, -2845505, 15661, -27331, 0.32000000476837154, 3},
        {4526344, -2845505, 4519432, -2849464, 15656, -27334, 0.32000000476837154, 3},
        {4519432, -2849464, 4512520, -2853424, 15659, -27332, 0.32000000476837154, 3},
        {4512520, -2853424, 4505608, -2857384, 15659, -27332, 0.32000000476837154, 3},
        {4505608, -2857384, 4499918, -2862129, 20174, -24192, 0.32000000476837154, 4},
        {4499918, -2862129, 4494228, -2866873, 20172, -24194, 0.32000000476837154, 4},
        {4494228, -2866873, 4488539, -2871618, 20176, -24190, 0.32000000476837154, 4},
        {4488539, -2871618, 4482849, -2876362, 20172, -24194, 0.32000000476837154, 4},
        {4482849, -2876362, 4477159, -2881107, 20174, -24192, 0.32000000476837154, 4},
        {4477159, -2881107, 4471469, -2885852, 20174, -24192, 0.32000000476837154, 4},
        {4471469, -2885852, 4465779, -2890596, 20172, -24194, 0.32000000476837154, 4},
        {4465779, -2890596, 4460090, -2895341, 20176, -24190, 0.32000000476837154, 4},
        {4460090, -2895341, 4454400, -2900085, 20172, -24194, 0.32000000476837154, 4},
        {4454400, -2900085, 4448710, -2904830, 20174, -24192, 0.32000000476837154, 4},
        {4448710, -2904830, 4443593, -2910958, 24179, -20190, 0.32000000476837154, 5},
        {4443593, -2910958, 4438476, -2917086, 24179, -20190, 0.32000000476837154, 5},
        {4438476, -2917086, 4433359, -2923214, 24179, -20190, 0.32000000476837154, 5},
        {4433359, -2923214, 4428242, -2929342, 24179, -20190, 0.32000000476837154, 5},
        {4428242, -2929342, 4423125, -2935470, 24179, -20190, 0.32000000476837154, 5},
        {4423125, -2935470, 4418007, -2941597, 24175, -20194, 0.32000000476837154, 5},
        {4418007, -2941597, 4412890, -2947725, 24179, -20190, 0.32000000476837154, 5},
        {4412890, -2947725, 4407773, -2953853, 24179, -20190, 0.32000000476837154, 5},
        {4407773, -2953853, 4402656, -2959981, 24179, -20190, 0.32000000476837154, 5},
        {4402656, -2959981, 4397539, -2966109, 24179, -20190, 0.32000000476837154, 5},
        {4397539, -2966109, 4393780, -2972765, 27428, -15490, 0.32000000476837154, 6},
        {4393780, -2972765, 4390022, -2979422, 27431, -15485, 0.32000000476837154, 6},
        {4390022, -2979422, 4386263, -2986078, 27428, -15490, 0.32000000476837154, 6},
        {4386263, -2986078, 4382505, -2992734, 27430, -15487, 0.32000000476837154, 6},
        {4382505, -2992734, 4378746, -2999391, 27429, -15488, 0.32000000476837154, 6},
        {4378746, -2999391, 4374988, -3006047, 27430, -15487, 0.32000000476837154, 6},
        {4374988, -3006047, 4371229, -3012704, 27429, -15488, 0.32000000476837154, 6},
        {4371229, -3012704, 4367471, -3019360, 27430, -15487, 0.32000000476837154, 6},
        {4367471, -3019360, 4363712, -3026016, 27428, -15490, 0.32000000476837154, 6},
        {4363712, -3026016, 4359954, -3032673, 27431, -15485, 0.32000000476837154, 6},
        {4359954, -3032673, 4356195, -3039329, 27428, -15490, 0.32000000476837154, 6},
        {4356195, -3039329, 4353674, -3046745, 29824, -10138, 0.32000000476837154, 7},
        {4353674, -3046745, 4351153, -3054161, 29824, -10138, 0.32000000476837154, 7},
        {4351153, -3054161, 4348633, -3061576, 29825, -10136, 0.32000000476837154, 7},
        {4348633, -3061576, 4346112, -3068992, 29824, -10138, 0.32000000476837154, 7},
        {4346112, -3068992, 4343591, -3076408, 29824, -10138, 0.32000000476837154, 7},
        {4343591, -3076408, 4341070, -3083824, 29824, -10138, 0.32000000476837154, 7},
        {4341070, -3083824, 4338549, -3091240, 29824, -10138, 0.32000000476837154, 7},
        {4338549, -3091240, 4336028, -3098656, 29824, -10138, 0.32000000476837154, 7},
        {4336028, -3098656, 4333508, -3106071, 29825, -10136, 0.32000000476837154, 7},
        {4333508, -3106071, 4330987, -3113487, 29824, -10138, 0.32000000476837154, 7},
        {4330987, -3113487, 4328466, -3120903, 29824, -10138, 0.32000000476837154, 7},
        {4328466, -3120903, 4327370, -3128613, 31186, -4433, 0.32000000476837154, 8},
        {4327370, -3128613, 4326275, -3136322, 31187, -4430, 0.32000000476837154, 8},
        {4326275, -3136322, 4325179, -3144032, 31186, -4433, 0.32000000476837154, 8},
        {4325179, -3144032, 4324083, -3151742, 31186, -4433, 0.32000000476837154, 8},
        {4324083, -3151742, 4322987, -3159452, 31186, -4433, 0.32000000476837154, 8},
        {4322987, -3159452, 4321892, -3167161, 31187, -4430, 0.32000000476837154, 8},
        {4321892, -3167161, 4320796, -3174871, 31186, -4433, 0.32000000476837154, 8},
        {4320796, -3174871, 4319700, -3182581, 31186, -4433, 0.32000000476837154, 8},
        {4319700, -3182581, 4318604, -3190291, 31186, -4433, 0.32000000476837154, 8},
        {4318604, -3190291, 4317509, -3198000, 31187, -4430, 0.32000000476837154, 8},
        {4317509, -3198000, 4316413, -3205710, 31186, -4433, 0.32000000476837154, 8},
        {4316413, -3205710, 4316768, -3213166, 31464, 1498, 0.32000000476837154, 9},
        {4316768, -3213166, 4317122, -3220622, 31465, 1494, 0.32000000476837154, 9},
        {4317122, -3220622, 4317477, -3228078, 31464, 1498, 0.32000000476837154, 9},
        {4317477, -3228078, 4317832, -3235534, 31464, 1498, 0.32000000476837154, 9},
        {4317832, -3235534, 4318186, -3242990, 31465, 1494, 0.32000000476837154, 9},
        {4318186, -3242990, 4318541, -3250446, 31464, 1498, 0.32000000476837154, 9},
        {4318541, -3250446, 4318895, -3257902, 31465, 1494, 0.32000000476837154, 9},
        {4318895, -3257902, 4319250, -3265358, 31464, 1498, 0.32000000476837154, 9},
        {4319250, -3265358, 4319605, -3272814, 31464, 1498, 0.32000000476837154, 9},
        {4319605, -3272814, 4319959, -3280270, 31465, 1494, 0.32000000476837154, 9},
        {4319959, -3280270, 4320314, -3287726, 31464, 1498, 0.32000000476837154, 9},
        {4320314, -3287726, 4322092, -3295208, 30647, 7283, 0.32000000476837154, 10},
        {4322092, -3295208, 4323870, -3302690, 30647, 7283, 0.32000000476837154, 10},
        {4323870, -3302690, 4325648, -3310172, 30647, 7283, 0.32000000476837154, 10},
        {4325648, -3310172, 4327426, -3317654, 30647, 7283, 0.32000000476837154, 10},
        {4327426, -3317654, 4329204, -3325137, 30647, 7282, 0.32000000476837154, 10},
        {4329204, -3325137, 4330981, -3332619, 30647, 7279, 0.32000000476837154, 10},
        {4330981, -3332619, 4332759, -3340101, 30647, 7283, 0.32000000476837154, 10},
        {4332759, -3340101, 4334537, -3347583, 30647, 7283, 0.32000000476837154, 10},
        {4334537, -3347583, 4336315, -3355065, 30647, 7283, 0.32000000476837154, 10},
        {4336315, -3355065, 4338093, -3362547, 30647, 7283, 0.32000000476837154, 10},
        {4338093, -3362547, 4341176, -3369440, 28755, 12861, 0.32000000476837154, 11},
        {4341176, -3369440, 4344259, -3376332, 28754, 12863, 0.32000000476837154, 11},
        {4344259, -3376332, 4347342, -3383225, 28755, 12861, 0.32000000476837154, 11},
        {4347342, -3383225, 4350425, -3390118, 28755, 12861, 0.32000000476837154, 11},
        {4350425, -3390118, 4353508, -3397011, 28755, 12861, 0.32000000476837154, 11},
        {4353508, -3397011, 4356590, -3403903, 28756, 12859, 0.32000000476837154, 11},
        {4356590, -3403903, 4359673, -3410796, 28755, 12861, 0.32000000476837154, 11},
        {4359673, -3410796, 4362756, -3417689, 28755, 12861, 0.32000000476837154, 11},
        {4362756, -3417689, 4365839, -3424581, 28754, 12863, 0.32000000476837154, 11},
        {4365839, -3424581, 4368922, -3431474, 28755, 12861, 0.32000000476837154, 11},
        {4368922, -3431474, 4373566, -3437853, 25466, 18540, 0.32000000476837154, 12},
        {4373566, -3437853, 4378209, -3444233, 25469, 18535, 0.32000000476837154, 12},
        {4378209, -3444233, 4382853, -3450612, 25466, 18540, 0.32000000476837154, 12},
        {4382853, -3450612, 4387496, -3456992, 25469, 18535, 0.32000000476837154, 12},
        {4387496, -3456992, 4392140, -3463371, 25466, 18540, 0.32000000476837154, 12},
        {4392140, -3463371, 4396783, -3469750, 25468, 18537, 0.32000000476837154, 12},
        {4396783, -3469750, 4401427, -3476130, 25468, 18538, 0.32000000476837154, 12},
        {4401427, -3476130, 4406070, -3482509, 25468, 18537, 0.32000000476837154, 12},
        {4406070, -3482509, 4410714, -3488889, 25468, 18538, 0.32000000476837154, 12},
        {4410714, -3488889, 4415357, -3495268, 25468, 18537, 0.32000000476837154, 12},
        {4415357, -3495268, 4420880, -3500053, 20626, 23808, 0.32000000476837154, 13},
        {4420880, -3500053, 4426403, -3504837, 20624, 23810, 0.32000000476837154, 13},
        {4426403, -3504837, 4431925, -3509622, 20629, 23806, 0.32000000476837154, 13},
        {4431925, -3509622, 4437448, -3514406, 20624, 23810, 0.32000000476837154, 13},
        {4437448, -3514406, 4442971, -3519191, 20626, 23808, 0.32000000476837154, 13},
        {4442971, -3519191, 4448494, -3523975, 20624, 23810, 0.32000000476837154, 13},
        {4448494, -3523975, 4454017, -3528760, 20626, 23808, 0.32000000476837154, 13},
        {4454017, -3528760, 4459540, -3533544, 20624, 23810, 0.32000000476837154, 13},
        {4459540, -3533544, 4465062, -3538329, 20629, 23806, 0.32000000476837154, 13},
        {4465062, -3538329, 4470585, -3543113, 20624, 23810, 0.32000000476837154, 13},
        {4470585, -3543113, 4476108, -3547898, 20626, 23808, 0.32000000476837154, 13},
        {4476108, -3547898, 4482676, -3551232, 14258, 28088, 0.32000000476837154, 14},
        {4482676, -3551232, 4489243, -3554567, 14263, 28086, 0.32000000476837154, 14},
        {4489243, -3554567, 4495811, -3557901, 14258, 28088, 0.32000000476837154, 14},
        {4495811, -3557901, 4502379, -3561235, 14258, 28088, 0.32000000476837154, 14},
        {4502379, -3561235, 4508946, -3564569, 14260, 28088, 0.32000000476837154, 14},
        {4508946, -3564569, 4515514, -3567904, 14261, 28087, 0.32000000476837154, 14},
        {4515514, -3567904, 4522081, -3571238, 14260, 28088, 0.32000000476837154, 14},
        {4522081, -3571238, 4528649, -3574572, 14258, 28088, 0.32000000476837154, 14},
        {4528649, -3574572, 4535217, -3577906, 14258, 28088, 0.32000000476837154, 14},
        {4535217, -3577906, 4541784, -3581241, 14263, 28086, 0.32000000476837154, 14},
        {4541784, -3581241, 4548352, -3584575, 14258, 28088, 0.32000000476837154, 14},
        {4548352, -3584575, 4555537, -3586179, 6863, 30743, 0.32000000476837154, 15},
        {4555537, -3586179, 4562723, -3587783, 6862, 30743, 0.32000000476837154, 15},
        {4562723, -3587783, 4569908, -3589386, 6859, 30744, 0.32000000476837154, 15},
        {4569908, -3589386, 4577094, -3590990, 6862, 30743, 0.32000000476837154, 15},
        {4577094, -3590990, 4584279, -3592594, 6863, 30743, 0.32000000476837154, 15},
        {4584279, -3592594, 4591465, -3594198, 6862, 30743, 0.32000000476837154, 15},
        {4591465, -3594198, 4598650, -3595802, 6863, 30743, 0.32000000476837154, 15},
        {4598650, -3595802, 4605836, -3597406, 6862, 30743, 0.32000000476837154, 15},
        {4605836, -3597406, 4613021, -3599009, 6859, 30744, 0.32000000476837154, 15},
        {4613021, -3599009, 4620207, -3600613, 6862, 30743, 0.32000000476837154, 15},
        {4620207, -3600613, 4627392, -3602217, 6863, 30743, 0.32000000476837154, 15},
        {4627392, -3602217, 4634642, -3602049, -730, 31492, 0.32000000476837154, 16},
        {4634642, -3602049, 4641891, -3601880, -734, 31491, 0.32000000476837154, 16},
        {4641891, -3601880, 4649141, -3601712, -730, 31492, 0.32000000476837154, 16},
        {4649141, -3601712, 4656391, -3601544, -730, 31492, 0.32000000476837154, 16},
        {4656391, -3601544, 4663640, -3601375, -734, 31491, 0.32000000476837154, 16},
        {4663640, -3601375, 4670890, -3601207, -730, 31492, 0.32000000476837154, 16},
        {4670890, -3601207, 4678140, -3601039, -730, 31492, 0.32000000476837154, 16},
        {4678140, -3601039, 4685389, -3600870, -734, 31491, 0.32000000476837154, 16},
        {4685389, -3600870, 4692639, -3600702, -730, 31492, 0.32000000476837154, 16},
        {4692639, -3600702, 4699991, -3600543, -681, 31493, 0.32000000476837154, 17},
        {4699991, -3600543, 4707343, -3600384, -681, 31493, 0.32000000476837154, 17},
        {4707343, -3600384, 4714915, -3598400, -7984, 30471, 0.32000000476837154, 18},
        {4714915, -3598400, 4722487, -3596416, -7984, 30471, 0.32000000476837154, 18},
        {4722487, -3596416, 4730059, -3594432, -7984, 30471, 0.32000000476837154, 18},
        {4730059, -3594432, 4737631, -3592448, -7984, 30471, 0.32000000476837154, 18},
        {4737631, -3592448, 4745203, -3590464, -7984, 30471, 0.32000000476837154, 18},
        {4745203, -3590464, 4752775, -3588480, -7984, 30471, 0.32000000476837154, 18},
        {4752775, -3588480, 4760347, -3586496, -7984, 30471, 0.32000000476837154, 18},
        {4760347, -3586496, 4767919, -3584512, -7984, 30471, 0.32000000476837154, 18},
        {4767919, -3584512, 4775491, -3582528, -7984, 30471, 0.32000000476837154, 18},
        {4775491, -3582528, 4783063, -3580544, -7984, 30471, 0.32000000476837154, 18},
        {4783063, -3580544, 4789786, -3577200, -14028, 28204, 0.32000000476837154, 19},
        {4789786, -3577200, 4796509, -3573856, -14028, 28204, 0.32000000476837154, 19},
        {4796509, -3573856, 4803233, -3570511, -14030, 28203, 0.32000000476837154, 19},
        {4803233, -3570511, 4809956, -3567167, -14028, 28204, 0.32000000476837154, 19},
        {4809956, -3567167, 4816679, -3563823, -14028, 28204, 0.32000000476837154, 19},
        {4816679, -3563823, 4823402, -3560479, -14028, 28204, 0.32000000476837154, 19},
        {4823402, -3560479, 4830125, -3557135, -14028, 28204, 0.32000000476837154, 19},
        {4830125, -3557135, 4836849, -3553790, -14030, 28203, 0.32000000476837154, 19},
        {4836849, -3553790, 4843572, -3550446, -14028, 28204, 0.32000000476837154, 19},
        {4843572, -3550446, 4850295, -3547102, -14028, 28204, 0.32000000476837154, 19},
        {4850295, -3547102, 4856333, -3542494, -19110, 25041, 0.32000000476837154, 20},
        {4856333, -3542494, 4862371, -3537887, -19108, 25043, 0.32000000476837154, 20},
        {4862371, -3537887, 4868409, -3533279, -19110, 25041, 0.32000000476837154, 20},
        {4868409, -3533279, 4874447, -3528671, -19110, 25041, 0.32000000476837154, 20},
        {4874447, -3528671, 4880485, -3524064, -19108, 25043, 0.32000000476837154, 20},
        {4880485, -3524064, 4886523, -3519456, -19110, 25041, 0.32000000476837154, 20},
        {4886523, -3519456, 4892561, -3514848, -19110, 25041, 0.32000000476837154, 20},
        {4892561, -3514848, 4898599, -3510240, -19110, 25041, 0.32000000476837154, 20},
        {4898599, -3510240, 4904637, -3505633, -19108, 25043, 0.32000000476837154, 20},
        {4904637, -3505633, 4910675, -3501025, -19110, 25041, 0.32000000476837154, 20},
        {4910675, -3501025, 4915622, -3495494, -23479, 21000, 0.32000000476837154, 21},
        {4915622, -3495494, 4920568, -3489963, -23481, 20997, 0.32000000476837154, 21},
        {4920568, -3489963, 4925515, -3484432, -23479, 21000, 0.32000000476837154, 21},
        {4925515, -3484432, 4930462, -3478901, -23479, 21000, 0.32000000476837154, 21},
        {4930462, -3478901, 4935408, -3473370, -23481, 20997, 0.32000000476837154, 21},
        {4935408, -3473370, 4940355, -3467838, -23481, 20998, 0.32000000476837154, 21},
        {4940355, -3467838, 4945301, -3462307, -23481, 20997, 0.32000000476837154, 21},
        {4945301, -3462307, 4950248, -3456776, -23479, 21000, 0.32000000476837154, 21},
        {4950248, -3456776, 4955195, -3451245, -23479, 21000, 0.32000000476837154, 21},
        {4955195, -3451245, 4960141, -3445714, -23481, 20997, 0.32000000476837154, 21},
        {4960141, -3445714, 4965088, -3440183, -23479, 21000, 0.32000000476837154, 21},
        {4965088, -3440183, 4969082, -3433560, -26975, 16267, 0.32000000476837154, 22},
        {4969082, -3433560, 4973077, -3426936, -26974, 16268, 0.32000000476837154, 22},
        {4973077, -3426936, 4977071, -3420313, -26975, 16267, 0.32000000476837154, 22},
        {4977071, -3420313, 4981065, -3413690, -26975, 16267, 0.32000000476837154, 22},
        {4981065, -3413690, 4985060, -3407066, -26974, 16268, 0.32000000476837154, 22},
        {4985060, -3407066, 4989054, -3400443, -26975, 16267, 0.32000000476837154, 22},
        {4989054, -3400443, 4993049, -3393819, -26974, 16268, 0.32000000476837154, 22},
        {4993049, -3393819, 4997043, -3387196, -26975, 16267, 0.32000000476837154, 22},
        {4997043, -3387196, 5001037, -3380573, -26975, 16267, 0.32000000476837154, 22},
        {5001037, -3380573, 5005032, -3373949, -26974, 16268, 0.32000000476837154, 22},
        {5005032, -3373949, 5009026, -3367326, -26975, 16267, 0.32000000476837154, 22},
        {5009026, -3367326, 5011756, -3359990, -29522, 10986, 0.32000000476837154, 23},
        {5011756, -3359990, 5014486, -3352653, -29523, 10985, 0.32000000476837154, 23},
        {5014486, -3352653, 5017216, -3345317, -29522, 10986, 0.32000000476837154, 23},
        {5017216, -3345317, 5019946, -3337981, -29522, 10986, 0.32000000476837154, 23},
        {5019946, -3337981, 5022676, -3330645, -29522, 10986, 0.32000000476837154, 23},
        {5022676, -3330645, 5025407, -3323308, -29521, 10988, 0.32000000476837154, 23},
        {5025407, -3323308, 5028137, -3315972, -29522, 10986, 0.32000000476837154, 23},
        {5028137, -3315972, 5030867, -3308636, -29522, 10986, 0.32000000476837154, 23},
        {5030867, -3308636, 5033597, -3301300, -29522, 10986, 0.32000000476837154, 23},
        {5033597, -3301300, 5036327, -3293963, -29523, 10985, 0.32000000476837154, 23},
        {5036327, -3293963, 5039057, -3286627, -29522, 10986, 0.32000000476837154, 23},
        {5039057, -3286627, 5040363, -3279102, -31036, 5386, 0.32000000476837154, 24},
        {5040363, -3279102, 5041669, -3271576, -31036, 5386, 0.32000000476837154, 24},
        {5041669, -3271576, 5042976, -3264051, -31035, 5390, 0.32000000476837154, 24},
        {5042976, -3264051, 5044282, -3256526, -31036, 5386, 0.32000000476837154, 24},
        {5044282, -3256526, 5045588, -3249000, -31036, 5386, 0.32000000476837154, 24},
        {5045588, -3249000, 5046894, -3241475, -31036, 5386, 0.32000000476837154, 24},
        {5046894, -3241475, 5048200, -3233949, -31036, 5386, 0.32000000476837154, 24},
        {5048200, -3233949, 5049506, -3226424, -31036, 5386, 0.32000000476837154, 24},
        {5049506, -3226424, 5050813, -3218899, -31035, 5390, 0.32000000476837154, 24},
        {5050813, -3218899, 5052119, -3211373, -31036, 5386, 0.32000000476837154, 24},
        {5052119, -3211373, 5053425, -3203848, -31036, 5386, 0.32000000476837154, 24},
        {5053425, -3203848, 5053332, -3196571, -31497, -403, 0.32000000476837154, 25},
        {5053332, -3196571, 5053239, -3189294, -31497, -403, 0.32000000476837154, 25},
        {5053239, -3189294, 5053145, -3182016, -31497, -407, 0.32000000476837154, 25},
        {5053145, -3182016, 5053052, -3174739, -31497, -403, 0.32000000476837154, 25},
        {5053052, -3174739, 5052959, -3167462, -31497, -403, 0.32000000476837154, 25},
        {5052959, -3167462, 5052866, -3160185, -31497, -403, 0.32000000476837154, 25},
        {5052866, -3160185, 5052773, -3152908, -31497, -403, 0.32000000476837154, 25},
        {5052773, -3152908, 5052680, -3145631, -31497, -403, 0.32000000476837154, 25},
        {5052680, -3145631, 5052586, -3138353, -31497, -407, 0.32000000476837154, 25},
        {5052586, -3138353, 5052493, -3131076, -31497, -403, 0.32000000476837154, 25},
        {5052493, -3131076, 5052400, -3123799, -31497, -403, 0.32000000476837154, 25},
        {5052400, -3123799, 5051021, -3116529, -30948, -5870, 0.32000000476837154, 26},
        {5051021, -3116529, 5049642, -3109259, -30948, -5870, 0.32000000476837154, 26},
        {5049642, -3109259, 5048263, -3101988, -30948, -5870, 0.32000000476837154, 26},
        {5048263, -3101988, 5046884, -3094718, -30948, -5870, 0.32000000476837154, 26},
        {5046884, -3094718, 5045505, -3087448, -30948, -5870, 0.32000000476837154, 26},
        {5045505, -3087448, 5044125, -3080178, -30947, -5874, 0.32000000476837154, 26},
        {5044125, -3080178, 5042746, -3072908, -30948, -5870, 0.32000000476837154, 26},
        {5042746, -3072908, 5041367, -3065637, -30948, -5870, 0.32000000476837154, 26},
        {5041367, -3065637, 5039988, -3058367, -30948, -5870, 0.32000000476837154, 26},
        {5039988, -3058367, 5038609, -3051097, -30948, -5870, 0.32000000476837154, 26},
        {5038609, -3051097, 5035925, -3044184, -29364, -11401, 0.32000000476837154, 27},
        {5035925, -3044184, 5033241, -3037272, -29364, -11402, 0.32000000476837154, 27},
        {5033241, -3037272, 5030557, -3030359, -29364, -11401, 0.32000000476837154, 27},
        {5030557, -3030359, 5027873, -3023446, -29364, -11401, 0.32000000476837154, 27},
        {5027873, -3023446, 5025189, -3016534, -29364, -11402, 0.32000000476837154, 27},
        {5025189, -3016534, 5022505, -3009621, -29364, -11401, 0.32000000476837154, 27},
        {5022505, -3009621, 5019821, -3002708, -29364, -11401, 0.32000000476837154, 27},
        {5019821, -3002708, 5017137, -2995796, -29364, -11402, 0.32000000476837154, 27},
        {5017137, -2995796, 5014453, -2988883, -29364, -11401, 0.32000000476837154, 27},
        {5014453, -2988883, 5010716, -2982701, -26957, -16296, 0.32000000476837154, 28},
        {5010716, -2982701, 5006979, -2976520, -26956, -16298, 0.32000000476837154, 28},
        {5006979, -2976520, 5003243, -2970338, -26959, -16292, 0.32000000476837154, 28},
        {5003243, -2970338, 4999506, -2964156, -26957, -16296, 0.32000000476837154, 28},
        {4999506, -2964156, 4995769, -2957975, -26956, -16298, 0.32000000476837154, 28},
        {4995769, -2957975, 4992032, -2951793, -26957, -16296, 0.32000000476837154, 28},
        {4992032, -2951793, 4988296, -2945611, -26959, -16292, 0.32000000476837154, 28},
        {4988296, -2945611, 4984559, -2939430, -26956, -16298, 0.32000000476837154, 28},
        {4984559, -2939430, 4980822, -2933248, -26957, -16296, 0.32000000476837154, 28},
        {4980822, -2933248, 4975929, -2927716, -23595, -20869, 0.32000000476837154, 29},
        {4975929, -2927716, 4971035, -2922184, -23593, -20872, 0.32000000476837154, 29},
        {4971035, -2922184, 4966142, -2916652, -23595, -20869, 0.32000000476837154, 29},
        {4966142, -2916652, 4961248, -2911120, -23593, -20872, 0.32000000476837154, 29},
        {4961248, -2911120, 4956355, -2905587, -23597, -20867, 0.32000000476837154, 29},
        {4956355, -2905587, 4951461, -2900055, -23593, -20872, 0.32000000476837154, 29},
        {4951461, -2900055, 4946568, -2894523, -23595, -20869, 0.32000000476837154, 29},
        {4946568, -2894523, 4941674, -2888991, -23593, -20872, 0.32000000476837154, 29},
        {4941674, -2888991, 4936781, -2883459, -23595, -20869, 0.32000000476837154, 29},
        {4936781, -2883459, 4930833, -2878890, -19189, -24981, 0.32000000476837154, 30},
        {4930833, -2878890, 4924886, -2874320, -19194, -24977, 0.32000000476837154, 30},
        {4924886, -2874320, 4918938, -2869751, -19189, -24981, 0.32000000476837154, 30},
        {4918938, -2869751, 4912990, -2865182, -19189, -24981, 0.32000000476837154, 30},
        {4912990, -2865182, 4907043, -2860612, -19194, -24977, 0.32000000476837154, 30},
        {4907043, -2860612, 4901095, -2856043, -19189, -24981, 0.32000000476837154, 30},
        {4901095, -2856043, 4895147, -2851474, -19189, -24981, 0.32000000476837154, 30},
        {4895147, -2851474, 4889200, -2846904, -19194, -24977, 0.32000000476837154, 30},
        {4889200, -2846904, 4883252, -2842335, -19189, -24981, 0.32000000476837154, 30},
        {4883252, -2842335, 4878146, -2839854, -13767, -28332, 0.32000000476837154, 31},
        {4878146, -2839854, 4873041, -2837374, -13764, -28334, 0.32000000476837154, 31},
        {4873041, -2837374, 4867935, -2834893, -13767, -28332, 0.32000000476837154, 31},
        {4867935, -2834893, 4863230, -2828872, -24821, -19396, 0.32000000476837154, 32},
        {4863230, -2828872, 4858525, -2822851, -24821, -19396, 0.32000000476837154, 32},
        {4858525, -2822851, 4853820, -2816830, -24821, -19396, 0.32000000476837154, 32},
        {4853820, -2816830, 4849115, -2810809, -24821, -19396, 0.32000000476837154, 32},
        {4849115, -2810809, 4844410, -2804788, -24821, -19396, 0.32000000476837154, 32},
        {4844410, -2804788, 4839704, -2798767, -24819, -19398, 0.32000000476837154, 32},
        {4839704, -2798767, 4834999, -2792746, -24821, -19396, 0.32000000476837154, 32},
        {4834999, -2792746, 4830294, -2786725, -24821, -19396, 0.32000000476837154, 32},
        {4830294, -2786725, 4825589, -2780704, -24821, -19396, 0.32000000476837154, 32},
        {4825589, -2780704, 4820884, -2774683, -24821, -19396, 0.32000000476837154, 32},
        {4820884, -2774683, 4814452, -2770414, -17419, -26245, 0.32000000476837154, 33},
        {4814452, -2770414, 4808020, -2766145, -17419, -26245, 0.32000000476837154, 33},
        {4808020, -2766145, 4801587, -2761876, -17417, -26247, 0.32000000476837154, 33},
        {4801587, -2761876, 4795155, -2757607, -17419, -26245, 0.32000000476837154, 33},
        {4795155, -2757607, 4788723, -2753339, -17417, -26247, 0.32000000476837154, 33},
        {4788723, -2753339, 4782291, -2749070, -17419, -26245, 0.32000000476837154, 33},
        {4782291, -2749070, 4775858, -2744801, -17417, -26247, 0.32000000476837154, 33},
        {4775858, -2744801, 4769426, -2740532, -17419, -26245, 0.32000000476837154, 33},
        {4769426, -2740532, 4762994, -2736263, -17419, -26245, 0.32000000476837154, 33},
        {4762994, -2736263, 4756010, -2735072, -5295, -31052, 0.32000000476837154, 34},
        {4756010, -2735072, 4749026, -2733881, -5295, -31052, 0.32000000476837154, 34},
        {4749026, -2733881, 4742042, -2732690, -5295, -31052, 0.32000000476837154, 34},
        {4742042, -2732690, 4735058, -2731499, -5295, -31052, 0.32000000476837154, 34},
        {4735058, -2731499, 4728073, -2730308, -5295, -31052, 0.32000000476837154, 34},
        {4728073, -2730308, 4721089, -2729117, -5295, -31052, 0.32000000476837154, 34},
        {4721089, -2729117, 4714105, -2727926, -5295, -31052, 0.32000000476837154, 34},
        {4714105, -2727926, 4707121, -2726735, -5295, -31052, 0.32000000476837154, 34},
    };
    auto spans = captured_corner(samples);
    for (auto &span : spans)
        span.protection_prepared = true;
    return spans;
}

void require_recorded_joint_phase_solution(const TextureMappingLineWidthJoinedPath &result,
                                           const std::vector<Span> &spans,
                                           const Point &translation)
{
    require_printable_chain(result, spans);
    CHECK(result.joined_seams == 1);
    CHECK(result.chain_breaks == 0);
    CHECK(result.joined_corners == 33);
    CHECK(result.smoothed_corners == 0);
    CHECK(result.removed_segments == 1);
    REQUIRE(result.segments.size() == 331);
    REQUIRE(result.segments.front().source_segment_index == 1);
    REQUIRE(result.segments.back().source_segment_index == 331);
    const Point intersection = Point(4704942, -2758318) + translation;
    const Point former_first_corner = Point(4704855, -2758343) + translation;
    const Point first_end = Point(4697886, -2760332) + translation;
    const Point last_start = Point(4708810, -2758978) + translation;
    const auto &first = result.segments.front();
    const auto &last = result.segments.back();
    const double phase = length_mm(former_first_corner, first.start);
    // A phase near the .002 mm remnant limit must survive integer rounding.
    // Do not require a particular search phase or XY.
    CHECK(phase > 0.001);
    CHECK(phase < 0.003);
    CHECK((first.start - former_first_corner).cast<double>().dot(
        (first_end - former_first_corner).cast<double>()) > 0.0);
    CHECK(length_mm(first.end, first_end) <= 2.0 * SCALING_FACTOR);
    CHECK(length_mm(last.start, last_start) <= 2.0 * SCALING_FACTOR);
    CHECK(length_mm(first.start, first.end) >= 0.002);
    CHECK(length_mm(last.start, last.end) >= 0.002);
    CHECK(length_mm(last.start, last.end) < 0.003);
    const double virtual_gap = length_mm(intersection, former_first_corner) +
        phase + length_mm(intersection, last.end);
    CHECK(virtual_gap == Approx(0.04).margin(2.0 * SCALING_FACTOR));
    CHECK(first.start != last.end);
    CHECK(length_mm(first.start, last.end) <= 0.04 + 2.0 * SCALING_FACTOR);
    for (const auto &segment : result.segments)
        CHECK(segment.width_mm == Approx(0.32000000476837154));

    // These eight real miters already solved the interior normal changes.
    // Only the coupled seam endpoints may move; none of them may fade or be
    // restored to the .95 mm reference-width geometry to hide the seam issue.
    struct GoldenMiter { size_t source; Point start, end; };
    const GoldenMiter golden[] = {
        {9, Point(4654944, -2772590), Point(4653906, -2773395)},
        {20, Point(4598990, -2815959), Point(4597458, -2818056)},
        {138, Point(4493814, -3521560), Point(4496937, -3523145)},
        {149, Point(4559079, -3554695), Point(4562400, -3555436)},
        {160, Point(4630501, -3570636), Point(4633910, -3570558)},
        {302, Point(4866601, -2869266), Point(4864381, -2868187)},
        {315, Point(4799206, -2798101), Point(4797033, -2796659)},
        {324, Point(4751130, -2766195), Point(4750715, -2766124)},
    };
    for (const auto &expected : golden) {
        const auto &actual = output_for_source(result, expected.source);
        CHECK(length_mm(actual.start, expected.start + translation) <= 2.0 * SCALING_FACTOR);
        CHECK(length_mm(actual.end, expected.end + translation) <= 2.0 * SCALING_FACTOR);
        CHECK(actual.width_mm == Approx(0.32000000476837154));
        CHECK_FALSE(actual.starts_new_chain);
    }
}

} // namespace

TEST_CASE("Joint seam phase keeps both captured layer 1193 endpoints printable",
          "[texture-mapping][line-width-geometry][line-width-seam][line-width-joint-phase]")
{
    auto spans = recorded_obj_joint_phase_seam();
    REQUIRE(spans.size() == 332);
    Point translation(0, 0);
    SECTION("The exact captured integer coordinates remain printable") {}
    SECTION("A one-quantum translation cannot turn the tail into a new short fragment") {
        // One integer grid step in X and -Y leaves every width, normal, source
        // edge and physical conflict unchanged while exercising rounding.
        translation = Point(1, -1);
        for (auto &span : spans) {
            span.source_a += translation;
            span.source_b += translation;
            span.shifted_a += translation;
            span.shifted_b += translation;
        }
    }
    TextureMappingLineWidthSeamContext seam;
    seam.complete_loop = true;
    seam.clip_length_mm = 0.04;
    const auto result = texture_mapping_join_line_width_corners(spans, 0.949999988079071, seam);
    require_recorded_joint_phase_solution(result, spans, translation);
}

TEST_CASE("Joint phase declines when the current printable first leg cannot fund a safe tail",
          "[texture-mapping][line-width-geometry][line-width-seam][line-width-joint-phase]")
{
    auto spans = recorded_obj_joint_phase_seam();
    const Span original = spans[1];
    const Vec2d direction = (original.source_b - original.source_a).cast<double>().normalized();
    const Vec2d offset = direction * (0.003 / SCALING_FACTOR);
    const Point split = original.source_a +
        Point(coord_t(std::llround(offset.x())), coord_t(std::llround(offset.y())));
    const Point shift = original.shifted_a - original.source_a;
    Span first = original, remainder = original;
    first.source_b = split;
    first.shifted_b = split + shift;
    remainder.source_a = split;
    remainder.shifted_a = split + shift;
    spans[1] = first;
    spans.insert(spans.begin() + 2, remainder);
    REQUIRE(length_mm(spans[1].source_a, spans[1].source_b) ==
            Approx(0.003).margin(2.0 * SCALING_FACTOR));
    // This is already a printable leg. Keeping .002 mm of it permits less
    // than .001 mm of phase, below the approximately .001876 mm needed at
    // the tail. A coupled phase would cross a new sample boundary; ordinary
    // cropping may still resolve the crossing without changing either anchor.
    TextureMappingLineWidthSeamContext seam;
    seam.complete_loop = true;
    seam.clip_length_mm = 0.04;
    const auto legacy = texture_mapping_join_line_width_corners(spans, 0.949999988079071);
    require_printable_chain(legacy, spans);
    CHECK(legacy.joined_seams == 0);
    CHECK(legacy.segments.front().start == spans.front().shifted_a);
    CHECK(legacy.segments.back().end == spans.back().shifted_b);
    const auto result = texture_mapping_join_line_width_corners(spans, 0.949999988079071, seam);
    require_printable_chain(result, spans);
    require_same_seam_control_output(result, legacy);
    CHECK(result.joined_seams == 0);
    CHECK(result.segments.front().start == spans.front().shifted_a);
    CHECK(result.segments.back().end == spans.back().shifted_b);
    for (const auto &segment : result.segments)
        CHECK(segment.width_mm == spans[segment.source_segment_index].width_mm);
}

TEST_CASE("Joint seam phase preserves protected endpoints and color boundaries",
          "[texture-mapping][line-width-geometry][line-width-seam][line-width-joint-phase]")
{
    auto spans = recorded_obj_joint_phase_seam();
    SECTION("The original first sample is protected generic geometry") {
        spans.front().protected_segment = true;
        spans.front().protection_prepared = false;
    }
    SECTION("The proposed retained first sample is protected generic geometry") {
        spans[1].protected_segment = true;
        spans[1].protection_prepared = false;
    }
    SECTION("The tail sample is protected generic geometry") {
        spans.back().protected_segment = true;
        spans.back().protection_prepared = false;
    }
    SECTION("The proposed retained first sample has another target width") {
        spans[1].width_mm = 0.55;
    }
    TextureMappingLineWidthSeamContext seam;
    seam.complete_loop = true;
    seam.clip_length_mm = 0.04;
    const auto legacy = texture_mapping_join_line_width_corners(spans, 0.949999988079071);
    const auto result = texture_mapping_join_line_width_corners(spans, 0.949999988079071, seam);
    require_same_seam_control_output(result, legacy);
    CHECK(result.joined_seams == 0);
    if (result.valid) {
        require_printable_chain(result, spans);
        require_protected_samples_unchanged(result, spans);
    }
}

namespace {

// Retain the exact slope and normal-shift quantization of the first sampled
// leg in the parrot layer-573 capture. Its nominal .002 mm cut rounds to the
// vector (39, -196), whose length is only .001998424379 mm. Synthetic remote
// connectors isolate that endpoint from a single immutable crossing leg;
// none of the source edges cross before the independent offset is applied.
std::vector<Span> slanted_anchor_quantization_fixture(bool reverse, bool mirror)
{
    const Point a(0, 0), b(1528, -7726), shift(18026, 3565);
    const Point c(100000, -100000), f(100000, 100000);
    const Point d(10000, -5000), e(-10000, -5000);
    const double target_width = 0.5824999630451202;
    std::vector<Span> spans {
        shifted_span(a - shift, b - shift, shift, target_width, 0),
        shifted_span(b - shift, c, Point(0, 0), target_width, 1),
        shifted_span(c, f, Point(0, 0), target_width, 2),
        shifted_span(f, d, Point(0, 0), target_width, 3),
        shifted_span(d, e, Point(0, 0), 0.949999988079071, 4)
    };
    // This connector joins the two explicitly supplied desired endpoints;
    // varying its start displacement avoids introducing another nearby edge.
    spans[1].shifted_a = b;
    spans.back().protected_segment = true;
    if (mirror) {
        for (auto &span : spans) {
            span.source_a = Point(-span.source_a.x(), -span.source_a.y());
            span.source_b = Point(-span.source_b.x(), -span.source_b.y());
            span.shifted_a = Point(-span.shifted_a.x(), -span.shifted_a.y());
            span.shifted_b = Point(-span.shifted_b.x(), -span.shifted_b.y());
        }
    }
    if (reverse) {
        std::reverse(spans.begin(), spans.end());
        for (auto &span : spans) {
            std::swap(span.source_a, span.source_b);
            std::swap(span.shifted_a, span.shifted_b);
        }
    }
    return spans;
}

void require_quantized_anchor_crop(const std::vector<Span> &spans, bool reverse)
{
    const size_t anchor_source = reverse ? spans.size() - 1 : 0;
    const Span &input = spans[anchor_source];
    const Point anchor = reverse ? input.shifted_b : input.shifted_a;
    const Point other = reverse ? input.shifted_a : input.shifted_b;
    const Vec2d nominal_delta = (other - anchor).cast<double>().normalized() * (0.002 / SCALING_FACTOR);
    const Point nominal = anchor + Point(coord_t(std::llround(nominal_delta.x())),
                                          coord_t(std::llround(nominal_delta.y())));
    REQUIRE(length_mm(anchor, nominal) < 0.002);
    REQUIRE(length_mm(input.source_a, input.source_b) > 0.002);

    const auto result = texture_mapping_join_line_width_corners(spans, 0.949999988079071);
    require_printable_chain(result, spans);
    require_protected_samples_unchanged(result, spans);
    REQUIRE(result.segments.size() == spans.size());
    CHECK(result.joined_corners >= 2); // The remote already accepted joins survive the local cut.
    CHECK(result.joined_seams == 0);
    CHECK(result.chain_breaks == 1);
    CHECK(result.segments.front().start == spans.front().shifted_a);
    CHECK(result.segments.back().end == spans.back().shifted_b);

    const auto &cropped = output_for_source(result, anchor_source);
    const double retained_length = length_mm(cropped.start, cropped.end);
    // This is the actual integer geometry, with no tolerance below the same
    // .002 mm production minimum. The correction is local to a few grid units.
    CHECK(retained_length >= 0.002);
    CHECK(retained_length <= 0.002 + 4.0 * SCALING_FACTOR);
    CHECK((reverse ? cropped.end : cropped.start) == anchor);
    CHECK(cropped.width_mm == input.width_mm);
    for (const auto &segment : result.segments)
        CHECK(segment.width_mm == spans[segment.source_segment_index].width_mm);

    // The cut is travel, never a fabricated extrusion joining its two ends.
    const size_t following = reverse ? result.segments.size() - 1 : 1;
    REQUIRE(result.segments[following].starts_new_chain);
    CHECK(result.segments[following - 1].end != result.segments[following].start);
    CHECK(length_mm(result.segments[following - 1].end, result.segments[following].start) > 0.05);
}

} // namespace

TEST_CASE("Slanted anchored cuts retain the strict minimum after integer quantization",
          "[texture-mapping][line-width-geometry][line-width-anchor-quantization]")
{
    bool reverse = false, mirror = false;
    SECTION("The first endpoint keeps its positive-direction remnant") {}
    SECTION("The first endpoint keeps its mirrored negative-direction remnant") { mirror = true; }
    SECTION("The last endpoint keeps its reversed remnant") { reverse = true; }
    SECTION("The last endpoint keeps its mirrored reversed remnant") { reverse = true; mirror = true; }
    const auto spans = slanted_anchor_quantization_fixture(reverse, mirror);
    const size_t anchor_source = reverse ? spans.size() - 1 : 0;
    const size_t protected_source = reverse ? 0 : spans.size() - 1;
    Point intersection;
    CHECK_FALSE(Line(spans[anchor_source].source_a, spans[anchor_source].source_b).intersection(
        Line(spans[protected_source].source_a, spans[protected_source].source_b), &intersection));
    REQUIRE(Line(spans[anchor_source].shifted_a, spans[anchor_source].shifted_b).intersection(
        Line(spans[protected_source].shifted_a, spans[protected_source].shifted_b), &intersection));
    require_quantized_anchor_crop(spans, reverse);
}

TEST_CASE("Quantized anchor cropping keeps a small target-width discontinuity unchanged",
          "[texture-mapping][line-width-geometry][line-width-anchor-quantization]")
{
    bool reverse = false;
    double width_delta = 2e-6;
    SECTION("The first leg is slightly wider") {}
    SECTION("The first leg is slightly narrower") { width_delta = -2e-6; }
    SECTION("The last leg is slightly wider") { reverse = true; }
    SECTION("The last leg is slightly narrower") { reverse = true; width_delta = -2e-6; }
    auto spans = slanted_anchor_quantization_fixture(reverse, false);
    const size_t anchor_source = reverse ? spans.size() - 1 : 0;
    spans[anchor_source].width_mm += width_delta;
    require_quantized_anchor_crop(spans, reverse);
}

TEST_CASE("An intersection on the anchored endpoint cannot be hidden by minimum-remnant rounding",
          "[texture-mapping][line-width-geometry][line-width-anchor-quantization]")
{
    bool reverse = false;
    SECTION("The first desired endpoint lies on protected extrusion") {}
    SECTION("The last desired endpoint lies on protected extrusion") { reverse = true; }
    auto spans = slanted_anchor_quantization_fixture(false, false);
    spans[3].source_b = spans[3].shifted_b = Point(10000, 0);
    spans[4].source_a = spans[4].shifted_a = Point(10000, 0);
    spans[4].source_b = spans[4].shifted_b = Point(-10000, 0);
    if (reverse) {
        std::reverse(spans.begin(), spans.end());
        for (auto &span : spans) {
            std::swap(span.source_a, span.source_b);
            std::swap(span.shifted_a, span.shifted_b);
        }
    }
    const auto result = texture_mapping_join_line_width_corners(spans, 0.949999988079071);
    CHECK_FALSE(result.valid);
    CHECK(result.segments.empty());
}

TEST_CASE("Minimum-remnant quantization does not bypass explicit seam color or protection guards",
          "[texture-mapping][line-width-geometry][line-width-seam][line-width-anchor-quantization]")
{
    auto spans = recorded_obj_offset_seam();
    SECTION("A 0.000002 mm target-width boundary is still a real seam color boundary") {
        spans.back().width_mm = spans.front().width_mm + 2e-6;
    }
    SECTION("A protected seam tail remains immutable") {
        spans.back().protected_segment = true;
    }
    const auto open = texture_mapping_join_line_width_corners(spans, 0.95);
    TextureMappingLineWidthSeamContext seam;
    seam.complete_loop = true;
    seam.clip_length_mm = 0.04;
    const auto result = texture_mapping_join_line_width_corners(spans, 0.95, seam);
    require_same_seam_control_output(result, open);
    CHECK(result.joined_seams == 0);
    if (result.valid) {
        require_printable_chain(result, spans);
        require_protected_samples_unchanged(result, spans);
        CHECK(result.segments.front().start == spans.front().shifted_a);
        CHECK(result.segments.back().end == spans.back().shifted_b);
        for (const auto &segment : result.segments)
            CHECK(segment.width_mm == spans[segment.source_segment_index].width_mm);
    }
}

namespace {

using MotionSegment = TextureMappingLineWidthSegment;

std::vector<MotionSegment> uniform_motion_segments(const Points &points,
                                                   double width = 0.32, double flow = 0.7)
{
    std::vector<MotionSegment> segments;
    for (size_t i = 1; i < points.size(); ++i)
        segments.push_back({points[i - 1], points[i], flow, width, i - 1, false});
    return segments;
}

bool motion_run_contains_arc(const TextureMappingLineWidthMotionRun &run)
{
    return std::any_of(run.polyline.fitting_result.begin(), run.polyline.fitting_result.end(),
        [](const PathFittingData &part) {
            return part.path_type == EMovePathType::Arc_move_cw ||
                   part.path_type == EMovePathType::Arc_move_ccw;
        });
}

double motion_run_length_mm(const TextureMappingLineWidthMotionRun &run)
{
    double length = 0.0;
    for (const auto &part : run.polyline.fitting_result) {
        if (part.path_type == EMovePathType::Linear_move) {
            for (size_t i = part.start_point_index; i < part.end_point_index; ++i)
                length += length_mm(run.polyline.points[i], run.polyline.points[i + 1]);
        } else {
            length += part.arc_data.length * SCALING_FACTOR;
        }
    }
    return length;
}

} // namespace

TEST_CASE("Final uniform line-width circle is fitted without changing its seam or material",
          "[texture-mapping][line-width-geometry][line-width-motion-runs]")
{
    Points points;
    bool clockwise = false;
    SECTION("Counterclockwise final geometry") {}
    SECTION("Clockwise final geometry") { clockwise = true; }
    constexpr size_t count = 720;
    for (size_t i = 0; i <= count; ++i) {
        const double angle = 2.0 * PI * double(i) / double(count);
        points.push_back(Point::new_scale(10.0 * std::cos(angle), 10.0 * std::sin(angle)));
    }
    // These .087 mm final samples have adjacent-triple area below the old
    // fitter's seed threshold. Increasing the point count must not prevent a
    // genuine uniform circle from producing bounded final-path arcs.
    const Vec2d first_chord = (points[1].cast<double>() - points[0].cast<double>()) * SCALING_FACTOR;
    const Vec2d second_chord = (points[2].cast<double>() - points[1].cast<double>()) * SCALING_FACTOR;
    REQUIRE(std::abs(cross(first_chord, second_chord)) < 0.0001);
    if (clockwise)
        std::reverse(points.begin(), points.end());
    const auto segments = uniform_motion_segments(points);
    const auto runs = texture_mapping_line_width_motion_runs(segments, scale_(0.002));
    REQUIRE(runs.size() == 2);
    CHECK(runs.front().first_segment == 0);
    CHECK(runs.front().end_segment == count / 2);
    CHECK(runs.back().first_segment == count / 2);
    CHECK(runs.back().end_segment == segments.size());
    CHECK(runs.front().polyline.points.front() == points.front());
    CHECK(runs.back().polyline.points.back() == points.back());
    CHECK(runs.front().polyline.points.back() == points[count / 2]);
    CHECK(runs.back().polyline.points.front() == points[count / 2]);
    double motion_length = 0.0;
    size_t fitting_records = 0;
    for (const auto &run : runs) {
        CHECK(run.flow_scale == 0.7);
        CHECK(run.target_width_mm == 0.32);
        REQUIRE(motion_run_contains_arc(run));
        CHECK(run.polyline.points.front() != run.polyline.points.back());
        motion_length += motion_run_length_mm(run);
        fitting_records += run.polyline.fitting_result.size();
        for (const auto &part : run.polyline.fitting_result) {
            if (part.path_type == EMovePathType::Linear_move)
                continue;
            CHECK(part.arc_data.radius * SCALING_FACTOR == Approx(10.0).margin(0.002));
            CHECK(part.arc_data.center.cast<double>().norm() * SCALING_FACTOR <= 0.002);
            CHECK(part.arc_data.start_point == run.polyline.points[part.start_point_index]);
            CHECK(part.arc_data.end_point == run.polyline.points[part.end_point_index]);
        }
    }
    CHECK(fitting_records < count / 10);
    // The printer extrudes along the fitted arcs, so their physical length,
    // rather than a sum of separately rounded E words, determines the volume.
    CHECK(motion_length == Approx(20.0 * PI).margin(0.005));
    CHECK(motion_length * 0.7 == Approx(20.0 * PI * 0.7).margin(0.005));
}

TEST_CASE("Final line-width motion retains exact width flow travel and source boundaries",
          "[texture-mapping][line-width-geometry][line-width-motion-runs]")
{
    Points points;
    for (size_t i = 0; i <= 8; ++i)
        points.push_back(Point::new_scale(double(i), 0.0));
    auto segments = uniform_motion_segments(points, 0.32, 1.0);
    segments[2].target_width_mm = std::nextafter(0.32, 1.0);
    segments[4].flow_scale = std::nextafter(1.0, 2.0);
    segments[5].starts_new_chain = true;
    segments[6].start = Point::new_scale(7.0, 0.0);
    segments[6].target = Point::new_scale(8.0, 0.0);
    segments[7].start = segments[6].target;
    segments[7].target = Point::new_scale(9.0, 0.0);
    segments[7].source_segment_index = 2; // Do not fit across regressing provenance.
    const auto runs = texture_mapping_line_width_motion_runs(segments, scale_(0.002));
    REQUIRE(runs.size() == 7);
    size_t expected_begin = 0;
    for (const auto &run : runs) {
        REQUIRE(run.first_segment == expected_begin);
        REQUIRE(run.end_segment > run.first_segment);
        REQUIRE(run.end_segment <= segments.size());
        CHECK(run.polyline.points.front() == segments[run.first_segment].start);
        CHECK(run.polyline.points.back() == segments[run.end_segment - 1].target);
        CHECK_FALSE(motion_run_contains_arc(run));
        for (size_t i = run.first_segment; i < run.end_segment; ++i) {
            CHECK(run.flow_scale == segments[i].flow_scale);
            CHECK(run.target_width_mm == segments[i].target_width_mm);
            if (i > run.first_segment) {
                CHECK_FALSE(segments[i].starts_new_chain);
                CHECK(segments[i - 1].target == segments[i].start);
            }
        }
        expected_begin = run.end_segment;
    }
    CHECK(expected_begin == segments.size());
    CHECK(runs[1].target_width_mm != runs[0].target_width_mm);
    CHECK(runs[3].flow_scale != runs[2].flow_scale);
    CHECK(runs[4].first_segment == 5);
    CHECK(segments[runs[4].first_segment].starts_new_chain);
    CHECK(runs[5].polyline.points.front() != runs[4].polyline.points.back());
}

TEST_CASE("Line-width motion fitting preserves reversals corners and sparse chord geometry",
          "[texture-mapping][line-width-geometry][line-width-motion-runs]")
{
    SECTION("A right angle is an exact endpoint of two runs") {
        const Points points {Point::new_scale(0.0, 0.0), Point::new_scale(1.0, 0.0),
                             Point::new_scale(1.0, 1.0)};
        const auto runs = texture_mapping_line_width_motion_runs(
            uniform_motion_segments(points), scale_(10.0));
        REQUIRE(runs.size() == 2);
        CHECK(runs[0].polyline.points.back() == points[1]);
        CHECK(runs[1].polyline.points.front() == points[1]);
    }
    SECTION("A genuine short return is not simplified away") {
        const Points points {Point::new_scale(0.0, 0.0), Point::new_scale(1.0, 0.0),
                             Point::new_scale(0.96, 0.0)};
        const auto runs = texture_mapping_line_width_motion_runs(
            uniform_motion_segments(points), scale_(0.1));
        REQUIRE(runs.size() == 2);
        CHECK(runs[0].polyline.points.back() == points[1]);
        CHECK((runs[1].polyline.points == Points{points[1], points[2]}));
    }
    SECTION("A coarse circular polyline cannot round off its long source chords") {
        Points points;
        for (size_t i = 0; i <= 9; ++i) {
            const double angle = double(i) * PI / 18.0;
            points.push_back(Point::new_scale(10.0 * std::cos(angle), 10.0 * std::sin(angle)));
        }
        // Radial error at the vertices is tiny, but the middle of each ten-
        // degree chord is about .038 mm inside the circle, well beyond .002.
        const Vec2d first_chord_midpoint =
            0.5 * (points[0].cast<double>() + points[1].cast<double>()) * SCALING_FACTOR;
        REQUIRE(10.0 - first_chord_midpoint.norm() > 0.03);
        const auto runs = texture_mapping_line_width_motion_runs(
            uniform_motion_segments(points), scale_(0.002));
        REQUIRE(runs.size() == 1);
        CHECK_FALSE(motion_run_contains_arc(runs.front()));
        CHECK(runs.front().polyline.points == points);
        CHECK(motion_run_length_mm(runs.front()) == Approx(Polyline(points).length() * SCALING_FACTOR));
    }
}

TEST_CASE("Uniform line-width motion has bounded fits and exact linear chunk endpoints",
          "[texture-mapping][line-width-geometry][line-width-motion-runs]")
{
    Points points;
    for (size_t i = 0; i <= 5000; ++i)
        points.push_back(Point::new_scale(double(i) * 0.01, 0.0));
    const auto segments = uniform_motion_segments(points);
    const auto runs = texture_mapping_line_width_motion_runs(segments, scale_(0.002));
    REQUIRE(runs.size() == 3);
    size_t previous_end = 0;
    for (const auto &run : runs) {
        CHECK(run.first_segment == previous_end);
        REQUIRE(run.end_segment > run.first_segment);
        CHECK(run.end_segment - run.first_segment <= 2047);
        REQUIRE(run.polyline.points.size() == 2);
        CHECK(run.polyline.points.front() == points[run.first_segment]);
        CHECK(run.polyline.points.back() == points[run.end_segment]);
        CHECK_FALSE(motion_run_contains_arc(run));
        previous_end = run.end_segment;
    }
    CHECK(previous_end == segments.size());
    CHECK(runs[0].polyline.points.back() == runs[1].polyline.points.front());
    CHECK(runs[1].polyline.points.back() == runs[2].polyline.points.front());
    CHECK(motion_run_length_mm(runs[0]) + motion_run_length_mm(runs[1]) +
          motion_run_length_mm(runs[2]) == Approx(50.0));
    size_t callbacks = 0;
    CHECK_THROWS_AS(texture_mapping_line_width_motion_runs(segments, scale_(0.002), [&]() {
        if (++callbacks == 4)
            throw std::runtime_error("canceled motion fit");
    }), std::runtime_error);
    CHECK(callbacks == 4);
    CHECK(segments.front().start == points.front());
    CHECK(segments.back().target == points.back());
}

TEST_CASE("Malformed or skipped line-width segments request the original emitter without partial runs",
          "[texture-mapping][line-width-geometry][line-width-motion-runs]")
{
    const Points points {Point::new_scale(0.0, 0.0), Point::new_scale(1.0, 0.0),
                         Point::new_scale(2.0, 0.0)};
    auto segments = uniform_motion_segments(points);
    double tolerance = scale_(0.002);
    SECTION("Zero-length final geometry") { segments.back().target = segments.back().start; }
    SECTION("A nonzero sub-EPSILON leg must not become printable by concatenation") {
        segments.back().target = segments.back().start + Point(1, 0);
        REQUIRE(length_mm(segments.back().start, segments.back().target) < EPSILON);
    }
    SECTION("A zero target width") { segments.back().target_width_mm = 0.0; }
    SECTION("A negative flow scale") { segments.back().flow_scale = -0.1; }
    SECTION("A nonfinite target width") { segments.back().target_width_mm = std::numeric_limits<double>::infinity(); }
    SECTION("A nonfinite flow scale") { segments.back().flow_scale = std::numeric_limits<double>::quiet_NaN(); }
    SECTION("Invalid source provenance") { segments.back().source_segment_index = size_t(-1); }
    SECTION("A zero tolerance") { tolerance = 0.0; }
    SECTION("A nonfinite tolerance") { tolerance = std::numeric_limits<double>::quiet_NaN(); }
    CHECK(texture_mapping_line_width_motion_runs(segments, tolerance).empty());
    CHECK(segments.front().start == points.front());
    CHECK(segments.front().target == points[1]);
    CHECK(texture_mapping_line_width_motion_runs({}, scale_(0.002)).empty());
}

namespace {

Points bounded_primitive_fixture()
{
    // A reduced final-machine-path capture: every twelfth body point, plus the
    // original dense prefix, greedy middle transition, and endpoint transition.
    // The source was a .95 mm run at Z12.92; translation removes its placement.
    // Values are micrometers, not internal scaled units. Keeping only these 71
    // points avoids embedding the original 415-point project capture.
    const std::pair<int, int> micrometers[] = {
        {-10212, 13621}, {-10246, 13594}, {-10304, 13549}, {-10363, 13503},
        {-10421, 13458}, {-10480, 13412}, {-10538, 13367}, {-10597, 13322},
        {-10656, 13276}, {-10714, 13231}, {-10884, 13086}, {-11553, 12499},
        {-12193, 11879}, {-12796, 11222}, {-13366, 10536}, {-13900, 9821},
        {-14394, 9082}, {-14850, 8315}, {-15265, 7527}, {-15637, 6718},
        {-15971, 5893}, {-16258, 5047}, {-16500, 4189}, {-16703, 3279},
        {-16854, 2368}, {-16955, 1484}, {-17009, 594}, {-17017, -298},
        {-16981, -1188}, {-16893, -2074}, {-16761, -2955}, {-16580, -3859},
        {-16343, -4764}, {-16071, -5613}, {-15756, -6445}, {-15397, -7263},
        {-15235, -7595}, {-15202, -7662}, {-15170, -7729}, {-15133, -7796},
        {-15096, -7864}, {-15059, -7931}, {-15022, -7999}, {-14985, -8066},
        {-14948, -8134}, {-14911, -8201}, {-14874, -8269}, {-14837, -8336},
        {-14800, -8404}, {-14763, -8471}, {-14726, -8539}, {-14689, -8606},
        {-14648, -8673}, {-14525, -8873}, {-14026, -9640}, {-13505, -10363},
        {-12943, -11055}, {-12347, -11717}, {-11717, -12347}, {-11335, -12700},
        {-11280, -12750}, {-11224, -12799}, {-11169, -12849}, {-11110, -12898},
        {-11050, -12946}, {-10991, -12995}, {-10931, -13044}, {-10872, -13092},
        {-10812, -13141}, {-10753, -13190}, {-10685, -13228},
    };
    Points points;
    for (const auto &p : micrometers)
        points.emplace_back(coord_t(std::llround(double(p.first) * .001 / SCALING_FACTOR)),
                            coord_t(std::llround(double(p.second) * .001 / SCALING_FACTOR)));
    return points;
}

size_t primitive_command_count(const Polyline &polyline)
{
    size_t count = 0;
    for (const auto &part : polyline.fitting_result)
        count += part.path_type == EMovePathType::Linear_move ?
            part.end_point_index - part.start_point_index : 1;
    return count;
}

// Independent geometric oracle for complete finite source chords. Distance to
// a finite line is convex, so its endpoint maxima suffice. For a circular
// primitive the radial maximum is at an endpoint and its minimum is at the
// exact finite-chord projection of the center. Angular coverage additionally
// excludes a nearby circle reached in the wrong direction or outside the arc.
double maximum_original_chord_error_mm(const Points &source, const Polyline &fitted)
{
    const double invalid = std::numeric_limits<double>::infinity();
    if (source.size() < 2 || fitted.points.size() < 2 || fitted.fitting_result.empty() ||
        fitted.points.front() != source.front() || fitted.points.back() != source.back())
        return invalid;
    std::vector<size_t> original_indices;
    size_t cursor = 0;
    for (const Point &point : fitted.points) {
        while (cursor < source.size() && source[cursor] != point) ++cursor;
        if (cursor == source.size()) return invalid;
        original_indices.push_back(cursor++);
    }
    if (original_indices.back() + 1 != source.size()) return invalid;
    const auto mm = [](const Point &point) -> Vec2d { return point.cast<double>() * SCALING_FACTOR; };
    const auto finite_line_distance = [](const Vec2d &point, const Vec2d &a, const Vec2d &b) {
        const Vec2d edge = b - a;
        const double t = std::clamp((point - a).dot(edge) / edge.squaredNorm(), 0., 1.);
        return (point - (a + t * edge)).norm();
    };
    double maximum_error = 0.;
    size_t previous_end = 0;
    for (const auto &part : fitted.fitting_result) {
        if (part.start_point_index != previous_end || part.end_point_index <= part.start_point_index ||
            part.end_point_index >= fitted.points.size()) return invalid;
        previous_end = part.end_point_index;
        if (part.path_type == EMovePathType::Linear_move) {
            for (size_t i = part.start_point_index; i < part.end_point_index; ++i) {
                const Vec2d a = mm(fitted.points[i]), b = mm(fitted.points[i + 1]);
                if ((b - a).squaredNorm() == 0.) return invalid;
                for (size_t j = original_indices[i]; j <= original_indices[i + 1]; ++j)
                    maximum_error = std::max(maximum_error, finite_line_distance(mm(source[j]), a, b));
            }
        } else {
            if (part.path_type != EMovePathType::Arc_move_cw && part.path_type != EMovePathType::Arc_move_ccw)
                return invalid;
            const auto &arc = part.arc_data;
            if (!arc.is_valid() || !std::isfinite(arc.radius) || arc.radius <= 0. ||
                arc.start_point != fitted.points[part.start_point_index] ||
                arc.end_point != fitted.points[part.end_point_index]) return invalid;
            const Vec2d center = mm(arc.center);
            const double radius = arc.radius * SCALING_FACTOR;
            const double orientation = part.path_type == EMovePathType::Arc_move_ccw ? 1. : -1.;
            const Vec2d first = mm(arc.start_point) - center, last = mm(arc.end_point) - center;
            double expected_angle = std::atan2(orientation * cross(first, last), first.dot(last));
            if (expected_angle <= 0.) expected_angle += 2. * double(PI);
            double accumulated_angle = 0.;
            for (size_t j = original_indices[part.start_point_index]; j < original_indices[part.end_point_index]; ++j) {
                const Vec2d a = mm(source[j]) - center, b = mm(source[j + 1]) - center;
                const Vec2d chord = b - a;
                if (chord.squaredNorm() == 0.) return invalid;
                const double t = std::clamp(-a.dot(chord) / chord.squaredNorm(), 0., 1.);
                const double closest_radius = (a + t * chord).norm();
                maximum_error = std::max({maximum_error, std::abs(a.norm() - radius),
                    std::abs(b.norm() - radius), std::abs(closest_radius - radius)});
                const double step = std::atan2(orientation * cross(a, b), a.dot(b));
                if (step < -1e-10) return invalid;
                accumulated_angle += std::max(0., step);
            }
            if (std::abs(accumulated_angle - expected_angle) > 1e-8) return invalid;
        }
    }
    return previous_end + 1 == fitted.points.size() ? maximum_error : invalid;
}

void require_original_chords_within_budget(const std::vector<MotionSegment> &segments,
                                         const std::vector<TextureMappingLineWidthMotionRun> &runs,
                                         double tolerance_mm)
{
    REQUIRE_FALSE(runs.empty());
    size_t previous_end = 0;
    for (const auto &run : runs) {
        REQUIRE(run.first_segment == previous_end);
        REQUIRE(run.end_segment > run.first_segment);
        REQUIRE(run.end_segment <= segments.size());
        Points source{segments[run.first_segment].start};
        for (size_t i = run.first_segment; i < run.end_segment; ++i) {
            CHECK(run.target_width_mm == segments[i].target_width_mm);
            CHECK(run.flow_scale == segments[i].flow_scale);
            if (i > run.first_segment) {
                CHECK_FALSE(segments[i].starts_new_chain);
                CHECK(segments[i - 1].target == segments[i].start);
            }
            source.push_back(segments[i].target);
        }
        INFO("complete chord error mm=" << maximum_original_chord_error_mm(source, run.polyline));
        CHECK(maximum_original_chord_error_mm(source, run.polyline) <= tolerance_mm + 1e-10);
        CHECK(run.polyline.points.front() == source.front());
        CHECK(run.polyline.points.back() == source.back());
        previous_end = run.end_segment;
    }
    CHECK(previous_end == segments.size());
}

} // namespace

TEST_CASE("Mapping primitive merging removes greedy fragments without swallowing the endpoint transition",
          "[texture-mapping][line-width-geometry][line-width-motion-runs][mapping-primitive-merge]")
{
    const Points points = bounded_primitive_fixture();
    constexpr double tolerance_mm = .012;
    const auto segments = uniform_motion_segments(points, .95, 1.);
    Polyline old_proposal(points);
    old_proposal.simplify(scale_(tolerance_mm * .5));
    old_proposal.simplify_by_fitting_arc(scale_(tolerance_mm * .5));
    const size_t old_commands = maximum_original_chord_error_mm(points, old_proposal) <= tolerance_mm ?
        primitive_command_count(old_proposal) : segments.size();
    REQUIRE(old_commands > 2);
    const auto runs = texture_mapping_line_width_motion_runs(segments, scale_(tolerance_mm));
    require_original_chords_within_budget(segments, runs, tolerance_mm);
    REQUIRE(runs.size() == 1);
    const auto &fitted = runs.front().polyline;
    INFO("legacy commands=" << old_commands << " accepted commands=" << primitive_command_count(fitted));
    CHECK(primitive_command_count(fitted) < old_commands);
    REQUIRE_FALSE(fitted.fitting_result.empty());
    const auto &first = fitted.fitting_result.front();
    REQUIRE(first.path_type == EMovePathType::Arc_move_ccw);
    CHECK(first.start_point_index == 0);
    // The first arc must absorb both the old short prefix and the dense middle
    // fragmentation. A real off-circle tail may remain a line or a small arc.
    const auto end = std::find(points.begin(), points.end(), fitted.points[first.end_point_index]);
    REQUIRE(end != points.end());
    CHECK(size_t(std::distance(points.begin(), end)) >= 52);
    CHECK(first.end_point_index + 1 < fitted.points.size());
    CHECK(primitive_command_count(fitted) >= 2);
    CHECK(fitted.points.front() == points.front());
    CHECK(fitted.points.back() == points.back());
    // The final endpoint is genuinely closer to the center, not noisy copies
    // of the same circle that a convenient whole-ring fit could erase.
    CHECK((points.front().cast<double>().norm() - points.back().cast<double>().norm()) * SCALING_FACTOR > .015);
}

TEST_CASE("Mapping primitive merging keeps exact flow width chain and gap anchors",
          "[texture-mapping][line-width-geometry][line-width-motion-runs][mapping-primitive-merge]")
{
    const Points points = bounded_primitive_fixture();
    auto segments = uniform_motion_segments(points, .95, 1.);
    for (size_t i = 20; i < segments.size(); ++i)
        segments[i].target_width_mm = std::nextafter(.95, 1.);
    for (size_t i = 35; i < segments.size(); ++i)
        segments[i].flow_scale = std::nextafter(1., 2.);
    segments[45].starts_new_chain = true;
    const Point gap(3, -2);
    for (size_t i = 55; i < segments.size(); ++i) {
        segments[i].start += gap;
        segments[i].target += gap;
    }
    const auto runs = texture_mapping_line_width_motion_runs(segments, scale_(.012));
    require_original_chords_within_budget(segments, runs, .012);
    REQUIRE(runs.size() == 5);
    const size_t begins[] = {0, 20, 35, 45, 55};
    for (size_t i = 0; i < runs.size(); ++i) {
        CHECK(runs[i].first_segment == begins[i]);
        CHECK(runs[i].polyline.points.front() == segments[begins[i]].start);
        if (i > 0 && begins[i] != 55)
            CHECK(runs[i - 1].polyline.points.back() == runs[i].polyline.points.front());
    }
    CHECK(runs[3].polyline.points.back() != runs[4].polyline.points.front());
}

TEST_CASE("Mapping rejects accumulated two-stage fitting error against the complete source",
          "[texture-mapping][line-width-geometry][line-width-motion-runs][mapping-primitive-merge]")
{
    // A shallow radial wave plus finer alternating displacement: DP may discard
    // the latter within .012 mm, and fitting the remaining wave may spend that
    // budget again. Both stages individually accepting a candidate does not
    // establish its accuracy against the untouched source.
    constexpr size_t count = 360;
    constexpr double tolerance_mm = .012;
    Points points;
    for (size_t i = 0; i <= count; ++i) {
        const double theta = (double(i) / count) * (2. * double(PI) / 3.);
        const double radius = 10. + .01 * std::sin(5. * theta) + .008 * ((i & 1) ? -1. : 1.);
        points.emplace_back(coord_t(std::llround(radius * std::cos(theta) / SCALING_FACTOR)),
                            coord_t(std::llround(radius * std::sin(theta) / SCALING_FACTOR)));
    }
    Polyline loose_proposal(points);
    loose_proposal.simplify(scale_(tolerance_mm));
    loose_proposal.simplify_by_fitting_arc(scale_(tolerance_mm));
    REQUIRE(std::any_of(loose_proposal.fitting_result.begin(), loose_proposal.fitting_result.end(),
        [](const auto &part) {
            return part.path_type == EMovePathType::Arc_move_ccw ||
                   part.path_type == EMovePathType::Arc_move_cw;
        }));
    const double loose_error = maximum_original_chord_error_mm(points, loose_proposal);
    REQUIRE(std::isfinite(loose_error));
    // The independently measured candidate is about .02118 mm off the source,
    // comfortably beyond the total budget, not a marginal floating-point case.
    REQUIRE(loose_error > tolerance_mm + .001);
    const auto segments = uniform_motion_segments(points, .95, 1.);
    const auto runs = texture_mapping_line_width_motion_runs(segments, scale_(tolerance_mm));
    require_original_chords_within_budget(segments, runs, tolerance_mm);
    REQUIRE(runs.size() == 1);
    CHECK(runs.front().polyline.points.front() == points.front());
    CHECK(runs.front().polyline.points.back() == points.back());
    // Safe local fits or linear simplification remain eligible; only adoption
    // of the inaccurate whole candidate is forbidden.
    CHECK(maximum_original_chord_error_mm(points, runs.front().polyline) < loose_error);
}

TEST_CASE("Mapping wipe compaction preserves a reversed two-millimeter wipe prefix",
          "[texture-mapping][line-width-geometry][mapping-wipe-compaction]")
{
    const coord_t sample_step = scaled<coord_t>(.1);
    Point step(sample_step, 0);
    SECTION("Horizontal machine samples") {}
    SECTION("Vertical machine samples") { step = Point(0, sample_step); }
    SECTION("Descending diagonal machine samples") { step = Point(-sample_step, sample_step); }
    Points points;
    for (coord_t i = 0; i <= 80; ++i)
        points.emplace_back(step.x() * i, step.y() * i);
    Polyline original(points), compact(points);
    compact.fitting_result.push_back({0, points.size() - 1, EMovePathType::Linear_move, ArcSegment()});
    texture_mapping_compact_line_width_wipe_path(compact);
    REQUIRE(compact.points.size() == 2);
    CHECK(compact.points.front() == points.front());
    CHECK(compact.points.back() == points.back());
    CHECK(compact.fitting_result.empty());
    CHECK(compact.length() * SCALING_FACTOR == Approx(original.length() * SCALING_FACTOR).margin(SCALING_FACTOR));

    // Wipe reverses the last actual extrusion chain, then retains its first
    // wipe_dist of travel. Compression must not change that physical path.
    original.reverse();
    compact.reverse();
    original.clip_end(original.length() - scale_(2.));
    compact.clip_end(compact.length() - scale_(2.));
    REQUIRE(original.points.size() >= 2);
    REQUIRE(compact.points.size() == 2);
    CHECK(original.points.front() == compact.points.front());
    CHECK(original.points.front() == points.back());
    CHECK((original.points.back().cast<double>() - compact.points.back().cast<double>()).norm() *
          SCALING_FACTOR <= 2. * SCALING_FACTOR);
    CHECK(original.length() * SCALING_FACTOR == Approx(2.).margin(2. * SCALING_FACTOR));
    CHECK(compact.length() * SCALING_FACTOR == Approx(original.length() * SCALING_FACTOR).margin(2. * SCALING_FACTOR));
}

TEST_CASE("Mapping wipe compaction keeps exact integer barriers and invalidates only changed fits",
          "[texture-mapping][line-width-geometry][mapping-wipe-compaction]")
{
    Points points{Point(0, 0), Point(10000, 0), Point(10000, 10000)};
    Points expected = points;
    SECTION("A real corner is retained") {}
    SECTION("A near-collinear corner is retained") {
        points = {Point(0, 0), Point(10000, 10000), Point(20000, 20001)};
        expected = points;
    }
    SECTION("A same-line reversal is retained") {
        points = {Point(0, 0), Point(20000, 0), Point(10000, 0)};
        expected = points;
    }
    SECTION("Adjacent duplicate points are barriers on both sides") {
        points = {Point(0, 0), Point(10000, 0), Point(10000, 0), Point(20000, 0)};
        expected = points;
    }
    SECTION("A closed returning chain keeps its turnaround and repeated seam") {
        points = {Point(0, 0), Point(10000, 0), Point(0, 0)};
        expected = points;
    }
    SECTION("A closed contour compacts only its same-direction edge interior") {
        points = {Point(0, 0), Point(10000, 0), Point(20000, 0), Point(20000, 10000),
                  Point(0, 10000), Point(0, 0)};
        expected = {Point(0, 0), Point(20000, 0), Point(20000, 10000), Point(0, 10000), Point(0, 0)};
    }
    SECTION("A determinant of minus one at the signed 32-bit coordinate limits is retained") {
        // u=(2147483647,2147483646), v=(2147483646,2147483645):
        // det(u,v)=-1, although its two large products round to the same double.
        const coord_t minimum = -2147483647 - 1, maximum = 2147483647;
        points = {Point(minimum, minimum + 2), Point(-1, 0), Point(maximum - 2, maximum - 2)};
        expected = points;
    }
    SECTION("A truly collinear span across the entire signed 32-bit range is compacted") {
        const coord_t minimum = -2147483647 - 1, maximum = 2147483647;
        points = {Point(minimum, minimum), Point(0, 0), Point(maximum, maximum)};
        expected = {points.front(), points.back()};
    }
    SECTION("The same large-span collinearity is exact in the reverse direction") {
        const coord_t minimum = -2147483647 - 1, maximum = 2147483647;
        points = {Point(maximum, maximum), Point(0, 0), Point(minimum, minimum)};
        expected = {points.front(), points.back()};
    }
    Polyline compact(points);
    compact.fitting_result.push_back({0, points.size() - 1, EMovePathType::Linear_move, ArcSegment()});
    texture_mapping_compact_line_width_wipe_path(compact);
    CHECK(compact.points == expected);
    CHECK(compact.points.front() == points.front());
    CHECK(compact.points.back() == points.back());
    if (expected == points) {
        REQUIRE(compact.fitting_result.size() == 1);
        CHECK(compact.fitting_result.front().start_point_index == 0);
        CHECK(compact.fitting_result.front().end_point_index == points.size() - 1);
        CHECK(compact.fitting_result.front().path_type == EMovePathType::Linear_move);
    } else {
        CHECK(compact.fitting_result.empty());
    }
    // Deliberately compare integer points only here: legacy Polyline length
    // arithmetic is not part of this regression at extreme coordinate spans.
}

TEST_CASE("Mapping wipe tolerance reduces curved sampling within one finite-path budget",
          "[texture-mapping][line-width-geometry][mapping-wipe-compaction][mapping-wipe-tolerance]")
{
    constexpr double tolerance_mm = .012;
    Points circle_points;
    for (size_t i = 0; i <= 400; ++i) {
        const double angle = double(i) * .08 / 30.;
        circle_points.emplace_back(coord_t(std::llround(30. * std::cos(angle) / SCALING_FACTOR)),
                                   coord_t(std::llround(30. * std::sin(angle) / SCALING_FACTOR)));
    }
    const Polyline long_circle(circle_points);
    const auto retain_reversed_two_mm = [](Polyline path) {
        path.reverse();
        path.clip_end(path.length() - scale_(2.));
        return path;
    };
    Polyline source = retain_reversed_two_mm(long_circle);
    double scaled_tolerance = scale_(tolerance_mm);
    bool exact_only = false, clip_after_compaction = false, major_reduction = true;
    Points expected;

    SECTION("A reversed two-millimeter dense arc keeps both original clip endpoints") {}
    SECTION("A long cached arc can be compacted before reverse and downstream clipping") {
        // More than 256 points also exercises the bounded-block path. The
        // downstream clipped endpoint may move within tolerance, not arbitrarily.
        source = long_circle;
        clip_after_compaction = true;
    }
    SECTION("One-integer-unit angular noise can be removed without arc metadata") {
        source = Polyline(Points{Point(0, 0), Point(10000, 1), Point(20000, -1),
                                 Point(30000, 1), Point(40000, -1), Point(50000, 0)});
        expected = {source.first_point(), source.last_point()};
    }
    SECTION("A tiny real return duplicate and right-angle anchors are retained") {
        source = Polyline(Points{Point(0, 0), Point(10000, 0), Point(9900, 0),
                                 Point(9900, 10000), Point(9900, 10000), Point(20000, 10000)});
        expected = source.points;
        major_reduction = false;
    }
    SECTION("A closed contour keeps its original seam and real corners") {
        source = Polyline(Points{Point(0, 0), Point(10000, 0), Point(20000, 0),
                                 Point(20000, 20000), Point(0, 20000), Point(0, 0)});
        expected = {Point(0, 0), Point(20000, 0), Point(20000, 20000), Point(0, 20000), Point(0, 0)};
        major_reduction = false;
    }
    SECTION("Zero tolerance retains the default exact-only behavior on a curve") {
        scaled_tolerance = 0.;
        exact_only = true;
    }
    SECTION("NaN tolerance retains the default exact-only behavior on a curve") {
        scaled_tolerance = std::numeric_limits<double>::quiet_NaN();
        exact_only = true;
    }

    Polyline compact(source.points);
    compact.fitting_result.push_back({0, compact.points.size() - 1, EMovePathType::Linear_move, ArcSegment()});
    if (exact_only) {
        Polyline exact(source.points);
        texture_mapping_compact_line_width_wipe_path(exact);
        expected = exact.points;
        REQUIRE(expected.size() > 2);
    }
    texture_mapping_compact_line_width_wipe_path(compact, scaled_tolerance);
    REQUIRE(compact.points.size() >= 2);
    CHECK(compact.first_point() == source.first_point());
    CHECK(compact.last_point() == source.last_point());
    if (!expected.empty())
        CHECK(compact.points == expected);
    if (!exact_only && major_reduction)
        CHECK(compact.points.size() * 2 < source.points.size());
    if (compact.points != source.points)
        CHECK(compact.fitting_result.empty());
    else {
        REQUIRE(compact.fitting_result.size() == 1);
        CHECK(compact.fitting_result.front().end_point_index == source.points.size() - 1);
    }

    // Ignore only zero-length geometric legs for this oracle; the direct point
    // comparison above still requires their duplicate barriers to survive.
    const auto without_adjacent_duplicates = [](const Points &input) {
        Points output;
        for (const Point &point : input)
            if (output.empty() || output.back() != point) output.push_back(point);
        return output;
    };
    const Points original_points = without_adjacent_duplicates(source.points);
    Polyline as_lines(without_adjacent_duplicates(compact.points));
    as_lines.fitting_result.push_back({0, as_lines.points.size() - 1, EMovePathType::Linear_move, ArcSegment()});
    // All finite original chords must remain in each replacement segment's
    // tolerance capsule. Continuity between its shared endpoints makes finite
    // projection cover that entire replacement chord, bounding both directions.
    CHECK(maximum_original_chord_error_mm(original_points, as_lines) <=
          (exact_only ? 0. : tolerance_mm) + 1e-10);

    if (clip_after_compaction) {
        const Polyline original_clip = retain_reversed_two_mm(long_circle);
        compact = retain_reversed_two_mm(std::move(compact));
        REQUIRE(compact.points.size() >= 2);
        CHECK(compact.points.size() * 2 < original_clip.points.size());
        CHECK(compact.first_point() == original_clip.first_point());
        CHECK((compact.last_point().cast<double>() - original_clip.last_point().cast<double>()).norm() *
              SCALING_FACTOR <= tolerance_mm + 2. * SCALING_FACTOR);
        CHECK(compact.length() * SCALING_FACTOR == Approx(2.).margin(2. * SCALING_FACTOR));
    }
}

namespace {

Points sampled_motion_circle(double radius_mm, size_t count, double angle = 2. * double(PI))
{
    Points points;
    for (size_t i = 0; i <= count; ++i) {
        const double theta = angle * double(i) / double(count);
        points.push_back(Point::new_scale(radius_mm * std::cos(theta), radius_mm * std::sin(theta)));
    }
    return points;
}

// The reference material is immaterial to the tests, but using the actual
// rounded-rectangle formula makes width and flow represent one cross-section.
double motion_test_area(double width_mm)
{
    constexpr double height_mm = .2;
    return height_mm * (width_mm - height_mm * (1. - double(PI) / 4.));
}

// This oracle checks all untouched source chords, not the points left by DP.
// It also checks source-length-weighted attributes and the material budget
// of the complete input path, independently of internal run boundaries.
// G1 simplification retains the .1% material budget; optional arcs use the
// ordinary ArcFitter length tolerance and extrude over the actual arc length.
void require_simplified_motion_budget(const std::vector<MotionSegment> &segments,
                                     const std::vector<TextureMappingLineWidthMotionRun> &runs,
                                     double tolerance_mm, bool arc_enabled, bool merge_attributes)
{
    REQUIRE_FALSE(runs.empty());
    size_t previous_end = 0;
    double original_volume = 0., emitted_volume = 0.;
    for (const auto &run : runs) {
        INFO("source range [" << run.first_segment << ", " << run.end_segment << ")");
        REQUIRE(run.first_segment == previous_end);
        REQUIRE(run.end_segment > run.first_segment);
        REQUIRE(run.end_segment <= segments.size());
        REQUIRE(run.polyline.points.size() >= 2);
        REQUIRE_FALSE(run.polyline.fitting_result.empty());
        CHECK(run.polyline.points.front() == segments[run.first_segment].start);
        CHECK(run.polyline.points.back() == segments[run.end_segment - 1].target);
        if (!arc_enabled)
            CHECK_FALSE(motion_run_contains_arc(run));
        Points source {segments[run.first_segment].start};
        double source_length = 0., source_volume = 0., weighted_width = 0.;
        double maximum_width_error = 0.;
        const bool protected_run = segments[run.first_segment].preserve_geometry;
        for (size_t i = run.first_segment; i < run.end_segment; ++i) {
            const auto &segment = segments[i];
            if (i != run.first_segment) {
                CHECK_FALSE(segment.starts_new_chain);
                CHECK(segments[i - 1].target == segment.start);
                CHECK(segment.source_segment_index >= segments[i - 1].source_segment_index);
            }
            CHECK(segment.preserve_geometry == protected_run);
            const double length = length_mm(segment.start, segment.target);
            source_length += length;
            source_volume += length * segment.flow_scale;
            weighted_width += length * segment.target_width_mm;
            maximum_width_error = std::max(maximum_width_error,
                std::abs(run.target_width_mm - segment.target_width_mm));
            if (!merge_attributes || protected_run) {
                CHECK(run.flow_scale == segment.flow_scale);
                CHECK(run.target_width_mm == segment.target_width_mm);
            } else {
                CHECK(std::abs(run.flow_scale - segment.flow_scale) /
                      segment.flow_scale <= .01 + 1e-10);
            }
            source.push_back(segment.target);
        }
        const double geometric_error = maximum_original_chord_error_mm(source, run.polyline);
        REQUIRE(std::isfinite(geometric_error));
        if (protected_run) {
            CHECK_FALSE(motion_run_contains_arc(run));
            CHECK(geometric_error <= 1e-12);
            for (size_t i = 1; i + 1 < source.size(); ++i) {
                const int64_t ax = int64_t(source[i].x()) - int64_t(source[i - 1].x());
                const int64_t ay = int64_t(source[i].y()) - int64_t(source[i - 1].y());
                const int64_t bx = int64_t(source[i + 1].x()) - int64_t(source[i].x());
                const int64_t by = int64_t(source[i + 1].y()) - int64_t(source[i].y());
                const bool collinear = Int128::sign_determinant_2x2_filtered(ax, ay, bx, by) == 0;
                if (!collinear || double(ax) * double(bx) + double(ay) * double(by) <= 0.)
                    CHECK(std::find(run.polyline.points.begin(), run.polyline.points.end(), source[i]) !=
                          run.polyline.points.end());
            }
        }
        CHECK(geometric_error + maximum_width_error * .5 <= tolerance_mm + 1e-9);
        CHECK(run.flow_scale == Approx(source_volume / source_length).margin(1e-12));
        CHECK(run.target_width_mm == Approx(weighted_width / source_length).margin(1e-12));
        const double output_volume = motion_run_length_mm(run) * run.flow_scale;
        original_volume += source_volume;
        emitted_volume += output_volume;
        previous_end = run.end_segment;
    }
    CHECK(previous_end == segments.size());
    const double material_tolerance = arc_enabled ? DEFAULT_ARC_LENGTH_PERCENT_TOLERANCE : .001;
    CHECK(std::abs(emitted_volume - original_volume) / original_volume <= material_tolerance + 1e-9);
}

size_t simplified_motion_commands(const std::vector<TextureMappingLineWidthMotionRun> &runs)
{
    size_t commands = 0;
    for (const auto &run : runs)
        commands += primitive_command_count(run.polyline);
    return commands;
}

} // namespace

TEST_CASE("Mapping straight simplification is independent of arc fitting and modulation mode",
          "[texture-mapping][line-width-geometry][mapping-motion-simplification]")
{
    bool arc_enabled = false, merge_attributes = false;
    SECTION("Line width with arcs disabled") { merge_attributes = true; }
    SECTION("Line width with arcs enabled") { merge_attributes = true; arc_enabled = true; }
    SECTION("Path V2 with arcs disabled") {}
    SECTION("Path V2 with arcs enabled") { arc_enabled = true; }
    Points points;
    for (size_t i = 0; i <= 100; ++i)
        points.push_back(Point::new_scale(double(i) * .08, 0.));
    const auto segments = uniform_motion_segments(points, .95, 1.);
    const auto runs = texture_mapping_simplified_motion_runs(
        segments, scale_(.012), arc_enabled, merge_attributes);
    require_simplified_motion_budget(segments, runs, .012, arc_enabled, merge_attributes);
    REQUIRE(runs.size() == 1);
    CHECK((runs.front().polyline.points == Points {points.front(), points.back()}));
    CHECK(simplified_motion_commands(runs) == 1);
    CHECK_FALSE(motion_run_contains_arc(runs.front()));
    // Constant extrema retain exact material values rather than a rounded mean.
    CHECK(runs.front().target_width_mm == .95);
    CHECK(runs.front().flow_scale == 1.);
}

TEST_CASE("Mapping curves retain bounded G1 chords when arc fitting is disabled",
          "[texture-mapping][line-width-geometry][mapping-motion-simplification]")
{
    bool arc_enabled = false, merge_attributes = false;
    SECTION("Line width G1 curve") { merge_attributes = true; }
    SECTION("Line width optional arcs") { merge_attributes = true; arc_enabled = true; }
    SECTION("Path V2 G1 curve") {}
    SECTION("Path V2 optional arcs") { arc_enabled = true; }
    const Points points = sampled_motion_circle(17.5, 1440);
    const auto segments = uniform_motion_segments(points, .95, 1.);
    const auto runs = texture_mapping_simplified_motion_runs(
        segments, scale_(.012), arc_enabled, merge_attributes);
    require_simplified_motion_budget(segments, runs, .012, arc_enabled, merge_attributes);
    CHECK(simplified_motion_commands(runs) < segments.size() / 8);
    CHECK(runs.front().polyline.points.front() == points.front());
    CHECK(runs.back().polyline.points.back() == points.back());
    // Keep the saved seam and traversal order even for a closed uniform ring.
    for (const auto &run : runs)
        CHECK(run.polyline.points.front() != run.polyline.points.back());
    if (arc_enabled)
        CHECK(std::any_of(runs.begin(), runs.end(), motion_run_contains_arc));
}

TEST_CASE("Line width simplification averages nearby material using original segment lengths",
          "[texture-mapping][line-width-geometry][mapping-motion-simplification]")
{
    std::vector<MotionSegment> segments;
    Point previous = Point::new_scale(0., 0.);
    double x = 0.;
    const double reference_area = motion_test_area(.95);
    for (size_t i = 0; i < 24; ++i) {
        x += (i % 3 == 0 ? .04 : .12);
        const Point next = Point::new_scale(x, 0.);
        const double width = .5 + .001 * double(i % 3);
        segments.push_back({previous, next, motion_test_area(width) / reference_area, width, i, false});
        previous = next;
    }
    const auto runs = texture_mapping_simplified_motion_runs(segments, scale_(.012), false, true);
    require_simplified_motion_budget(segments, runs, .012, false, true);
    REQUIRE(runs.size() == 1);
    CHECK(simplified_motion_commands(runs) == 1);
    // Unequal source lengths distinguish a material-weighted mean from merely
    // averaging the widths of the original sampling records.
    CHECK(runs.front().target_width_mm != Approx(.501).margin(1e-7));
    CHECK(runs.front().flow_scale == Approx(motion_test_area(runs.front().target_width_mm) /
                                          reference_area).margin(1e-12));
}

TEST_CASE("Line width attribute simplification bounds whole ranges instead of adjacent drift",
          "[texture-mapping][line-width-geometry][mapping-motion-simplification]")
{
    Points points;
    for (size_t i = 0; i <= 100; ++i)
        points.push_back(Point::new_scale(double(i) * .08, 0.));
    auto segments = uniform_motion_segments(points);
    const double reference_area = motion_test_area(.95);
    for (size_t i = 0; i < segments.size(); ++i) {
        segments[i].target_width_mm = .42 + .0006 * double(i);
        segments[i].flow_scale = motion_test_area(segments[i].target_width_mm) / reference_area;
    }
    const auto runs = texture_mapping_simplified_motion_runs(segments, scale_(.012), false, true);
    require_simplified_motion_budget(segments, runs, .012, false, true);
    CHECK(runs.size() > 1);
    CHECK(runs.size() < segments.size() / 2);
}

TEST_CASE("Mapping simplification retains sharp material transitions and exact Path V2 attributes",
          "[texture-mapping][line-width-geometry][mapping-motion-simplification]")
{
    Points points;
    for (size_t i = 0; i <= 12; ++i)
        points.push_back(Point::new_scale(double(i) * .08, 0.));
    auto segments = uniform_motion_segments(points, .32, .5);
    bool merge_attributes = true;
    SECTION("Sharp texture change cannot be averaged into a neighboring color span") {
        for (size_t i = 6; i < segments.size(); ++i) {
            segments[i].target_width_mm = .95;
            segments[i].flow_scale = 1.6;
        }
    }
    SECTION("Path V2 preserves even floating point attribute boundaries") {
        merge_attributes = false;
        for (size_t i = 4; i < segments.size(); ++i)
            segments[i].target_width_mm = std::nextafter(.32, 1.);
        for (size_t i = 8; i < segments.size(); ++i)
            segments[i].flow_scale = std::nextafter(.5, 1.);
    }
    const auto runs = texture_mapping_simplified_motion_runs(segments, scale_(.012), false, merge_attributes);
    require_simplified_motion_budget(segments, runs, .012, false, merge_attributes);
    REQUIRE(runs.size() >= 2);
    for (size_t i = 1; i < segments.size(); ++i) {
        if (segments[i - 1].flow_scale == segments[i].flow_scale &&
            segments[i - 1].target_width_mm == segments[i].target_width_mm)
            continue;
        CHECK(std::any_of(runs.begin(), runs.end(), [i](const auto &run) { return run.first_segment == i; }));
    }
}

TEST_CASE("Mapping simplification shares the width and centerline error budget",
          "[texture-mapping][line-width-geometry][mapping-motion-simplification]")
{
    auto segments = uniform_motion_segments(sampled_motion_circle(10., 720), .9, 1.);
    const double reference_area = motion_test_area(.95);
    for (size_t i = 0; i < segments.size(); ++i) {
        segments[i].target_width_mm = .9 + .004 * double(i & 1);
        segments[i].flow_scale = motion_test_area(segments[i].target_width_mm) / reference_area;
    }
    bool arc_enabled = false;
    SECTION("Linear commands") {}
    SECTION("Optional arc commands") { arc_enabled = true; }
    const auto runs = texture_mapping_simplified_motion_runs(segments, scale_(.012), arc_enabled, true);
    require_simplified_motion_budget(segments, runs, .012, arc_enabled, true);
    CHECK(simplified_motion_commands(runs) < segments.size() / 4);
    CHECK(std::any_of(runs.begin(), runs.end(), [](const auto &run) { return run.end_segment > run.first_segment + 1; }));
}

TEST_CASE("Mapping linear simplification limits material loss on tight curves",
          "[texture-mapping][line-width-geometry][mapping-motion-simplification]")
{
    // Geometry alone permits quite coarse chords here. The material budget
    // must tighten them rather than increasing flow beyond the maximum width.
    const auto segments = uniform_motion_segments(sampled_motion_circle(.6, 720), .95, 1.);
    const auto runs = texture_mapping_simplified_motion_runs(segments, scale_(.012), false, true);
    require_simplified_motion_budget(segments, runs, .012, false, true);
    CHECK(simplified_motion_commands(runs) > 20);
    CHECK(simplified_motion_commands(runs) < segments.size() / 4);
    for (const auto &run : runs) {
        CHECK(run.flow_scale == 1.);
        CHECK(run.target_width_mm == .95);
    }
}

TEST_CASE("Mapping motion simplification keeps chain gaps provenance and protected spans",
          "[texture-mapping][line-width-geometry][mapping-motion-simplification]")
{
    Points points;
    for (size_t i = 0; i <= 20; ++i)
        points.push_back(Point::new_scale(double(i) * .08, .003 * std::sin(double(i))));
    auto segments = uniform_motion_segments(points);
    SECTION("A chain boundary with coincident coordinates") { segments[8].starts_new_chain = true; }
    SECTION("A genuine unmarked coordinate gap is not bridged") {
        for (size_t i = 8; i < segments.size(); ++i) {
            segments[i].start += Point::new_scale(.03, .01);
            segments[i].target += Point::new_scale(.03, .01);
        }
    }
    SECTION("Regressing source ownership remains a boundary") {
        for (size_t i = 8; i < segments.size(); ++i)
            segments[i].source_segment_index -= 8;
    }
    SECTION("Protected geometry and both neighboring transitions remain exact") {
        for (size_t i = 8; i < 12; ++i)
            segments[i].preserve_geometry = true;
    }
    const auto runs = texture_mapping_simplified_motion_runs(segments, scale_(.012), true, true);
    require_simplified_motion_budget(segments, runs, .012, true, true);
    CHECK(std::any_of(runs.begin(), runs.end(), [](const auto &run) { return run.first_segment == 8; }));
}

TEST_CASE("Mapping simplification preserves right angles reversals and deliberate seam gaps",
          "[texture-mapping][line-width-geometry][mapping-motion-simplification]")
{
    SECTION("Right angle") {
        const Points points {Point::new_scale(0., 0.), Point::new_scale(1., 0.), Point::new_scale(1., 1.)};
        const auto segments = uniform_motion_segments(points);
        const auto runs = texture_mapping_simplified_motion_runs(segments, scale_(.5), false, true);
        require_simplified_motion_budget(segments, runs, .5, false, true);
        REQUIRE(runs.size() == 2);
        CHECK(runs.front().polyline.points.back() == points[1]);
        CHECK(runs.back().polyline.points.front() == points[1]);
    }
    SECTION("Reversal") {
        const Points points {Point::new_scale(0., 0.), Point::new_scale(1., 0.), Point::new_scale(.96, 0.)};
        const auto segments = uniform_motion_segments(points);
        const auto runs = texture_mapping_simplified_motion_runs(segments, scale_(.1), true, true);
        require_simplified_motion_budget(segments, runs, .1, true, true);
        REQUIRE(runs.size() == 2);
        CHECK(runs.front().polyline.points.back() == points[1]);
        CHECK(runs.back().polyline.points.front() == points[1]);
    }
    SECTION("An open clipped loop keeps its original seam anchors") {
        const Points points = sampled_motion_circle(10., 720, 2. * double(PI) - .004);
        const auto segments = uniform_motion_segments(points, .95, 1.);
        const auto runs = texture_mapping_simplified_motion_runs(segments, scale_(.012), false, true);
        require_simplified_motion_budget(segments, runs, .012, false, true);
        CHECK(runs.front().polyline.points.front() == points.front());
        CHECK(runs.back().polyline.points.back() == points.back());
        CHECK(length_mm(runs.front().polyline.points.front(), runs.back().polyline.points.back()) ==
              Approx(length_mm(points.front(), points.back())).margin(1e-12));
    }
}

TEST_CASE("Malformed Mapping motion does not publish partial simplification",
          "[texture-mapping][line-width-geometry][mapping-motion-simplification]")
{
    const Points points {Point::new_scale(0., 0.), Point::new_scale(1., 0.), Point::new_scale(2., 0.)};
    auto segments = uniform_motion_segments(points);
    double tolerance = scale_(.012);
    SECTION("Zero length") { segments.back().target = segments.back().start; }
    SECTION("Skipped sub-EPSILON length") { segments.back().target = segments.back().start + Point(1, 0); }
    SECTION("Zero width") { segments.back().target_width_mm = 0.; }
    SECTION("Nonfinite width") { segments.back().target_width_mm = std::numeric_limits<double>::infinity(); }
    SECTION("Negative flow") { segments.back().flow_scale = -.1; }
    SECTION("Nonfinite flow") { segments.back().flow_scale = std::numeric_limits<double>::quiet_NaN(); }
    SECTION("Invalid provenance") { segments.back().source_segment_index = size_t(-1); }
    SECTION("Zero tolerance") { tolerance = 0.; }
    SECTION("Negative tolerance") { tolerance = -1.; }
    SECTION("Nonfinite tolerance") { tolerance = std::numeric_limits<double>::quiet_NaN(); }
    CHECK(texture_mapping_simplified_motion_runs(segments, tolerance, false, true).empty());
    CHECK(texture_mapping_simplified_motion_runs(segments, tolerance, true, false).empty());
    CHECK(texture_mapping_simplified_motion_runs({}, scale_(.012), false, true).empty());
    CHECK(segments.front().start == points.front());
    CHECK(segments.front().target == points[1]);
}

TEST_CASE("Canceling Mapping simplification leaves its source untouched",
          "[texture-mapping][line-width-geometry][mapping-motion-simplification]")
{
    Points points;
    for (size_t i = 0; i <= 5000; ++i)
        points.push_back(Point::new_scale(double(i) * .01, 0.));
    const auto segments = uniform_motion_segments(points);
    size_t callbacks = 0;
    CHECK_THROWS_AS(texture_mapping_simplified_motion_runs(segments, scale_(.012), true, true, [&]() {
        if (++callbacks == 4)
            throw std::runtime_error("cancel simplified motion");
    }), std::runtime_error);
    CHECK(callbacks == 4);
    REQUIRE(segments.size() + 1 == points.size());
    for (size_t i = 0; i < segments.size(); ++i) {
        CHECK(segments[i].start == points[i]);
        CHECK(segments[i].target == points[i + 1]);
        CHECK(segments[i].target_width_mm == .32);
        CHECK(segments[i].flow_scale == .7);
        CHECK(segments[i].source_segment_index == i);
    }
}

TEST_CASE("Closed Mapping simplification recomputes material for its retained source ranges",
          "[texture-mapping][line-width-geometry][mapping-motion-simplification]")
{
    // Equal sample counts deliberately cover very different lengths: the first
    // half occupies 30 degrees, the second 330. An entire-loop material mean
    // must not be retained after opening the fit at an exact half-range anchor.
    constexpr size_t count = 720;
    Points points;
    for (size_t i = 0; i <= count; ++i) {
        const double theta = i <= count / 2 ?
            (double(i) / (count / 2)) * double(PI) / 6. :
            double(PI) / 6. + (double(i - count / 2) / (count / 2)) * 11. * double(PI) / 6.;
        points.push_back(Point::new_scale(10. * std::cos(theta), 10. * std::sin(theta)));
    }
    auto segments = uniform_motion_segments(points);
    for (size_t i = 0; i < segments.size(); ++i) {
        segments[i].flow_scale = i < count / 2 ? .995 : 1.0049;
        segments[i].target_width_mm = .5 + .5 * (segments[i].flow_scale - .995);
    }
    bool arc_enabled = false;
    SECTION("Closed G1 material ranges") {}
    SECTION("Closed optional arc material ranges") { arc_enabled = true; }
    const auto runs = texture_mapping_simplified_motion_runs(segments, scale_(.012), arc_enabled, true);
    require_simplified_motion_budget(segments, runs, .012, arc_enabled, true);
    REQUIRE(runs.size() >= 2);
    CHECK(runs.front().polyline.points.front() == points.front());
    CHECK(runs.back().polyline.points.back() == points.back());
    CHECK(runs.front().flow_scale < runs.back().flow_scale - .005);
    CHECK(runs.front().target_width_mm < runs.back().target_width_mm - .002);
}

TEST_CASE("Mapping motion handles extreme coordinate differences without integer overflow",
          "[texture-mapping][line-width-geometry][mapping-motion-simplification]")
{
    constexpr coord_t minimum = -2147483647 - 1, maximum = 2147483647;
    Points points;
    SECTION("An entire signed 32-bit diagonal") {
        points = {Point(minimum, minimum), Point(0, 0), Point(maximum, maximum)};
    }
    SECTION("The same diagonal in reverse") {
        points = {Point(maximum, maximum), Point(0, 0), Point(minimum, minimum)};
    }
    SECTION("Large finite chords with a real bend") {
        points = {Point(minimum, minimum), Point(-1, maximum / 2), Point(maximum, maximum)};
    }
    const auto segments = uniform_motion_segments(points, .95, 1.);
    for (const bool arc_enabled : {false, true}) {
        const auto runs = texture_mapping_simplified_motion_runs(segments, scale_(.012), arc_enabled, true);
        require_simplified_motion_budget(segments, runs, .012, arc_enabled, true);
        CHECK(runs.front().polyline.points.front() == points.front());
        CHECK(runs.back().polyline.points.back() == points.back());
        for (const auto &run : runs)
            CHECK_FALSE(motion_run_contains_arc(run));
    }
}

TEST_CASE("Mapping simplification cannot cross another extrusion chain",
          "[texture-mapping][line-width-geometry][mapping-motion-simplification]")
{
    const Points points {Point::new_scale(0., 0.), Point::new_scale(1., .01), Point::new_scale(2., 0.)};
    auto segments = uniform_motion_segments(points);
    segments.push_back({Point::new_scale(1., -.02), Point::new_scale(1., .005), .7, .32, 2, true});
    const Line obstacle(segments.back().start, segments.back().target);
    Point hit;
    REQUIRE_FALSE(Line(points[0], points[1]).intersection(obstacle, &hit));
    REQUIRE_FALSE(Line(points[1], points[2]).intersection(obstacle, &hit));
    // Pure DP would accept the .01 mm deviation and introduce a crossing.
    REQUIRE(Line(points.front(), points.back()).intersection(obstacle, &hit));
    bool arc_enabled = false;
    SECTION("Linear candidates") {}
    SECTION("Optional arc candidates") { arc_enabled = true; }
    const auto runs = texture_mapping_simplified_motion_runs(segments, scale_(.012), arc_enabled, true);
    require_simplified_motion_budget(segments, runs, .012, arc_enabled, true);
    CHECK(std::any_of(runs.begin(), runs.end(), [&](const auto &run) {
        return std::find(run.polyline.points.begin(), run.polyline.points.end(), points[1]) != run.polyline.points.end();
    }));
    for (const auto &run : runs) {
        if (run.first_segment >= 2)
            continue;
        CHECK_FALSE(motion_run_contains_arc(run));
        for (size_t i = 1; i < run.polyline.points.size(); ++i)
            CHECK_FALSE(Line(run.polyline.points[i - 1], run.polyline.points[i]).intersection(obstacle, &hit));
    }
}

TEST_CASE("Exact collinear Mapping simplification remains eligible beside a nearby chain",
          "[texture-mapping][line-width-geometry][mapping-motion-simplification]")
{
    const Points first {Point::new_scale(0., 0.), Point::new_scale(1., 0.), Point::new_scale(2., 0.)};
    auto segments = uniform_motion_segments(first, .95, 1.);
    const Point shift = Point::new_scale(0., .005);
    auto second = uniform_motion_segments(Points {first[0] + shift, first[1] + shift, first[2] + shift}, .95, 1.);
    second.front().starts_new_chain = true;
    for (auto &segment : second)
        segment.source_segment_index += 2;
    segments.insert(segments.end(), second.begin(), second.end());
    bool arc_enabled = false;
    SECTION("Exact G1 candidates") {}
    SECTION("Optional arcs retain exact G1 candidates") { arc_enabled = true; }
    const auto runs = texture_mapping_simplified_motion_runs(segments, scale_(.012), arc_enabled, true);
    require_simplified_motion_budget(segments, runs, .012, arc_enabled, true);
    REQUIRE(runs.size() == 2);
    CHECK(simplified_motion_commands(runs) == 2);
    CHECK((runs[0].polyline.points == Points {first.front(), first.back()}));
    CHECK((runs[1].polyline.points == Points {first.front() + shift, first.back() + shift}));
    for (const auto &run : runs) {
        CHECK_FALSE(motion_run_contains_arc(run));
        CHECK(run.target_width_mm == .95);
        CHECK(run.flow_scale == 1.);
    }
    Point hit;
    CHECK_FALSE(Line(runs[0].polyline.points.front(), runs[0].polyline.points.back()).intersection(
        Line(runs[1].polyline.points.front(), runs[1].polyline.points.back()), &hit));
}

TEST_CASE("Mapping arc simplification retains dense tessellated circle compaction",
          "[texture-mapping][line-width-geometry][mapping-motion-simplification]")
{
    // A 360-facet mesh, followed by uneven 1/2/3-way image sampling of each
    // finite facet. Small deterministic radial noise prevents this regression
    // from relying on mathematically perfect, uniformly spaced circle points.
    constexpr size_t facets = 360;
    Points vertices;
    for (size_t i = 0; i <= facets; ++i) {
        const double theta = 2. * double(PI) * double(i) / facets;
        const double radius = 17.5 + .0001 * std::sin(17. * theta) +
                              .00005 * (i & 1 ? -1. : 1.);
        vertices.push_back(Point::new_scale(radius * std::cos(theta), radius * std::sin(theta)));
    }
    vertices.back() = vertices.front();
    Points points {vertices.front()};
    for (size_t i = 0; i < facets; ++i) {
        const size_t subdivisions = 1 + i % 3;
        for (size_t j = 1; j <= subdivisions; ++j) {
            const double t = double(j) / subdivisions;
            const Vec2d point = (1. - t) * vertices[i].cast<double>() + t * vertices[i + 1].cast<double>();
            points.emplace_back(coord_t(std::llround(point.x())), coord_t(std::llround(point.y())));
        }
    }
    const auto segments = uniform_motion_segments(points, .95, 1.);
    const auto old_runs = texture_mapping_line_width_motion_runs(segments, scale_(.012));
    require_simplified_motion_budget(segments, old_runs, .012, true, false);
    const size_t old_commands = simplified_motion_commands(old_runs);
    REQUIRE(old_commands > 0);
    REQUIRE(old_commands <= 16);
    bool merge_attributes = false;
    SECTION("Path V2 retains exact attributes") {}
    SECTION("Line width permits bounded attribute merging") { merge_attributes = true; }
    const auto runs = texture_mapping_simplified_motion_runs(segments, scale_(.012), true, merge_attributes);
    require_simplified_motion_budget(segments, runs, .012, true, merge_attributes);
    const size_t commands = simplified_motion_commands(runs);
    INFO("existing arc commands=" << old_commands << ", simplified commands=" << commands);
    // A few locally retained safe motions are acceptable; merely producing
    // some arcs while doubling the final command count is a regression.
    CHECK(commands <= old_commands + 2);
    CHECK(commands < old_commands * 2);
    CHECK(runs.front().polyline.points.front() == points.front());
    CHECK(runs.back().polyline.points.back() == points.back());
}

TEST_CASE("Protected Mapping paths compact only exact same-direction collinear samples",
          "[texture-mapping][line-width-geometry][mapping-motion-simplification]")
{
    Points points;
    for (size_t i = 0; i <= 100; ++i)
        points.push_back(Point::new_scale(double(i) * .08, 0.));
    bool tiny_bend = false;
    SECTION("A protected straight path emits a single unchanged G1") {}
    SECTION("One integer unit of real protected geometry remains exact") {
        tiny_bend = true;
        points[50].y() = 1;
    }
    auto segments = uniform_motion_segments(points, .95, 1.);
    for (auto &segment : segments)
        segment.preserve_geometry = true;
    for (const bool arc_enabled : {false, true}) {
        const auto runs = texture_mapping_simplified_motion_runs(segments, scale_(.012), arc_enabled, true);
        require_simplified_motion_budget(segments, runs, .012, arc_enabled, true);
        REQUIRE(runs.size() == 1);
        const Points expected = tiny_bend ? Points {points.front(), points[49], points[50], points[51], points.back()} :
                                           Points {points.front(), points.back()};
        CHECK(runs.front().polyline.points == expected);
        CHECK(simplified_motion_commands(runs) == expected.size() - 1);
        CHECK_FALSE(motion_run_contains_arc(runs.front()));
        CHECK(runs.front().target_width_mm == .95);
        CHECK(runs.front().flow_scale == 1.);
    }
}

TEST_CASE("Mapping material budgeting spans short curve and long straight source ranges",
          "[texture-mapping][line-width-geometry][mapping-motion-simplification]")
{
    // Eight short source chords are within the contour tolerance of their true
    // arc, whose natural length difference exceeds the stricter G1 .1% budget.
    // The ordinary ArcFitter length tolerance permits this arc both alone and
    // beside a long chain, with E computed from its actual emitted arc length.
    const auto curve = uniform_motion_segments(sampled_motion_circle(.3, 8, double(PI) / 2.), .95, 1.);
    const auto old_curve_runs = texture_mapping_line_width_motion_runs(curve, scale_(.012));
    REQUIRE_FALSE(old_curve_runs.empty());
    REQUIRE(std::any_of(old_curve_runs.begin(), old_curve_runs.end(), motion_run_contains_arc));
    double original_curve_length = 0., old_curve_length = 0.;
    for (const auto &segment : curve)
        original_curve_length += length_mm(segment.start, segment.target);
    for (const auto &run : old_curve_runs)
        old_curve_length += motion_run_length_mm(run);
    const double old_relative_length_error = std::abs(old_curve_length - original_curve_length) / original_curve_length;
    REQUIRE(old_relative_length_error > .001);
    REQUIRE(old_relative_length_error <= DEFAULT_ARC_LENGTH_PERCENT_TOLERANCE);
    auto segments = curve;
    SECTION("The complete path permits a useful short arc") {
        segments.push_back({Point::new_scale(2., 2.), Point::new_scale(22., 2.),
                            1., .95, segments.size(), true});
    }
    SECTION("An isolated curve retains ordinary arc length semantics") {}
    const auto runs = texture_mapping_simplified_motion_runs(segments, scale_(.012), true, true);
    require_simplified_motion_budget(segments, runs, .012, true, true);
    CHECK(std::any_of(runs.begin(), runs.end(), motion_run_contains_arc));
    for (const auto &run : runs) {
        CHECK(run.target_width_mm == .95);
        CHECK(run.flow_scale == 1.);
    }
}

TEST_CASE("Line-width motion conservatively inherits source overhang speed and fan sections",
          "[texture-mapping][line-width-geometry][line-width-dynamic-overhang]")
{
    const std::vector<TextureMappingLineWidthSegment> segments {
        {Point::new_scale(0., .2), Point::new_scale(.35, .2), .4, .376, 0},
        {Point::new_scale(.35, .2), Point::new_scale(.7, .2), .6, .6, 1},
        {Point::new_scale(.7, .2), Point::new_scale(1.05, .2), 1., .95, 2}
    };
    const auto states = texture_mapping_line_width_speed_states(segments, {0., .35, .7, 1.05},
        {{0., .2, 40., false}, {.2, .6, 15., true}, {.6, 1.05, 30., false}});
    REQUIRE(states.has_value());
    REQUIRE(states->size() == segments.size());
    CHECK((*states)[0].speed_mm_s == 15.);
    CHECK((*states)[1].speed_mm_s == 15.);
    CHECK((*states)[2].speed_mm_s == 30.);
    CHECK((*states)[0].overhang_fan);
    CHECK((*states)[1].overhang_fan);
    CHECK_FALSE((*states)[2].overhang_fan);
}

TEST_CASE("Line-width source ownership survives trimmed paths and separate chains",
          "[texture-mapping][line-width-geometry][line-width-dynamic-overhang]")
{
    // Source owners 1 and 3 were removed by corner joining. Their slower speeds
    // and fan demand must not leak across the missing source spans or travels.
    const std::vector<TextureMappingLineWidthSegment> segments {
        {Point::new_scale(0., .2), Point::new_scale(.4, .2), .5, .5, 0},
        {Point::new_scale(.4, .2), Point::new_scale(.8, .2), .5, .5, 0},
        {Point::new_scale(3., .2), Point::new_scale(3.5, .2), 1., .95, 2, true},
        {Point::new_scale(3.5, .2), Point::new_scale(4., .2), .5, .5, 4}
    };
    const auto states = texture_mapping_line_width_speed_states(segments, {0., 1., 2., 3., 4., 5.},
        {{0., 1., 40., false}, {1., 2., 5., true}, {2., 3., 20., false},
         {3., 4., 10., true}, {4., 5., 35., false}});
    REQUIRE(states.has_value());
    REQUIRE(states->size() == 4);
    CHECK((*states)[0].speed_mm_s == 40.);
    CHECK((*states)[1].speed_mm_s == 40.);
    CHECK((*states)[2].speed_mm_s == 20.);
    CHECK((*states)[3].speed_mm_s == 35.);
    for (const auto &state : *states)
        CHECK_FALSE(state.overhang_fan);
}

TEST_CASE("Line-width source speed boundaries do not overlap at shared endpoints",
          "[texture-mapping][line-width-geometry][line-width-dynamic-overhang]")
{
    const std::vector<TextureMappingLineWidthSegment> segments {
        {Point::new_scale(0., 0.), Point::new_scale(1., 0.), 1., .95, 0},
        {Point::new_scale(1., 0.), Point::new_scale(2., 0.), 1., .95, 1}
    };
    const auto states = texture_mapping_line_width_speed_states(segments, {0., 1., 2.},
        {{0., 1., 40., false}, {1., 2., 10., true}});
    REQUIRE(states.has_value());
    CHECK((*states)[0].speed_mm_s == 40.);
    CHECK_FALSE((*states)[0].overhang_fan);
    CHECK((*states)[1].speed_mm_s == 10.);
    CHECK((*states)[1].overhang_fan);
}

TEST_CASE("Line-width speed transfer rejects incomplete or invalid source profiles",
          "[texture-mapping][line-width-geometry][line-width-dynamic-overhang]")
{
    std::vector<TextureMappingLineWidthSegment> segments {
        {Point::new_scale(0., 0.), Point::new_scale(1., 0.), 1., .95, 0},
        {Point::new_scale(1., 0.), Point::new_scale(2., 0.), 1., .95, 1}
    };
    std::vector<double> distances {0., 1., 2.};
    std::vector<TextureMappingLineWidthSourceSpeed> speeds {{0., 1., 40., false}, {1., 2., 20., true}};
    SECTION("Empty final path") { segments.clear(); }
    SECTION("Unknown source owner") { segments.back().source_segment_index = size_t(-1); }
    SECTION("Source owner beyond final endpoint") { segments.back().source_segment_index = 2; }
    SECTION("Empty source distances") { distances.clear(); }
    SECTION("Non-increasing source distances") { distances[1] = 0.; }
    SECTION("Negative source distance") { distances.front() = -1.; }
    SECTION("Non-finite source distance") { distances.back() = std::numeric_limits<double>::infinity(); }
    SECTION("Missing speed profile") { speeds.clear(); }
    SECTION("Uncovered source beginning") { speeds.front().source_begin_mm = .1; }
    SECTION("Uncovered source end") { speeds.back().source_end_mm = 1.9; }
    SECTION("Gap between speed sections") { speeds.back().source_begin_mm = 1.1; }
    SECTION("Overlapping speed sections") { speeds.back().source_begin_mm = .9; }
    SECTION("Non-monotone microscopic speed sections") {
        speeds = {{0., 1e-8, 40., false}, {0., 5e-9, 20., true}, {5e-9, 2., 30., false}};
    }
    SECTION("Zero-length speed section") { speeds.back().source_end_mm = 1.; }
    SECTION("Non-finite speed section boundary") { speeds.front().source_end_mm = std::numeric_limits<double>::quiet_NaN(); }
    SECTION("Zero speed") { speeds.back().speed_mm_s = 0.; }
    SECTION("Negative speed") { speeds.back().speed_mm_s = -1.; }
    SECTION("Non-finite speed") { speeds.back().speed_mm_s = std::numeric_limits<double>::quiet_NaN(); }
    CHECK_FALSE(texture_mapping_line_width_speed_states(segments, distances, speeds).has_value());
}

TEST_CASE("Line-width speed transfer propagates cancellation without changing final motion",
          "[texture-mapping][line-width-geometry][line-width-dynamic-overhang]")
{
    const std::vector<TextureMappingLineWidthSegment> segments {
        {Point::new_scale(0., .25), Point::new_scale(1., .25), .5, .5, 0}
    };
    size_t calls = 0;
    CHECK_THROWS_AS(texture_mapping_line_width_speed_states(segments, {0., 1.}, {{0., 1., 20., true}}, [&]() {
        if (++calls == 3)
            throw std::runtime_error("canceled source speed transfer");
    }), std::runtime_error);
    CHECK(segments.front().start == Point::new_scale(0., .25));
    CHECK(segments.front().target == Point::new_scale(1., .25));
    CHECK(segments.front().flow_scale == .5);
    CHECK(segments.front().target_width_mm == .5);
}
